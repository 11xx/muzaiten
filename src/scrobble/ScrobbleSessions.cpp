#include "scrobble/ScrobbleSessions.h"

#include "db/Database.h"
#include "db/SettingsMirror.h"
#include "db/SqlUtil.h"
#include "scrobble/ScrobbleDestination.h"

#include <QScopeGuard>
#include <QSqlQuery>
#include <QSqlError>
#include <QUuid>
#include <atomic>
#include <sodium.h>

namespace {
using Backend = ScrobbleSessions::Backend;
using Result = ScrobbleSessions::Result;
using Operation = ExtensionSecrets::HostOperation;

QString newSlot() { return QUuid::createUuid().toString(QUuid::WithoutBraces); }

std::optional<Backend> parseBackend(const QString &name)
{
    for (const auto candidate : {Backend::Keyring, Backend::Passphrase, Backend::SessionMemory})
        if (extensionSecretBackendName(candidate) == name) return candidate;
    return std::nullopt;
}
}

ScrobbleSessions::ScrobbleSessions(Database &settings, ExtensionSecrets &secrets, const QString &path, RetainedSettings retained)
    : m_settings(settings), m_retained(std::move(retained)), m_secrets(secrets), m_connection(QStringLiteral("scrobbler-sessions-") + newSlot()),
      m_database(QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), m_connection))
{
    if (path.isEmpty()) return;
    m_database.setDatabaseName(path);
    m_database.setConnectOptions(QStringLiteral("QSQLITE_BUSY_TIMEOUT=5000"));
    if (!m_database.open()) return;
    // Route changes share the lifetime of the library that holds the legacy rows.
    QSqlQuery query(m_database);
    if (!query.exec(QStringLiteral("PRAGMA synchronous=FULL"))
        || !query.exec(QStringLiteral("CREATE TABLE IF NOT EXISTS scrobbler_session_routes("
                                      "id TEXT PRIMARY KEY, backend TEXT NOT NULL, slot TEXT NOT NULL, account TEXT NOT NULL)"))
        || !query.exec(QStringLiteral("CREATE TABLE IF NOT EXISTS scrobbler_session_disconnects("
                                      "id TEXT PRIMARY KEY, backend TEXT NOT NULL, slot TEXT NOT NULL, "
                                      "clear_legacy INTEGER)"))
        || !SqlUtil::ensureColumn(m_database, QStringLiteral("scrobbler_session_disconnects"),
                                  QStringLiteral("clear_legacy"),
                                  QStringLiteral("clear_legacy INTEGER"), nullptr)
        || !query.exec(QStringLiteral("SELECT id, backend, slot, account FROM scrobbler_session_routes"))) return;

    while (query.next()) {
        const QString backend = query.value(1).toString();
        const auto selected = parseBackend(backend);
        const QString slot = query.value(2).toString();
        if ((!selected && backend != QLatin1String("disconnected"))
            || (slot != QLatin1String("initial") && !ScrobbleDestinationConfig::isCustomId(slot))) return;
        m_routes.insert(query.value(0).toString(), {selected, slot, query.value(3).toString()});
    }
    if (query.lastError().isValid()) return;
    if (!query.exec(QStringLiteral("SELECT id, backend, slot, clear_legacy FROM scrobbler_session_disconnects"))) return;
    while (query.next()) {
        const QString id = query.value(0).toString();
        const QString backendName = query.value(1).toString();
        const auto backend = parseBackend(backendName);
        const QString slot = query.value(2).toString();
        // Rows upgraded from the 3-column disconnect table carry NULL here;
        // infer legacy cleanup from profile authority while preserving explicit 0/1 values.
        const bool clearLegacy = query.value(3).isNull() ? !bool(m_retained) : (query.value(3).toInt() != 0);
        if ((!backend && backendName != QLatin1String("disconnected"))
            || (slot != QLatin1String("initial") && !ScrobbleDestinationConfig::isCustomId(slot))) return;
        m_pendingDisconnects.insert(id, {backend, slot, clearLegacy, !backend.has_value()});
    }
    m_ready = !query.lastError().isValid();
}

ScrobbleSessions::~ScrobbleSessions()
{
    invalidateAll();
    if (m_database.isOpen()) m_database.close();
    m_database = QSqlDatabase();
    QSqlDatabase::removeDatabase(m_connection);
}

ScrobbleSessions::Value ScrobbleSessions::secret(QString text)
{
    auto bytes = text.toUtf8();
    if (!text.isEmpty()) sodium_memzero(text.data(), text.size() * sizeof(QChar));
    if (bytes.isEmpty() || bytes.size() > ExtensionSecrets::maxValueBytes || bytes.contains('\0')
        || bytes.contains('\r') || bytes.contains('\n')) {
        ExtensionSecrets::wipe(bytes);
        return {};
    }
    return std::make_shared<ExtensionSecrets::Sensitive>(std::move(bytes));
}

QString ScrobbleSessions::legacyKey(const QString &id)
{
    return id == ScrobbleDestinationConfig::lastFmId() ? QStringLiteral("lastfm.sessionKey")
                                                     : ScrobbleDestinationConfig::tokenSettingKey(id);
}

QString ScrobbleSessions::legacy(const QString &id) const
{
    return originalSetting(legacyKey(id));
}

QString ScrobbleSessions::originalSetting(const QString &key) const
{
    return m_retained ? m_retained(key) : m_settings.setting(key);
}

ScrobbleSessions::Route ScrobbleSessions::route(const QString &id) const
{
    return m_routes.value(id, {{}, QStringLiteral("initial")});
}

bool ScrobbleSessions::publish(const QString &id, const Route &selected, bool keepPendingLegacyCleanup)
{
    QSqlQuery query(m_database);
    if (!query.exec(QStringLiteral("BEGIN IMMEDIATE"))) return false;
    auto rollback = qScopeGuard([this] { QSqlQuery(m_database).exec(QStringLiteral("ROLLBACK")); });
    const QString expectedBackend = selected.backend ? extensionSecretBackendName(*selected.backend)
                                                     : QStringLiteral("disconnected");
    const QString expectedAccount = selected.account.isNull() ? QStringLiteral("") : selected.account;
    if (!query.prepare(QStringLiteral("INSERT INTO scrobbler_session_routes VALUES(?,?,?,?) ON CONFLICT(id) "
                                      "DO UPDATE SET backend=excluded.backend, slot=excluded.slot, account=excluded.account"))) return false;
    query.addBindValue(id);
    query.addBindValue(expectedBackend);
    query.addBindValue(selected.slot);
    query.addBindValue(expectedAccount);
    if (!query.exec()) return false;
    {
        QSqlQuery verify(m_database);
        if (!verify.prepare(QStringLiteral(
                "SELECT backend, slot, account FROM scrobbler_session_routes WHERE id = ?"))) return false;
        verify.addBindValue(id);
        if (!verify.exec() || !verify.next()) return false;
        if (verify.value(0).isNull() || verify.value(0).toString() != expectedBackend
            || verify.value(1).isNull() || verify.value(1).toString() != selected.slot
            || verify.value(2).isNull() || verify.value(2).toString() != expectedAccount) return false;
    }
    if (keepPendingLegacyCleanup) {
        if (!query.prepare(QStringLiteral(
                "INSERT INTO scrobbler_session_disconnects(id, backend, slot, clear_legacy) "
                "VALUES(?, 'disconnected', ?, 1) "
                "ON CONFLICT(id) DO UPDATE SET backend='disconnected', slot=excluded.slot, clear_legacy=1"))) return false;
        query.addBindValue(id);
        query.addBindValue(selected.slot);
        if (!query.exec()) return false;
        QSqlQuery verify(m_database);
        if (!verify.prepare(QStringLiteral(
                "SELECT backend, slot, clear_legacy FROM scrobbler_session_disconnects WHERE id = ?"))) return false;
        verify.addBindValue(id);
        if (!verify.exec() || !verify.next()) return false;
        if (verify.value(0).isNull() || verify.value(0).toString() != QLatin1String("disconnected")
            || verify.value(1).isNull() || verify.value(1).toString() != selected.slot
            || verify.value(2).isNull() || verify.value(2).toInt() != 1) return false;
    } else {
        if (!query.prepare(QStringLiteral("DELETE FROM scrobbler_session_disconnects WHERE id = ?"))) return false;
        query.addBindValue(id);
        if (!query.exec()) return false;
        QSqlQuery verify(m_database);
        if (!verify.prepare(QStringLiteral(
                "SELECT COUNT(*) FROM scrobbler_session_disconnects WHERE id = ?"))) return false;
        verify.addBindValue(id);
        if (!verify.exec() || !verify.next() || verify.value(0).toInt() != 0) return false;
    }
    if (!query.exec(QStringLiteral("COMMIT"))) return false;
    rollback.dismiss();
    m_routes.insert(id, selected);
    if (keepPendingLegacyCleanup) {
        m_pendingDisconnects.insert(id, {std::nullopt, selected.slot, true, true});
    } else {
        m_pendingDisconnects.remove(id);
    }
    return true;
}

bool ScrobbleSessions::markPendingDisconnect(const QString &id, Backend backend, const QString &slot, bool clearLegacy)
{
    QSqlQuery query(m_database);
    if (!query.exec(QStringLiteral("BEGIN IMMEDIATE"))) return false;
    auto rollback = qScopeGuard([this] { QSqlQuery(m_database).exec(QStringLiteral("ROLLBACK")); });
    const QString expectedBackend = extensionSecretBackendName(backend);
    const int expectedClearLegacy = clearLegacy ? 1 : 0;
    if (!query.prepare(QStringLiteral(
            "INSERT INTO scrobbler_session_disconnects(id, backend, slot, clear_legacy) VALUES(?,?,?,?) "
            "ON CONFLICT(id) DO UPDATE SET backend=excluded.backend, slot=excluded.slot, "
            "clear_legacy=excluded.clear_legacy"))) return false;
    query.addBindValue(id);
    query.addBindValue(expectedBackend);
    query.addBindValue(slot);
    query.addBindValue(expectedClearLegacy);
    if (!query.exec()) return false;
    {
        QSqlQuery verify(m_database);
        if (!verify.prepare(QStringLiteral(
                "SELECT backend, slot, clear_legacy FROM scrobbler_session_disconnects WHERE id = ?"))) return false;
        verify.addBindValue(id);
        if (!verify.exec() || !verify.next()) return false;
        if (verify.value(0).isNull() || verify.value(0).toString() != expectedBackend
            || verify.value(1).isNull() || verify.value(1).toString() != slot
            || verify.value(2).isNull() || verify.value(2).toInt() != expectedClearLegacy) return false;
    }
    if (!query.exec(QStringLiteral("COMMIT"))) return false;
    rollback.dismiss();
    m_pendingDisconnects.insert(id, {backend, slot, clearLegacy, false});
    return true;
}

bool ScrobbleSessions::clearPendingDisconnect(const QString &id)
{
    QSqlQuery query(m_database);
    if (!query.exec(QStringLiteral("BEGIN IMMEDIATE"))) return false;
    auto rollback = qScopeGuard([this] { QSqlQuery(m_database).exec(QStringLiteral("ROLLBACK")); });
    if (!query.prepare(QStringLiteral("DELETE FROM scrobbler_session_disconnects WHERE id = ?"))) return false;
    query.addBindValue(id);
    if (!query.exec()) return false;
    {
        QSqlQuery verify(m_database);
        if (!verify.prepare(QStringLiteral("SELECT COUNT(*) FROM scrobbler_session_disconnects WHERE id = ?"))) return false;
        verify.addBindValue(id);
        if (!verify.exec() || !verify.next() || verify.value(0).toInt() != 0) return false;
    }
    if (!query.exec(QStringLiteral("COMMIT"))) return false;
    rollback.dismiss();
    m_pendingDisconnects.remove(id);
    return true;
}

ScrobbleSessions::Epoch ScrobbleSessions::epoch(const QString &id)
{
    auto &current = m_epochs[id];
    if (!current) current = makeScrobblePermit();
    return current;
}

void ScrobbleSessions::invalidate(const QString &id)
{
    if (auto current = m_epochs.take(id)) revokeScrobblePermit(current);
}

void ScrobbleSessions::invalidateAll()
{
    for (const auto &current : std::as_const(m_epochs)) revokeScrobblePermit(current);
    m_epochs.clear();
}

ScrobbleSessions::Status ScrobbleSessions::status(const QString &id) const
{
    const auto selected = route(id);
    const bool exists = !legacy(id).isEmpty();
    const bool legacyActive = !m_routes.contains(id);
    const auto account = id == ScrobbleDestinationConfig::lastFmId() && legacyActive
        ? originalSetting(QStringLiteral("lastfm.username")) : selected.account;
    const auto pending = m_pendingDisconnects.constFind(id);
    const bool pendingDeleted = pending != m_pendingDisconnects.cend() && pending->deleted;
    const bool environmentActive = !pendingDeleted && !m_retained && legacyActive && !exists
        && id == ScrobbleDestinationConfig::listenBrainzId()
        && bool(secret(QString::fromLocal8Bit(qgetenv("LISTENBRAINZ_TOKEN")).trimmed()));
    return {pendingDeleted ? std::nullopt : selected.backend, exists, exists && legacyActive, bool(m_retained),
            !m_ready || pendingDeleted ? Result::Unavailable : busy(id) ? Result::Busy : Result::Missing,
            pendingDeleted ? QString() : account, environmentActive};
}

void ScrobbleSessions::request(const QString &id, const Route &selected, Operation operation,
                                Value value, ExtensionSecrets::Reply reply, Epoch auth)
{
    const auto current = epoch(id);
    m_secrets.requestScrobbler(*selected.backend, id, selected.slot, operation, std::move(value),
        [current, auth] { return scrobbleCurrent(current) && scrobbleCurrent(auth); }, std::move(reply));
}

void ScrobbleSessions::read(const QString &id, ExtensionSecrets::Reply reply, bool upload)
{
    if (!m_ready || legacyKey(id).isEmpty()) { reply(Result::Unavailable, {}); return; }
    if (busy(id)) { reply(Result::Busy, {}); return; }
    const auto selected = route(id);
    if (const auto pendingIt = m_pendingDisconnects.constFind(id); pendingIt != m_pendingDisconnects.cend()) {
        const auto pending = *pendingIt;
        if (pending.deleted || !pending.backend || !selected.backend
            || *selected.backend != *pending.backend || selected.slot != pending.slot) {
            m_mutating.insert(id);
            const auto finishRecovery = [this, id, reply = std::move(reply)](Result r) mutable {
                m_mutating.remove(id);
                reply(r == Result::Ok ? Result::Missing : Result::Unavailable, {});
            };
            if (!pending.backend && !selected.backend && m_routes.contains(id)) {
                completeLegacyDisconnectCleanup(id, pending.clearLegacy, std::move(finishRecovery));
                return;
            }
            finalizePendingDisconnect(id, pending.clearLegacy, std::move(finishRecovery));
            return;
        }
        // Reconcile an interrupted disconnect against the secret backend before
        // advertising the route as active or disconnected.
        request(id, selected, Operation::Get, {},
                [this, id, clearLegacy = pending.clearLegacy, reply = std::move(reply)](Result result, QByteArrayView value) mutable {
            if (result == Result::Missing) {
                if (busy(id)) { reply(Result::Busy, {}); return; }
                m_mutating.insert(id);
                finalizePendingDisconnect(id, clearLegacy, [this, id, reply = std::move(reply)](Result r) mutable {
                    m_mutating.remove(id);
                    reply(r == Result::Ok ? Result::Missing : Result::Unavailable, {});
                });
                return;
            }
            if (result == Result::Ok) {
                if (busy(id)) { reply(Result::Busy, {}); return; }
                if (!clearPendingDisconnect(id)) {
                    reply(Result::Unavailable, {});
                    return;
                }
            }
            reply(result, value);
        });
        return;
    }
    if (selected.backend) { request(id, selected, Operation::Get, {}, std::move(reply)); return; }
    auto value = m_routes.contains(id) ? Value{} : secret(legacy(id));
    if (!value && upload && !m_retained && !m_routes.contains(id) && id == ScrobbleDestinationConfig::listenBrainzId())
        value = secret(QString::fromLocal8Bit(qgetenv("LISTENBRAINZ_TOKEN")).trimmed());
    reply(value ? Result::Ok : Result::Missing, value ? QByteArrayView(value->bytes) : QByteArrayView());
}

bool ScrobbleSessions::startMutation(const QString &id, const Done &done)
{
    if (!m_ready || legacyKey(id).isEmpty()) { done(Result::Unavailable); return false; }
    if (busy(id)) { done(Result::Busy); return false; }
    m_mutating.insert(id);
    return true;
}

void ScrobbleSessions::finishMutation(const QString &id, const Done &done, Result result)
{
    m_mutating.remove(id);
    done(result);
}

bool ScrobbleSessions::hasConfirmedPendingDisconnect(const QString &id) const
{
    const auto it = m_pendingDisconnects.constFind(id);
    return it != m_pendingDisconnects.cend() && it->deleted;
}

void ScrobbleSessions::adopt(const QString &id, Backend backend, Done done)
{
    if (backend == Backend::SessionMemory || m_routes.contains(id) || m_pendingDisconnects.contains(id)) {
        done(Result::Conflict);
        return;
    }
    const auto value = secret(legacy(id));
    if (!value) { done(Result::Missing); return; }
    copy(id, backend, value, true, std::move(done), {}, status(id).account);
}

void ScrobbleSessions::store(const QString &id, Backend backend, Value value, Done done, Epoch auth, QString account)
{
    if (!m_ready || legacyKey(id).isEmpty()) { done(Result::Unavailable); return; }
    if (!value) { done(Result::Missing); return; }
    if (const auto pendingIt = m_pendingDisconnects.constFind(id); pendingIt != m_pendingDisconnects.cend()) {
        if (!startMutation(id, done)) return;
        const auto pending = *pendingIt;
        const auto selected = route(id);
        if (pending.deleted || !pending.backend || !selected.backend
            || *selected.backend != *pending.backend || selected.slot != pending.slot) {
            auto resume = [this, id, backend, value = std::move(value), done = std::move(done),
                           auth = std::move(auth), account = std::move(account)](Result r) mutable {
                m_mutating.remove(id);
                if (r != Result::Ok) { done(Result::Unavailable); return; }
                store(id, backend, std::move(value), std::move(done), std::move(auth), std::move(account));
            };
            if (!pending.backend && !selected.backend && m_routes.contains(id)) {
                completeLegacyDisconnectCleanup(id, pending.clearLegacy, std::move(resume));
            } else {
                finalizePendingDisconnect(id, pending.clearLegacy, std::move(resume));
            }
            return;
        }
        // Reconcile an indeterminate backend delete before replacing the route
        // so confirmed deletions finish recorded legacy cleanup and pre-delete
        // interruptions preserve the existing credential.
        request(id, selected, Operation::Get, {},
                [this, id, backend, value = std::move(value), done = std::move(done),
                 auth, account = std::move(account), clearLegacy = pending.clearLegacy](Result result, QByteArrayView) mutable {
            if (result == Result::Missing) {
                finalizePendingDisconnect(id, clearLegacy,
                    [this, id, backend, value = std::move(value), done = std::move(done),
                     auth = std::move(auth), account = std::move(account)](Result r) mutable {
                        m_mutating.remove(id);
                        if (r != Result::Ok) { done(Result::Unavailable); return; }
                        store(id, backend, std::move(value), std::move(done), std::move(auth), std::move(account));
                    });
                return;
            }
            if (result == Result::Ok) {
                if (!clearPendingDisconnect(id)) {
                    finishMutation(id, done, Result::Unavailable);
                    return;
                }
                m_mutating.remove(id);
                store(id, backend, std::move(value), std::move(done), std::move(auth), std::move(account));
                return;
            }
            finishMutation(id, done, result);
        }, auth);
        return;
    }
    const auto selected = route(id);
    if ((selected.backend && backend != selected.backend)
        || (!m_routes.contains(id) && !legacy(id).isEmpty())) { done(Result::Conflict); return; }
    copy(id, backend, std::move(value), false, std::move(done), std::move(auth), std::move(account));
}

void ScrobbleSessions::probe(const QString &id, Backend backend, Done done)
{
    if (!m_ready) { done(Result::Unavailable); return; }
    const auto selected = route(id);
    // Rotation writes into a fresh slot in the destination collection, so probe
    // that target destination rather than only the existing credential slot.
    const Route target{backend, selected.backend ? newSlot() : selected.slot};
    request(id, target, Operation::Probe, {},
        [done = std::move(done)](Result result, QByteArrayView) { done(result); });
}

void ScrobbleSessions::copy(const QString &id, Backend backend, Value value, bool adopting, Done done, Epoch auth, QString account)
{
    if (!startMutation(id, done)) return;
    const auto previous = route(id);
    const Route next{backend, previous.backend ? newSlot() : previous.slot, std::move(account)};
    const auto input = value;
    request(id, next, Operation::Copy, std::move(value),
        [this, id, next, previous, input, adopting, done = std::move(done)](Result result, QByteArrayView) {
        if (result == Result::Ok && adopting) {
            const auto source = secret(legacy(id));
            if (!source || source->bytes != input->bytes || status(id).account != next.account) result = Result::Conflict;
        }
        if (result == Result::Ok && !publish(id, next)) result = Result::Unavailable;
        if (result == Result::Ok && previous.backend) {
            // This immutable slot belongs to the retired route. A live
            // destination changing address cannot make it authoritative again.
            m_secrets.requestScrobbler(*previous.backend, id, previous.slot, Operation::Delete, {},
                [] { return true; }, [this, id, done](Result, QByteArrayView) {
                    finishMutation(id, done, Result::Ok);
                });
            return;
        }
        finishMutation(id, done, result);
    }, std::move(auth));
}

void ScrobbleSessions::completeLegacyDisconnectCleanup(const QString &id, bool clearLegacy, Done done)
{
    if (!clearLegacy || m_retained) {
        done(clearPendingDisconnect(id) ? Result::Ok : Result::Unavailable);
        return;
    }
    const QString key = legacyKey(id);
    if (m_settings.removeSetting(key)) {
        auto verifyAndFinish = [this, id, key, done = std::move(done)](bool flushOk) mutable {
            if (!flushOk) {
                done(Result::Unavailable);
                return;
            }
            // Verify directly against SQLite that the plaintext legacy
            // credential row is durably absent before retiring the pending
            // disconnect intent or publishing a replacement route.
            QSqlQuery verify(m_database);
            if (!verify.prepare(QStringLiteral("SELECT COUNT(*) FROM app_settings WHERE key = ?"))) {
                done(Result::Unavailable);
                return;
            }
            verify.addBindValue(key);
            if (!verify.exec() || !verify.next() || verify.value(0).toInt() != 0) {
                done(Result::Unavailable);
                return;
            }
            done(clearPendingDisconnect(id) ? Result::Ok : Result::Unavailable);
        };
        if (auto mirror = m_settings.settingsMirror()) {
            mirror->flush(this, std::move(verifyAndFinish));
            return;
        }
        verifyAndFinish(true);
        return;
    }
    done(Result::Unavailable);
}

void ScrobbleSessions::finalizePendingDisconnect(const QString &id, bool clearLegacy, Done done)
{
    const bool needsLegacyCleanup = clearLegacy && !m_retained;
    if (!publish(id, {{}, newSlot()}, needsLegacyCleanup)) {
        if (auto it = m_pendingDisconnects.find(id); it != m_pendingDisconnects.end()) it->deleted = true;
        done(Result::Unavailable);
        return;
    }
    if (!needsLegacyCleanup) {
        done(Result::Ok);
        return;
    }
    completeLegacyDisconnectCleanup(id, clearLegacy, std::move(done));
}

void ScrobbleSessions::disconnect(const QString &id, Done done)
{
    if (!startMutation(id, done)) return;
    const auto selected = route(id);
    const bool clearLegacy = !m_retained;
    if (!selected.backend) {
        finalizePendingDisconnect(id, clearLegacy, [this, id, done = std::move(done)](Result r) {
            finishMutation(id, done, r);
        });
        return;
    }
    // Persist the disconnect intent before deleting the backend secret so a
    // routes-database timeout aborts with both route and credential intact, and
    // a later failure after deletion remains durably recoverable through
    // writable legacy settings cleanup.
    if (!markPendingDisconnect(id, *selected.backend, selected.slot, clearLegacy)) {
        finishMutation(id, done, Result::Unavailable);
        return;
    }
    request(id, selected, Operation::Delete, {}, [this, id, clearLegacy, done = std::move(done)](Result result, QByteArrayView) mutable {
        if (result == Result::Ok || result == Result::Missing) {
            if (auto it = m_pendingDisconnects.find(id); it != m_pendingDisconnects.end()) it->deleted = true;
            finalizePendingDisconnect(id, clearLegacy, [this, id, done = std::move(done)](Result r) {
                finishMutation(id, done, r);
            });
            return;
        }
        clearPendingDisconnect(id);
        finishMutation(id, done, result);
    });
}

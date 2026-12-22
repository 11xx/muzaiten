#include "scrobble/ScrobbleSessions.h"

#include "db/Database.h"
#include "db/SettingsMirror.h"
#include "native/Crypto.h"
#include "scrobble/ScrobbleDestination.h"

#include <atomic>
#include <filesystem>
#include <sodium.h>
#include <string>
#include <string_view>

namespace {
using Backend = ScrobbleSessions::Backend;
using Result = ScrobbleSessions::Result;
using Operation = ExtensionSecrets::HostOperation;
using muzaiten::native::SqliteDb;
using muzaiten::native::SqliteOpenOptions;
using muzaiten::native::SqliteStmt;
using muzaiten::native::SqliteTransaction;

std::filesystem::path toFsPath(const QString &path)
{
    const QByteArray encoded = path.toUtf8();
    return std::filesystem::path(std::string(encoded.constData(), static_cast<size_t>(encoded.size())));
}

QString fromUtf8(std::string_view view)
{
    return QString::fromUtf8(view.data(), static_cast<qsizetype>(view.size()));
}

bool bindText(SqliteStmt &stmt, int index, const QString &value)
{
    const QByteArray utf8 = value.toUtf8();
    return stmt.bind(index, std::string_view(utf8.constData(), static_cast<size_t>(utf8.size())));
}

QString newSlot() { return QString::fromStdString(muzaiten::native::randomUuidV4()); }

std::optional<Backend> parseBackend(const QString &name)
{
    for (const auto candidate : {Backend::Keyring, Backend::Passphrase, Backend::SessionMemory})
        if (extensionSecretBackendName(candidate) == name) return candidate;
    return std::nullopt;
}
}

ScrobbleSessions::ScrobbleSessions(Database &settings, ExtensionSecrets &secrets, const QString &path, RetainedSettings retained)
    : m_settings(settings), m_retained(std::move(retained)), m_secrets(secrets)
{
    if (path.isEmpty()) return;
    SqliteOpenOptions opts;
    opts.readOnly = false;
    opts.createIfMissing = true;
    opts.walMode = false;
    opts.foreignKeys = false;
    opts.synchronousNormal = false;
    opts.busyTimeoutMs = 5000;
    auto opened = SqliteDb::open(toFsPath(path), opts);
    if (!opened) return;
    m_database = std::move(*opened);

    // Route changes share the lifetime of the library that holds the legacy rows.
    if (!m_database.exec("PRAGMA synchronous=FULL")
        || !m_database.exec("CREATE TABLE IF NOT EXISTS scrobbler_session_routes("
                            "id TEXT PRIMARY KEY, backend TEXT NOT NULL, slot TEXT NOT NULL, account TEXT NOT NULL)")
        || !m_database.exec("CREATE TABLE IF NOT EXISTS scrobbler_session_disconnects("
                            "id TEXT PRIMARY KEY, backend TEXT NOT NULL, slot TEXT NOT NULL, "
                            "clear_legacy INTEGER)")
        || !m_database.ensureColumn("scrobbler_session_disconnects", "clear_legacy", "clear_legacy INTEGER")) {
        return;
    }

    {
        auto query = m_database.prepare("SELECT id, backend, slot, account FROM scrobbler_session_routes");
        if (!query) return;
        while (true) {
            auto row = query->step();
            if (!row) return;
            if (!*row) break;
            const QString backend = fromUtf8(query->columnTextView(1));
            const auto selected = parseBackend(backend);
            const QString slot = fromUtf8(query->columnTextView(2));
            if ((!selected && backend != QLatin1String("disconnected"))
                || (slot != QLatin1String("initial") && !ScrobbleDestinationConfig::isCustomId(slot))) return;
            m_routes.insert(fromUtf8(query->columnTextView(0)),
                            {selected, slot, fromUtf8(query->columnTextView(3))});
        }
    }
    {
        auto query = m_database.prepare("SELECT id, backend, slot, clear_legacy FROM scrobbler_session_disconnects");
        if (!query) return;
        while (true) {
            auto row = query->step();
            if (!row) return;
            if (!*row) break;
            const QString id = fromUtf8(query->columnTextView(0));
            const QString backendName = fromUtf8(query->columnTextView(1));
            const auto backend = parseBackend(backendName);
            const QString slot = fromUtf8(query->columnTextView(2));
            // Rows upgraded from the 3-column disconnect table carry NULL here;
            // infer legacy cleanup from profile authority while preserving explicit 0/1 values.
            const bool clearLegacy = query->columnIsNull(3) ? !bool(m_retained) : (query->columnInt(3) != 0);
            if ((!backend && backendName != QLatin1String("disconnected"))
                || (slot != QLatin1String("initial") && !ScrobbleDestinationConfig::isCustomId(slot))) return;
            m_pendingDisconnects.insert(id, {backend, slot, clearLegacy, !backend.has_value()});
        }
    }
    m_ready = true;
}

ScrobbleSessions::~ScrobbleSessions()
{
    m_alive.invalidate();
    invalidateAll();
    m_database.close();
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
    auto tx = SqliteTransaction::begin(m_database, SqliteTransaction::Mode::Immediate);
    if (!tx) return false;
    const QString expectedBackend = selected.backend ? extensionSecretBackendName(*selected.backend)
                                                     : QStringLiteral("disconnected");
    const QString expectedAccount = selected.account.isNull() ? QStringLiteral("") : selected.account;
    {
        auto stmt = m_database.prepare(
            "INSERT INTO scrobbler_session_routes VALUES(?,?,?,?) ON CONFLICT(id) "
            "DO UPDATE SET backend=excluded.backend, slot=excluded.slot, account=excluded.account");
        if (!stmt) return false;
        bindText(*stmt, 1, id);
        bindText(*stmt, 2, expectedBackend);
        bindText(*stmt, 3, selected.slot);
        bindText(*stmt, 4, expectedAccount);
        if (!stmt->exec()) return false;
    }
    {
        auto verify = m_database.prepare(
            "SELECT backend, slot, account FROM scrobbler_session_routes WHERE id = ?");
        if (!verify) return false;
        bindText(*verify, 1, id);
        auto row = verify->step();
        if (!row || !*row) return false;
        if (verify->columnIsNull(0) || fromUtf8(verify->columnTextView(0)) != expectedBackend
            || verify->columnIsNull(1) || fromUtf8(verify->columnTextView(1)) != selected.slot
            || verify->columnIsNull(2) || fromUtf8(verify->columnTextView(2)) != expectedAccount) return false;
    }
    if (keepPendingLegacyCleanup) {
        {
            auto stmt = m_database.prepare(
                "INSERT INTO scrobbler_session_disconnects(id, backend, slot, clear_legacy) "
                "VALUES(?, 'disconnected', ?, 1) "
                "ON CONFLICT(id) DO UPDATE SET backend='disconnected', slot=excluded.slot, clear_legacy=1");
            if (!stmt) return false;
            bindText(*stmt, 1, id);
            bindText(*stmt, 2, selected.slot);
            if (!stmt->exec()) return false;
        }
        auto verify = m_database.prepare(
            "SELECT backend, slot, clear_legacy FROM scrobbler_session_disconnects WHERE id = ?");
        if (!verify) return false;
        bindText(*verify, 1, id);
        auto row = verify->step();
        if (!row || !*row) return false;
        if (verify->columnIsNull(0) || fromUtf8(verify->columnTextView(0)) != QLatin1String("disconnected")
            || verify->columnIsNull(1) || fromUtf8(verify->columnTextView(1)) != selected.slot
            || verify->columnIsNull(2) || verify->columnInt(2) != 1) return false;
    } else {
        {
            auto stmt = m_database.prepare("DELETE FROM scrobbler_session_disconnects WHERE id = ?");
            if (!stmt) return false;
            bindText(*stmt, 1, id);
            if (!stmt->exec()) return false;
        }
        auto verify = m_database.prepare("SELECT COUNT(*) FROM scrobbler_session_disconnects WHERE id = ?");
        if (!verify) return false;
        bindText(*verify, 1, id);
        auto row = verify->step();
        if (!row || !*row || verify->columnInt(0) != 0) return false;
    }
    if (!tx->commit()) return false;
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
    auto tx = SqliteTransaction::begin(m_database, SqliteTransaction::Mode::Immediate);
    if (!tx) return false;
    const QString expectedBackend = extensionSecretBackendName(backend);
    const int expectedClearLegacy = clearLegacy ? 1 : 0;
    {
        auto stmt = m_database.prepare(
            "INSERT INTO scrobbler_session_disconnects(id, backend, slot, clear_legacy) VALUES(?,?,?,?) "
            "ON CONFLICT(id) DO UPDATE SET backend=excluded.backend, slot=excluded.slot, "
            "clear_legacy=excluded.clear_legacy");
        if (!stmt) return false;
        bindText(*stmt, 1, id);
        bindText(*stmt, 2, expectedBackend);
        bindText(*stmt, 3, slot);
        stmt->bind(4, expectedClearLegacy);
        if (!stmt->exec()) return false;
    }
    {
        auto verify = m_database.prepare(
            "SELECT backend, slot, clear_legacy FROM scrobbler_session_disconnects WHERE id = ?");
        if (!verify) return false;
        bindText(*verify, 1, id);
        auto row = verify->step();
        if (!row || !*row) return false;
        if (verify->columnIsNull(0) || fromUtf8(verify->columnTextView(0)) != expectedBackend
            || verify->columnIsNull(1) || fromUtf8(verify->columnTextView(1)) != slot
            || verify->columnIsNull(2) || verify->columnInt(2) != expectedClearLegacy) return false;
    }
    if (!tx->commit()) return false;
    m_pendingDisconnects.insert(id, {backend, slot, clearLegacy, false});
    return true;
}

bool ScrobbleSessions::clearPendingDisconnect(const QString &id)
{
    auto tx = SqliteTransaction::begin(m_database, SqliteTransaction::Mode::Immediate);
    if (!tx) return false;
    {
        auto stmt = m_database.prepare("DELETE FROM scrobbler_session_disconnects WHERE id = ?");
        if (!stmt) return false;
        bindText(*stmt, 1, id);
        if (!stmt->exec()) return false;
    }
    {
        auto verify = m_database.prepare("SELECT COUNT(*) FROM scrobbler_session_disconnects WHERE id = ?");
        if (!verify) return false;
        bindText(*verify, 1, id);
        auto row = verify->step();
        if (!row || !*row || verify->columnInt(0) != 0) return false;
    }
    if (!tx->commit()) return false;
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
            auto verify = m_database.prepare("SELECT COUNT(*) FROM app_settings WHERE key = ?");
            if (!verify) {
                done(Result::Unavailable);
                return;
            }
            bindText(*verify, 1, key);
            auto row = verify->step();
            if (!row || !*row || verify->columnInt(0) != 0) {
                done(Result::Unavailable);
                return;
            }
            done(clearPendingDisconnect(id) ? Result::Ok : Result::Unavailable);
        };
        if (auto mirror = m_settings.settingsMirror()) {
            mirror->flush(nullptr, [alive = m_alive.token(), verifyAndFinish = std::move(verifyAndFinish)](bool flushOk) mutable {
                if (!alive.alive()) return;
                verifyAndFinish(flushOk);
            });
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

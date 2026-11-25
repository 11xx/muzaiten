#include "scrobble/ScrobbleSessions.h"

#include "db/Database.h"
#include "db/SettingsMirror.h"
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
                                      "id TEXT PRIMARY KEY, backend TEXT NOT NULL, slot TEXT NOT NULL)"))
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
    if (!query.exec(QStringLiteral("SELECT id, backend, slot FROM scrobbler_session_disconnects"))) return;
    while (query.next()) {
        const QString id = query.value(0).toString();
        const auto backend = parseBackend(query.value(1).toString());
        const QString slot = query.value(2).toString();
        if (!backend || (slot != QLatin1String("initial") && !ScrobbleDestinationConfig::isCustomId(slot))) return;
        m_pendingDisconnects.insert(id, {*backend, slot, false});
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

bool ScrobbleSessions::publish(const QString &id, const Route &selected)
{
    QSqlQuery query(m_database);
    if (!query.exec(QStringLiteral("BEGIN IMMEDIATE"))) return false;
    auto rollback = qScopeGuard([this] { QSqlQuery(m_database).exec(QStringLiteral("ROLLBACK")); });
    if (!query.prepare(QStringLiteral("INSERT INTO scrobbler_session_routes VALUES(?,?,?,?) ON CONFLICT(id) "
                                      "DO UPDATE SET backend=excluded.backend, slot=excluded.slot, account=excluded.account"))) return false;
    query.addBindValue(id);
    query.addBindValue(selected.backend ? extensionSecretBackendName(*selected.backend)
                                        : QStringLiteral("disconnected"));
    query.addBindValue(selected.slot);
    query.addBindValue(selected.account.isNull() ? QStringLiteral("") : selected.account);
    if (!query.exec()) return false;
    if (!query.prepare(QStringLiteral("DELETE FROM scrobbler_session_disconnects WHERE id = ?"))) return false;
    query.addBindValue(id);
    if (!query.exec()) return false;
    if (!query.exec(QStringLiteral("COMMIT"))) return false;
    rollback.dismiss();
    m_routes.insert(id, selected);
    m_pendingDisconnects.remove(id);
    return true;
}

bool ScrobbleSessions::markPendingDisconnect(const QString &id, Backend backend, const QString &slot)
{
    QSqlQuery query(m_database);
    if (!query.prepare(QStringLiteral("INSERT INTO scrobbler_session_disconnects(id, backend, slot) VALUES(?,?,?) "
                                      "ON CONFLICT(id) DO UPDATE SET backend=excluded.backend, slot=excluded.slot"))) return false;
    query.addBindValue(id);
    query.addBindValue(extensionSecretBackendName(backend));
    query.addBindValue(slot);
    if (!query.exec()) return false;
    m_pendingDisconnects.insert(id, {backend, slot, false});
    return true;
}

bool ScrobbleSessions::clearPendingDisconnect(const QString &id)
{
    QSqlQuery query(m_database);
    if (!query.prepare(QStringLiteral("DELETE FROM scrobbler_session_disconnects WHERE id = ?"))) return false;
    query.addBindValue(id);
    if (!query.exec()) return false;
    m_pendingDisconnects.remove(id);
    return true;
}

ScrobbleSessions::Epoch ScrobbleSessions::epoch(const QString &id)
{
    auto &current = m_epochs[id];
    if (!current) current = std::make_shared<std::atomic_bool>(true);
    return current;
}

void ScrobbleSessions::invalidate(const QString &id)
{
    if (auto current = m_epochs.take(id)) *current = false;
}

void ScrobbleSessions::invalidateAll()
{
    for (const auto &current : std::as_const(m_epochs)) *current = false;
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
    return {pendingDeleted ? std::nullopt : selected.backend, exists, exists && legacyActive, bool(m_retained),
            !m_ready || pendingDeleted ? Result::Unavailable : busy(id) ? Result::Busy : Result::Missing,
            pendingDeleted ? QString() : account};
}

void ScrobbleSessions::request(const QString &id, const Route &selected, Operation operation,
                                Value value, ExtensionSecrets::Reply reply, Epoch auth)
{
    const auto current = epoch(id);
    m_secrets.requestScrobbler(*selected.backend, id, selected.slot, operation, std::move(value),
        [current, auth] { return current->load() && scrobbleCurrent(auth); }, std::move(reply));
}

void ScrobbleSessions::read(const QString &id, ExtensionSecrets::Reply reply, bool upload)
{
    if (!m_ready || legacyKey(id).isEmpty()) { reply(Result::Unavailable, {}); return; }
    if (busy(id)) { reply(Result::Busy, {}); return; }
    const auto selected = route(id);
    if (const auto pendingIt = m_pendingDisconnects.constFind(id); pendingIt != m_pendingDisconnects.cend()) {
        const auto pending = *pendingIt;
        if (pending.deleted || !selected.backend || *selected.backend != pending.backend || selected.slot != pending.slot) {
            if (!publish(id, {{}, newSlot()})) { reply(Result::Unavailable, {}); return; }
            reply(Result::Missing, {});
            return;
        }
        // Reconcile an interrupted disconnect against the secret backend before
        // advertising the route as active or disconnected.
        request(id, selected, Operation::Get, {}, [this, id, selected, reply = std::move(reply)](Result result, QByteArrayView value) {
            if (result == Result::Missing) {
                if (!publish(id, {{}, newSlot()})) {
                    if (auto it = m_pendingDisconnects.find(id); it != m_pendingDisconnects.end()) it->deleted = true;
                    reply(Result::Unavailable, {});
                    return;
                }
                reply(Result::Missing, {});
                return;
            }
            if (result == Result::Ok) {
                clearPendingDisconnect(id);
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

void ScrobbleSessions::adopt(const QString &id, Backend backend, Done done)
{
    if (backend == Backend::SessionMemory || m_routes.contains(id)) { done(Result::Conflict); return; }
    const auto value = secret(legacy(id));
    if (!value) { done(Result::Missing); return; }
    copy(id, backend, value, true, std::move(done), {}, status(id).account);
}

void ScrobbleSessions::store(const QString &id, Backend backend, Value value, Done done, Epoch auth, QString account)
{
    if (const auto pendingIt = m_pendingDisconnects.constFind(id);
        pendingIt != m_pendingDisconnects.cend() && pendingIt->deleted) {
        if (!publish(id, {{}, newSlot()})) { done(Result::Unavailable); return; }
    }
    const auto selected = route(id);
    if (!value) { done(Result::Missing); return; }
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

void ScrobbleSessions::finishDisconnectCleanup(const QString &id, const Done &done)
{
    if (m_retained || legacy(id).isEmpty()) {
        finishMutation(id, done, Result::Ok);
        return;
    }
    if (m_settings.removeSetting(legacyKey(id))) {
        m_settings.settingsMirror()->flush(this, [this, id, done](bool ok) {
            finishMutation(id, done, ok ? Result::Ok : Result::Unavailable);
        });
        return;
    }
    finishMutation(id, done, Result::Unavailable);
}

void ScrobbleSessions::disconnect(const QString &id, Done done)
{
    if (!startMutation(id, done)) return;
    const auto selected = route(id);
    if (!selected.backend) {
        if (!publish(id, {{}, newSlot()})) {
            finishMutation(id, done, Result::Unavailable);
            return;
        }
        finishDisconnectCleanup(id, done);
        return;
    }
    // Persist the disconnect intent before deleting the backend secret so a
    // routes-database timeout aborts with both route and credential intact, and
    // a later failure after deletion remains durably recoverable.
    if (!markPendingDisconnect(id, *selected.backend, selected.slot)) {
        finishMutation(id, done, Result::Unavailable);
        return;
    }
    request(id, selected, Operation::Delete, {}, [this, id, done = std::move(done)](Result result, QByteArrayView) {
        if (result == Result::Ok || result == Result::Missing) {
            if (auto it = m_pendingDisconnects.find(id); it != m_pendingDisconnects.end()) it->deleted = true;
            if (!publish(id, {{}, newSlot()})) {
                finishMutation(id, done, Result::Unavailable);
                return;
            }
            finishDisconnectCleanup(id, done);
            return;
        }
        clearPendingDisconnect(id);
        finishMutation(id, done, result);
    });
}

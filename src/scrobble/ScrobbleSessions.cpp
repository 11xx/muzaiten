#include "scrobble/ScrobbleSessions.h"

#include "db/Database.h"
#include "db/SettingsMirror.h"
#include "native/Crypto.h"
#include "native/Utf8.h"
#include "scrobble/ScrobbleDestination.h"

#include <sodium.h>

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {
using Backend = ScrobbleSessions::Backend;
using Result = ScrobbleSessions::Result;
using Operation = ExtensionSecrets::HostOperation;
using muzaiten::native::SqliteDb;
using muzaiten::native::SqliteOpenOptions;
using muzaiten::native::SqliteStmt;
using muzaiten::native::SqliteTransaction;

std::string newSlot() { return muzaiten::native::randomUuidV4(); }

std::optional<Backend> parseBackend(std::string_view name)
{
    for (const auto candidate : {Backend::Keyring, Backend::Passphrase, Backend::SessionMemory})
        if (extensionSecretBackendName(candidate) == name) return candidate;
    return std::nullopt;
}

constexpr std::string_view settingsStorage = "settings";

std::string storageName(const std::optional<Backend> &backend)
{
    return backend ? extensionSecretBackendName(*backend) : std::string(settingsStorage);
}

std::string envListenBrainzToken()
{
    const char *raw = std::getenv("LISTENBRAINZ_TOKEN");
    if (!raw || *raw == '\0') return {};
    return muzaiten::native::trimUnicode(raw);
}
}

ScrobbleSessions::ScrobbleSessions(Database &settings, ExtensionSecrets &secrets, const std::string &path,
                                   RetainedSettings retained)
    : m_settings(settings), m_retained(std::move(retained)), m_secrets(secrets)
{
    if (path.empty()) return;
    SqliteOpenOptions opts;
    opts.readOnly = false;
    opts.createIfMissing = true;
    opts.walMode = false;
    opts.foreignKeys = false;
    opts.synchronousNormal = false;
    opts.busyTimeoutMs = 5000;
    auto opened = SqliteDb::open(std::filesystem::path(path), opts);
    if (!opened) return;
    m_database = std::move(*opened);

    // Route changes share the lifetime of the library that holds the legacy rows.
    if (!m_database.exec("PRAGMA synchronous=FULL")
        || !m_database.exec("CREATE TABLE IF NOT EXISTS scrobbler_session_routes("
                            "id TEXT PRIMARY KEY, backend TEXT NOT NULL, slot TEXT NOT NULL, account TEXT NOT NULL)")
        || !m_database.exec("CREATE TABLE IF NOT EXISTS scrobbler_session_disconnects("
                            "id TEXT PRIMARY KEY, backend TEXT NOT NULL, slot TEXT NOT NULL, "
                            "clear_legacy INTEGER)")
        || !m_database.exec("CREATE TABLE IF NOT EXISTS scrobbler_session_retired("
                            "id TEXT NOT NULL, backend TEXT NOT NULL, slot TEXT NOT NULL, "
                            "PRIMARY KEY(id, backend, slot))")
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
            const std::string_view backend = query->columnTextView(1);
            const auto selected = parseBackend(backend);
            const std::string slot(query->columnTextView(2));
            if ((!selected && backend != "disconnected")
                || (slot != "initial" && !ScrobbleDestinationConfig::isCustomId(slot))) return;
            m_routes.insert_or_assign(std::string(query->columnTextView(0)),
                                      Route{selected, slot, std::string(query->columnTextView(3))});
        }
    }
    {
        auto query = m_database.prepare("SELECT id, backend, slot, clear_legacy FROM scrobbler_session_disconnects");
        if (!query) return;
        while (true) {
            auto row = query->step();
            if (!row) return;
            if (!*row) break;
            const std::string id(query->columnTextView(0));
            const std::string_view backendName = query->columnTextView(1);
            const auto backend = parseBackend(backendName);
            const std::string slot(query->columnTextView(2));
            // Rows upgraded from the 3-column disconnect table carry NULL here;
            // infer legacy cleanup from profile authority while preserving explicit 0/1 values.
            const bool clearLegacy = query->columnIsNull(3) ? !bool(m_retained) : (query->columnInt(3) != 0);
            if ((!backend && backendName != "disconnected")
                || (slot != "initial" && !ScrobbleDestinationConfig::isCustomId(slot))) return;
            m_pendingDisconnects.insert_or_assign(id, PendingDisconnect{backend, slot, clearLegacy, !backend.has_value()});
        }
    }
    {
        auto query = m_database.prepare("SELECT id, backend, slot FROM scrobbler_session_retired");
        if (!query) return;
        while (true) {
            auto row = query->step();
            if (!row) return;
            if (!*row) break;
            const std::string_view name = query->columnTextView(1);
            const auto backend = parseBackend(name);
            const std::string slot(query->columnTextView(2));
            if ((!backend && name != settingsStorage)
                || (slot != "initial" && !ScrobbleDestinationConfig::isCustomId(slot))) return;
            noteRetired(std::string(query->columnTextView(0)), Route{backend, slot}, true);
        }
    }
    const auto loaded = m_retired;
    for (const auto &[id, copies] : loaded)
        for (const auto &entry : copies)
            if (holdsSignIn(id, entry)) (void)setRetired(id, entry, false);
    m_ready = true;
}

ScrobbleSessions::~ScrobbleSessions()
{
    m_alive.invalidate();
    invalidateAll();
    m_database.close();
}

ScrobbleSessions::Value ScrobbleSessions::secret(std::string text)
{
    if (text.empty() || text.size() > ExtensionSecrets::maxValueBytes
        || text.find('\0') != std::string::npos
        || text.find('\r') != std::string::npos
        || text.find('\n') != std::string::npos) {
        ExtensionSecrets::wipe(text);
        return {};
    }
    return std::make_shared<ExtensionSecrets::Sensitive>(std::move(text));
}

std::string ScrobbleSessions::legacyKey(std::string_view id)
{
    return id == ScrobbleDestinationConfig::lastFmId() ? std::string("lastfm.sessionKey")
                                                       : ScrobbleDestinationConfig::tokenSettingKey(id);
}

std::string ScrobbleSessions::legacy(const std::string &id) const
{
    return originalSetting(legacyKey(id));
}

std::string ScrobbleSessions::originalSetting(const std::string &key) const
{
    return m_retained ? m_retained(key) : m_settings.setting(key);
}

ScrobbleSessions::Route ScrobbleSessions::route(const std::string &id) const
{
    if (const auto it = m_routes.find(id); it != m_routes.end()) {
        return it->second;
    }
    return {{}, "initial"};
}

bool ScrobbleSessions::retired(const std::string &id, const Route &copy) const
{
    const auto it = m_retired.find(id);
    return it != m_retired.end()
        && std::ranges::any_of(it->second, [&copy](const Route &entry) { return entry.sameSlot(copy); });
}

bool ScrobbleSessions::holdsSignIn(const std::string &id, const Route &copy) const
{
    return copy.backend ? route(id).sameSlot(copy) : !m_routes.contains(id);
}

bool ScrobbleSessions::hasPlainCopy(const std::string &id) const
{
    return !m_retained && !legacy(id).empty();
}

void ScrobbleSessions::noteRetired(const std::string &id, const Route &copy, bool present)
{
    auto &copies = m_retired[id];
    std::erase_if(copies, [&copy](const Route &entry) { return entry.sameSlot(copy); });
    if (present) copies.push_back({copy.backend, copy.slot});
    if (copies.empty()) m_retired.erase(id);
}

bool ScrobbleSessions::writeRetired(const std::string &id, const Route &copy, bool present)
{
    const std::string backend = storageName(copy.backend);
    const auto run = [&](std::string_view sql) {
        auto stmt = m_database.prepare(sql);
        if (!stmt) return std::optional<int>{};
        stmt->bind(1, id);
        stmt->bind(2, backend);
        stmt->bind(3, copy.slot);
        auto row = stmt->step();
        if (!row) return std::optional<int>{};
        return std::optional<int>(*row ? stmt->columnInt(0) : 0);
    };
    if (!run(present ? "INSERT OR IGNORE INTO scrobbler_session_retired(id, backend, slot) VALUES(?,?,?)"
                     : "DELETE FROM scrobbler_session_retired WHERE id = ? AND backend = ? AND slot = ?")) return false;
    return run("SELECT COUNT(*) FROM scrobbler_session_retired WHERE id = ? AND backend = ? AND slot = ?")
        == std::optional<int>(present ? 1 : 0);
}

bool ScrobbleSessions::setRetired(const std::string &id, const Route &copy, bool present)
{
    auto tx = SqliteTransaction::begin(m_database, SqliteTransaction::Mode::Immediate);
    if (!tx || !writeRetired(id, copy, present) || !tx->commit()) return false;
    noteRetired(id, copy, present);
    return true;
}

bool ScrobbleSessions::writeSetting(const std::string &key, const std::optional<std::string> &value)
{
    auto stmt = m_database.prepare(value
        ? "INSERT INTO app_settings(key,value,updated_at) VALUES(?,?,datetime('now')) "
          "ON CONFLICT(key) DO UPDATE SET value=excluded.value,updated_at=excluded.updated_at"
        : "DELETE FROM app_settings WHERE key=?");
    if (!stmt) return false;
    stmt->bind(1, key);
    if (value) stmt->bind(2, *value);
    return bool(stmt->exec());
}

bool ScrobbleSessions::publish(const std::string &id, const Route &selected, bool keepPendingLegacyCleanup,
                               const std::vector<Route> &superseded, const SettingRows &settings)
{
    auto tx = SqliteTransaction::begin(m_database, SqliteTransaction::Mode::Immediate);
    if (!tx) return false;
    const std::string expectedBackend = selected.backend ? extensionSecretBackendName(*selected.backend)
                                                         : std::string("disconnected");
    const std::string &expectedAccount = selected.account;
    {
        auto stmt = m_database.prepare(
            "INSERT INTO scrobbler_session_routes VALUES(?,?,?,?) ON CONFLICT(id) "
            "DO UPDATE SET backend=excluded.backend, slot=excluded.slot, account=excluded.account");
        if (!stmt) return false;
        stmt->bind(1, id);
        stmt->bind(2, expectedBackend);
        stmt->bind(3, selected.slot);
        stmt->bind(4, expectedAccount);
        if (!stmt->exec()) return false;
    }
    {
        auto verify = m_database.prepare(
            "SELECT backend, slot, account FROM scrobbler_session_routes WHERE id = ?");
        if (!verify) return false;
        verify->bind(1, id);
        auto row = verify->step();
        if (!row || !*row) return false;
        if (verify->columnIsNull(0) || verify->columnTextView(0) != expectedBackend
            || verify->columnIsNull(1) || verify->columnTextView(1) != selected.slot
            || verify->columnIsNull(2) || verify->columnTextView(2) != expectedAccount) return false;
    }
    if (keepPendingLegacyCleanup) {
        {
            auto stmt = m_database.prepare(
                "INSERT INTO scrobbler_session_disconnects(id, backend, slot, clear_legacy) "
                "VALUES(?, 'disconnected', ?, 1) "
                "ON CONFLICT(id) DO UPDATE SET backend='disconnected', slot=excluded.slot, clear_legacy=1");
            if (!stmt) return false;
            stmt->bind(1, id);
            stmt->bind(2, selected.slot);
            if (!stmt->exec()) return false;
        }
        auto verify = m_database.prepare(
            "SELECT backend, slot, clear_legacy FROM scrobbler_session_disconnects WHERE id = ?");
        if (!verify) return false;
        verify->bind(1, id);
        auto row = verify->step();
        if (!row || !*row) return false;
        if (verify->columnIsNull(0) || verify->columnTextView(0) != "disconnected"
            || verify->columnIsNull(1) || verify->columnTextView(1) != selected.slot
            || verify->columnIsNull(2) || verify->columnInt(2) != 1) return false;
    } else {
        {
            auto stmt = m_database.prepare("DELETE FROM scrobbler_session_disconnects WHERE id = ?");
            if (!stmt) return false;
            stmt->bind(1, id);
            if (!stmt->exec()) return false;
        }
        auto verify = m_database.prepare("SELECT COUNT(*) FROM scrobbler_session_disconnects WHERE id = ?");
        if (!verify) return false;
        verify->bind(1, id);
        auto row = verify->step();
        if (!row || !*row || verify->columnInt(0) != 0) return false;
    }
    // Authority and the duty to delete the other copy change together.
    if (retired(id, selected) && !writeRetired(id, selected, false)) return false;
    for (const auto &copy : superseded)
        if (!writeRetired(id, copy, true)) return false;
    for (const auto &[key, value] : settings)
        if (!writeSetting(key, value)) return false;
    if (!tx->commit()) return false;
    m_routes.insert_or_assign(id, selected);
    noteRetired(id, selected, false);
    for (const auto &copy : superseded) noteRetired(id, copy, true);
    if (keepPendingLegacyCleanup) {
        m_pendingDisconnects.insert_or_assign(id, PendingDisconnect{std::nullopt, selected.slot, true, true});
    } else {
        m_pendingDisconnects.erase(id);
    }
    // The shared cache follows and overwrites an older edit it still has queued.
    for (const auto &[key, value] : settings)
        (void)(value ? m_settings.setSetting(key, *value) : m_settings.removeSetting(key));
    return true;
}

bool ScrobbleSessions::markPendingDisconnect(const std::string &id, Backend backend, const std::string &slot,
                                             bool clearLegacy)
{
    auto tx = SqliteTransaction::begin(m_database, SqliteTransaction::Mode::Immediate);
    if (!tx) return false;
    const std::string expectedBackend = extensionSecretBackendName(backend);
    const int expectedClearLegacy = clearLegacy ? 1 : 0;
    {
        auto stmt = m_database.prepare(
            "INSERT INTO scrobbler_session_disconnects(id, backend, slot, clear_legacy) VALUES(?,?,?,?) "
            "ON CONFLICT(id) DO UPDATE SET backend=excluded.backend, slot=excluded.slot, "
            "clear_legacy=excluded.clear_legacy");
        if (!stmt) return false;
        stmt->bind(1, id);
        stmt->bind(2, expectedBackend);
        stmt->bind(3, slot);
        stmt->bind(4, expectedClearLegacy);
        if (!stmt->exec()) return false;
    }
    {
        auto verify = m_database.prepare(
            "SELECT backend, slot, clear_legacy FROM scrobbler_session_disconnects WHERE id = ?");
        if (!verify) return false;
        verify->bind(1, id);
        auto row = verify->step();
        if (!row || !*row) return false;
        if (verify->columnIsNull(0) || verify->columnTextView(0) != expectedBackend
            || verify->columnIsNull(1) || verify->columnTextView(1) != slot
            || verify->columnIsNull(2) || verify->columnInt(2) != expectedClearLegacy) return false;
    }
    if (!tx->commit()) return false;
    m_pendingDisconnects.insert_or_assign(id, PendingDisconnect{backend, slot, clearLegacy, false});
    return true;
}

bool ScrobbleSessions::clearPendingDisconnect(const std::string &id)
{
    auto tx = SqliteTransaction::begin(m_database, SqliteTransaction::Mode::Immediate);
    if (!tx) return false;
    {
        auto stmt = m_database.prepare("DELETE FROM scrobbler_session_disconnects WHERE id = ?");
        if (!stmt) return false;
        stmt->bind(1, id);
        if (!stmt->exec()) return false;
    }
    {
        auto verify = m_database.prepare("SELECT COUNT(*) FROM scrobbler_session_disconnects WHERE id = ?");
        if (!verify) return false;
        verify->bind(1, id);
        auto row = verify->step();
        if (!row || !*row || verify->columnInt(0) != 0) return false;
    }
    if (!tx->commit()) return false;
    m_pendingDisconnects.erase(id);
    return true;
}

ScrobbleSessions::Epoch ScrobbleSessions::epoch(const std::string &id)
{
    auto &current = m_epochs[id];
    if (!current) current = makeScrobblePermit();
    return current;
}

void ScrobbleSessions::invalidate(const std::string &id)
{
    if (const auto it = m_epochs.find(id); it != m_epochs.end()) {
        auto current = std::move(it->second);
        m_epochs.erase(it);
        revokeScrobblePermit(current);
    }
}

void ScrobbleSessions::invalidateAll()
{
    for (const auto &[id, current] : m_epochs) revokeScrobblePermit(current);
    m_epochs.clear();
}

ScrobbleSessions::Status ScrobbleSessions::status(const std::string &id) const
{
    const auto selected = route(id);
    const bool exists = !legacy(id).empty();
    const bool legacyActive = !m_routes.contains(id);
    const auto account = id == ScrobbleDestinationConfig::lastFmId() && legacyActive
        ? originalSetting("lastfm.username") : selected.account;
    const auto pending = m_pendingDisconnects.find(id);
    const bool pendingDeleted = pending != m_pendingDisconnects.end() && pending->second.deleted;
    const bool environmentActive = !pendingDeleted && !m_retained && legacyActive && !exists
        && id == ScrobbleDestinationConfig::listenBrainzId()
        && bool(secret(envListenBrainzToken()));
    const auto leftover = m_retired.find(id);
    const bool hasLeftover = leftover != m_retired.end() && !busy(id);
    return {pendingDeleted ? std::nullopt : selected.backend, exists, exists && legacyActive, bool(m_retained),
            !m_ready || pendingDeleted ? Result::Unavailable : busy(id) ? Result::Busy : Result::Missing,
            pendingDeleted ? std::string() : account, environmentActive,
            hasLeftover, hasLeftover ? leftover->second.front().backend : std::nullopt};
}

// The secret service outlives this object and answers revoked requests too.
ExtensionSecrets::Reply ScrobbleSessions::whileAlive(ExtensionSecrets::Reply reply) const
{
    return [alive = m_alive.token(), reply = std::move(reply)](Result result, std::string_view bytes) {
        if (alive.alive()) reply(result, bytes);
    };
}

void ScrobbleSessions::request(const std::string &id, const Route &selected, Operation operation,
                               Value value, ExtensionSecrets::Reply reply, Epoch auth)
{
    const auto current = epoch(id);
    m_secrets.requestScrobbler(*selected.backend, id, selected.slot, operation, std::move(value),
        [current, auth] { return scrobbleCurrent(current) && scrobbleCurrent(auth); }, whileAlive(std::move(reply)));
}

void ScrobbleSessions::read(const std::string &id, ExtensionSecrets::Reply reply, bool upload)
{
    if (!m_ready || legacyKey(id).empty()) { reply(Result::Unavailable, {}); return; }
    if (busy(id)) { reply(Result::Busy, {}); return; }
    const auto selected = route(id);
    if (const auto pendingIt = m_pendingDisconnects.find(id); pendingIt != m_pendingDisconnects.end()) {
        const auto pending = pendingIt->second;
        if (pending.deleted || !pending.backend || !selected.backend
            || *selected.backend != *pending.backend || selected.slot != pending.slot) {
            m_mutating.insert(id);
            const auto finishRecovery = [this, id, reply = std::move(reply)](Result r) mutable {
                m_mutating.erase(id);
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
                [this, id, clearLegacy = pending.clearLegacy, reply = std::move(reply)](Result result, std::string_view value) mutable {
            if (result == Result::Missing) {
                if (busy(id)) { reply(Result::Busy, {}); return; }
                m_mutating.insert(id);
                finalizePendingDisconnect(id, clearLegacy, [this, id, reply = std::move(reply)](Result r) mutable {
                    m_mutating.erase(id);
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
        value = secret(envListenBrainzToken());
    reply(value ? Result::Ok : Result::Missing, value ? value->bytes : std::string_view{});
}

bool ScrobbleSessions::startMutation(const std::string &id, const Done &done)
{
    if (!m_ready || legacyKey(id).empty()) { done(Result::Unavailable); return false; }
    if (busy(id)) { done(Result::Busy); return false; }
    m_mutating.insert(id);
    return true;
}

void ScrobbleSessions::finishMutation(const std::string &id, const Done &done, Result result)
{
    m_mutating.erase(id);
    done(result);
}

bool ScrobbleSessions::hasConfirmedPendingDisconnect(const std::string &id) const
{
    const auto it = m_pendingDisconnects.find(id);
    return it != m_pendingDisconnects.end() && it->second.deleted;
}

void ScrobbleSessions::adopt(const std::string &id, Backend backend, Done done)
{
    if (backend == Backend::SessionMemory || m_routes.contains(id) || m_pendingDisconnects.contains(id)) {
        done(Result::Conflict);
        return;
    }
    const auto value = secret(legacy(id));
    if (!value) { done(Result::Missing); return; }
    copy(id, backend, value, true, std::move(done), {}, status(id).account);
}

void ScrobbleSessions::store(const std::string &id, Backend backend, Value value, Done done, Epoch auth,
                             std::string account, Companion companion)
{
    if (!m_ready || legacyKey(id).empty()) { done(Result::Unavailable); return; }
    if (!value) { done(Result::Missing); return; }
    if (const auto pendingIt = m_pendingDisconnects.find(id); pendingIt != m_pendingDisconnects.end()) {
        if (!startMutation(id, done)) return;
        const auto pending = pendingIt->second;
        const auto selected = route(id);
        if (pending.deleted || !pending.backend || !selected.backend
            || *selected.backend != *pending.backend || selected.slot != pending.slot) {
            auto resume = [this, id, backend, value = std::move(value), done = std::move(done),
                           auth = std::move(auth), account = std::move(account), companion = std::move(companion)](Result r) mutable {
                m_mutating.erase(id);
                if (r != Result::Ok) { done(Result::Unavailable); return; }
                store(id, backend, std::move(value), std::move(done), std::move(auth), std::move(account), std::move(companion));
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
                 auth, account = std::move(account), companion = std::move(companion), clearLegacy = pending.clearLegacy](Result result, std::string_view) mutable {
            if (result == Result::Missing) {
                finalizePendingDisconnect(id, clearLegacy,
                    [this, id, backend, value = std::move(value), done = std::move(done),
                     auth = std::move(auth), account = std::move(account), companion = std::move(companion)](Result r) mutable {
                        m_mutating.erase(id);
                        if (r != Result::Ok) { done(Result::Unavailable); return; }
                        store(id, backend, std::move(value), std::move(done), std::move(auth), std::move(account), std::move(companion));
                    });
                return;
            }
            if (result == Result::Ok) {
                if (!clearPendingDisconnect(id)) {
                    finishMutation(id, done, Result::Unavailable);
                    return;
                }
                m_mutating.erase(id);
                store(id, backend, std::move(value), std::move(done), std::move(auth), std::move(account), std::move(companion));
                return;
            }
            finishMutation(id, done, result);
        }, auth);
        return;
    }
    if (!m_routes.contains(id) && !legacy(id).empty()) { done(Result::Conflict); return; }
    copy(id, backend, std::move(value), false, std::move(done), std::move(auth), std::move(account), false,
         std::move(companion));
}

void ScrobbleSessions::probe(const std::string &id, Backend backend, Done done)
{
    if (!m_ready) { done(Result::Unavailable); return; }
    // Every copy goes to a fresh slot in the destination collection, so probe
    // that target destination rather than the existing credential slot.
    const Route target{backend, newSlot()};
    request(id, target, Operation::Probe, {},
        [done = std::move(done)](Result result, std::string_view) { done(result); });
}

void ScrobbleSessions::move(const std::string &id, Backend backend, Done done)
{
    const auto source = route(id);
    const bool fromLegacy = !m_routes.contains(id);
    read(id, [this, id, backend, source, fromLegacy, done = std::move(done)](Result result, std::string_view bytes) mutable {
        if (result != Result::Ok) { done(result); return; }
        if (!route(id).sameSlot(source)) { done(Result::Cancelled); return; }
        if (source.backend == backend) {
            if (!startMutation(id, done)) return;
            if (hasPlainCopy(id) && !setRetired(id, plainCopy(), true)) {
                finishMutation(id, done, Result::Unavailable);
                return;
            }
            removeRetired(id, [this, id, done = std::move(done)](Result) { finishMutation(id, done, Result::Ok); });
            return;
        }
        const auto account = status(id).account;
        copy(id, backend, secret(std::string(bytes)), fromLegacy, std::move(done), {}, account, true);
    });
}

void ScrobbleSessions::copy(const std::string &id, Backend backend, Value value, bool adopting, Done done, Epoch auth,
                            std::string account, bool moving, Companion companion)
{
    if (!value) { done(Result::Missing); return; }
    if (!startMutation(id, done)) return;
    const auto previous = route(id);
    // A slot that no other player can choose again is safe to delete later.
    const Route next{backend, newSlot(), std::move(account)};
    std::vector<Route> superseded;
    if (previous.backend) superseded.push_back(previous);
    if (moving && hasPlainCopy(id)) superseded.push_back(plainCopy());

    auto finish = [this, id, next, superseded, value, adopting, done, companion = std::move(companion)](Result result) mutable {
        if (result == Result::Ok && adopting) {
            const auto source = secret(legacy(id));
            if (!source || source->bytes != value->bytes || status(id).account != next.account) result = Result::Conflict;
        }
        if (result == Result::Ok && !publish(id, next, false, superseded, companion ? companion() : SettingRows{}))
            result = Result::Unavailable;
        // Deletes the superseded copy after success, the new one after a failure.
        removeRetired(id, [this, id, result, done = std::move(done)](Result) { finishMutation(id, done, result); });
    };
    // Refuse a locked or missing storage before recording a copy in it.
    request(id, next, Operation::Probe, {},
        [this, id, next, auth, value = std::move(value), done, finish = std::move(finish)](Result ready, std::string_view) mutable {
        if (ready == Result::Ok || ready == Result::Missing)
            ready = setRetired(id, next, true) ? Result::Ok : Result::Unavailable;
        if (ready != Result::Ok) { finishMutation(id, done, ready); return; }
        request(id, next, Operation::Copy, std::move(value),
            [finish = std::move(finish)](Result result, std::string_view) mutable { finish(result); }, std::move(auth));
    }, auth);
}

void ScrobbleSessions::removeRetired(const std::string &id, Done done)
{
    const auto it = m_retired.find(id);
    removeNextRetired(id, it != m_retired.end() ? it->second : std::vector<Route>{}, Result::Ok, std::move(done));
}

void ScrobbleSessions::removeNextRetired(const std::string &id, std::vector<Route> copies, Result outcome, Done done)
{
    if (copies.empty()) { done(outcome); return; }
    const Route entry = std::move(copies.back());
    copies.pop_back();
    auto next = [this, id, entry, copies = std::move(copies), outcome, done = std::move(done)](Result result) mutable {
        if (result == Result::Missing) result = Result::Ok;
        if (result == Result::Ok && !setRetired(id, entry, false)) result = Result::Unavailable;
        removeNextRetired(id, std::move(copies), outcome == Result::Ok ? result : outcome, std::move(done));
    };
    // Only the record goes when the copy is the sign-in in use.
    if (holdsSignIn(id, entry)) { next(Result::Ok); return; }
    if (!entry.backend) { removeLegacy(id, std::move(next)); return; }
    m_secrets.requestScrobbler(*entry.backend, id, entry.slot, Operation::Delete, {},
        [alive = m_alive.token()] { return alive.alive(); },
        whileAlive([next = std::move(next)](Result result, std::string_view) mutable { next(result); }));
}

void ScrobbleSessions::sweepRetired()
{
    std::vector<std::string> ids;
    for (const auto &[id, copies] : m_retired) {
        // A running change removes its own copies, and its new slot is still
        // waiting for a route.
        if (!busy(id)) ids.push_back(id);
    }
    for (const auto &id : ids) removeRetired(id, [](Result) {});
}

void ScrobbleSessions::completeLegacyDisconnectCleanup(const std::string &id, bool clearLegacy, Done done)
{
    if (!clearLegacy || m_retained) {
        done(clearPendingDisconnect(id) ? Result::Ok : Result::Unavailable);
        return;
    }
    removeLegacy(id, [this, id, done = std::move(done)](Result result) {
        if (result == Result::Ok && !clearPendingDisconnect(id)) result = Result::Unavailable;
        done(result);
    });
}

void ScrobbleSessions::removeLegacy(const std::string &id, Done done)
{
    const std::string key = legacyKey(id);
    if (m_settings.removeSetting(key)) {
        auto verifyAndFinish = [this, key, done = std::move(done)](bool flushOk) mutable {
            if (!flushOk) {
                done(Result::Unavailable);
                return;
            }
            // Verify directly against SQLite that the plaintext legacy
            // credential row is durably absent before the caller retires its
            // record of the cleanup.
            auto verify = m_database.prepare("SELECT COUNT(*) FROM app_settings WHERE key = ?");
            if (!verify) {
                done(Result::Unavailable);
                return;
            }
            verify->bind(1, key);
            auto row = verify->step();
            if (!row || !*row || verify->columnInt(0) != 0) {
                done(Result::Unavailable);
                return;
            }
            done(Result::Ok);
        };
        if (auto mirror = m_settings.settingsMirror()) {
            mirror->flush({}, [alive = m_alive.token(), verifyAndFinish = std::move(verifyAndFinish)](bool flushOk) mutable {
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

void ScrobbleSessions::finalizePendingDisconnect(const std::string &id, bool clearLegacy, Done done)
{
    const bool needsLegacyCleanup = clearLegacy && !m_retained;
    if (!publish(id, {{}, newSlot()}, needsLegacyCleanup)) {
        if (auto it = m_pendingDisconnects.find(id); it != m_pendingDisconnects.end()) it->second.deleted = true;
        done(Result::Unavailable);
        return;
    }
    if (!needsLegacyCleanup) {
        done(Result::Ok);
        return;
    }
    completeLegacyDisconnectCleanup(id, clearLegacy, std::move(done));
}

void ScrobbleSessions::disconnect(const std::string &id, Done done)
{
    if (!startMutation(id, done)) return;
    const auto selected = route(id);
    const bool clearLegacy = !m_retained;
    auto finish = [this, id, done](Result result) {
        if (result != Result::Ok) { finishMutation(id, done, result); return; }
        removeRetired(id, [this, id, done](Result) { finishMutation(id, done, Result::Ok); });
    };
    if (!selected.backend) {
        finalizePendingDisconnect(id, clearLegacy, std::move(finish));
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
    request(id, selected, Operation::Delete, {},
            [this, id, clearLegacy, done, finish = std::move(finish)](Result result, std::string_view) mutable {
        if (result == Result::Ok || result == Result::Missing) {
            if (auto it = m_pendingDisconnects.find(id); it != m_pendingDisconnects.end()) it->second.deleted = true;
            finalizePendingDisconnect(id, clearLegacy, std::move(finish));
            return;
        }
        clearPendingDisconnect(id);
        finishMutation(id, done, result);
    });
}

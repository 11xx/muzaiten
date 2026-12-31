#pragma once

#include "extensions/ExtensionSecrets.h"
#include "native/EventLoop.h"
#include "native/SqliteDb.h"
#include "scrobble/ScrobbleDestination.h"

#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

class Database;

// Native credential authority is scoped to a destination ID. The database
// records only the routing decision; tokens are held by the shared secret service.
//
// Every completion runs once, unless the object ends first. Then it never runs,
// and the stored state is what the next object finishes from.
class ScrobbleSessions final {
public:
    using Backend = ExtensionSecretBackend;
    using Result = ExtensionSecrets::Result;
    using Value = ExtensionSecrets::Value;
    using Done = std::function<void(Result)>;
    using Epoch = ScrobblePermit;
    using RetainedSettings = std::function<std::string(const std::string &)>;
    // Settings that belong to a new sign-in, such as its address. They are asked
    // for when the sign-in takes over and commit with it, or not at all. Reads
    // answer Busy from then until the completion. No value removes a row.
    using SettingRows = std::vector<std::pair<std::string, std::optional<std::string>>>;
    using Companion = std::function<SettingRows()>;

    struct Status {
        std::optional<Backend> backend;
        bool legacy = false;
        bool legacyActive = false;
        bool legacyRetained = false;
        Result result = Result::Missing;
        std::string account = {};
        bool environmentActive = false;
        // A copy outside the active storage still awaits deletion. No backend
        // means that the copy is in the settings table.
        bool leftover = false;
        std::optional<Backend> leftoverBackend = {};
    };

    ScrobbleSessions(Database &settings, ExtensionSecrets &secrets, const std::string &path,
                     RetainedSettings retained = {});
    ~ScrobbleSessions();
    static Value secret(std::string text);
    static std::string legacyKey(std::string_view id);

    Status status(const std::string &id) const;
    void read(const std::string &id, ExtensionSecrets::Reply reply, bool upload = false);
    void adopt(const std::string &id, Backend backend, Done done);
    void store(const std::string &id, Backend backend, Value value, Done done, Epoch auth = {},
               std::string account = {}, Companion companion = {});
    // Moves the saved credential unchanged. A failure before the new copy takes
    // over keeps the old one active. Ok means that `backend` is active; check
    // Status::leftover, and repeat the move to retry an unfinished deletion. A
    // plain copy in the settings goes too, unless the settings are retained.
    void move(const std::string &id, Backend backend, Done done);
    // Retries unfinished deletions for every destination.
    void sweepRetired();
    void probe(const std::string &id, Backend backend, Done done);
    void disconnect(const std::string &id, Done done);
    void invalidate(const std::string &id);
    void invalidateAll();
    Epoch epoch(const std::string &id);
    bool busy(const std::string &id) const { return m_mutating.contains(id); }
    bool hasConfirmedPendingDisconnect(const std::string &id) const;

private:
    struct Route {
        std::optional<Backend> backend;
        std::string slot;
        std::string account = {};
        bool sameSlot(const Route &other) const { return backend == other.backend && slot == other.slot; }
    };
    static Route plainCopy() { return {{}, "initial"}; } // the settings row
    struct PendingDisconnect {
        std::optional<Backend> backend;
        std::string slot;
        bool clearLegacy = false;
        bool deleted = false;
    };

    std::string legacy(const std::string &id) const;
    std::string originalSetting(const std::string &key) const;
    Route route(const std::string &id) const;
    bool publish(const std::string &id, const Route &route, bool keepPendingLegacyCleanup = false,
                 const std::vector<Route> &superseded = {}, const SettingRows &settings = {});
    bool writeSetting(const std::string &key, const std::optional<std::string> &value);
    bool writeRetired(const std::string &id, const Route &copy, bool present);
    bool setRetired(const std::string &id, const Route &copy, bool present);
    void noteRetired(const std::string &id, const Route &copy, bool present);
    bool retired(const std::string &id, const Route &copy) const;
    bool hasPlainCopy(const std::string &id) const;
    bool holdsSignIn(const std::string &id, const Route &copy) const;
    void removeRetired(const std::string &id, Done done);
    void removeNextRetired(const std::string &id, std::vector<Route> copies, Result outcome, Done done);
    void removeLegacy(const std::string &id, Done done);
    bool markPendingDisconnect(const std::string &id, Backend backend, const std::string &slot, bool clearLegacy);
    bool clearPendingDisconnect(const std::string &id);
    void completeLegacyDisconnectCleanup(const std::string &id, bool clearLegacy, Done done);
    void finalizePendingDisconnect(const std::string &id, bool clearLegacy, Done done);
    bool startMutation(const std::string &id, const Done &done);
    void finishMutation(const std::string &id, const Done &done, Result result);
    void copy(const std::string &id, Backend backend, Value input, bool adopting, Done done, Epoch auth = {},
              std::string account = {}, bool moving = false, Companion companion = {});
    ExtensionSecrets::Reply whileAlive(ExtensionSecrets::Reply reply) const;
    void request(const std::string &id, const Route &route, ExtensionSecrets::HostOperation operation,
                 Value value, ExtensionSecrets::Reply reply, Epoch auth = {});

    Database &m_settings;
    RetainedSettings m_retained;
    ExtensionSecrets &m_secrets;
    muzaiten::native::SqliteDb m_database;
    std::unordered_map<std::string, Route> m_routes;
    std::unordered_map<std::string, PendingDisconnect> m_pendingDisconnects;
    // Slots without authority whose contents still have to be deleted. A slot
    // is recorded before its first write and leaves when its route is published.
    // A player without this list can give a recorded copy authority again.
    std::unordered_map<std::string, std::vector<Route>> m_retired;
    std::unordered_map<std::string, Epoch> m_epochs;
    std::unordered_set<std::string> m_mutating;
    bool m_ready = false;
    muzaiten::native::AliveGuard m_alive;
};

struct ScrobbleRemovalStatus {
    enum class Stage { Removing, HistoryQueueFailed, CredentialFailed, HistoryFailed, ConfigurationFailed, Removed };
    Stage stage;
    ScrobbleSessions::Result credential = ScrobbleSessions::Result::Ok;
};

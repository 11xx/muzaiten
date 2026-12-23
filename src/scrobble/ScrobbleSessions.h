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

class Database;

// Native credential authority is scoped to a destination ID. The database
// records only the routing decision; tokens are held by the shared secret service.
class ScrobbleSessions final {
public:
    using Backend = ExtensionSecretBackend;
    using Result = ExtensionSecrets::Result;
    using Value = ExtensionSecrets::Value;
    using Done = std::function<void(Result)>;
    using Epoch = ScrobblePermit;
    using RetainedSettings = std::function<std::string(const std::string &)>;

    struct Status {
        std::optional<Backend> backend;
        bool legacy = false;
        bool legacyActive = false;
        bool legacyRetained = false;
        Result result = Result::Missing;
        std::string account = {};
        bool environmentActive = false;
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
               std::string account = {});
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
    };
    struct PendingDisconnect {
        std::optional<Backend> backend;
        std::string slot;
        bool clearLegacy = false;
        bool deleted = false;
    };

    std::string legacy(const std::string &id) const;
    std::string originalSetting(const std::string &key) const;
    Route route(const std::string &id) const;
    bool publish(const std::string &id, const Route &route, bool keepPendingLegacyCleanup = false);
    bool markPendingDisconnect(const std::string &id, Backend backend, const std::string &slot, bool clearLegacy);
    bool clearPendingDisconnect(const std::string &id);
    void completeLegacyDisconnectCleanup(const std::string &id, bool clearLegacy, Done done);
    void finalizePendingDisconnect(const std::string &id, bool clearLegacy, Done done);
    bool startMutation(const std::string &id, const Done &done);
    void finishMutation(const std::string &id, const Done &done, Result result);
    void copy(const std::string &id, Backend backend, Value input, bool adopting, Done done, Epoch auth = {},
              std::string account = {});
    void request(const std::string &id, const Route &route, ExtensionSecrets::HostOperation operation,
                 Value value, ExtensionSecrets::Reply reply, Epoch auth = {});

    Database &m_settings;
    RetainedSettings m_retained;
    ExtensionSecrets &m_secrets;
    muzaiten::native::SqliteDb m_database;
    std::unordered_map<std::string, Route> m_routes;
    std::unordered_map<std::string, PendingDisconnect> m_pendingDisconnects;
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

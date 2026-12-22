#pragma once

#include "extensions/ExtensionSecrets.h"
#include "native/EventLoop.h"
#include "native/SqliteDb.h"
#include "scrobble/ScrobbleDestination.h"

#include <QHash>
#include <QSet>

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
    using RetainedSettings = std::function<QString(const QString &)>;

    struct Status {
        std::optional<Backend> backend;
        bool legacy = false;
        bool legacyActive = false;
        bool legacyRetained = false;
        Result result = Result::Missing;
        QString account = {};
        bool environmentActive = false;
    };

    ScrobbleSessions(Database &settings, ExtensionSecrets &secrets, const QString &path,
                     RetainedSettings retained = {});
    ~ScrobbleSessions();
    static Value secret(QString text);
    static QString legacyKey(const QString &id);

    Status status(const QString &id) const;
    void read(const QString &id, ExtensionSecrets::Reply reply, bool upload = false);
    void adopt(const QString &id, Backend backend, Done done);
    void store(const QString &id, Backend backend, Value value, Done done, Epoch auth = {}, QString account = {});
    void probe(const QString &id, Backend backend, Done done);
    void disconnect(const QString &id, Done done);
    void invalidate(const QString &id);
    void invalidateAll();
    Epoch epoch(const QString &id);
    bool busy(const QString &id) const { return m_mutating.contains(id); }
    bool hasConfirmedPendingDisconnect(const QString &id) const;

private:
    struct Route {
        std::optional<Backend> backend;
        QString slot;
        QString account = {};
    };
    struct PendingDisconnect {
        std::optional<Backend> backend;
        QString slot;
        bool clearLegacy = false;
        bool deleted = false;
    };

    QString legacy(const QString &id) const;
    QString originalSetting(const QString &key) const;
    Route route(const QString &id) const;
    bool publish(const QString &id, const Route &route, bool keepPendingLegacyCleanup = false);
    bool markPendingDisconnect(const QString &id, Backend backend, const QString &slot, bool clearLegacy);
    bool clearPendingDisconnect(const QString &id);
    void completeLegacyDisconnectCleanup(const QString &id, bool clearLegacy, Done done);
    void finalizePendingDisconnect(const QString &id, bool clearLegacy, Done done);
    bool startMutation(const QString &id, const Done &done);
    void finishMutation(const QString &id, const Done &done, Result result);
    void copy(const QString &id, Backend backend, Value input, bool adopting, Done done, Epoch auth = {}, QString account = {});
    void request(const QString &id, const Route &route, ExtensionSecrets::HostOperation operation,
                 Value value, ExtensionSecrets::Reply reply, Epoch auth = {});

    Database &m_settings;
    RetainedSettings m_retained;
    ExtensionSecrets &m_secrets;
    muzaiten::native::SqliteDb m_database;
    QHash<QString, Route> m_routes;
    QHash<QString, PendingDisconnect> m_pendingDisconnects;
    QHash<QString, Epoch> m_epochs;
    QSet<QString> m_mutating;
    bool m_ready = false;
    muzaiten::native::AliveGuard m_alive;
};

struct ScrobbleRemovalStatus {
    enum class Stage { Removing, HistoryQueueFailed, CredentialFailed, HistoryFailed, ConfigurationFailed, Removed };
    Stage stage;
    ScrobbleSessions::Result credential = ScrobbleSessions::Result::Ok;
};

Q_DECLARE_METATYPE(ScrobbleRemovalStatus)

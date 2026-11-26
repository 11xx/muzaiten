#pragma once

#include "app/StoreFile.h"
#include "scrobble/ListenHistoryStore.h"

#include <memory>
#include <expected>
#include <optional>
#include <QSet>
#include <QVariant>

struct ScrobblePendingAck {
    QString routeDigest;
    QStringList acceptedIds;
    QStringList skippedIds;
    int settledAcceptedCount = 0;
    int settledSkippedCount = 0;

    bool isEmpty() const
    {
        return acceptedIds.isEmpty() && skippedIds.isEmpty()
            && settledAcceptedCount == 0 && settledSkippedCount == 0;
    }
};

struct ScrobbleDeliveryPath {
    StoreFile file;
    QString generation;
    bool legacyBridge = false;

    bool isEmpty() const { return file.isEmpty(); }
    bool operator==(const ScrobbleDeliveryPath &other) const
    {
        return file.path() == other.file.path() && generation == other.generation && legacyBridge == other.legacyBridge;
    }
};

class ScrobbleDeliveryStore final {
public:
    struct Listen {
        QString id;
        qint64 listenedAtSecs;
        Track track;
    };
    struct SessionListen {
        QString listen, extension, session, recording, occurrence, connection;
    };

    explicit ScrobbleDeliveryStore(const ScrobbleDeliveryPath &path);
    ~ScrobbleDeliveryStore();
    ScrobbleDeliveryStore(const ScrobbleDeliveryStore &) = delete;
    ScrobbleDeliveryStore &operator=(const ScrobbleDeliveryStore &) = delete;

    bool isOpen() const { return m_ready; }
    QString lastError() const { return m_error; }

    bool beginBatch();
    bool commitBatch();
    void rollbackBatch();

    int owe(const Listen &listen, const QStringList &destinations, bool ready = true);
    static inline const QString legacyGeneration = QStringLiteral("legacy-installation");
    bool seedLegacy(qint64 id, qint64 listenedAt, const Track &track, const QString &destination, bool sent);
    bool accept(const QString &listenId);
    bool discard(const QString &listenId);
    QStringList staged(int limit) const;
    bool stageSessionListen(const SessionListen &row);
    std::expected<std::optional<SessionListen>, QString> nextSessionListen() const;
    bool retireSessionListen(const QString &listen);
    QList<Listen> unsent(const QString &destination, int limit) const;
    DeliverySettlement settleDelivered(const QString &destination, const QStringList &ids,
                                       int *settledCount = nullptr);
    bool markSent(const QString &destination, const QStringList &ids);
    int count(const QString &destination, bool sent) const;
    int countWithLegacy(const QString &destination, bool sent) const;
    int clearPending(const QString &destination);
    int forgetDestination(const QString &destination);
    QList<ListenHistoryStore::Delivery> deliveries(const QString &id) const;

    QString metaValue(const QString &key) const;
    std::expected<std::optional<QString>, QString> tryMetaValue(const QString &key) const;
    bool setMetaValue(const QString &key, const QString &value);
    bool removeMetaValue(const QString &key);

private:
    DeliverySettlement settleDeliveredImpl(const QString &destination, const QStringList &ids,
                                           bool requireAllPresent, int *settledCount);
    bool execute(QSqlQuery &query, const QString &sql, const QVariantList &values = {}) const;
    int erase(const QString &condition, const QString &id);

    QString m_connection, m_generation, m_sessionListenRun;
    QSqlDatabase m_db;
    bool m_legacyBridge;
    bool m_ready = false;
    mutable QString m_error;
};

// Both upload workers use the same delivery contract. Only the legacy
// adapter translates integer row IDs from its own database.
class ScrobbleQueue final {
public:
    void select(const StoreFile &legacy, const ScrobbleDeliveryPath &delivery, const QString &destination = {});
    bool ensureOpen();
    bool isOpen() const;
    bool isDestinationIsolated(const QString &destination) const;
    QList<ScrobbleDeliveryStore::Listen> unsent(const QString &destination, int limit) const;
    DeliverySettlement settleDelivered(const QString &destination, const QStringList &ids,
                                       int *settledCount = nullptr, QStringList *remainingIds = nullptr);
    bool markSent(const QString &destination, const QStringList &ids);
    int pendingCount(const QString &destination) const;
    std::expected<std::optional<ScrobblePendingAck>, QString> loadPendingAck(const QString &destination) const;
    bool savePendingAck(const QString &destination, const ScrobblePendingAck &ack);
    bool clearPendingAck(const QString &destination);

private:
    StoreFile m_legacyFile;
    ScrobbleDeliveryPath m_deliveryPath;
    QString m_destination;
    QSet<QString> m_isolatedDestinations;
    std::unique_ptr<ListenHistoryStore> m_legacy;
    std::unique_ptr<ScrobbleDeliveryStore> m_delivery;
    std::unique_ptr<ScrobbleDeliveryStore> m_bridge;
    bool m_bridgeReady = true;
};

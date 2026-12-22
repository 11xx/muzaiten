#pragma once

#include "app/StoreFile.h"
#include "native/SqliteDb.h"
#include "scrobble/ListenHistoryStore.h"

#include <memory>
#include <expected>
#include <optional>
#include <string_view>
#include <QSet>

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

    int oweSelected(const QList<Listen> &listens, const QStringList &destinations,
                    QHash<QString, int> &added);
    int owe(const Listen &listen, const QStringList &destinations, bool ready = true);
    static inline const QString legacyGeneration = QStringLiteral("legacy-installation");
    bool seedLegacy(qint64 id, qint64 listenedAt, const Track &track, const QString &destination, bool sent);
    bool accept(const QString &listenId);
    bool discard(const QString &listenId);
    QStringList staged(int limit) const;
    bool stageSessionListen(const SessionListen &row);
    std::expected<std::optional<SessionListen>, QString> nextSessionListen() const;
    bool retireSessionListen(const QString &listen);
    struct UnsentBatch {
        QList<Listen> rows;
        qint64 deliveryEpoch = 0;
    };

    QList<Listen> unsent(const QString &destination, int limit) const;
    std::expected<UnsentBatch, QString> readUnsentBatch(const QString &destination, int limit) const;
    DeliverySettlement settleDelivered(const QString &destination, const QStringList &ids,
                                       int *settledCount = nullptr,
                                       std::optional<qint64> expectedDeliveryEpoch = std::nullopt);
    bool markSent(const QString &destination, const QStringList &ids);
    std::expected<qint64, QString> queueEpoch(const QString &destination) const;
    std::expected<std::optional<ScrobblePendingAck>, QString> loadPendingAck(const QString &destination) const;
    PendingAckWriteResult savePendingAck(const QString &destination, const ScrobblePendingAck &ack);
    bool clearPendingAck(const QString &destination);
    static QString serializePendingAck(const ScrobblePendingAck &ack);
    static std::expected<ScrobblePendingAck, QString> parsePendingAck(const QString &raw);
    int count(const QString &destination, bool sent) const;
    int countWithLegacy(const QString &destination, bool sent) const;
    int clearPending(const QString &destination);
    int clearPending(const QStringList &destinations);
    int forgetDestination(const QString &destination);
    QList<ListenHistoryStore::Delivery> deliveries(const QString &id) const;

    QString metaValue(const QString &key) const;
    std::expected<std::optional<QString>, QString> tryMetaValue(const QString &key) const;
    bool setMetaValue(const QString &key, const QString &value);
    bool removeMetaValue(const QString &key);
    void releaseCacheMemory();

private:
    QString epochGeneration() const { return m_legacyBridge ? legacyGeneration : m_generation; }
    std::expected<qint64, QString> readQueueEpochInTx(const QString &generation, const QString &destination) const;
    DeliverySettlement settleDeliveredImpl(const QString &destination, const QStringList &ids,
                                           bool requireAllPresent, int *settledCount,
                                           std::optional<qint64> expectedQueueEpoch = std::nullopt);
    bool recordError(std::string_view err) const;
    bool execChecked(std::string_view sql) const;
    std::optional<muzaiten::native::SqliteStmt> prepareChecked(std::string_view sql) const;
    int erase(std::string_view condition, const QString &id);

    QString m_generation, m_sessionListenRun;
    mutable muzaiten::native::SqliteDb m_db;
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
    struct UnsentBatch {
        QList<ScrobbleDeliveryStore::Listen> rows;
        ScrobbleQueueEpoch epoch;
    };

    QList<ScrobbleDeliveryStore::Listen> unsent(const QString &destination, int limit) const;
    std::expected<UnsentBatch, QString> readUnsentBatch(const QString &destination, int limit) const;
    std::expected<ScrobbleQueueEpoch, QString> queueEpoch(const QString &destination) const;
    DeliverySettlement settleDelivered(const QString &destination, const QStringList &ids,
                                       int *settledCount = nullptr, QStringList *remainingIds = nullptr,
                                       std::optional<ScrobbleQueueEpoch> expectedQueueEpoch = std::nullopt);
    bool markSent(const QString &destination, const QStringList &ids);
    int pendingCount(const QString &destination) const;
    std::expected<std::optional<ScrobblePendingAck>, QString> loadPendingAck(const QString &destination) const;
    PendingAckWriteResult savePendingAck(const QString &destination, const ScrobblePendingAck &ack);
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

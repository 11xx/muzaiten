#pragma once

#include "app/StoreFile.h"
#include "native/SqliteDb.h"
#include "scrobble/ListenHistoryStore.h"

#include <cstdint>
#include <expected>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

struct ScrobbleDeliveryPath {
    StoreFile file;
    std::string generation;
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
        std::string id;
        std::int64_t listenedAtSecs = 0;
        Track track;
    };
    struct SessionListen {
        std::string listen, extension, session, recording, occurrence, connection;
    };

    explicit ScrobbleDeliveryStore(const ScrobbleDeliveryPath &path);
    ~ScrobbleDeliveryStore();
    ScrobbleDeliveryStore(const ScrobbleDeliveryStore &) = delete;
    ScrobbleDeliveryStore &operator=(const ScrobbleDeliveryStore &) = delete;

    bool isOpen() const { return m_ready; }
    std::string lastError() const { return m_error; }

    bool beginBatch();
    bool commitBatch();
    void rollbackBatch();

    int oweSelected(const std::vector<Listen> &listens, const std::vector<std::string> &destinations,
                    std::unordered_map<std::string, int> &added);
    int owe(const Listen &listen, const std::vector<std::string> &destinations, bool ready = true);
    static inline const std::string legacyGeneration = "legacy-installation";
    bool seedLegacy(std::int64_t id, std::int64_t listenedAt, const Track &track,
                    const std::string &destination, bool sent);
    bool accept(const std::string &listenId);
    bool discard(const std::string &listenId);
    std::vector<std::string> staged(int limit) const;
    bool stageSessionListen(const SessionListen &row);
    std::expected<std::optional<SessionListen>, std::string> nextSessionListen() const;
    bool retireSessionListen(const std::string &listen);
    struct UnsentBatch {
        std::vector<Listen> rows;
        std::int64_t deliveryEpoch = 0;
    };

    std::vector<Listen> unsent(const std::string &destination, int limit) const;
    std::expected<UnsentBatch, std::string> readUnsentBatch(const std::string &destination, int limit) const;
    DeliverySettlement settleDelivered(const std::string &destination, const std::vector<std::string> &ids,
                                       int *settledCount = nullptr,
                                       std::optional<std::int64_t> expectedDeliveryEpoch = std::nullopt);
    bool markSent(const std::string &destination, const std::vector<std::string> &ids);
    std::expected<std::int64_t, std::string> queueEpoch(const std::string &destination) const;
    std::expected<std::optional<ScrobblePendingAck>, std::string> loadPendingAck(const std::string &destination) const;
    PendingAckWriteResult savePendingAck(const std::string &destination, const ScrobblePendingAck &ack);
    bool clearPendingAck(const std::string &destination);
    static std::string serializePendingAck(const ScrobblePendingAck &ack);
    static std::expected<ScrobblePendingAck, std::string> parsePendingAck(std::string_view raw);
    int count(const std::string &destination, bool sent) const;
    int countWithLegacy(const std::string &destination, bool sent) const;
    int clearPending(const std::string &destination);
    int clearPending(const std::vector<std::string> &destinations);
    int forgetDestination(const std::string &destination);
    std::vector<ListenHistoryStore::Delivery> deliveries(const std::string &id) const;

    std::string metaValue(const std::string &key) const;
    std::expected<std::optional<std::string>, std::string> tryMetaValue(const std::string &key) const;
    bool setMetaValue(const std::string &key, const std::string &value);
    bool removeMetaValue(const std::string &key);
    void releaseCacheMemory();

private:
    std::string epochGeneration() const { return m_legacyBridge ? legacyGeneration : m_generation; }
    std::expected<std::int64_t, std::string> readQueueEpochInTx(const std::string &generation,
                                                                const std::string &destination) const;
    DeliverySettlement settleDeliveredImpl(const std::string &destination, const std::vector<std::string> &ids,
                                           bool requireAllPresent, int *settledCount,
                                           std::optional<std::int64_t> expectedQueueEpoch = std::nullopt);
    bool recordError(std::string_view err) const;
    bool execChecked(std::string_view sql) const;
    std::optional<muzaiten::native::SqliteStmt> prepareChecked(std::string_view sql) const;
    int erase(std::string_view condition, const std::string &id);

    std::string m_generation, m_sessionListenRun;
    mutable muzaiten::native::SqliteDb m_db;
    bool m_legacyBridge = false;
    bool m_ready = false;
    mutable std::string m_error;
};

// Both upload workers use the same delivery contract. Only the legacy
// adapter translates integer row IDs from its own database.
class ScrobbleQueue final {
public:
    void select(const StoreFile &legacy, const ScrobbleDeliveryPath &delivery, const std::string &destination = {});
    bool ensureOpen();
    bool isOpen() const;
    bool isDestinationIsolated(const std::string &destination) const;
    struct UnsentBatch {
        std::vector<ScrobbleDeliveryStore::Listen> rows;
        ScrobbleQueueEpoch epoch;
    };

    std::vector<ScrobbleDeliveryStore::Listen> unsent(const std::string &destination, int limit) const;
    std::expected<UnsentBatch, std::string> readUnsentBatch(const std::string &destination, int limit) const;
    std::expected<ScrobbleQueueEpoch, std::string> queueEpoch(const std::string &destination) const;
    DeliverySettlement settleDelivered(const std::string &destination, const std::vector<std::string> &ids,
                                       int *settledCount = nullptr,
                                       std::vector<std::string> *remainingIds = nullptr,
                                       std::optional<ScrobbleQueueEpoch> expectedQueueEpoch = std::nullopt);
    bool markSent(const std::string &destination, const std::vector<std::string> &ids);
    int pendingCount(const std::string &destination) const;
    std::expected<std::optional<ScrobblePendingAck>, std::string> loadPendingAck(const std::string &destination) const;
    PendingAckWriteResult savePendingAck(const std::string &destination, const ScrobblePendingAck &ack);
    bool clearPendingAck(const std::string &destination);

private:
    StoreFile m_legacyFile;
    ScrobbleDeliveryPath m_deliveryPath;
    std::string m_destination;
    std::unordered_set<std::string> m_isolatedDestinations;
    std::unique_ptr<ListenHistoryStore> m_legacy;
    std::unique_ptr<ScrobbleDeliveryStore> m_delivery;
    std::unique_ptr<ScrobbleDeliveryStore> m_bridge;
    bool m_bridgeReady = true;
};

#pragma once

#include "core/Track.h"

#include <QByteArray>
#include <QHash>
#include <QJsonObject>
#include <QList>
#include <QSet>
#include <QSqlDatabase>
#include <QString>
#include <QStringList>
#include <QVector>

#include <expected>
#include <memory>
#include <optional>

namespace SqlUtil {
class Savepoint;
}

enum class DeliverySettlement {
    Settled,
    ClearedOrAlreadySent,
    StaleEpoch,
    Failed,
};

enum class PendingAckWriteResult {
    Saved,
    StaleEpoch,
    Failed,
};

struct ScrobbleQueueEpoch {
    qint64 deliveryEpoch = 0;
    qint64 legacyEpoch = 0;

    bool operator==(const ScrobbleQueueEpoch &) const = default;
    bool isValid() const { return deliveryEpoch >= 0 && legacyEpoch >= 0; }
};

struct ScrobblePendingAck {
    QString routeDigest;
    ScrobbleQueueEpoch queueEpoch;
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

// Always-on local listening history, independent of any scrobbling service.
// Every completed listen is recorded here (full track snapshot, timestamped to
// the second the track started playing). Per-service `owed_*` flags capture
// which scrobblers were enabled when the listen happened, and `sent_*` flags
// record which services have already received it. Lives in the data dir
// (`history.sqlite`) because it is durable, user-owned data like the library.
//
// Not thread-safe: runtime and worker threads open their own connections.
// SQLite WAL + busy_timeout arbitrate concurrent access.
class ListenHistoryStore final {
public:
    static QJsonObject trackSnapshot(const Track &track);
    static Track trackFromSnapshot(const QJsonObject &snapshot);

    static constexpr int currentSchemaVersion = 9;
    struct Listen {
        qint64 id = 0;
        qint64 listenedAtSecs = 0;
        Track track;
    };

    // One listen's obligation towards one destination. The row existing at all
    // means the listen is owed there; `sent` records whether delivery completed.
    struct Delivery {
        QString destinationId;
        bool sent = false;
    };

    struct HistoryRow {
        qint64 id = 0;
        qint64 listenedAtSecs = 0;
        Track track;
        QList<Delivery> deliveries;   // only destinations this listen is owed to
        QString listenId = {};        // portable ID in a selected generation
        bool locallyRecorded = true;
        bool timeKnown = true;

        int owedCount() const { return static_cast<int>(deliveries.size()); }
        int sentCount() const;
        bool owedTo(const QString &destinationId) const;
        bool sentTo(const QString &destinationId) const;
    };

    // A single track playback ("spin"): how it ended, how much was actually
    // heard, where it came from, and which listening session it belonged to.
    // Recorded for every spin regardless of outcome — skips and stops are as
    // much signal as completed listens. Groundwork for the recommendation
    // engine; never leaves the machine.
    struct PlayEvent {
        qint64 id = 0;
        qint64 startedAtSecs = 0;
        qint64 endedAtSecs = 0;
        qint64 playedMs = 0;
        qint64 durationMs = 0;
        double completion = -1.0;   // <0 = unknown, stored as NULL
        QString outcome;
        bool userInitiated = false;
        QString source;
        QString shuffleMode;
        Track track;                // persisted as track_path/mb_recording_id/track_json
        QString previousTrackPath;
        QString previousRecording = {};
        QString sessionId;
    };

    // Append-only local telemetry for explicit user track-rating edits. This is
    // record-only provenance data; recommendation affinity deliberately ignores it.
    struct RatingEvent {
        qint64 id = 0;
        qint64 occurredAtSecs = 0;
        Track track;                // persisted as track_path/mb_recording_id/track_json
        bool hasOldUserRating = false;
        int oldUserRating0To100 = -1;
        int oldEffectiveRating0To100 = -1;
        int newRating0To100 = -1;   // <0 = rating cleared, stored as NULL
        QString sourceSurface;
        QString playingTrackPath;
        QString playingSource;
        bool radioActive = false;
    };

    // Append-only telemetry for explicit queue row removals. These rows are
    // record-only provenance; recommendation affinity deliberately ignores them.
    struct QueueRemovalEvent {
        qint64 id = 0;
        qint64 occurredAtSecs = 0;
        Track track;                // persisted as track_path/mb_recording_id
        bool wasRadioPick = false;
        bool wasUnheard = false;
        bool radioActive = false;
    };

    struct RadioPickComponent {
        QString name;
        double value = 0.0;
    };

    // Append-only telemetry for generated radio picks. These rows are
    // record-only training data for offline analysis; recommendation affinity
    // deliberately ignores them.
    struct RadioPickEvent {
        qint64 id = 0;
        qint64 occurredAtSecs = 0;
        Track track;                // persisted as track_path/mb_recording_id
        QString sessionKind;
        int exploration0To100 = 0;
        QByteArray weightsJson;
        QVector<RadioPickComponent> components;
        double score = 0.0;
    };

    // One historical listen pulled from a scrobbler service (ListenBrainz's
    // full listen export, or a Last.fm import), destined for `imported_listens`.
    // Deliberately a separate table from `listens`: imported rows carry no
    // `owed_*`/`sent_*` flags and so can never enter the scrobble-backlog drain
    // — muzaiten must never re-scrobble history it merely mirrored back.
    struct ImportedListen {
        QString source;              // 'listenbrainz' | 'lastfm'
        qint64 listenedAtSecs = 0;
        QString title;
        QString artist;
        QString album;
        QString mbRecordingId;
        QString matchedTrackPath;    // resolved library track; empty when unmatched
        QString providerRow;         // source event ID or evidence coordinate
        QString providerAccount;
        QByteArray providerEvidence; // allowlisted provider facts, JSON encoded
    };

    // One per-service, per-track playcount snapshot (MusicBee-style count sync),
    // stored in `playcount_baselines`. Artist/title are the service-side identity
    // kept verbatim so the row can be re-matched after later library rescans.
    struct PlaycountBaseline {
        QString source;
        QString artist;
        QString title;
        QString mbRecordingId;
        QString matchedTrackPath;
        qint64 count = 0;
        qint64 syncedAtSecs = 0;
    };

    // Per-track listening affinity aggregated across every history source, for
    // the radio recommender (Stage 1). Fields mirror TrackScorer::Affinity so the
    // caller can copy them across without a Qt-SQL dependency leaking into reco/.
    struct TrackAffinityRow {
        int playEvents = 0;
        int finished = 0;
        int skipped = 0;
        qint64 lastPlayedAtSecs = 0;
        int listenCount = 0;   // local listens + imported listens
        int baselineMax = 0;   // max playcount baseline across services
    };

    // Reserved destination identifiers. These doubled as the legacy per-service
    // flag names, which is why migrating the old columns needs no id remapping.
    static const QString LastFm;
    static const QString ListenBrainz;

    // ReadOnly opens an existing history whose schema is current for queries
    // only: nothing is created, migrated or written, and the writer's lock is
    // never taken, so another thread can read alongside the writer. isOpen() is
    // false for a missing or outdated file.
    enum class Access { ReadWrite, ReadOnly };
    explicit ListenHistoryStore(const QString &path, Access access = Access::ReadWrite);
    ~ListenHistoryStore();

    ListenHistoryStore(const ListenHistoryStore &) = delete;
    ListenHistoryStore &operator=(const ListenHistoryStore &) = delete;

    bool isOpen() const;
    QString connectionName() const { return m_connectionName; }
    bool beginBatch();
    bool commitBatch();
    void rollbackBatch();
    QString lastError() const { return m_lastError; }
    void releaseCacheMemory();
    // Stops commits on this connection from checkpointing the WAL, for a
    // store that a WalCheckpointer checkpoints from its own thread.
    bool disableAutoCheckpoint();

    // Records a completed listen. Duplicate (timestamp, artist, title) rows are
    // ignored so replays of the same event (e.g. session restore) collapse.
    // One delivery row is created per destination that was enabled when the
    // listen happened; destinations enabled later must not claim old listens,
    // which is exactly what "no row" means. Returns the row id, or -1 if not
    // inserted.
    qint64 recordListen(const Track &track, qint64 listenedAtSecs, const QStringList &destinationIds);

    // Oldest-first undelivered listens for one destination (uploads must be in
    // order). Delivery is per destination throughout: one destination's backlog,
    // failures, or removal never touch another's.
    struct UnsentBatch {
        QList<Listen> rows;
        qint64 legacyEpoch = 0;
    };

    QList<Listen> unsent(const QString &destinationId, int limit) const;
    std::expected<UnsentBatch, QString> readUnsentBatch(const QString &destinationId, int limit) const;
    void setBridgedDeliveriesPath(const QString &file);
    bool bindBridgedDeliveries(const QString &file, const QString &destinationId = {},
                               QSet<QString> *isolatedDestinations = nullptr);
    int pendingCount(const QString &destinationId) const;
    int sentCount(const QString &destinationId) const;
    int totalCount() const;
    DeliverySettlement settleDelivered(const QString &destinationId, const QList<qint64> &ids,
                                       int *settledCount = nullptr,
                                       std::optional<ScrobbleQueueEpoch> expectedQueueEpoch = std::nullopt);
    bool markSent(const QString &destinationId, const QList<qint64> &ids);
    std::expected<qint64, QString> queueEpoch(const QString &destinationId) const;
    std::expected<std::optional<ScrobblePendingAck>, QString> loadPendingAck(const QString &destinationId) const;
    PendingAckWriteResult savePendingAck(const QString &destinationId, const ScrobblePendingAck &ack);
    bool clearPendingAck(const QString &destinationId);
    // Drops the destination's undelivered obligations, leaving local history and
    // anything already delivered intact. Returns rows dropped.
    int clearPending(const QString &destinationId);
    int clearPending(const QStringList &destinationIds);
    // Enqueues listens for a destination that does not already owe them.
    int markOwed(const QString &destinationId, const QList<qint64> &ids);
    int markOwed(const QHash<QString, QList<qint64>> &idsByDestination,
                 QHash<QString, int> *perDestinationCounts = nullptr, bool requireAll = false);
    // Forgets a destination entirely: every delivery row it owns, sent or not.
    int forgetDestination(const QString &destinationId);

    static bool ensureBridgedPendingOpSchema(QSqlDatabase &database, QString *error = nullptr);

    QList<HistoryRow> historyRows(int limit, int offset = 0) const;

    // Records one finalized play event. Rejected (returns -1) if the store is
    // closed, the outcome/sessionId is empty, or the track has no path.
    qint64 recordPlayEvent(const PlayEvent &event);
    // Newest-first play events, for inspection and analysis.
    QList<PlayEvent> recentPlayEvents(int limit, int offset = 0) const;
    int playEventCount() const;

    bool recordRatingEvent(const RatingEvent &event);
    QVector<RatingEvent> ratingEvents(int limit = -1) const;
    bool recordQueueRemoval(const QueueRemovalEvent &event);
    QVector<QueueRemovalEvent> queueRemovalEvents(int limit = -1) const;
    bool recordRadioPick(const RadioPickEvent &event);
    QVector<RadioPickEvent> radioPickEvents(int limit = -1) const;

    int forgetTrackBehavior(const QStringList &paths, bool includeImportedListens = false);

    // Scrobbler backfill (Stage 0b). Imported history and per-service playcount
    // baselines live in their own tables and never touch the scrobble backlog.

    // Insert one page atomically. A provider coordinate is scoped to its
    // source and account. Unkeyed rows use the historical source tuple.
    // Returns the number inserted or -1 on a storage failure.
    int recordImportedListens(const QList<ImportedListen> &rows);

    // Upsert one playcount baseline keyed by (source, artist, title); an
    // existing row's count/synced_at/mbid/matched path are overwritten.
    bool upsertPlaycountBaseline(const PlaycountBaseline &row);

    QList<PlaycountBaseline> playcountBaselines(const QString &source) const;
    int importedListenCount(const QString &source) const;

    // Per-track affinity across play events, listen tuples and aggregate
    // counts. Equal listen tuples contribute one signal per path.
    QHash<QString, TrackAffinityRow> trackAffinities() const;

    // Backfill cursor and durable delivery-metadata persistence, stored in the
    // existing `meta` table (see the constructor). Empty string when the key is absent.
    QString metaValue(const QString &key) const;
    std::expected<std::optional<QString>, QString> tryMetaValue(const QString &key) const;
    bool setMetaValue(const QString &key, const QString &value);
    bool removeMetaValue(const QString &key);

private:
    // Converts the legacy fixed owed_*/sent_* columns into delivery rows for the
    // two reserved destinations, once, under its own idempotence marker.
    bool migrateLegacyDeliveries();
    int deliveryCount(const QString &destinationId, bool sent) const;
    bool ensureMainFullSync();
    bool flushMainWalSync();
    bool acquireMainWriteLock();
    bool ensureAdoptedWriteDb();
    bool reconcilePendingBridgedOps(const QStringList &targetDestinations = {},
                                    QSet<QString> *isolatedDestinations = nullptr);
    bool reconcileAndLockBridged(std::unique_ptr<SqlUtil::Savepoint> &mainTx, bool keepCleanLocks,
                                 const QStringList &targetDestinations = {},
                                 QSet<QString> *isolatedDestinations = nullptr);
    DeliverySettlement settleDeliveredImpl(const QString &destinationId, const QList<qint64> &ids,
                                           bool requireAllPresent, int *settledCount,
                                           std::optional<ScrobbleQueueEpoch> expectedQueueEpoch = std::nullopt);
    bool clearPendingBridgedOps(const QStringList &opIds, bool recordError);
    bool deleteLegacyDeliveriesByIds(const QString &destinationId, const QList<qint64> &ids, int *deletedCount);
    QString bridgedPendingOpFilter(const QString &deliveryAlias, bool clearOnlyNonBridged = false,
                                   const QString &adoptedAlias = {}) const;

    QString m_connectionName;
    QString m_adoptedConnectionName;
    QSqlDatabase m_db;
    QSqlDatabase m_adoptedDb;
    QString m_bridgedDeliveriesPath;
    QStringList m_pendingBatchCleanupOps;
    bool m_readOnly = false;
    bool m_inBatch = false;
    bool m_batchHasWrites = false;
    bool m_batchDirtiedMain = false;
    bool m_mainSyncFull = false;
    bool m_ready = false;
    bool m_bridgedDeliveries = false;
    bool m_hasBridgedPendingOpsTable = false;
    bool m_hasBridgedPendingListensTable = false;
    bool m_hasBridgedPendingOpVerifiedCols = false;
    mutable QString m_lastError;
};

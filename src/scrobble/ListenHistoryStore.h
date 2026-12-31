#pragma once

#include "core/Track.h"
#include "native/JsonFwd.h"
#include "native/SqliteDb.h"

#include <cstdint>
#include <expected>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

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
    std::int64_t deliveryEpoch = 0;
    std::int64_t legacyEpoch = 0;

    bool operator==(const ScrobbleQueueEpoch &) const = default;
    bool isValid() const { return deliveryEpoch >= 0 && legacyEpoch >= 0; }
};

struct ScrobblePendingAck {
    std::string routeDigest;
    ScrobbleQueueEpoch queueEpoch;
    std::vector<std::string> acceptedIds;
    std::vector<std::string> skippedIds;
    int settledAcceptedCount = 0;
    int settledSkippedCount = 0;

    bool isEmpty() const
    {
        return acceptedIds.empty() && skippedIds.empty()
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
    static muzaiten::native::Json trackSnapshot(const Track &track);
    static Track trackFromSnapshot(const muzaiten::native::Json &snapshot);

    static constexpr int currentSchemaVersion = 9;
    struct Listen {
        std::int64_t id = 0;
        std::int64_t listenedAtSecs = 0;
        Track track;
    };

    // One listen's obligation towards one destination. The row existing at all
    // means the listen is owed there; `sent` records whether delivery completed.
    struct Delivery {
        std::string destinationId;
        bool sent = false;
    };

    struct HistoryRow {
        std::int64_t id = 0;
        std::int64_t listenedAtSecs = 0;
        Track track;
        std::vector<Delivery> deliveries;   // only destinations this listen is owed to
        std::string listenId = {};          // portable ID in a selected generation
        bool locallyRecorded = true;
        bool timeKnown = true;

        int owedCount() const { return static_cast<int>(deliveries.size()); }
        int sentCount() const;
        bool owedTo(std::string_view destinationId) const;
        bool sentTo(std::string_view destinationId) const;
    };

    // A single track playback ("spin"): how it ended, how much was actually
    // heard, where it came from, and which listening session it belonged to.
    // Recorded for every spin regardless of outcome: skips and stops are as
    // much signal as completed listens. Groundwork for the recommendation
    // engine; never leaves the machine.
    struct PlayEvent {
        std::int64_t id = 0;
        std::int64_t startedAtSecs = 0;
        std::int64_t endedAtSecs = 0;
        std::int64_t playedMs = 0;
        std::int64_t durationMs = 0;
        double completion = -1.0;   // <0 = unknown, stored as NULL
        std::string outcome;
        bool userInitiated = false;
        std::string source;
        std::string shuffleMode;
        Track track;                // persisted as track_path/mb_recording_id/track_json
        std::string previousTrackPath;
        std::string previousRecording = {};
        std::string sessionId;
    };

    // Append-only local telemetry for explicit user track-rating edits. This is
    // record-only provenance data; recommendation affinity deliberately ignores it.
    struct RatingEvent {
        std::int64_t id = 0;
        std::int64_t occurredAtSecs = 0;
        Track track;                // persisted as track_path/mb_recording_id/track_json
        bool hasOldUserRating = false;
        int oldUserRating0To100 = -1;
        int oldEffectiveRating0To100 = -1;
        int newRating0To100 = -1;   // <0 = rating cleared, stored as NULL
        std::string sourceSurface;
        std::string playingTrackPath;
        std::string playingSource;
        bool radioActive = false;
    };

    // Append-only telemetry for explicit queue row removals. These rows are
    // record-only provenance; recommendation affinity deliberately ignores them.
    struct QueueRemovalEvent {
        std::int64_t id = 0;
        std::int64_t occurredAtSecs = 0;
        Track track;                // persisted as track_path/mb_recording_id
        bool wasRadioPick = false;
        bool wasUnheard = false;
        bool radioActive = false;
    };

    struct RadioPickComponent {
        std::string name;
        double value = 0.0;
    };

    // Append-only telemetry for generated radio picks. These rows are
    // record-only training data for offline analysis; recommendation affinity
    // deliberately ignores them.
    struct RadioPickEvent {
        std::int64_t id = 0;
        std::int64_t occurredAtSecs = 0;
        Track track;                // persisted as track_path/mb_recording_id
        std::string sessionKind;
        int exploration0To100 = 0;
        std::string weightsJson;
        std::vector<RadioPickComponent> components;
        double score = 0.0;
    };

    // One historical listen pulled from a scrobbler service (ListenBrainz's
    // full listen export, or a Last.fm import), destined for `imported_listens`.
    // Deliberately a separate table from `listens`: imported rows carry no
    // `owed_*`/`sent_*` flags and so can never enter the scrobble-backlog drain,
    // so muzaiten never re-scrobbles history it merely mirrored back.
    struct ImportedListen {
        std::string source;              // 'listenbrainz' | 'lastfm'
        std::int64_t listenedAtSecs = 0;
        std::string title;
        std::string artist;
        std::string album;
        std::string mbRecordingId;
        std::string matchedTrackPath;    // resolved library track; empty when unmatched
        std::string providerRow;         // source event ID or evidence coordinate
        std::string providerAccount;
        std::string providerEvidence;    // allowlisted provider facts, JSON encoded
    };

    // One per-service, per-track playcount snapshot (MusicBee-style count sync),
    // stored in `playcount_baselines`. Artist/title are the service-side identity
    // kept verbatim so the row can be re-matched after later library rescans.
    struct PlaycountBaseline {
        std::string source;
        std::string artist;
        std::string title;
        std::string mbRecordingId;
        std::string matchedTrackPath;
        std::int64_t count = 0;
        std::int64_t syncedAtSecs = 0;
    };

    // Per-track listening affinity aggregated across every history source, for
    // the radio recommender. Fields mirror TrackScorer::Affinity so the caller
    // can copy them across without a SQL dependency leaking into reco/.
    struct TrackAffinityRow {
        int playEvents = 0;
        int finished = 0;
        int skipped = 0;
        std::int64_t lastPlayedAtSecs = 0;
        int listenCount = 0;   // local listens + imported listens
        int baselineMax = 0;   // max playcount baseline across services
    };

    // Reserved destination identifiers. These doubled as the legacy per-service
    // flag names, which is why migrating the old columns needs no id remapping.
    static const std::string LastFm;
    static const std::string ListenBrainz;

    // ReadOnly opens an existing history whose schema is current for queries
    // only: nothing is created, migrated or written, and the writer's lock is
    // never taken, so another thread can read alongside the writer. isOpen() is
    // false for a missing or outdated file.
    enum class Access { ReadWrite, ReadOnly };
    explicit ListenHistoryStore(const std::string &path, Access access = Access::ReadWrite);
    ~ListenHistoryStore();

    ListenHistoryStore(const ListenHistoryStore &) = delete;
    ListenHistoryStore &operator=(const ListenHistoryStore &) = delete;

    bool isOpen() const;
    int mainSynchronousLevel() const;
    bool beginBatch();
    bool commitBatch();
    void rollbackBatch();
    std::string lastError() const { return m_lastError; }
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
    std::int64_t recordListen(const Track &track, std::int64_t listenedAtSecs,
                              const std::vector<std::string> &destinationIds);

    // Oldest-first undelivered listens for one destination (uploads must be in
    // order). Delivery is per destination throughout: one destination's backlog,
    // failures, or removal never touch another's.
    struct UnsentBatch {
        std::vector<Listen> rows;
        std::int64_t legacyEpoch = 0;
    };

    std::vector<Listen> unsent(const std::string &destinationId, int limit) const;
    std::expected<UnsentBatch, std::string> readUnsentBatch(const std::string &destinationId, int limit) const;
    void setBridgedDeliveriesPath(const std::string &file);
    bool bindBridgedDeliveries(const std::string &file, const std::string &destinationId = {},
                               std::unordered_set<std::string> *isolatedDestinations = nullptr);
    int pendingCount(const std::string &destinationId) const;
    int sentCount(const std::string &destinationId) const;
    int totalCount() const;
    DeliverySettlement settleDelivered(const std::string &destinationId, const std::vector<std::int64_t> &ids,
                                       int *settledCount = nullptr,
                                       std::optional<ScrobbleQueueEpoch> expectedQueueEpoch = std::nullopt);
    bool markSent(const std::string &destinationId, const std::vector<std::int64_t> &ids);
    std::expected<std::int64_t, std::string> queueEpoch(const std::string &destinationId) const;
    std::expected<std::optional<ScrobblePendingAck>, std::string> loadPendingAck(const std::string &destinationId) const;
    PendingAckWriteResult savePendingAck(const std::string &destinationId, const ScrobblePendingAck &ack);
    bool clearPendingAck(const std::string &destinationId);
    // Drops the destination's undelivered obligations, leaving local history and
    // anything already delivered intact. Returns rows dropped.
    int clearPending(const std::string &destinationId);
    int clearPending(const std::vector<std::string> &destinationIds);
    // Enqueues listens for a destination that does not already owe them.
    int markOwed(const std::string &destinationId, const std::vector<std::int64_t> &ids);
    int markOwed(const std::unordered_map<std::string, std::vector<std::int64_t>> &idsByDestination,
                 std::unordered_map<std::string, int> *perDestinationCounts = nullptr, bool requireAll = false);
    // Forgets a destination entirely: every delivery row it owns, sent or not.
    int forgetDestination(const std::string &destinationId);

    static bool ensureBridgedPendingOpSchema(muzaiten::native::SqliteDb &database, std::string *error = nullptr);

    std::vector<HistoryRow> historyRows(int limit, int offset = 0) const;
    // Rows for the given listen ids, in the given order. Unknown ids are skipped.
    std::vector<HistoryRow> historyRowsAt(const std::vector<std::int64_t> &ids) const;

    // Identifies the set of listens held. A listen is only ever inserted, with
    // an id above every earlier one, so equal extents mean equal listens.
    struct ListenExtent {
        std::int64_t count = 0;
        std::int64_t newestId = 0;
    };
    std::optional<ListenExtent> listenExtent() const;
    // Streams the text historyRows displays for every listen, in its order,
    // until the callback returns false. Returns false when a read fails.
    bool visitListenText(const std::function<bool(std::int64_t id, const std::string &title,
                                                  const std::string &artist, const std::string &album)> &visit) const;

    // Streams every listen, imported ones included, newest first. An imported
    // copy of a local listen is left out. Rows carry no deliveries. Returns
    // false when a read fails.
    bool visitListens(const std::function<bool(const HistoryRow &)> &visit) const;

    // Records one finalized play event. Rejected (returns -1) if the store is
    // closed, the outcome/sessionId is empty, or the track has no path.
    std::int64_t recordPlayEvent(const PlayEvent &event);
    // Newest-first play events, for inspection and analysis.
    std::vector<PlayEvent> recentPlayEvents(int limit, int offset = 0) const;
    int playEventCount() const;

    bool recordRatingEvent(const RatingEvent &event);
    std::vector<RatingEvent> ratingEvents(int limit = -1) const;
    bool recordQueueRemoval(const QueueRemovalEvent &event);
    std::vector<QueueRemovalEvent> queueRemovalEvents(int limit = -1) const;
    bool recordRadioPick(const RadioPickEvent &event);
    std::vector<RadioPickEvent> radioPickEvents(int limit = -1) const;

    int forgetTrackBehavior(const std::vector<std::string> &paths, bool includeImportedListens = false);

    // Scrobbler backfill. Imported history and per-service playcount
    // baselines live in their own tables and never touch the scrobble backlog.

    // Insert one page atomically. A provider coordinate is scoped to its
    // source and account. Unkeyed rows use the historical source tuple.
    // Returns the number inserted or -1 on a storage failure.
    int recordImportedListens(const std::vector<ImportedListen> &rows);

    // Upsert one playcount baseline keyed by (source, artist, title); an
    // existing row's count/synced_at/mbid/matched path are overwritten.
    bool upsertPlaycountBaseline(const PlaycountBaseline &row);

    std::vector<PlaycountBaseline> playcountBaselines(const std::string &source) const;
    int importedListenCount(const std::string &source) const;

    // Per-track affinity across play events, listen tuples and aggregate
    // counts. Equal listen tuples contribute one signal per path.
    std::unordered_map<std::string, TrackAffinityRow> trackAffinities() const;

    // Backfill cursor and durable delivery-metadata persistence, stored in the
    // existing `meta` table (see the constructor). Empty string when the key is absent.
    std::string metaValue(const std::string &key) const;
    std::expected<std::optional<std::string>, std::string> tryMetaValue(const std::string &key) const;
    bool setMetaValue(const std::string &key, const std::string &value);
    bool removeMetaValue(const std::string &key);

private:
    // Converts the legacy fixed owed_*/sent_* columns into delivery rows for the
    // two reserved destinations, once, under its own idempotence marker.
    bool migrateLegacyDeliveries();
    int deliveryCount(const std::string &destinationId, bool sent) const;
    // Fills the deliveries of rows that already carry their listen ids.
    void readHistoryDeliveries(std::vector<HistoryRow> &rows) const;
    bool ensureMainFullSync();
    bool flushMainWalSync();
    bool acquireMainWriteLock();
    bool ensureAdoptedWriteDb();
    bool reconcilePendingBridgedOps(const std::vector<std::string> &targetDestinations = {},
                                    std::unordered_set<std::string> *isolatedDestinations = nullptr);
    bool reconcileAndLockBridged(std::unique_ptr<muzaiten::native::SqliteSavepoint> &mainTx, bool keepCleanLocks,
                                 const std::vector<std::string> &targetDestinations = {},
                                 std::unordered_set<std::string> *isolatedDestinations = nullptr);
    DeliverySettlement settleDeliveredImpl(const std::string &destinationId, const std::vector<std::int64_t> &ids,
                                           bool requireAllPresent, int *settledCount,
                                           std::optional<ScrobbleQueueEpoch> expectedQueueEpoch = std::nullopt);
    bool clearPendingBridgedOps(const std::vector<std::string> &opIds, bool recordError);
    bool deleteLegacyDeliveriesByIds(const std::string &destinationId, const std::vector<std::int64_t> &ids,
                                     int *deletedCount);
    std::string bridgedPendingOpFilter(std::string_view deliveryAlias, bool clearOnlyNonBridged = false,
                                       std::string_view adoptedAlias = {}) const;

    mutable muzaiten::native::SqliteDb m_db;
    mutable muzaiten::native::SqliteDb m_adoptedDb;
    std::string m_bridgedDeliveriesPath;
    std::vector<std::string> m_pendingBatchCleanupOps;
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
    mutable std::string m_lastError;
};

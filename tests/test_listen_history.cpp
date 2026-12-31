#include "app/StoreGeneration.h"
#include "native/Deadline.h"
#include "native/SqliteDb.h"
#include "native_test/NativeTest.h"
#include "native_test/NativeTestSupport.h"
#include "scrobble/ListenHistoryStore.h"
#include "scrobble/ScrobbleDeliveryStore.h"

#include <array>
#include <atomic>
#include <barrier>
#include <cstdint>
#include <filesystem>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace {

using muzaiten::native::SqliteDb;
using muzaiten::native::SqliteOpenOptions;

SqliteOpenOptions rawOpenOptions(bool readOnly = false)
{
    SqliteOpenOptions opts;
    opts.readOnly = readOnly;
    opts.createIfMissing = !readOnly;
    opts.walMode = false;
    opts.foreignKeys = false;
    opts.busyTimeoutMs = 5000;
    return opts;
}

StoreFile makeStoreFile(std::string path)
{
    nt::TempDir root("muzaiten-lh-store-gen-");
    nt::ScopedEnv env("MUZAITEN_STATE_ROOT", root.pathString());
    return StoreGeneration::select().inputFile(std::move(path));
}

bool execSqlOn(const std::string &dbPath, const std::string &sql)
{
    auto db = SqliteDb::open(dbPath, rawOpenOptions());
    return db && static_cast<bool>(db->exec(sql));
}

int countSqlOn(const std::string &dbPath, const std::string &sql)
{
    auto db = SqliteDb::open(dbPath, rawOpenOptions());
    if (!db) return -1;
    auto stmt = db->prepare(sql);
    if (!stmt) return -1;
    auto step = stmt->step();
    if (!step || !*step) return -1;
    return stmt->columnInt(0);
}

bool isWriteLocked(const std::string &dbPath)
{
    auto opts = rawOpenOptions();
    opts.busyTimeoutMs = 10;
    auto db = SqliteDb::open(dbPath, opts);
    if (!db) return false;
    if (db->exec("BEGIN IMMEDIATE")) {
        (void)db->exec("ROLLBACK");
        return false;
    }
    return true;
}

} // namespace

class TestListenHistory final {
public:
    NT_SUITE(TestListenHistory)
    NT_CASE(concurrentConnectionsInitialize)
    NT_CASE(recordAndQueryUnsent)
    NT_CASE(recordOnlyOwesEnabledServices)
    NT_CASE(recordWithNoServicesKeepsHistoryOnly)
    NT_CASE(recordDeduplicatesNonEmptyObligations)
    NT_CASE(recordRollsBackWhenDeliveryInsertFails)
    NT_CASE(duplicateTimestampCollapses)
    NT_CASE(markSentPerService)
    NT_CASE(clearPendingPreservesHistory)
    NT_CASE(markOwedSkipsAlreadyOwedRows)
    NT_CASE(invalidListensRejected)
    NT_CASE(recordAndQueryRatingEvents)
    NT_CASE(ratingEventsDoNotAffectAffinities)
    NT_CASE(recordAndQueryQueueRemovals)
    NT_CASE(queueRemovalsDoNotAffectAffinities)
    NT_CASE(recordAndQueryRadioPicks)
    NT_CASE(radioPicksDoNotAffectAffinities)
    NT_CASE(openInitializesWalBeforeFirstWrite)
    NT_CASE(radioPickRowsKeepOrderPastRejectedPick)
    NT_CASE(schemaVersionIsCurrent)
    NT_CASE(destinationsDeliverIndependently)
    NT_CASE(backlogDrainsOldestFirstPerDestination)
    NT_CASE(enablingADestinationDoesNotClaimOldListens)
    NT_CASE(removingADestinationDropsOnlyItsRows)
    NT_CASE(historyRowsSummarizeDeliveryAcrossDestinations)
    NT_CASE(migratesLegacyFlagsOnce)
    NT_CASE(migrationLeavesLegacyColumnsInPlace)
    NT_CASE(bridgedClearPendingPreservesSentAndAvoidsDoubleCounting)
    NT_CASE(bridgedClearPendingRollsBackAtomicallyOnError)
    NT_CASE(bridgedForgetDestinationPurgesAdoptedAndLegacyRows)
    NT_CASE(bridgedForgetDestinationRollsBackAtomicallyOnError)
    NT_CASE(bridgedClearAndForgetLeaveBothStoresUntouchedOnAdoptedFailure)
    NT_CASE(bridgedClearAndForgetRecoverAfterInterruptionBetweenWalCommits)
    NT_CASE(bridgedMarkOwedRestoresClearedBridgedAndNativeAndPreservesSent)
    NT_CASE(bridgedClearForgetAndReconcileSyncHistoryWalBeforeIntentRetirement)
    NT_CASE(bridgedMixedMarkOwedRecoversCompleteSelectionAfterInterruption)
    NT_CASE(bridgedSurvivingClearIntentBlocksLaterMarkOwedUntilRetired)
    NT_CASE(bridgedMultiDestinationClearPendingRollsBackAllOnSecondDestinationFailure)
    NT_CASE(scrobbleQueueRetriesAfterTemporaryReconciliationFailure)
    NT_CASE(bridgedConcurrentReconcileAndMarkOwedDoNotEraseRequeue)
    NT_CASE(bridgedMarkSentMaterializesPendingMarkOwedAndVerifiesAffectedIds)
    NT_CASE(bridgedBatchedMutationsDoNotDeadlockWithConcurrentReconciler)
    NT_CASE(scrobbleQueueAndStoresEnforceDeliverySettlementContract)
    NT_CASE(bridgedRaiseIgnoreTriggersRejectDirectBatchedAndReplayedMutations)
    NT_CASE(bridgedPhaseOneRejectsSkippedPendingOpAndPendingListenInserts)
    NT_CASE(bridgedReplayForgetPreservesNewerAdoptedGenerationDeliveries)
    NT_CASE(bridgedReplayMarkOwedPreservesNewerAdoptedClearPending)
    NT_CASE(bridgedLegacyMarkOwedRefusesIncompleteMembersAndRecoversCompleteSet)
    NT_CASE(bridgedVerifiedMarkOwedRecoversExplicitSubsetAndRejectsTampering)
    NT_CASE(bridgedLegacyIntentsRefuseUnappliedAdoptedStateWithoutOverwriting)
    NT_CASE(bridgedOldFormatSparseMarkOwedIsolatesDestinationAndUnblocksUnrelatedQueues)
    NT_CASE(largePathForgetAndHistoryRowsChunkSafely)
    NT_CASE(skipsFollowTheListeningThreshold)
    NT_END_SUITE()

    void concurrentConnectionsInitialize();
    void recordAndQueryUnsent();
    void recordOnlyOwesEnabledServices();
    void recordWithNoServicesKeepsHistoryOnly();
    void recordDeduplicatesNonEmptyObligations();
    void recordRollsBackWhenDeliveryInsertFails();
    void duplicateTimestampCollapses();
    void markSentPerService();
    void clearPendingPreservesHistory();
    void markOwedSkipsAlreadyOwedRows();
    void invalidListensRejected();
    void recordAndQueryRatingEvents();
    void ratingEventsDoNotAffectAffinities();
    void recordAndQueryQueueRemovals();
    void queueRemovalsDoNotAffectAffinities();
    void recordAndQueryRadioPicks();
    void radioPicksDoNotAffectAffinities();
    void openInitializesWalBeforeFirstWrite();
    void radioPickRowsKeepOrderPastRejectedPick();
    void schemaVersionIsCurrent();
    void destinationsDeliverIndependently();
    void backlogDrainsOldestFirstPerDestination();
    void enablingADestinationDoesNotClaimOldListens();
    void removingADestinationDropsOnlyItsRows();
    void historyRowsSummarizeDeliveryAcrossDestinations();
    void migratesLegacyFlagsOnce();
    void migrationLeavesLegacyColumnsInPlace();
    void bridgedClearPendingPreservesSentAndAvoidsDoubleCounting();
    void bridgedClearPendingRollsBackAtomicallyOnError();
    void bridgedForgetDestinationPurgesAdoptedAndLegacyRows();
    void bridgedForgetDestinationRollsBackAtomicallyOnError();
    void bridgedClearAndForgetLeaveBothStoresUntouchedOnAdoptedFailure();
    void bridgedClearAndForgetRecoverAfterInterruptionBetweenWalCommits();
    void bridgedMarkOwedRestoresClearedBridgedAndNativeAndPreservesSent();
    void bridgedClearForgetAndReconcileSyncHistoryWalBeforeIntentRetirement();
    void bridgedMixedMarkOwedRecoversCompleteSelectionAfterInterruption();
    void bridgedSurvivingClearIntentBlocksLaterMarkOwedUntilRetired();
    void bridgedMultiDestinationClearPendingRollsBackAllOnSecondDestinationFailure();
    void scrobbleQueueRetriesAfterTemporaryReconciliationFailure();
    void bridgedConcurrentReconcileAndMarkOwedDoNotEraseRequeue();
    void bridgedMarkSentMaterializesPendingMarkOwedAndVerifiesAffectedIds();
    void bridgedBatchedMutationsDoNotDeadlockWithConcurrentReconciler();
    void scrobbleQueueAndStoresEnforceDeliverySettlementContract();
    void bridgedRaiseIgnoreTriggersRejectDirectBatchedAndReplayedMutations();
    void bridgedPhaseOneRejectsSkippedPendingOpAndPendingListenInserts();
    void bridgedReplayForgetPreservesNewerAdoptedGenerationDeliveries();
    void bridgedReplayMarkOwedPreservesNewerAdoptedClearPending();
    void bridgedLegacyMarkOwedRefusesIncompleteMembersAndRecoversCompleteSet();
    void bridgedVerifiedMarkOwedRecoversExplicitSubsetAndRejectsTampering();
    void bridgedLegacyIntentsRefuseUnappliedAdoptedStateWithoutOverwriting();
    void bridgedOldFormatSparseMarkOwedIsolatesDestinationAndUnblocksUnrelatedQueues();
    void largePathForgetAndHistoryRowsChunkSafely();
    void skipsFollowTheListeningThreshold();

private:
    // A history database as an earlier build left it: fixed owed_*/sent_*
    // columns, no delivery rows, and no migration marker.
    static void writeLegacyHistory(const std::string &path)
    {
        auto db = SqliteDb::open(path, rawOpenOptions());
        NT_VERIFY(db.has_value());

        NT_VERIFY(db->exec(
            "CREATE TABLE listens ("
            " id INTEGER PRIMARY KEY,"
            " listened_at INTEGER NOT NULL,"
            " title TEXT NOT NULL,"
            " artist TEXT NOT NULL,"
            " album TEXT,"
            " path TEXT,"
            " duration_ms INTEGER,"
            " track_json TEXT NOT NULL,"
            " owed_lastfm INTEGER NOT NULL DEFAULT 0,"
            " sent_lastfm INTEGER NOT NULL DEFAULT 0,"
            " owed_listenbrainz INTEGER NOT NULL DEFAULT 0,"
            " sent_listenbrainz INTEGER NOT NULL DEFAULT 0,"
            " UNIQUE(listened_at, artist, title))").has_value());
        NT_VERIFY(db->exec("CREATE TABLE meta (key TEXT PRIMARY KEY, value TEXT NOT NULL)").has_value());
        NT_VERIFY(db->exec("INSERT INTO meta(key, value) VALUES('schemaVersion', '7')").has_value());

        // Owed to both, delivered to neither; delivered to Last.fm only;
        // owed to ListenBrainz only; owed to nobody.
        const std::vector<std::array<int, 5>> rows = {
            {1000, 1, 0, 1, 0},
            {2000, 1, 1, 0, 0},
            {3000, 0, 0, 1, 0},
            {4000, 0, 0, 0, 0},
        };
        auto insert = db->prepare(
            "INSERT INTO listens(listened_at, title, artist, album, path, duration_ms, track_json,"
            " owed_lastfm, sent_lastfm, owed_listenbrainz, sent_listenbrainz)"
            " VALUES(?, ?, 'Artist', 'Album', '/music/a.flac', 200000, '{\"title\":\"Song\"}', ?, ?, ?, ?)");
        NT_VERIFY(insert.has_value());
        for (const auto &row : rows) {
            insert->resetAndClear();
            insert->bind(1, row[0]);
            insert->bind(2, "Song " + std::to_string(row[0]));
            insert->bind(3, row[1]);
            insert->bind(4, row[2]);
            insert->bind(5, row[3]);
            insert->bind(6, row[4]);
            NT_VERIFY(insert->exec().has_value());
        }
    }

    static Track makeTrack(const std::string &title = "Song",
                           const std::string &artist = "Artist")
    {
        Track track;
        track.title = title;
        track.artistName = artist;
        track.albumTitle = "Album";
        track.path = "/music/a.flac";
        track.durationMs = 200000;
        track.trackNumber = 3;
        track.musicBrainz.recordingId = "rec-mbid";
        return track;
    }

    // Every radio_picks column, rendered by SQLite's quote() so NULL, text and
    // number representations are compared exactly.
    static std::vector<std::string> rawRadioPickRows(const std::string &path)
    {
        std::vector<std::string> rows;
        if (auto db = SqliteDb::open(path, rawOpenOptions(/*readOnly=*/true))) {
            if (auto query = db->prepare(
                    "SELECT quote(id) || '|' || quote(occurred_at) || '|' || quote(track_path) || '|' || "
                    "quote(mb_recording_id) || '|' || quote(session_kind) || '|' || quote(exploration) || '|' || "
                    "quote(weights_json) || '|' || quote(components_json) || '|' || quote(score) "
                    "FROM radio_picks ORDER BY id")) {
                while (auto step = query->step()) {
                    if (!*step) break;
                    rows.push_back(query->columnText(0));
                }
            }
        }
        return rows;
    }

    static ListenHistoryStore::RadioPickEvent radioPick(std::int64_t occurredAtSecs, const std::string &path, double score)
    {
        ListenHistoryStore::RadioPickEvent pick;
        pick.occurredAtSecs = occurredAtSecs;
        pick.track = makeTrack();
        pick.track.path = path;
        pick.sessionKind = "seeded";
        pick.exploration0To100 = 25;
        pick.weightsJson = R"({"genreWeight":3.0})";
        pick.components = {{"genre", score}};
        pick.score = score;
        return pick;
    }
};

void TestListenHistory::concurrentConnectionsInitialize()
{
    nt::TempDir dir("muzaiten-lh-");
    const std::string path = dir.filePathString("history.sqlite");
    { ListenHistoryStore seed(path); NT_VERIFY2(seed.isOpen(), seed.lastError().c_str()); }
    std::barrier start(4);
    std::array<std::string, 4> errors;
    std::array<std::jthread, 4> workers;
    for (size_t i = 0; i < workers.size(); ++i) {
        workers[i] = std::jthread([&, i] {
            for (int round = 0; round < 20; ++round) {
                start.arrive_and_wait();
                ListenHistoryStore store(path);
                if (!store.isOpen()) errors[i] = store.lastError();
            }
        });
    }
    for (auto &worker : workers) worker.join();
    for (const auto &error : errors) NT_VERIFY2(error.empty(), error.c_str());
}

void TestListenHistory::recordAndQueryUnsent()
{
    nt::TempDir dir("muzaiten-lh-");
    ListenHistoryStore store(dir.filePathString("history.sqlite"));
    NT_VERIFY(store.isOpen());

    NT_VERIFY(store.recordListen(makeTrack(), 1000, {ListenHistoryStore::LastFm, ListenHistoryStore::ListenBrainz}) > 0);
    NT_VERIFY(store.recordListen(makeTrack("Other"), 2000, {ListenHistoryStore::LastFm, ListenHistoryStore::ListenBrainz}) > 0);
    NT_COMPARE(store.totalCount(), 2);
    NT_COMPARE(store.pendingCount(ListenHistoryStore::LastFm), 2);
    NT_COMPARE(store.pendingCount(ListenHistoryStore::ListenBrainz), 2);

    const auto listens = store.unsent(ListenHistoryStore::LastFm, 10);
    NT_COMPARE(listens.size(), std::size_t(2));
    // Oldest first, and the round-tripped snapshot keeps the track fields.
    NT_COMPARE(listens.front().listenedAtSecs, 1000);
    NT_COMPARE(listens.front().track.title, std::string("Song"));
    NT_COMPARE(listens.front().track.artistName, std::string("Artist"));
    NT_COMPARE(listens.front().track.albumTitle, std::string("Album"));
    NT_COMPARE(listens.front().track.durationMs, 200000);
    NT_COMPARE(listens.front().track.trackNumber, 3);
    NT_COMPARE(listens.front().track.musicBrainz.recordingId, std::string("rec-mbid"));
}

void TestListenHistory::recordOnlyOwesEnabledServices()
{
    nt::TempDir dir("muzaiten-lh-");
    ListenHistoryStore store(dir.filePathString("history.sqlite"));

    NT_VERIFY(store.recordListen(makeTrack(), 1000, {ListenHistoryStore::LastFm}) > 0);
    NT_COMPARE(store.totalCount(), 1);
    NT_COMPARE(store.pendingCount(ListenHistoryStore::LastFm), 1);
    NT_COMPARE(store.pendingCount(ListenHistoryStore::ListenBrainz), 0);

    const auto rows = store.historyRows(10);
    NT_COMPARE(rows.size(), std::size_t(1));
    NT_VERIFY(rows.front().owedTo(ListenHistoryStore::LastFm));
    NT_VERIFY(!rows.front().owedTo(ListenHistoryStore::ListenBrainz));
    NT_COMPARE(rows.front().owedCount(), 1);
}

void TestListenHistory::recordWithNoServicesKeepsHistoryOnly()
{
    nt::TempDir dir("muzaiten-lh-");
    ListenHistoryStore store(dir.filePathString("history.sqlite"));

    NT_VERIFY(store.recordListen(makeTrack(), 1000, {}) > 0);
    NT_COMPARE(store.totalCount(), 1);
    NT_COMPARE(store.pendingCount(ListenHistoryStore::LastFm), 0);
    NT_COMPARE(store.pendingCount(ListenHistoryStore::ListenBrainz), 0);
}

void TestListenHistory::recordDeduplicatesNonEmptyObligations()
{
    nt::TempDir dir("muzaiten-lh-");
    ListenHistoryStore store(dir.filePathString("history.sqlite"));

    NT_VERIFY(store.recordListen(makeTrack(), 1000,
                               {ListenHistoryStore::LastFm, "  ", ListenHistoryStore::LastFm})
            > 0);
    NT_COMPARE(store.totalCount(), 1);
    NT_COMPARE(store.pendingCount(ListenHistoryStore::LastFm), 1);
}

void TestListenHistory::recordRollsBackWhenDeliveryInsertFails()
{
    nt::TempDir dir("muzaiten-lh-");
    const std::string path = dir.filePathString("history.sqlite");
    ListenHistoryStore store(path);
    NT_VERIFY(store.isOpen());

    NT_VERIFY(execSqlOn(path, std::string(
        "CREATE TRIGGER reject_delivery BEFORE INSERT ON listen_deliveries "
        "BEGIN SELECT RAISE(ABORT, 'delivery rejected'); END")));

    NT_COMPARE(store.recordListen(makeTrack(), 1000, {ListenHistoryStore::LastFm}), -1);
    NT_COMPARE(store.totalCount(), 0);
    NT_COMPARE(store.pendingCount(ListenHistoryStore::LastFm), 0);
}

void TestListenHistory::duplicateTimestampCollapses()
{
    nt::TempDir dir("muzaiten-lh-");
    ListenHistoryStore store(dir.filePathString("history.sqlite"));

    NT_VERIFY(store.recordListen(makeTrack(), 1000, {ListenHistoryStore::LastFm, ListenHistoryStore::ListenBrainz}) > 0);
    NT_COMPARE(store.recordListen(makeTrack(), 1000, {ListenHistoryStore::LastFm, ListenHistoryStore::ListenBrainz}), -1);
    NT_COMPARE(store.totalCount(), 1);
}

void TestListenHistory::markSentPerService()
{
    nt::TempDir dir("muzaiten-lh-");
    ListenHistoryStore store(dir.filePathString("history.sqlite"));

    const std::int64_t id = store.recordListen(makeTrack(), 1000, {ListenHistoryStore::LastFm, ListenHistoryStore::ListenBrainz});
    store.markSent(ListenHistoryStore::LastFm, {id});
    NT_COMPARE(store.pendingCount(ListenHistoryStore::LastFm), 0);
    NT_COMPARE(store.pendingCount(ListenHistoryStore::ListenBrainz), 1);
}

void TestListenHistory::clearPendingPreservesHistory()
{
    nt::TempDir dir("muzaiten-lh-");
    ListenHistoryStore store(dir.filePathString("history.sqlite"));

    NT_VERIFY(store.recordListen(makeTrack(), 1000, {ListenHistoryStore::LastFm}) > 0);
    NT_COMPARE(store.clearPending(ListenHistoryStore::LastFm), 1);
    NT_COMPARE(store.totalCount(), 1);
    NT_COMPARE(store.pendingCount(ListenHistoryStore::LastFm), 0);
    const auto rows = store.historyRows(10);
    NT_COMPARE(rows.size(), std::size_t(1));
    NT_VERIFY(!rows.front().owedTo(ListenHistoryStore::LastFm));
    NT_VERIFY(!rows.front().sentTo(ListenHistoryStore::LastFm));
}

void TestListenHistory::markOwedSkipsAlreadyOwedRows()
{
    nt::TempDir dir("muzaiten-lh-");
    ListenHistoryStore store(dir.filePathString("history.sqlite"));

    const std::int64_t unsentId = store.recordListen(makeTrack(), 1000, {});
    const std::int64_t sentId = store.recordListen(makeTrack("Other"), 2000, {ListenHistoryStore::LastFm});
    store.markSent(ListenHistoryStore::LastFm, {sentId});

    NT_COMPARE(store.markOwed(ListenHistoryStore::LastFm, {unsentId, sentId}), 1);
    NT_COMPARE(store.pendingCount(ListenHistoryStore::LastFm), 1);
}

void TestListenHistory::invalidListensRejected()
{
    nt::TempDir dir("muzaiten-lh-");
    ListenHistoryStore store(dir.filePathString("history.sqlite"));

    NT_COMPARE(store.recordListen(makeTrack(), 0, {ListenHistoryStore::LastFm, ListenHistoryStore::ListenBrainz}), -1);
    Track untitled;
    NT_COMPARE(store.recordListen(untitled, 1000, {ListenHistoryStore::LastFm, ListenHistoryStore::ListenBrainz}), -1);
    // A title-less track still records under its filename (local history keeps
    // everything; per-service metadata rules apply only at upload time).
    Track fileOnly;
    fileOnly.filename = "a.flac";
    NT_VERIFY(store.recordListen(fileOnly, 1000, {ListenHistoryStore::LastFm, ListenHistoryStore::ListenBrainz}) > 0);
}

void TestListenHistory::recordAndQueryRatingEvents()
{
    nt::TempDir dir("muzaiten-lh-");
    ListenHistoryStore store(dir.filePathString("history.sqlite"));
    NT_VERIFY(store.isOpen());

    Track track = makeTrack();
    ListenHistoryStore::RatingEvent set;
    set.occurredAtSecs = 1000;
    set.track = track;
    set.oldEffectiveRating0To100 = 55;
    set.newRating0To100 = 80;
    set.sourceSurface = "track_table";
    set.playingTrackPath = "/music/playing.flac";
    set.playingSource = "radio";
    set.radioActive = true;
    NT_VERIFY(store.recordRatingEvent(set));

    ListenHistoryStore::RatingEvent change;
    change.occurredAtSecs = 1001;
    change.track = track;
    change.hasOldUserRating = true;
    change.oldUserRating0To100 = 80;
    change.oldEffectiveRating0To100 = 80;
    change.newRating0To100 = 40;
    change.sourceSurface = "player_bar";
    NT_VERIFY(store.recordRatingEvent(change));

    ListenHistoryStore::RatingEvent clear;
    clear.occurredAtSecs = 1002;
    clear.track = track;
    clear.hasOldUserRating = true;
    clear.oldUserRating0To100 = 40;
    clear.oldEffectiveRating0To100 = 40;
    clear.newRating0To100 = -1;
    clear.sourceSurface = "ipc";
    clear.playingTrackPath = "/music/playing.flac";
    clear.playingSource = "queue_manual";
    NT_VERIFY(store.recordRatingEvent(clear));

    const std::vector<ListenHistoryStore::RatingEvent> events = store.ratingEvents();
    NT_COMPARE(events.size(), std::size_t(3));
    NT_COMPARE(events.at(0).occurredAtSecs, 1000);
    NT_COMPARE(events.at(0).track.path, track.path);
    NT_COMPARE(events.at(0).track.title, track.title);
    NT_COMPARE(events.at(0).track.musicBrainz.recordingId, std::string("rec-mbid"));
    NT_VERIFY(!events.at(0).hasOldUserRating);
    NT_COMPARE(events.at(0).oldUserRating0To100, -1);
    NT_COMPARE(events.at(0).oldEffectiveRating0To100, 55);
    NT_COMPARE(events.at(0).newRating0To100, 80);
    NT_COMPARE(events.at(0).sourceSurface, std::string("track_table"));
    NT_COMPARE(events.at(0).playingTrackPath, std::string("/music/playing.flac"));
    NT_COMPARE(events.at(0).playingSource, std::string("radio"));
    NT_VERIFY(events.at(0).radioActive);

    NT_VERIFY(events.at(1).hasOldUserRating);
    NT_COMPARE(events.at(1).oldUserRating0To100, 80);
    NT_COMPARE(events.at(1).oldEffectiveRating0To100, 80);
    NT_COMPARE(events.at(1).newRating0To100, 40);
    NT_COMPARE(events.at(1).sourceSurface, std::string("player_bar"));
    NT_VERIFY(events.at(1).playingTrackPath.empty());
    NT_VERIFY(events.at(1).playingSource.empty());
    NT_VERIFY(!events.at(1).radioActive);

    NT_COMPARE(events.at(2).oldUserRating0To100, 40);
    NT_COMPARE(events.at(2).oldEffectiveRating0To100, 40);
    NT_COMPARE(events.at(2).newRating0To100, -1);
    NT_COMPARE(events.at(2).sourceSurface, std::string("ipc"));

    const std::vector<ListenHistoryStore::RatingEvent> limited = store.ratingEvents(2);
    NT_COMPARE(limited.size(), std::size_t(2));
    NT_COMPARE(limited.at(0).newRating0To100, 80);
    NT_COMPARE(limited.at(1).newRating0To100, 40);
}

void TestListenHistory::ratingEventsDoNotAffectAffinities()
{
    nt::TempDir dir("muzaiten-lh-");
    ListenHistoryStore store(dir.filePathString("history.sqlite"));
    NT_VERIFY(store.isOpen());

    Track track = makeTrack();
    ListenHistoryStore::PlayEvent play;
    play.startedAtSecs = 1000;
    play.endedAtSecs = 1200;
    play.playedMs = 200000;
    play.durationMs = 200000;
    play.completion = 1.0;
    play.outcome = "finished";
    play.source = "queue_auto";
    play.sessionId = "session-1";
    play.track = track;
    NT_VERIFY(store.recordPlayEvent(play) > 0);
    NT_VERIFY(store.recordListen(track, 1000, {}) > 0);

    const auto before = store.trackAffinities();
    NT_VERIFY(before.contains(track.path));

    ListenHistoryStore::RatingEvent sameTrack;
    sameTrack.occurredAtSecs = 1300;
    sameTrack.track = track;
    sameTrack.newRating0To100 = 100;
    sameTrack.sourceSurface = "playlist";
    NT_VERIFY(store.recordRatingEvent(sameTrack));

    Track other = makeTrack("Other", "Other Artist");
    other.path = "/music/other.flac";
    ListenHistoryStore::RatingEvent otherTrack;
    otherTrack.occurredAtSecs = 1301;
    otherTrack.track = other;
    otherTrack.oldEffectiveRating0To100 = 20;
    otherTrack.newRating0To100 = 60;
    otherTrack.sourceSurface = "music_explorer";
    NT_VERIFY(store.recordRatingEvent(otherTrack));

    const auto after = store.trackAffinities();
    NT_COMPARE(after.size(), before.size());
    NT_VERIFY(after.contains(track.path));
    NT_COMPARE(after.at(track.path).playEvents, before.at(track.path).playEvents);
    NT_COMPARE(after.at(track.path).finished, before.at(track.path).finished);
    NT_COMPARE(after.at(track.path).skipped, before.at(track.path).skipped);
    NT_COMPARE(after.at(track.path).lastPlayedAtSecs, before.at(track.path).lastPlayedAtSecs);
    NT_COMPARE(after.at(track.path).listenCount, before.at(track.path).listenCount);
    NT_COMPARE(after.at(track.path).baselineMax, before.at(track.path).baselineMax);
    NT_VERIFY(!after.contains(other.path));
}

void TestListenHistory::recordAndQueryQueueRemovals()
{
    nt::TempDir dir("muzaiten-lh-");
    ListenHistoryStore store(dir.filePathString("history.sqlite"));
    NT_VERIFY(store.isOpen());

    Track radio = makeTrack();
    ListenHistoryStore::QueueRemovalEvent radioEvent;
    radioEvent.occurredAtSecs = 1000;
    radioEvent.track = radio;
    radioEvent.wasRadioPick = true;
    radioEvent.wasUnheard = true;
    radioEvent.radioActive = true;
    NT_VERIFY(store.recordQueueRemoval(radioEvent));

    Track manual = makeTrack("Manual", "Other Artist");
    manual.path = "/music/manual.flac";
    manual.musicBrainz.recordingId.clear();
    ListenHistoryStore::QueueRemovalEvent manualEvent;
    manualEvent.occurredAtSecs = 1001;
    manualEvent.track = manual;
    manualEvent.wasUnheard = false;
    NT_VERIFY(store.recordQueueRemoval(manualEvent));

    const std::vector<ListenHistoryStore::QueueRemovalEvent> events = store.queueRemovalEvents();
    NT_COMPARE(events.size(), std::size_t(2));
    NT_COMPARE(events.at(0).occurredAtSecs, 1000);
    NT_COMPARE(events.at(0).track.path, radio.path);
    NT_COMPARE(events.at(0).track.musicBrainz.recordingId, std::string("rec-mbid"));
    NT_VERIFY(events.at(0).wasRadioPick);
    NT_VERIFY(events.at(0).wasUnheard);
    NT_VERIFY(events.at(0).radioActive);

    NT_COMPARE(events.at(1).occurredAtSecs, 1001);
    NT_COMPARE(events.at(1).track.path, std::string("/music/manual.flac"));
    NT_VERIFY(events.at(1).track.musicBrainz.recordingId.empty());
    NT_VERIFY(!events.at(1).wasRadioPick);
    NT_VERIFY(!events.at(1).wasUnheard);
    NT_VERIFY(!events.at(1).radioActive);

    const std::vector<ListenHistoryStore::QueueRemovalEvent> limited = store.queueRemovalEvents(1);
    NT_COMPARE(limited.size(), std::size_t(1));
    NT_COMPARE(limited.front().track.path, radio.path);
}

void TestListenHistory::queueRemovalsDoNotAffectAffinities()
{
    nt::TempDir dir("muzaiten-lh-");
    ListenHistoryStore store(dir.filePathString("history.sqlite"));
    NT_VERIFY(store.isOpen());

    Track track = makeTrack();
    ListenHistoryStore::PlayEvent play;
    play.startedAtSecs = 1000;
    play.endedAtSecs = 1200;
    play.playedMs = 200000;
    play.durationMs = 200000;
    play.completion = 1.0;
    play.outcome = "finished";
    play.source = "queue_auto";
    play.sessionId = "session-1";
    play.track = track;
    NT_VERIFY(store.recordPlayEvent(play) > 0);
    NT_VERIFY(store.recordListen(track, 1000, {}) > 0);

    const auto before = store.trackAffinities();
    NT_VERIFY(before.contains(track.path));

    ListenHistoryStore::QueueRemovalEvent sameTrack;
    sameTrack.occurredAtSecs = 1300;
    sameTrack.track = track;
    sameTrack.wasRadioPick = true;
    sameTrack.wasUnheard = true;
    sameTrack.radioActive = true;
    NT_VERIFY(store.recordQueueRemoval(sameTrack));

    Track other = makeTrack("Other", "Other Artist");
    other.path = "/music/other.flac";
    ListenHistoryStore::QueueRemovalEvent otherTrack;
    otherTrack.occurredAtSecs = 1301;
    otherTrack.track = other;
    otherTrack.wasUnheard = true;
    NT_VERIFY(store.recordQueueRemoval(otherTrack));

    const auto after = store.trackAffinities();
    NT_COMPARE(after.size(), before.size());
    NT_VERIFY(after.contains(track.path));
    NT_COMPARE(after.at(track.path).playEvents, before.at(track.path).playEvents);
    NT_COMPARE(after.at(track.path).finished, before.at(track.path).finished);
    NT_COMPARE(after.at(track.path).skipped, before.at(track.path).skipped);
    NT_COMPARE(after.at(track.path).lastPlayedAtSecs, before.at(track.path).lastPlayedAtSecs);
    NT_COMPARE(after.at(track.path).listenCount, before.at(track.path).listenCount);
    NT_COMPARE(after.at(track.path).baselineMax, before.at(track.path).baselineMax);
    NT_VERIFY(!after.contains(other.path));
}

void TestListenHistory::recordAndQueryRadioPicks()
{
    nt::TempDir dir("muzaiten-lh-");
    ListenHistoryStore store(dir.filePathString("history.sqlite"));
    NT_VERIFY(store.isOpen());

    ListenHistoryStore::RadioPickEvent pick;
    pick.occurredAtSecs = 1000;
    pick.track = makeTrack();
    pick.sessionKind = "seeded";
    pick.exploration0To100 = 35;
    pick.weightsJson = R"({"genreWeight":2.5,"ratingWeight":0.5})";
    pick.components = {
        {"genre", 1.25},
        {"rating", 0.5},
        {"same-artist", -0.25},
    };
    pick.score = 1.5;
    NT_VERIFY(store.recordRadioPick(pick));

    ListenHistoryStore::RadioPickEvent anchorless;
    anchorless.occurredAtSecs = 1001;
    anchorless.track = makeTrack("Other", "Other Artist");
    anchorless.track.path = "/music/other.flac";
    anchorless.track.musicBrainz.recordingId.clear();
    anchorless.sessionKind = "anchorless";
    anchorless.exploration0To100 = 60;
    anchorless.weightsJson = R"({"genreWeight":3.0})";
    anchorless.components = {{"novelty", 0.8}};
    anchorless.score = 0.8;
    NT_VERIFY(store.recordRadioPick(anchorless));

    const std::vector<ListenHistoryStore::RadioPickEvent> events = store.radioPickEvents();
    NT_COMPARE(events.size(), std::size_t(2));
    NT_COMPARE(events.at(0).occurredAtSecs, 1000);
    NT_COMPARE(events.at(0).track.path, std::string("/music/a.flac"));
    NT_COMPARE(events.at(0).track.musicBrainz.recordingId, std::string("rec-mbid"));
    NT_COMPARE(events.at(0).sessionKind, std::string("seeded"));
    NT_COMPARE(events.at(0).exploration0To100, 35);
    NT_COMPARE(events.at(0).weightsJson, std::string(R"({"genreWeight":2.5,"ratingWeight":0.5})"));
    NT_COMPARE(events.at(0).components.size(), std::size_t(3));
    NT_COMPARE(events.at(0).components.at(0).name, std::string("genre"));
    NT_FUZZY_COMPARE(events.at(0).components.at(0).value, 1.25, 1e-9);
    NT_COMPARE(events.at(0).components.at(2).name, std::string("same-artist"));
    NT_FUZZY_COMPARE(events.at(0).components.at(2).value, -0.25, 1e-9);
    NT_FUZZY_COMPARE(events.at(0).score, 1.5, 1e-9);

    NT_COMPARE(events.at(1).track.path, std::string("/music/other.flac"));
    NT_VERIFY(events.at(1).track.musicBrainz.recordingId.empty());
    NT_COMPARE(events.at(1).sessionKind, std::string("anchorless"));

    const std::vector<ListenHistoryStore::RadioPickEvent> limited = store.radioPickEvents(1);
    NT_COMPARE(limited.size(), std::size_t(1));
    NT_COMPARE(limited.front().sessionKind, std::string("seeded"));
}

void TestListenHistory::radioPicksDoNotAffectAffinities()
{
    nt::TempDir dir("muzaiten-lh-");
    ListenHistoryStore store(dir.filePathString("history.sqlite"));
    NT_VERIFY(store.isOpen());

    Track track = makeTrack();
    ListenHistoryStore::PlayEvent play;
    play.startedAtSecs = 1000;
    play.endedAtSecs = 1200;
    play.playedMs = 200000;
    play.durationMs = 200000;
    play.completion = 1.0;
    play.outcome = "finished";
    play.source = "radio";
    play.sessionId = "session-1";
    play.track = track;
    NT_VERIFY(store.recordPlayEvent(play) > 0);
    NT_VERIFY(store.recordListen(track, 1000, {}) > 0);

    const auto before = store.trackAffinities();
    NT_VERIFY(before.contains(track.path));

    ListenHistoryStore::RadioPickEvent sameTrack;
    sameTrack.occurredAtSecs = 1300;
    sameTrack.track = track;
    sameTrack.sessionKind = "seeded";
    sameTrack.exploration0To100 = 30;
    sameTrack.weightsJson = R"({"genreWeight":3.0})";
    sameTrack.components = {{"genre", 1.0}};
    sameTrack.score = 1.0;
    NT_VERIFY(store.recordRadioPick(sameTrack));

    Track other = makeTrack("Other", "Other Artist");
    other.path = "/music/other.flac";
    ListenHistoryStore::RadioPickEvent otherTrack;
    otherTrack.occurredAtSecs = 1301;
    otherTrack.track = other;
    otherTrack.sessionKind = "artist";
    otherTrack.exploration0To100 = 80;
    otherTrack.weightsJson = R"({"genreWeight":3.0})";
    otherTrack.components = {{"novelty", 0.8}};
    otherTrack.score = 0.8;
    NT_VERIFY(store.recordRadioPick(otherTrack));

    const auto after = store.trackAffinities();
    NT_COMPARE(after.size(), before.size());
    NT_VERIFY(after.contains(track.path));
    NT_COMPARE(after.at(track.path).playEvents, before.at(track.path).playEvents);
    NT_COMPARE(after.at(track.path).finished, before.at(track.path).finished);
    NT_COMPARE(after.at(track.path).skipped, before.at(track.path).skipped);
    NT_COMPARE(after.at(track.path).lastPlayedAtSecs, before.at(track.path).lastPlayedAtSecs);
    NT_COMPARE(after.at(track.path).listenCount, before.at(track.path).listenCount);
    NT_COMPARE(after.at(track.path).baselineMax, before.at(track.path).baselineMax);
    NT_VERIFY(!after.contains(other.path));
}

// Claim: opening the store leaves the WAL holding a frame, so the first write
// a session makes appends to an initialized WAL. Rejects an open that commits
// nothing and leaves the WAL empty, which defers the WAL header sync (and the
// new file's directory sync) to whichever write comes first, typically radio
// pick recording on the GUI thread.
void TestListenHistory::openInitializesWalBeforeFirstWrite()
{
    nt::TempDir dir("muzaiten-lh-");
    const std::string path = dir.filePathString("history.sqlite");
    const std::string wal = path + std::string("-wal");
    {
        ListenHistoryStore store(path);
        NT_VERIFY(store.isOpen());
        NT_VERIFY(store.recordRadioPick(radioPick(1000, "/music/a.flac", 1.0)));
    }
    NT_VERIFY2(!nt::fileExists(wal), "closing the last connection checkpoints and removes the WAL");

    ListenHistoryStore store(path);
    NT_VERIFY(store.isOpen());
    NT_VERIFY2(nt::fileSize(wal).value_or(0) > 0, "the open must leave a WAL frame behind");
    NT_COMPARE(store.radioPickEvents().size(), std::size_t(1));
}

// Claim: a run of picks lands as exactly those rows, in call order, and a pick
// the store rejects writes nothing and does not stop the picks after it.
// Rejects any change to the recorded columns' values or types, and recording
// that stops or reorders at a rejected pick.
void TestListenHistory::radioPickRowsKeepOrderPastRejectedPick()
{
    nt::TempDir dir("muzaiten-lh-");
    const std::string path = dir.filePathString("history.sqlite");
    {
        ListenHistoryStore store(path);
        NT_VERIFY(store.isOpen());
    }
    {
        ListenHistoryStore store(path);
        NT_VERIFY(store.isOpen());
        ListenHistoryStore::RadioPickEvent noMbid = radioPick(2000, "/music/c.flac", 0.5);
        noMbid.track.musicBrainz.recordingId.clear();
        ListenHistoryStore::RadioPickEvent rejected = radioPick(2000, "/music/b.flac", 2.0);
        rejected.sessionKind.clear();
        NT_VERIFY(store.recordRadioPick(radioPick(2000, "/music/a.flac", 1.25)));
        NT_VERIFY(!store.recordRadioPick(rejected));
        NT_VERIFY(store.recordRadioPick(noMbid));
        NT_VERIFY(store.recordRadioPick(radioPick(2001, "/music/d.flac", -0.75)));
    }
    NT_COMPARE(rawRadioPickRows(path), (std::vector<std::string>{
        R"(1|2000|'/music/a.flac'|'rec-mbid'|'seeded'|25|'{"genreWeight":3.0}'|'[{"name":"genre","value":1.25}]'|1.25)",
        R"(2|2000|'/music/c.flac'|NULL|'seeded'|25|'{"genreWeight":3.0}'|'[{"name":"genre","value":0.5}]'|0.5)",
        R"(3|2001|'/music/d.flac'|'rec-mbid'|'seeded'|25|'{"genreWeight":3.0}'|'[{"name":"genre","value":-0.75}]'|-0.75)",
    }));
}

void TestListenHistory::schemaVersionIsCurrent()
{
    nt::TempDir dir("muzaiten-lh-");
    ListenHistoryStore store(dir.filePathString("history.sqlite"));
    NT_VERIFY(store.isOpen());

    NT_COMPARE(store.metaValue("schemaVersion"), std::string("9"));
}

void TestListenHistory::destinationsDeliverIndependently()
{
    nt::TempDir dir("muzaiten-lh-");
    ListenHistoryStore store(dir.filePathString("history.sqlite"));

    const std::string koito = "4f32f046-df07-4be8-9d8b-6d7a8e6f1b2c";
    const std::string other = "5e97b3c7-5a40-4d1f-bfdc-d9a5cf8e205f";

    const std::int64_t first = store.recordListen(makeTrack(), 1000, {koito, other});
    const std::int64_t second = store.recordListen(makeTrack("Two"), 2000, {koito, other});
    const std::int64_t third = store.recordListen(makeTrack("Three"), 3000, {koito});

    NT_COMPARE(store.pendingCount(koito), 3);
    NT_COMPARE(store.pendingCount(other), 2);

    // Draining one destination leaves the other's backlog exactly as it was.
    store.markSent(koito, {first, second, third});
    NT_COMPARE(store.pendingCount(koito), 0);
    NT_COMPARE(store.sentCount(koito), 3);
    NT_COMPARE(store.pendingCount(other), 2);
    NT_COMPARE(store.sentCount(other), 0);

    // And so does clearing one destination's backlog.
    NT_COMPARE(store.clearPending(other), 2);
    NT_COMPARE(store.pendingCount(other), 0);
    NT_COMPARE(store.sentCount(koito), 3);
    NT_COMPARE(store.totalCount(), 3);
}

void TestListenHistory::backlogDrainsOldestFirstPerDestination()
{
    nt::TempDir dir("muzaiten-lh-");
    ListenHistoryStore store(dir.filePathString("history.sqlite"));

    const std::string koito = "4f32f046-df07-4be8-9d8b-6d7a8e6f1b2c";
    store.recordListen(makeTrack("Third"), 3000, {koito});
    store.recordListen(makeTrack("First"), 1000, {koito});
    store.recordListen(makeTrack("Second"), 2000, {koito});

    const auto listens = store.unsent(koito, 10);
    NT_COMPARE(listens.size(), std::size_t(3));
    NT_COMPARE(listens.at(0).listenedAtSecs, 1000);
    NT_COMPARE(listens.at(1).listenedAtSecs, 2000);
    NT_COMPARE(listens.at(2).listenedAtSecs, 3000);

    // The batch limit takes the oldest, not an arbitrary slice.
    const auto batch = store.unsent(koito, 2);
    NT_COMPARE(batch.size(), std::size_t(2));
    NT_COMPARE(batch.at(0).listenedAtSecs, 1000);
    NT_COMPARE(batch.at(1).listenedAtSecs, 2000);
}

void TestListenHistory::enablingADestinationDoesNotClaimOldListens()
{
    nt::TempDir dir("muzaiten-lh-");
    ListenHistoryStore store(dir.filePathString("history.sqlite"));

    const std::string koito = "4f32f046-df07-4be8-9d8b-6d7a8e6f1b2c";
    store.recordListen(makeTrack(), 1000, {ListenHistoryStore::LastFm});
    store.recordListen(makeTrack("Two"), 2000, {ListenHistoryStore::LastFm});

    // A destination configured after the fact starts empty: history it never
    // witnessed is not a backlog it is owed.
    NT_COMPARE(store.pendingCount(koito), 0);
    NT_COMPARE(store.unsent(koito, 10).size(), std::size_t(0));

    // The user can still enqueue specific rows explicitly.
    const auto rows = store.historyRows(10);
    NT_COMPARE(store.markOwed(koito, {rows.front().id}), 1);
    NT_COMPARE(store.pendingCount(koito), 1);
}

void TestListenHistory::removingADestinationDropsOnlyItsRows()
{
    nt::TempDir dir("muzaiten-lh-");
    ListenHistoryStore store(dir.filePathString("history.sqlite"));

    const std::string koito = "4f32f046-df07-4be8-9d8b-6d7a8e6f1b2c";
    const std::string other = "5e97b3c7-5a40-4d1f-bfdc-d9a5cf8e205f";
    const std::int64_t id = store.recordListen(makeTrack(), 1000, {koito, other, ListenHistoryStore::LastFm});
    store.recordListen(makeTrack("Two"), 2000, {koito, other});
    store.markSent(koito, {id});

    // Removal takes delivered and pending rows alike, and nothing else.
    NT_COMPARE(store.forgetDestination(koito), 2);
    NT_COMPARE(store.pendingCount(koito), 0);
    NT_COMPARE(store.sentCount(koito), 0);
    NT_COMPARE(store.pendingCount(other), 2);
    NT_COMPARE(store.pendingCount(ListenHistoryStore::LastFm), 1);
    // Local history is permanent; it is not a scrobbler's to delete.
    NT_COMPARE(store.totalCount(), 2);
}

void TestListenHistory::historyRowsSummarizeDeliveryAcrossDestinations()
{
    nt::TempDir dir("muzaiten-lh-");
    ListenHistoryStore store(dir.filePathString("history.sqlite"));

    const std::string koito = "4f32f046-df07-4be8-9d8b-6d7a8e6f1b2c";
    const std::int64_t id = store.recordListen(makeTrack(), 1000, {koito, ListenHistoryStore::LastFm});
    store.recordListen(makeTrack("Two"), 2000, {});
    store.markSent(koito, {id});

    const auto rows = store.historyRows(10);
    NT_COMPARE(rows.size(), std::size_t(2));

    // Newest first, so the listen owed to nobody leads.
    NT_COMPARE(rows.at(0).listenedAtSecs, 2000);
    NT_COMPARE(rows.at(0).owedCount(), 0);
    NT_COMPARE(rows.at(0).sentCount(), 0);

    const ListenHistoryStore::HistoryRow &owed = rows.at(1);
    NT_COMPARE(owed.owedCount(), 2);
    NT_COMPARE(owed.sentCount(), 1);
    NT_VERIFY(owed.sentTo(koito));
    NT_VERIFY(owed.owedTo(ListenHistoryStore::LastFm));
    NT_VERIFY(!owed.sentTo(ListenHistoryStore::LastFm));
    NT_VERIFY(!owed.owedTo(ListenHistoryStore::ListenBrainz));
}

void TestListenHistory::migratesLegacyFlagsOnce()
{
    nt::TempDir dir("muzaiten-lh-");
    const std::string path = dir.filePathString("history.sqlite");
    writeLegacyHistory(path);

    {
        ListenHistoryStore store(path);
        NT_VERIFY(store.isOpen());

        // Each legacy owed flag becomes a delivery row carrying its sent state.
        NT_COMPARE(store.totalCount(), 4);
        NT_COMPARE(store.pendingCount(ListenHistoryStore::LastFm), 1);
        NT_COMPARE(store.sentCount(ListenHistoryStore::LastFm), 1);
        NT_COMPARE(store.pendingCount(ListenHistoryStore::ListenBrainz), 2);
        NT_COMPARE(store.sentCount(ListenHistoryStore::ListenBrainz), 0);

        // A listen that was owed to nobody stays owed to nobody.
        const auto rows = store.historyRows(10);
        NT_COMPARE(rows.size(), std::size_t(4));
        for (const auto &row : rows) {
            if (row.listenedAtSecs == 4000) {
                NT_COMPARE(row.owedCount(), 0);
            }
        }
    }

    // Work done after migrating must survive reopening: the marker is what stops
    // a second pass from resurrecting a backlog the user deliberately cleared.
    {
        ListenHistoryStore store(path);
        NT_COMPARE(store.clearPending(ListenHistoryStore::ListenBrainz), 2);
        store.markSent(ListenHistoryStore::LastFm, {1});
    }
    {
        ListenHistoryStore store(path);
        NT_COMPARE(store.pendingCount(ListenHistoryStore::ListenBrainz), 0);
        NT_COMPARE(store.sentCount(ListenHistoryStore::ListenBrainz), 0);
        NT_COMPARE(store.pendingCount(ListenHistoryStore::LastFm), 0);
        NT_COMPARE(store.sentCount(ListenHistoryStore::LastFm), 2);
        NT_COMPARE(store.totalCount(), 4);
    }
}

void TestListenHistory::migrationLeavesLegacyColumnsInPlace()
{
    nt::TempDir dir("muzaiten-lh-");
    const std::string path = dir.filePathString("history.sqlite");
    writeLegacyHistory(path);

    {
        ListenHistoryStore store(path);
        NT_VERIFY(store.isOpen());
        // New listens no longer write the legacy flags, but the columns stay:
        // dropping them would mean rewriting the whole listens table.
        store.recordListen(makeTrack("Fresh"), 9000, {ListenHistoryStore::LastFm});
        NT_COMPARE(store.pendingCount(ListenHistoryStore::LastFm), 2);
    }

    {
        auto db = SqliteDb::open(path, rawOpenOptions());
        NT_VERIFY(db.has_value());

        auto columns = db->prepare(
            "SELECT COUNT(*) FROM pragma_table_info('listens') "
            "WHERE name IN ('owed_lastfm','sent_lastfm',"
            "'owed_listenbrainz','sent_listenbrainz')");
        NT_VERIFY(columns.has_value());
        auto colStep = columns->step();
        NT_VERIFY(colStep.has_value() && *colStep);
        NT_COMPARE(columns->columnInt(0), 4);

        // The fresh listen left them at their defaults rather than writing them.
        auto fresh = db->prepare("SELECT owed_lastfm, sent_lastfm FROM listens WHERE listened_at = 9000");
        NT_VERIFY(fresh.has_value());
        auto freshStep = fresh->step();
        NT_VERIFY(freshStep.has_value() && *freshStep);
        NT_COMPARE(fresh->columnInt(0), 0);
        NT_COMPARE(fresh->columnInt(1), 0);
    }
}

void TestListenHistory::bridgedClearPendingPreservesSentAndAvoidsDoubleCounting()
{
    nt::TempDir dir("muzaiten-lh-");
    NT_VERIFY(dir.isValid());
    const std::string historyPath = dir.filePathString("history.sqlite");
    const std::string deliveryPath = dir.filePathString("scrobble-delivery.sqlite");
    const std::string target = "4f32f046-df07-4be8-9d8b-6d7a8e6f1b2c";
    const std::string other = "5e97b3c7-5a40-4d1f-bfdc-d9a5cf8e205f";

    ListenHistoryStore store(historyPath);
    NT_VERIFY(store.isOpen());

    const std::int64_t bridgedSent = store.recordListen(makeTrack("Bridged Sent"), 1000, {target});
    const std::int64_t bridgedPending = store.recordListen(makeTrack("Bridged Pending"), 2000, {target, other});
    const std::int64_t bridgedAlreadyCleared = store.recordListen(makeTrack("Bridged Cleared"), 3000, {target});
    const std::int64_t legacyPending = store.recordListen(makeTrack("Legacy Pending"), 4000, {target});
    const std::int64_t legacySent = store.recordListen(makeTrack("Legacy Sent"), 5000, {target});
    NT_VERIFY(bridgedSent > 0 && bridgedPending > 0 && bridgedAlreadyCleared > 0 && legacyPending > 0 && legacySent > 0);
    store.markSent(target, {legacySent});

    {
        ScrobbleDeliveryStore delivery({makeStoreFile(deliveryPath), ScrobbleDeliveryStore::legacyGeneration});
        NT_VERIFY(delivery.isOpen());
        NT_VERIFY(delivery.seedLegacy(bridgedSent, 1000, makeTrack("Bridged Sent"), target, true));
        NT_VERIFY(delivery.seedLegacy(bridgedPending, 2000, makeTrack("Bridged Pending"), target, false));
        NT_VERIFY(delivery.seedLegacy(bridgedPending, 2000, makeTrack("Bridged Pending"), other, false));
        NT_VERIFY(delivery.seedLegacy(bridgedAlreadyCleared, 3000, makeTrack("Bridged Cleared"), target, false));
    }
    // Simulate a row that was previously cleared while adopted (ready=0, sent=0).
    {
        auto db = SqliteDb::open(deliveryPath, rawOpenOptions());
        NT_VERIFY(db.has_value());
        auto update = db->prepare(
            "UPDATE scrobble_delivery SET ready=0 WHERE generation_id=? AND listen_id=? AND destination_id=?");
        NT_VERIFY(update.has_value());
        update->bind(1, ScrobbleDeliveryStore::legacyGeneration);
        update->bind(2, "legacy:" + std::to_string(bridgedAlreadyCleared));
        update->bind(3, target);
        NT_VERIFY(update->exec().has_value());
        NT_COMPARE(db->changes(), 1);
    }

    NT_VERIFY(store.bindBridgedDeliveries(deliveryPath));
    NT_COMPARE(store.pendingCount(target), 2);
    NT_COMPARE(store.sentCount(target), 2);
    NT_COMPARE(store.pendingCount(other), 1);

    // Must clear only bridgedPending + legacyPending without double-counting or
    // deleting the legacy row backing bridgedSent.
    NT_COMPARE(store.clearPending(target), 2);
    NT_COMPARE(store.pendingCount(target), 0);
    NT_COMPARE(store.sentCount(target), 2);
    NT_COMPARE(store.pendingCount(other), 1);
    NT_VERIFY(store.unsent(target, 10).empty());

    const auto rows = store.historyRows(10);
    NT_COMPARE(rows.size(), std::size_t(5));
    std::unordered_map<std::int64_t, ListenHistoryStore::HistoryRow> byId;
    for (const auto &row : rows) byId[row.id] = row;

    NT_VERIFY(byId.at(bridgedSent).owedTo(target));
    NT_VERIFY(byId.at(bridgedSent).sentTo(target));
    NT_VERIFY(byId.at(legacySent).owedTo(target));
    NT_VERIFY(byId.at(legacySent).sentTo(target));
    NT_VERIFY(!byId.at(bridgedPending).owedTo(target));
    NT_VERIFY(byId.at(bridgedPending).owedTo(other));
    NT_VERIFY(!byId.at(bridgedPending).sentTo(other));
    NT_VERIFY(!byId.at(bridgedAlreadyCleared).owedTo(target));
    NT_VERIFY(!byId.at(legacyPending).owedTo(target));

    // A second clearPending is an exact no-op.
    NT_COMPARE(store.clearPending(target), 0);
}

void TestListenHistory::bridgedClearPendingRollsBackAtomicallyOnError()
{
    nt::TempDir dir("muzaiten-lh-");
    NT_VERIFY(dir.isValid());
    const std::string historyPath = dir.filePathString("history.sqlite");
    const std::string deliveryPath = dir.filePathString("scrobble-delivery.sqlite");
    const std::string target = "4f32f046-df07-4be8-9d8b-6d7a8e6f1b2c";

    ListenHistoryStore store(historyPath);
    NT_VERIFY(store.isOpen());
    const std::int64_t bridgedPending = store.recordListen(makeTrack("Bridged"), 1000, {target});
    const std::int64_t legacyPending = store.recordListen(makeTrack("Legacy"), 2000, {target});
    NT_VERIFY(bridgedPending > 0 && legacyPending > 0);
    {
        ScrobbleDeliveryStore delivery({makeStoreFile(deliveryPath), ScrobbleDeliveryStore::legacyGeneration});
        NT_VERIFY(delivery.isOpen());
        NT_VERIFY(delivery.seedLegacy(bridgedPending, 1000, makeTrack("Bridged"), target, false));
    }
    NT_VERIFY(store.bindBridgedDeliveries(deliveryPath));

    NT_VERIFY(execSqlOn(historyPath, std::string(
        "CREATE TRIGGER reject_delivery_delete BEFORE DELETE ON listen_deliveries "
        "BEGIN SELECT RAISE(ABORT, 'delete rejected'); END")));

    NT_COMPARE(store.clearPending(target), -1);
    NT_COMPARE(store.pendingCount(target), 2);
    ScrobbleDeliveryStore verify({makeStoreFile(deliveryPath), ScrobbleDeliveryStore::legacyGeneration});
    NT_VERIFY(verify.isOpen());
    NT_COMPARE(verify.count(target, false), 1);
}

void TestListenHistory::bridgedForgetDestinationPurgesAdoptedAndLegacyRows()
{
    nt::TempDir dir("muzaiten-lh-");
    NT_VERIFY(dir.isValid());
    const std::string historyPath = dir.filePathString("history.sqlite");
    const std::string deliveryPath = dir.filePathString("scrobble-delivery.sqlite");
    const std::string target = "4f32f046-df07-4be8-9d8b-6d7a8e6f1b2c";
    const std::string other = "5e97b3c7-5a40-4d1f-bfdc-d9a5cf8e205f";

    ListenHistoryStore store(historyPath);
    NT_VERIFY(store.isOpen());
    const std::int64_t first = store.recordListen(makeTrack("One"), 1000, {target, other});
    const std::int64_t second = store.recordListen(makeTrack("Two"), 2000, {target, other});
    NT_VERIFY(first > 0 && second > 0);
    store.markSent(target, {first});

    {
        ScrobbleDeliveryStore legacy({makeStoreFile(deliveryPath), ScrobbleDeliveryStore::legacyGeneration});
        NT_VERIFY(legacy.isOpen());
        NT_VERIFY(legacy.seedLegacy(first, 1000, makeTrack("One"), target, true));
        NT_VERIFY(legacy.seedLegacy(second, 2000, makeTrack("Two"), target, false));
        NT_VERIFY(legacy.seedLegacy(second, 2000, makeTrack("Two"), other, false));

        ScrobbleDeliveryStore adopted({makeStoreFile(deliveryPath), "adopted-gen-1"});
        NT_VERIFY(adopted.isOpen());
        NT_COMPARE(adopted.owe({"listen_0123456789abcdef0123456789", 3000,
                              makeTrack("Adopted Only")}, {target, other}, true), 2);
    }

    NT_VERIFY(store.bindBridgedDeliveries(deliveryPath));
    NT_VERIFY(store.forgetDestination(target) > 0);
    NT_COMPARE(store.pendingCount(target), 0);
    NT_COMPARE(store.sentCount(target), 0);
    NT_COMPARE(store.pendingCount(other), 2);
    NT_COMPARE(store.totalCount(), 2);

    {
        auto db = SqliteDb::open(deliveryPath, rawOpenOptions());
        NT_VERIFY(db.has_value());
        auto count = db->prepare("SELECT COUNT(*) FROM scrobble_delivery WHERE destination_id = ?");
        NT_VERIFY(count.has_value());
        count->bind(1, target);
        auto step = count->step();
        NT_VERIFY(step.has_value() && *step);
        NT_COMPARE(count->columnInt(0), 0);

        count->resetAndClear();
        count->bind(1, other);
        step = count->step();
        NT_VERIFY(step.has_value() && *step);
        NT_COMPARE(count->columnInt(0), 2);
    }
}

void TestListenHistory::bridgedForgetDestinationRollsBackAtomicallyOnError()
{
    nt::TempDir dir("muzaiten-lh-");
    NT_VERIFY(dir.isValid());
    const std::string historyPath = dir.filePathString("history.sqlite");
    const std::string deliveryPath = dir.filePathString("scrobble-delivery.sqlite");
    const std::string target = "4f32f046-df07-4be8-9d8b-6d7a8e6f1b2c";

    ListenHistoryStore store(historyPath);
    NT_VERIFY(store.isOpen());
    const std::int64_t listen = store.recordListen(makeTrack("Keep"), 1000, {target});
    NT_VERIFY(listen > 0);
    {
        ScrobbleDeliveryStore legacy({makeStoreFile(deliveryPath), ScrobbleDeliveryStore::legacyGeneration});
        NT_VERIFY(legacy.isOpen());
        NT_VERIFY(legacy.seedLegacy(listen, 1000, makeTrack("Keep"), target, false));
    }
    NT_VERIFY(store.bindBridgedDeliveries(deliveryPath));

    NT_VERIFY(execSqlOn(historyPath, std::string(
        "CREATE TRIGGER reject_forget_delete BEFORE DELETE ON listen_deliveries "
        "BEGIN SELECT RAISE(ABORT, 'forget delete rejected'); END")));

    NT_COMPARE(store.forgetDestination(target), -1);
    NT_COMPARE(store.pendingCount(target), 1);
    ScrobbleDeliveryStore verify({makeStoreFile(deliveryPath), ScrobbleDeliveryStore::legacyGeneration});
    NT_VERIFY(verify.isOpen());
    NT_COMPARE(verify.count(target, false), 1);
}

void TestListenHistory::bridgedClearAndForgetLeaveBothStoresUntouchedOnAdoptedFailure()
{
    nt::TempDir dir("muzaiten-lh-");
    NT_VERIFY(dir.isValid());
    const std::string historyPath = dir.filePathString("history.sqlite");
    const std::string deliveryPath = dir.filePathString("scrobble-delivery.sqlite");
    const std::string target = "4f32f046-df07-4be8-9d8b-6d7a8e6f1b2c";

    std::int64_t bridgedPending = 0;
    std::int64_t nativePending = 0;
    {
        ListenHistoryStore seed(historyPath);
        NT_VERIFY(seed.isOpen());
        bridgedPending = seed.recordListen(makeTrack("Bridged"), 1000, {target});
        nativePending = seed.recordListen(makeTrack("Native"), 2000, {target});
        NT_VERIFY(bridgedPending > 0 && nativePending > 0);
        ScrobbleDeliveryStore delivery({makeStoreFile(deliveryPath), ScrobbleDeliveryStore::legacyGeneration});
        NT_VERIFY(delivery.isOpen());
        NT_VERIFY(delivery.seedLegacy(bridgedPending, 1000, makeTrack("Bridged"), target, false));
        ScrobbleDeliveryStore adopted({makeStoreFile(deliveryPath), "adopted-gen-1"});
        NT_VERIFY(adopted.isOpen());
        NT_COMPARE(adopted.owe({"listen_0123456789abcdef0123456789", 3000,
                              makeTrack("Adopted Only")}, {target}, true), 1);
    }

    // 1. Mid-transaction Phase 1 failure on adopted after main probe succeeds
    // and after Phase 1 inserts its pending-op intent: neither database nor
    // scrobble_bridge_pending_op may persist any change.
    NT_VERIFY(execSqlOn(deliveryPath, std::string(
        "CREATE TRIGGER block_adopted_update BEFORE UPDATE ON scrobble_delivery "
        "BEGIN SELECT RAISE(ABORT, 'simulated adopted update failure'); END")));
    NT_VERIFY(execSqlOn(deliveryPath, std::string(
        "CREATE TRIGGER block_adopted_delete BEFORE DELETE ON scrobble_delivery "
        "BEGIN SELECT RAISE(ABORT, 'simulated adopted delete failure'); END")));

    {
        ListenHistoryStore store(historyPath);
        NT_VERIFY(store.isOpen());
        NT_VERIFY(store.bindBridgedDeliveries(deliveryPath));
        NT_COMPARE(store.clearPending(target), -1);
        NT_COMPARE(store.forgetDestination(target), -1);
    }

    NT_COMPARE(countSqlOn(deliveryPath, std::string("SELECT COUNT(*) FROM scrobble_bridge_pending_op")), 0);
    NT_VERIFY(execSqlOn(deliveryPath, std::string("DROP TRIGGER block_adopted_update")));
    NT_VERIFY(execSqlOn(deliveryPath, std::string("DROP TRIGGER block_adopted_delete")));

    // 2. OS-level WAL failure on the adopted ledger while main remains writable:
    // placing a directory at the -wal path forces EISDIR on WAL open without
    // touching main.
    const std::string walPath = deliveryPath + std::string("-wal");
    const auto restoreWal = nt::makeScopeGuard([&] {
        std::error_code ec;
        std::filesystem::remove(walPath, ec);
    });
    {
        std::error_code ec;
        std::filesystem::remove(walPath, ec);
        NT_VERIFY(std::filesystem::create_directory(walPath, ec) && !ec);
    }

    {
        ListenHistoryStore store(historyPath);
        NT_VERIFY(store.isOpen());
        store.setBridgedDeliveriesPath(deliveryPath);
        NT_COMPARE(store.clearPending(target), -1);
        NT_COMPARE(store.forgetDestination(target), -1);
    }

    { std::error_code ec; NT_VERIFY(std::filesystem::remove(walPath, ec) && !ec); }

    // Reopening both stores must show zero changes persisted to either database.
    ListenHistoryStore reopened(historyPath);
    NT_VERIFY(reopened.isOpen());
    NT_VERIFY(reopened.bindBridgedDeliveries(deliveryPath));
    NT_COMPARE(reopened.pendingCount(target), 2);
    const auto reopenedUnsent = reopened.unsent(target, 10);
    NT_COMPARE(reopenedUnsent.size(), std::size_t{1});
    NT_COMPARE(reopenedUnsent.front().id, nativePending);

    ScrobbleDeliveryStore verifyLegacy({makeStoreFile(deliveryPath), ScrobbleDeliveryStore::legacyGeneration});
    NT_VERIFY(verifyLegacy.isOpen());
    NT_COMPARE(verifyLegacy.count(target, false), 1);
    ScrobbleDeliveryStore verifyAdopted({makeStoreFile(deliveryPath), "adopted-gen-1"});
    NT_VERIFY(verifyAdopted.isOpen());
    NT_COMPARE(verifyAdopted.count(target, false), 1);
}

void TestListenHistory::bridgedClearAndForgetRecoverAfterInterruptionBetweenWalCommits()
{
    nt::TempDir dir("muzaiten-lh-");
    NT_VERIFY(dir.isValid());
    const std::string historyPath = dir.filePathString("history.sqlite");
    const std::string deliveryPath = dir.filePathString("scrobble-delivery.sqlite");
    const std::string target = "4f32f046-df07-4be8-9d8b-6d7a8e6f1b2c";
    const std::string other = "5e97b3c7-5a40-4d1f-bfdc-d9a5cf8e205f";

    std::int64_t bridgedPending = 0;
    std::int64_t bridgedSent = 0;
    std::int64_t nativePending = 0;
    std::int64_t nativeSent = 0;
    std::int64_t newerNative = 0;
    {
        ListenHistoryStore seed(historyPath);
        NT_VERIFY(seed.isOpen());
        bridgedPending = seed.recordListen(makeTrack("Bridged Pending"), 1000, {target, other});
        bridgedSent = seed.recordListen(makeTrack("Bridged Sent"), 2000, {target});
        nativePending = seed.recordListen(makeTrack("Native Pending"), 3000, {target, other});
        nativeSent = seed.recordListen(makeTrack("Native Sent"), 4000, {target});
        newerNative = seed.recordListen(makeTrack("Newer Native"), 5000, {target});
        NT_VERIFY(bridgedPending > 0 && bridgedSent > 0 && nativePending > 0 && nativeSent > 0 && newerNative > 0);
        seed.markSent(target, {nativeSent});

        ScrobbleDeliveryStore delivery({makeStoreFile(deliveryPath), ScrobbleDeliveryStore::legacyGeneration});
        NT_VERIFY(delivery.isOpen());
        NT_VERIFY(delivery.seedLegacy(bridgedPending, 1000, makeTrack("Bridged Pending"), target, false));
        NT_VERIFY(delivery.seedLegacy(bridgedPending, 1000, makeTrack("Bridged Pending"), other, false));
        NT_VERIFY(delivery.seedLegacy(bridgedSent, 2000, makeTrack("Bridged Sent"), target, true));
    }

    auto pendingOpCount = [&]() {
        return countSqlOn(deliveryPath, std::string("SELECT COUNT(*) FROM scrobble_bridge_pending_op"));
    };

    // Simulate a crash right after Phase 1 (adopted committed clear_pending
    // with cutoff = nativePending) and before Phase 2 deleted nativePending
    // from main.listen_deliveries.
    {
        auto db = SqliteDb::open(deliveryPath, rawOpenOptions());
        NT_VERIFY(db.has_value());
        auto q = db->prepare(
            "UPDATE scrobble_delivery SET ready=0 WHERE generation_id='legacy-installation'"
            " AND destination_id=? AND sent=0 AND ready=1");
        NT_VERIFY(q.has_value());
        q->bind(1, target);
        NT_VERIFY(q->exec().has_value());

        auto ins = db->prepare(
            "INSERT INTO scrobble_bridge_pending_op(op_id, kind, destination_id, cutoff_listen_id) "
            "VALUES('op-clear-1', 'clear_pending', ?, ?)");
        NT_VERIFY(ins.has_value());
        ins->bind(1, target);
        ins->bind(2, nativePending);
        NT_VERIFY(ins->exec().has_value());
    }

    // Even a read-only reader sees the consistent post-clear view before
    // reconciliation completes, while leaving newer listens (id > cutoff) visible.
    {
        ListenHistoryStore ro(historyPath, ListenHistoryStore::Access::ReadOnly);
        NT_VERIFY(ro.isOpen());
        NT_VERIFY(ro.bindBridgedDeliveries(deliveryPath));
        NT_COMPARE(ro.pendingCount(target), 1);
        NT_COMPARE(ro.sentCount(target), 2);
        NT_COMPARE(ro.pendingCount(other), 2);
        const auto pending = ro.unsent(target, 10);
        NT_COMPARE(pending.size(), std::size_t(1));
        NT_COMPARE(pending.front().id, newerNative);

        const auto rows = ro.historyRows(10);
        std::unordered_map<std::int64_t, ListenHistoryStore::HistoryRow> byId;
        for (const auto &row : rows) byId[row.id] = row;
        NT_VERIFY(!byId.at(bridgedPending).owedTo(target));
        NT_VERIFY(byId.at(bridgedPending).owedTo(other));
        NT_VERIFY(byId.at(bridgedSent).sentTo(target));
        NT_VERIFY(!byId.at(nativePending).owedTo(target));
        NT_VERIFY(byId.at(nativePending).owedTo(other));
        NT_VERIFY(byId.at(nativeSent).sentTo(target));
        NT_VERIFY(byId.at(newerNative).owedTo(target));
        NT_VERIFY(!byId.at(newerNative).sentTo(target));
    }

    // Opening read-write automatically reconciles main and retires the pending op.
    {
        ListenHistoryStore rw(historyPath);
        NT_VERIFY(rw.isOpen());
        NT_VERIFY(rw.bindBridgedDeliveries(deliveryPath));
        NT_COMPARE(pendingOpCount(), 0);
        NT_COMPARE(rw.pendingCount(target), 1);
        NT_COMPARE(rw.sentCount(target), 2);
        NT_COMPARE(rw.pendingCount(other), 2);
    }

    // Now simulate an interruption right after Phase 1 of forget_destination
    // (adopted rows deleted + durable op recorded with cutoff = nativeSent,
    // before main deleted rows <= cutoff).
    {
        auto db = SqliteDb::open(deliveryPath, rawOpenOptions());
        NT_VERIFY(db.has_value());
        auto del = db->prepare("DELETE FROM scrobble_delivery WHERE destination_id = ?");
        NT_VERIFY(del.has_value());
        del->bind(1, target);
        NT_VERIFY(del->exec().has_value());

        auto ins = db->prepare(
            "INSERT INTO scrobble_bridge_pending_op(op_id, kind, destination_id, cutoff_listen_id) "
            "VALUES('op-forget-1', 'forget_destination', ?, ?)");
        NT_VERIFY(ins.has_value());
        ins->bind(1, target);
        ins->bind(2, nativeSent);
        NT_VERIFY(ins->exec().has_value());
    }

    {
        ListenHistoryStore ro(historyPath, ListenHistoryStore::Access::ReadOnly);
        NT_VERIFY(ro.isOpen());
        NT_VERIFY(ro.bindBridgedDeliveries(deliveryPath));
        NT_COMPARE(ro.pendingCount(target), 1); // newerNative > cutoff survives
        NT_COMPARE(ro.sentCount(target), 0);
        NT_COMPARE(ro.pendingCount(other), 2);
    }

    {
        ListenHistoryStore rw(historyPath);
        NT_VERIFY(rw.isOpen());
        NT_VERIFY(rw.bindBridgedDeliveries(deliveryPath));
        NT_COMPARE(pendingOpCount(), 0);
        NT_COMPARE(rw.pendingCount(target), 1);
        NT_COMPARE(rw.sentCount(target), 0);
        NT_COMPARE(rw.pendingCount(other), 2);
        NT_COMPARE(rw.totalCount(), 5);
    }
}

void TestListenHistory::bridgedMarkOwedRestoresClearedBridgedAndNativeAndPreservesSent()
{
    nt::TempDir dir("muzaiten-lh-");
    NT_VERIFY(dir.isValid());
    const std::string historyPath = dir.filePathString("history.sqlite");
    const std::string deliveryPath = dir.filePathString("scrobble-delivery.sqlite");
    const std::string target = ListenHistoryStore::LastFm;

    ListenHistoryStore store(historyPath);
    NT_VERIFY(store.isOpen());
    const std::int64_t bridgedPending = store.recordListen(makeTrack("Bridged Pending"), 1000, {target});
    const std::int64_t bridgedSent = store.recordListen(makeTrack("Bridged Sent"), 2000, {target});
    const std::int64_t nativePending = store.recordListen(makeTrack("Native Pending"), 3000, {target});
    const std::int64_t nativeSent = store.recordListen(makeTrack("Native Sent"), 4000, {target});
    NT_VERIFY(bridgedPending > 0 && bridgedSent > 0 && nativePending > 0 && nativeSent > 0);
    store.markSent(target, {nativeSent});

    {
        ScrobbleDeliveryStore delivery({makeStoreFile(deliveryPath), ScrobbleDeliveryStore::legacyGeneration});
        NT_VERIFY(delivery.isOpen());
        NT_VERIFY(delivery.seedLegacy(bridgedPending, 1000, makeTrack("Bridged Pending"), target, false));
        NT_VERIFY(delivery.seedLegacy(bridgedSent, 2000, makeTrack("Bridged Sent"), target, true));
    }

    NT_VERIFY(store.bindBridgedDeliveries(deliveryPath));
    NT_COMPARE(store.clearPending(target), 2);
    NT_COMPARE(store.pendingCount(target), 0);
    NT_COMPARE(store.sentCount(target), 2);

    // Re-queueing all four (plus a duplicate of bridgedPending) must restore
    // only bridgedPending and nativePending once each, preserving both sent rows.
    NT_COMPARE(store.markOwed(target, {bridgedPending, bridgedPending, bridgedSent, nativePending, nativeSent}), 2);
    NT_COMPARE(store.pendingCount(target), 2);
    NT_COMPARE(store.sentCount(target), 2);

    // Repeating markOwed is a no-op.
    NT_COMPARE(store.markOwed(target, {bridgedPending, bridgedSent, nativePending, nativeSent}), 0);

    ScrobbleDeliveryStore verify({makeStoreFile(deliveryPath), ScrobbleDeliveryStore::legacyGeneration});
    NT_VERIFY(verify.isOpen());
    NT_COMPARE(verify.count(target, false), 1);
    NT_COMPARE(verify.count(target, true), 1);

    const auto rows = store.historyRows(10);
    std::unordered_map<std::int64_t, ListenHistoryStore::HistoryRow> byId;
    for (const auto &row : rows) byId[row.id] = row;
    NT_VERIFY(byId.at(bridgedPending).owedTo(target) && !byId.at(bridgedPending).sentTo(target));
    NT_VERIFY(byId.at(bridgedSent).owedTo(target) && byId.at(bridgedSent).sentTo(target));
    NT_VERIFY(byId.at(nativePending).owedTo(target) && !byId.at(nativePending).sentTo(target));
    NT_VERIFY(byId.at(nativeSent).owedTo(target) && byId.at(nativeSent).sentTo(target));
}

void TestListenHistory::bridgedClearForgetAndReconcileSyncHistoryWalBeforeIntentRetirement()
{
    auto mainSyncLevel = [](const ListenHistoryStore &store) {
        return store.mainSynchronousLevel();
    };
    auto copyDbAndSidecars = [](const std::string &srcDb, const std::string &dstDb) {
        for (const std::string &suffix : {std::string(), std::string("-wal"), std::string("-shm")}) {
            const std::string src = srcDb + suffix;
            const std::string dst = dstDb + suffix;
            std::error_code ec;
            std::filesystem::remove(dst, ec);
            if (nt::fileExists(src) && !nt::copyFile(src, dst)) return false;
        }
        return true;
    };

    // 1. Direct clearPending and forgetDestination enable PRAGMA main.synchronous=FULL
    // and produce a durable live WAL snapshot before connection close.
    {
        nt::TempDir dir("muzaiten-lh-");
        NT_VERIFY(dir.isValid());
        const std::string historyPath = dir.filePathString("history.sqlite");
        const std::string deliveryPath = dir.filePathString("scrobble-delivery.sqlite");
        const std::string target = "4f32f046-df07-4be8-9d8b-6d7a8e6f1b2c";

        ListenHistoryStore store(historyPath);
        NT_VERIFY(store.isOpen());
        NT_COMPARE(mainSyncLevel(store), 1); // NORMAL before bridge binding
        const std::int64_t bridged = store.recordListen(makeTrack("Bridged"), 1000, {target});
        const std::int64_t native = store.recordListen(makeTrack("Native"), 2000, {target});
        NT_VERIFY(bridged > 0 && native > 0);
        {
            ScrobbleDeliveryStore delivery({makeStoreFile(deliveryPath), ScrobbleDeliveryStore::legacyGeneration});
            NT_VERIFY(delivery.isOpen());
            NT_VERIFY(delivery.seedLegacy(bridged, 1000, makeTrack("Bridged"), target, false));
        }
        NT_VERIFY(store.bindBridgedDeliveries(deliveryPath));
        NT_COMPARE(mainSyncLevel(store), 2); // FULL once bridged

        NT_COMPARE(store.clearPending(target), 2);
        NT_COMPARE(mainSyncLevel(store), 2);

        // Snapshot both DBs and WALs BEFORE closing `store`.
        nt::TempDir snapDir("muzaiten-lh-snap-");
        NT_VERIFY(snapDir.isValid());
        const std::string snapHistory = snapDir.filePathString("history.sqlite");
        const std::string snapDelivery = snapDir.filePathString("scrobble-delivery.sqlite");
        NT_VERIFY(copyDbAndSidecars(historyPath, snapHistory));
        NT_VERIFY(copyDbAndSidecars(deliveryPath, snapDelivery));
        {
            ListenHistoryStore ro(snapHistory, ListenHistoryStore::Access::ReadOnly);
            NT_VERIFY(ro.isOpen());
            NT_VERIFY(ro.bindBridgedDeliveries(snapDelivery));
            NT_COMPARE(ro.pendingCount(target), 0);
            NT_VERIFY(ro.unsent(target, 10).empty());
        }
    }

    // 2. Batched clearPending and forgetDestination enable FULL sync before beginBatch
    // and sync main before commitBatch retires the pending op intent.
    {
        nt::TempDir dir("muzaiten-lh-");
        NT_VERIFY(dir.isValid());
        const std::string historyPath = dir.filePathString("history.sqlite");
        const std::string deliveryPath = dir.filePathString("scrobble-delivery.sqlite");
        const std::string target = "4f32f046-df07-4be8-9d8b-6d7a8e6f1b2c";
        {
            ListenHistoryStore seed(historyPath);
            NT_VERIFY(seed.isOpen());
            const std::int64_t bridged = seed.recordListen(makeTrack("Bridged"), 1000, {target});
            const std::int64_t native = seed.recordListen(makeTrack("Native"), 2000, {target});
            NT_VERIFY(bridged > 0 && native > 0);
            ScrobbleDeliveryStore delivery({makeStoreFile(deliveryPath), ScrobbleDeliveryStore::legacyGeneration});
            NT_VERIFY(delivery.isOpen());
            NT_VERIFY(delivery.seedLegacy(bridged, 1000, makeTrack("Bridged"), target, false));
        }

        ListenHistoryStore writer(historyPath);
        NT_VERIFY(writer.isOpen());
        writer.setBridgedDeliveriesPath(deliveryPath);
        NT_COMPARE(mainSyncLevel(writer), 2);
        NT_VERIFY(writer.beginBatch());
        NT_COMPARE(mainSyncLevel(writer), 2);
        NT_COMPARE(writer.forgetDestination(target), 3);
        NT_VERIFY(writer.commitBatch());
        NT_COMPARE(mainSyncLevel(writer), 2);

        nt::TempDir snapDir("muzaiten-lh-snap-");
        NT_VERIFY(snapDir.isValid());
        const std::string snapHistory = snapDir.filePathString("history.sqlite");
        const std::string snapDelivery = snapDir.filePathString("scrobble-delivery.sqlite");
        NT_VERIFY(copyDbAndSidecars(historyPath, snapHistory));
        NT_VERIFY(copyDbAndSidecars(deliveryPath, snapDelivery));
        {
            ListenHistoryStore ro(snapHistory, ListenHistoryStore::Access::ReadOnly);
            NT_VERIFY(ro.isOpen());
            NT_VERIFY(ro.bindBridgedDeliveries(snapDelivery));
            NT_COMPARE(ro.pendingCount(target), 0);
            NT_COMPARE(ro.sentCount(target), 0);
        }
    }

    // 3. Reconciliation on reopen uses PRAGMA main.synchronous=FULL before retiring the intent.
    {
        nt::TempDir dir("muzaiten-lh-");
        NT_VERIFY(dir.isValid());
        const std::string historyPath = dir.filePathString("history.sqlite");
        const std::string deliveryPath = dir.filePathString("scrobble-delivery.sqlite");
        const std::string target = "4f32f046-df07-4be8-9d8b-6d7a8e6f1b2c";
        std::int64_t native = 0;
        {
            ListenHistoryStore seed(historyPath);
            NT_VERIFY(seed.isOpen());
            native = seed.recordListen(makeTrack("Native"), 1000, {target});
            NT_VERIFY(native > 0);
            ScrobbleDeliveryStore delivery({makeStoreFile(deliveryPath), ScrobbleDeliveryStore::legacyGeneration});
            NT_VERIFY(delivery.isOpen());
        }
        {
            auto db = SqliteDb::open(deliveryPath, rawOpenOptions());
            NT_VERIFY(db.has_value());
            auto q = db->prepare(
                "INSERT INTO scrobble_bridge_pending_op(op_id, kind, destination_id, cutoff_listen_id) "
                "VALUES('op-sync-1', 'clear_pending', ?, ?)");
            NT_VERIFY(q.has_value());
            q->bind(1, target);
            q->bind(2, native);
            NT_VERIFY(q->exec().has_value());
        }

        ListenHistoryStore reopened(historyPath);
        NT_VERIFY(reopened.isOpen());
        NT_VERIFY(reopened.bindBridgedDeliveries(deliveryPath));
        NT_COMPARE(mainSyncLevel(reopened), 2);
        NT_COMPARE(reopened.pendingCount(target), 0);
    }
}

void TestListenHistory::bridgedMixedMarkOwedRecoversCompleteSelectionAfterInterruption()
{
    nt::TempDir dir("muzaiten-lh-");
    NT_VERIFY(dir.isValid());
    const std::string historyPath = dir.filePathString("history.sqlite");
    const std::string deliveryPath = dir.filePathString("scrobble-delivery.sqlite");
    const std::string target = ListenHistoryStore::LastFm;

    std::int64_t bridged = 0;
    std::int64_t native = 0;
    {
        ListenHistoryStore seed(historyPath);
        NT_VERIFY(seed.isOpen());
        bridged = seed.recordListen(makeTrack("Bridged"), 1000, {target});
        native = seed.recordListen(makeTrack("Native"), 2000, {target});
        NT_VERIFY(bridged > 0 && native > 0);
        ScrobbleDeliveryStore delivery({makeStoreFile(deliveryPath), ScrobbleDeliveryStore::legacyGeneration});
        NT_VERIFY(delivery.isOpen());
        NT_VERIFY(delivery.seedLegacy(bridged, 1000, makeTrack("Bridged"), target, false));
        NT_VERIFY(seed.bindBridgedDeliveries(deliveryPath));
        NT_COMPARE(seed.clearPending(target), 2);
        NT_COMPARE(seed.pendingCount(target), 0);
    }

    auto pendingOpCount = [&](const std::string &table) {
        return countSqlOn(deliveryPath, std::string("SELECT COUNT(*) FROM ") + table);
    };

    // Simulate interruption / EIO on history.sqlite-wal after Phase 1 committed
    // adopted.scrobble_delivery + durable mark_owed intent: rolling back the
    // history batch leaves main without native's delivery row while the intent
    // remains durable in scrobble-delivery.sqlite.
    {
        ListenHistoryStore writer(historyPath);
        NT_VERIFY(writer.isOpen());
        writer.setBridgedDeliveriesPath(deliveryPath);
        NT_VERIFY(writer.beginBatch());
        NT_COMPARE(writer.markOwed(target, {bridged, native}), 2);
        writer.rollbackBatch();
    }
    NT_COMPARE(pendingOpCount(std::string("scrobble_bridge_pending_op")), 1);
    NT_COMPARE(pendingOpCount(std::string("scrobble_bridge_pending_listen")), 2);

    // Read-only reopen sees the complete selected set (both bridged and native).
    {
        ListenHistoryStore ro(historyPath, ListenHistoryStore::Access::ReadOnly);
        NT_VERIFY(ro.isOpen());
        NT_VERIFY(ro.bindBridgedDeliveries(deliveryPath));
        NT_COMPARE(ro.pendingCount(target), 2);
        const auto nativeUnsent = ro.unsent(target, 10);
        NT_COMPARE(nativeUnsent.size(), std::size_t(1));
        NT_COMPARE(nativeUnsent.front().id, native);

        const auto rows = ro.historyRows(10);
        std::unordered_map<std::int64_t, ListenHistoryStore::HistoryRow> byId;
        for (const auto &row : rows) byId[row.id] = row;
        NT_VERIFY(byId.at(bridged).owedTo(target) && !byId.at(bridged).sentTo(target));
        NT_VERIFY(byId.at(native).owedTo(target) && !byId.at(native).sentTo(target));
    }

    // Read-write reopen reconciles main, retires the mark_owed intent, and
    // preserves both listens as pending.
    {
        ListenHistoryStore rw(historyPath);
        NT_VERIFY(rw.isOpen());
        NT_VERIFY(rw.bindBridgedDeliveries(deliveryPath));
        NT_COMPARE(pendingOpCount(std::string("scrobble_bridge_pending_op")), 0);
        NT_COMPARE(pendingOpCount(std::string("scrobble_bridge_pending_listen")), 0);
        NT_COMPARE(rw.pendingCount(target), 2);
        const auto nativeUnsent = rw.unsent(target, 10);
        NT_COMPARE(nativeUnsent.size(), std::size_t(1));
        NT_COMPARE(nativeUnsent.front().id, native);
    }
}

void TestListenHistory::bridgedSurvivingClearIntentBlocksLaterMarkOwedUntilRetired()
{
    nt::TempDir dir("muzaiten-lh-");
    NT_VERIFY(dir.isValid());
    const std::string historyPath = dir.filePathString("history.sqlite");
    const std::string deliveryPath = dir.filePathString("scrobble-delivery.sqlite");
    const std::string target = ListenHistoryStore::LastFm;

    std::int64_t bridged = 0;
    std::int64_t native = 0;
    {
        ListenHistoryStore seed(historyPath);
        NT_VERIFY(seed.isOpen());
        bridged = seed.recordListen(makeTrack("Bridged"), 1000, {target});
        native = seed.recordListen(makeTrack("Native"), 2000, {target});
        NT_VERIFY(bridged > 0 && native > 0);
        ScrobbleDeliveryStore delivery({makeStoreFile(deliveryPath), ScrobbleDeliveryStore::legacyGeneration});
        NT_VERIFY(delivery.isOpen());
        NT_VERIFY(delivery.seedLegacy(bridged, 1000, makeTrack("Bridged"), target, false));
    }

    auto execDelivery = [&](const std::string &sql) {
        return execSqlOn(deliveryPath, sql);
    };

    // Block deletion of scrobble_bridge_pending_op so clearPending leaves its
    // clear_pending intent unretired.
    NT_VERIFY(execDelivery(std::string(
        "CREATE TRIGGER reject_pending_op_delete BEFORE DELETE ON scrobble_bridge_pending_op "
        "BEGIN SELECT RAISE(ABORT, 'retire blocked'); END")));

    {
        ListenHistoryStore store(historyPath);
        NT_VERIFY(store.isOpen());
        NT_VERIFY(store.bindBridgedDeliveries(deliveryPath));
        NT_COMPARE(store.clearPending(target), 2);
        NT_COMPARE(store.pendingCount(target), 0);

        // Subsequent markOwed must fail while the earlier clear intent cannot retire.
        NT_COMPARE(store.markOwed(target, {bridged, native}), -1);
    }

    // Batched writer markOwed must also fail while the stale clear intent cannot retire.
    {
        ListenHistoryStore writer(historyPath);
        NT_VERIFY(writer.isOpen());
        writer.setBridgedDeliveriesPath(deliveryPath);
        NT_VERIFY(writer.beginBatch());
        NT_COMPARE(writer.markOwed(target, {bridged, native}), -1);
        writer.rollbackBatch();
    }

    // Reopening read-write cannot report bound while retirement is blocked.
    {
        ListenHistoryStore blocked(historyPath);
        NT_VERIFY(blocked.isOpen());
        NT_VERIFY(!blocked.bindBridgedDeliveries(deliveryPath));
    }

    // Lift the trigger: recovery retires the stale clear intent cleanly and
    // subsequent markOwed survives all future read-write and read-only binds.
    NT_VERIFY(execDelivery(std::string("DROP TRIGGER reject_pending_op_delete")));

    {
        ListenHistoryStore writer(historyPath);
        NT_VERIFY(writer.isOpen());
        writer.setBridgedDeliveriesPath(deliveryPath);
        NT_VERIFY(writer.beginBatch());
        NT_COMPARE(writer.markOwed(target, {bridged, native}), 2);
        NT_VERIFY(writer.commitBatch());
    }

    {
        ListenHistoryStore rw(historyPath);
        NT_VERIFY(rw.isOpen());
        NT_VERIFY(rw.bindBridgedDeliveries(deliveryPath));
        NT_COMPARE(rw.pendingCount(target), 2);
        const auto nativeUnsent = rw.unsent(target, 10);
        NT_COMPARE(nativeUnsent.size(), std::size_t(1));
        NT_COMPARE(nativeUnsent.front().id, native);
    }
    {
        ListenHistoryStore ro(historyPath, ListenHistoryStore::Access::ReadOnly);
        NT_VERIFY(ro.isOpen());
        NT_VERIFY(ro.bindBridgedDeliveries(deliveryPath));
        NT_COMPARE(ro.pendingCount(target), 2);
        const auto nativeUnsent = ro.unsent(target, 10);
        NT_COMPARE(nativeUnsent.size(), std::size_t(1));
        NT_COMPARE(nativeUnsent.front().id, native);
    }
}

void TestListenHistory::bridgedMultiDestinationClearPendingRollsBackAllOnSecondDestinationFailure()
{
    nt::TempDir dir("muzaiten-lh-");
    NT_VERIFY(dir.isValid());
    const std::string historyPath = dir.filePathString("history.sqlite");
    const std::string deliveryPath = dir.filePathString("scrobble-delivery.sqlite");
    const std::string lastFm = ListenHistoryStore::LastFm;
    const std::string lb = ListenHistoryStore::ListenBrainz;

    {
        ListenHistoryStore seed(historyPath);
        NT_VERIFY(seed.isOpen());
        const std::int64_t l1 = seed.recordListen(makeTrack("One"), 1000, {lastFm, lb});
        const std::int64_t l2 = seed.recordListen(makeTrack("Two"), 2000, {lastFm, lb});
        NT_VERIFY(l1 > 0 && l2 > 0);
        seed.markSent(lb, {l1});
        ScrobbleDeliveryStore delivery({makeStoreFile(deliveryPath), ScrobbleDeliveryStore::legacyGeneration});
        NT_VERIFY(delivery.isOpen());
        NT_VERIFY(delivery.seedLegacy(l1, 1000, makeTrack("One"), lastFm, false));
        NT_VERIFY(delivery.seedLegacy(l1, 1000, makeTrack("One"), lb, true));
        NT_VERIFY(delivery.seedLegacy(l2, 2000, makeTrack("Two"), lb, false));
    }

    auto execDelivery = [&](const std::string &sql) {
        return execSqlOn(deliveryPath, sql);
    };

    NT_VERIFY(execDelivery(std::string(
        "CREATE TRIGGER reject_lb_update BEFORE UPDATE ON scrobble_delivery "
        "WHEN OLD.destination_id = 'listenbrainz' "
        "BEGIN SELECT RAISE(ABORT, 'second destination rejected'); END")));

    ListenHistoryStore store(historyPath);
    NT_VERIFY(store.isOpen());
    NT_VERIFY(store.bindBridgedDeliveries(deliveryPath));
    NT_COMPARE(store.pendingCount(lastFm), 2);
    NT_COMPARE(store.pendingCount(lb), 1);
    NT_COMPARE(store.sentCount(lb), 1);

    // Clearing both destinations together must fail atomically with zero
    // pending listens cleared for either Last.fm or ListenBrainz.
    NT_COMPARE(store.clearPending(std::vector<std::string>{lastFm, lb}), -1);
    NT_COMPARE(store.pendingCount(lastFm), 2);
    NT_COMPARE(store.pendingCount(lb), 1);
    NT_COMPARE(store.sentCount(lb), 1);

    NT_VERIFY(execDelivery(std::string("DROP TRIGGER reject_lb_update")));
    NT_COMPARE(store.clearPending(std::vector<std::string>{lastFm, lb}), 3);
    NT_COMPARE(store.pendingCount(lastFm), 0);
    NT_COMPARE(store.pendingCount(lb), 0);
    NT_COMPARE(store.sentCount(lb), 1);
}

void TestListenHistory::scrobbleQueueRetriesAfterTemporaryReconciliationFailure()
{
    nt::TempDir dir("muzaiten-lh-");
    NT_VERIFY(dir.isValid());
    const std::string historyPath = dir.filePathString("history.sqlite");
    const std::string deliveryPath = dir.filePathString("scrobble-delivery.sqlite");
    const std::string target = ListenHistoryStore::ListenBrainz;

    std::int64_t second = 0;
    {
        ListenHistoryStore seed(historyPath);
        NT_VERIFY(seed.isOpen());
        NT_VERIFY(seed.recordListen(makeTrack("One"), 1000, {target}) > 0);
        second = seed.recordListen(makeTrack("Two"), 2000, {target});
        NT_VERIFY(second > 0);
        ScrobbleDeliveryStore delivery({makeStoreFile(deliveryPath), ScrobbleDeliveryStore::legacyGeneration});
        NT_VERIFY(delivery.isOpen());
    }
    {
        auto db = SqliteDb::open(deliveryPath, rawOpenOptions());
        NT_VERIFY(db.has_value());
        auto q = db->prepare(
            "INSERT INTO scrobble_bridge_pending_op(op_id, kind, destination_id, cutoff_listen_id) "
            "VALUES('op-queue-1', 'clear_pending', ?, ?)");
        NT_VERIFY(q.has_value());
        q->bind(1, target);
        q->bind(2, second);
        NT_VERIFY(q->exec().has_value());
    }
    auto execHistory = [&](const std::string &sql) {
        return execSqlOn(historyPath, sql);
    };

    NT_VERIFY(execHistory(std::string(
        "CREATE TRIGGER reject_queue_replay_delete BEFORE DELETE ON listen_deliveries "
        "BEGIN SELECT RAISE(ABORT, 'temporary replay refusal'); END")));

    const StoreFile legacyFile = makeStoreFile(historyPath);
    const ScrobbleDeliveryPath deliverySpec{makeStoreFile(deliveryPath), {}, /*legacyBridge=*/true};
    ScrobbleQueue queue;
    queue.select(legacyFile, deliverySpec);
    NT_VERIFY(!queue.isOpen());

    // Lift the fault and record a third listen; reselecting the exact same
    // paths on the existing ScrobbleQueue must retry, reconcile, and reopen.
    NT_VERIFY(execHistory(std::string("DROP TRIGGER reject_queue_replay_delete")));
    std::int64_t third = 0;
    {
        ListenHistoryStore extra(historyPath);
        NT_VERIFY(extra.isOpen());
        third = extra.recordListen(makeTrack("Three"), 3000, {target});
        NT_VERIFY(third > 0);
    }

    queue.select(legacyFile, deliverySpec);
    NT_VERIFY(queue.isOpen());
    NT_COMPARE(queue.pendingCount(target), 1);
    const auto deliverable = queue.unsent(target, 10);
    NT_COMPARE(deliverable.size(), std::size_t(1));
    NT_COMPARE(deliverable.front().id, std::to_string(third));
}

void TestListenHistory::bridgedConcurrentReconcileAndMarkOwedDoNotEraseRequeue()
{
    nt::TempDir dir("muzaiten-lh-");
    NT_VERIFY(dir.isValid());
    const std::string historyPath = dir.filePathString("history.sqlite");
    const std::string deliveryPath = dir.filePathString("scrobble-delivery.sqlite");
    const std::string target = ListenHistoryStore::LastFm;

    std::int64_t bridged = 0;
    std::int64_t native = 0;
    ListenHistoryStore writer(historyPath);
    NT_VERIFY(writer.isOpen());
    bridged = writer.recordListen(makeTrack("Bridged"), 1001, {target});
    native = writer.recordListen(makeTrack("Native"), 1002, {target});
    NT_VERIFY(bridged > 0 && native > 0);
    {
        ScrobbleDeliveryStore delivery({makeStoreFile(deliveryPath), ScrobbleDeliveryStore::legacyGeneration});
        NT_VERIFY(delivery.isOpen());
        NT_VERIFY(delivery.seedLegacy(bridged, 1001, makeTrack("Bridged"), target, false));
    }
    writer.setBridgedDeliveriesPath(deliveryPath);

    auto execSql = [](const std::string &dbPath, const std::string &sql) {
        return execSqlOn(dbPath, sql);
    };

    // Leave an unretired clear_pending intent in delivery.sqlite while history
    // still has the native row so the concurrent queue reconciler must execute
    // a write on history.sqlite.
    NT_VERIFY(execSql(deliveryPath, std::string(
        "CREATE TRIGGER hold_retire BEFORE DELETE ON scrobble_bridge_pending_op "
        "BEGIN SELECT RAISE(ABORT, 'hold'); END")));
    NT_COMPARE(writer.clearPending(target), 2);
    NT_VERIFY(execSql(deliveryPath, std::string("DROP TRIGGER hold_retire")));
    NT_VERIFY(execSql(historyPath, "INSERT OR IGNORE INTO listen_deliveries(listen_id, destination_id, sent) VALUES(" + std::to_string(native) + ", '" + target + "', 0)"));

    // Open both worker connections on their own threads before locking
    // delivery.sqlite so the uploader blocks mid-reconcile (after acquiring
    // main's write lock in strict main -> adopted order and waiting on
    // delivery.sqlite) while the concurrent writer attempts a batched requeue.
    std::barrier opened(3);
    std::barrier deliveryLocked(2);
    std::barrier startWriter(2);

    std::atomic<bool> uploaderDone{false};
    bool uploaderBound = false;
    std::jthread uploader([&] {
        ListenHistoryStore queueHistory(historyPath);
        opened.arrive_and_wait();
        deliveryLocked.arrive_and_wait();
        if (queueHistory.isOpen()) {
            uploaderBound = queueHistory.bindBridgedDeliveries(deliveryPath);
        }
        uploaderDone.store(true);
    });

    std::atomic<bool> writerDone{false};
    int writerCount = -1;
    bool writerCommitted = false;
    std::jthread requeuer([&] {
        ListenHistoryStore concurrentWriter(historyPath);
        concurrentWriter.setBridgedDeliveriesPath(deliveryPath);
        opened.arrive_and_wait();
        startWriter.arrive_and_wait();
        if (concurrentWriter.isOpen() && concurrentWriter.beginBatch()) {
            writerCount = concurrentWriter.markOwed(target, {bridged, native});
            writerCommitted = writerCount == 2 && concurrentWriter.commitBatch();
        }
        writerDone.store(true);
    });

    opened.arrive_and_wait();

    auto delLock = SqliteDb::open(deliveryPath, rawOpenOptions());
    NT_VERIFY(delLock.has_value());
    const auto closeDelLock = nt::makeScopeGuard([&] {
        if (delLock && delLock->isOpen()) {
            (void)delLock->exec("ROLLBACK");
            delLock->close();
        }
    });
    NT_VERIFY(delLock->exec("BEGIN IMMEDIATE").has_value());
    deliveryLocked.arrive_and_wait();

    // Wait until the uploader thread holds history.sqlite's write lock (proving
    // main -> adopted lock order) while waiting on delivery.sqlite.
    const auto historyWriteLocked = [&] {
        return isWriteLocked(historyPath);
    };
    NT_TRY_VERIFY_WITH_TIMEOUT(historyWriteLocked(), 5000);
    NT_VERIFY(!uploaderDone.load());

    // Release the concurrent History writer requeue while the uploader holds
    // main mid-reconcile. Global main -> adopted ordering holds the writer
    // cleanly behind the uploader's replay and retirement.
    startWriter.arrive_and_wait();
    NT_WAIT(100);
    NT_VERIFY(!writerDone.load());

    // Release delivery.sqlite so the uploader finishes replay + retirement and
    // the writer then commits the requeue cleanly without losing native.
    NT_VERIFY(delLock->exec("ROLLBACK").has_value());
    delLock->close();

    uploader.join();
    requeuer.join();

    NT_VERIFY(uploaderBound);
    NT_COMPARE(writerCount, 2);
    NT_VERIFY(writerCommitted);

    ListenHistoryStore ro(historyPath, ListenHistoryStore::Access::ReadOnly);
    NT_VERIFY(ro.isOpen());
    NT_VERIFY(ro.bindBridgedDeliveries(deliveryPath));
    NT_COMPARE(ro.pendingCount(target), 2);
    const auto nativeUnsent = ro.unsent(target, 10);
    NT_COMPARE(nativeUnsent.size(), std::size_t(1));
    NT_COMPARE(nativeUnsent.front().id, native);

    ScrobbleQueue reopened;
    reopened.select(makeStoreFile(historyPath), {makeStoreFile(deliveryPath), {}, true});
    NT_VERIFY(reopened.isOpen());
    NT_COMPARE(reopened.pendingCount(target), 2);
    NT_COMPARE(reopened.unsent(target, 10).size(), std::size_t(2));
}

void TestListenHistory::bridgedMarkSentMaterializesPendingMarkOwedAndVerifiesAffectedIds()
{
    nt::TempDir dir("muzaiten-lh-");
    NT_VERIFY(dir.isValid());
    const std::string historyPath = dir.filePathString("history.sqlite");
    const std::string deliveryPath = dir.filePathString("scrobble-delivery.sqlite");
    const std::string target = ListenHistoryStore::LastFm;

    ListenHistoryStore writer(historyPath);
    NT_VERIFY(writer.isOpen());
    const std::int64_t bridged = writer.recordListen(makeTrack("Bridged"), 1001, {target});
    const std::int64_t native = writer.recordListen(makeTrack("Native"), 1002, {target});
    NT_VERIFY(bridged > 0 && native > 0);
    {
        ScrobbleDeliveryStore delivery({makeStoreFile(deliveryPath), ScrobbleDeliveryStore::legacyGeneration});
        NT_VERIFY(delivery.isOpen());
        NT_VERIFY(delivery.seedLegacy(bridged, 1001, makeTrack("Bridged"), target, false));
    }
    writer.setBridgedDeliveriesPath(deliveryPath);
    NT_COMPARE(writer.clearPending(target), 2);

    // Acknowledging an unmaterialized / absent native row must fail instead of
    // returning silent success.
    NT_VERIFY(!writer.markSent(target, {native}));

    // Open the uploader queue BEFORE the rolled-back mixed markOwed creates a
    // durable mark_owed intent in delivery.sqlite without a materialized main row.
    ScrobbleQueue queue;
    queue.select(makeStoreFile(historyPath), {makeStoreFile(deliveryPath), {}, true});
    NT_VERIFY(queue.isOpen());
    NT_COMPARE(queue.unsent(target, 10).size(), std::size_t(0));

    NT_VERIFY(writer.beginBatch());
    NT_COMPARE(writer.markOwed(target, {bridged, native}), 2);
    writer.rollbackBatch();

    const auto projected = queue.unsent(target, 10);
    NT_COMPARE(projected.size(), std::size_t(2));

    // While pending-op retirement is blocked, acknowledging the projected native
    // listen must fail rather than reporting false success.
    auto execDelivery = [&](const std::string &sql) {
        return execSqlOn(deliveryPath, sql);
    };
    NT_VERIFY(execDelivery(std::string(
        "CREATE TRIGGER block_mark_owed_retire BEFORE DELETE ON scrobble_bridge_pending_op "
        "BEGIN SELECT RAISE(ABORT, 'retire blocked'); END")));
    NT_VERIFY(!queue.markSent(target, {"legacy:" + std::to_string(bridged), std::to_string(native)}));
    NT_VERIFY(execDelivery(std::string("DROP TRIGGER block_mark_owed_retire")));

    // Retrying markSent after recovery must materialize native into history,
    // retire the mark_owed intent, and mark both bridged and native sent.
    NT_VERIFY(queue.markSent(target, {"legacy:" + std::to_string(bridged), std::to_string(native)}));
    NT_COMPARE(queue.pendingCount(target), 0);
    NT_VERIFY(queue.unsent(target, 10).empty());

    ListenHistoryStore reopened(historyPath);
    NT_VERIFY(reopened.isOpen());
    NT_VERIFY(reopened.bindBridgedDeliveries(deliveryPath));
    NT_COMPARE(reopened.pendingCount(target), 0);
    NT_COMPARE(reopened.sentCount(target), 2);
}

void TestListenHistory::bridgedBatchedMutationsDoNotDeadlockWithConcurrentReconciler()
{
    enum class Mode { Clear, MarkOwed, Forget };
    for (const Mode mode : {Mode::Clear, Mode::MarkOwed, Mode::Forget}) {
        nt::TempDir dir("muzaiten-lh-");
        NT_VERIFY(dir.isValid());
        const std::string historyPath = dir.filePathString("history.sqlite");
        const std::string deliveryPath = dir.filePathString("scrobble-delivery.sqlite");
        const std::string dst = ListenHistoryStore::LastFm;

        ListenHistoryStore writer(historyPath);
        NT_VERIFY(writer.isOpen());
        const std::int64_t bridged = writer.recordListen(makeTrack("Bridged"), 1001, {dst});
        const std::int64_t native = writer.recordListen(makeTrack("Native"), 1002, {dst});
        NT_VERIFY(bridged > 0 && native > 0);
        {
            ScrobbleDeliveryStore ledger({makeStoreFile(deliveryPath), ScrobbleDeliveryStore::legacyGeneration});
            NT_VERIFY(ledger.isOpen());
            NT_VERIFY(ledger.seedLegacy(bridged, 1001, makeTrack("Bridged"), dst, false));
        }
        writer.setBridgedDeliveriesPath(deliveryPath);
        if (mode == Mode::MarkOwed) {
            NT_COMPARE(writer.clearPending(dst), 2);
        }

        // Keep an already-open second connection that enters bindBridgedDeliveries()
        // immediately after Phase 1 commits its adopted pending intent while the
        // outer History batch still holds main's write lock.
        std::barrier ready(2);
        std::barrier startReconcile(2);
        std::atomic<bool> reconcilerEntered{false};
        std::atomic<bool> reconcilerDone{false};
        bool reconcilerOk = false;
        std::string reconcilerError;
        std::jthread other([&] {
            ListenHistoryStore uploader(historyPath);
            const bool initialOk = uploader.isOpen() && uploader.bindBridgedDeliveries(deliveryPath);
            ready.arrive_and_wait();
            if (!initialOk) {
                reconcilerError = uploader.lastError();
                reconcilerDone.store(true);
                return;
            }
            startReconcile.arrive_and_wait();
            reconcilerEntered.store(true);
            reconcilerOk = uploader.bindBridgedDeliveries(deliveryPath);
            reconcilerError = uploader.lastError();
            reconcilerDone.store(true);
        });

        ready.arrive_and_wait();

        const auto deliveryWriteLocked = [&] {
            return isWriteLocked(deliveryPath);
        };

        muzaiten::native::ElapsedTimer elapsed;
        elapsed.start();
        NT_VERIFY(writer.beginBatch());
        const int count = mode == Mode::MarkOwed
            ? writer.markOwed(dst, {bridged, native})
            : mode == Mode::Forget ? writer.forgetDestination(dst)
                                   : writer.clearPending(dst);
        NT_COMPARE(count, mode == Mode::Forget ? 3 : 2);

        // Release the second connection right after Phase 1 committed its
        // durable intent on delivery.sqlite and while writer still holds main.
        // Because the reconciler acquires main before adopted, it must wait on
        // main without grabbing delivery.sqlite out of order.
        startReconcile.arrive_and_wait();
        NT_TRY_VERIFY_WITH_TIMEOUT(reconcilerEntered.load(), 2000);
        NT_WAIT(120);
        NT_VERIFY(!reconcilerDone.load());
        NT_VERIFY(!deliveryWriteLocked());

        NT_VERIFY2(writer.commitBatch(), writer.lastError().c_str());
        other.join();

        NT_VERIFY2(reconcilerOk, reconcilerError.c_str());
        NT_VERIFY2(elapsed.elapsedMs() < 3000, "Lock-order inversion caused a busy timeout");

        ListenHistoryStore ro(historyPath, ListenHistoryStore::Access::ReadOnly);
        NT_VERIFY(ro.isOpen());
        NT_VERIFY(ro.bindBridgedDeliveries(deliveryPath));
        NT_COMPARE(ro.pendingCount(dst), mode == Mode::MarkOwed ? 2 : 0);
        NT_COMPARE(ro.sentCount(dst), 0);

        const int pendingOps = countSqlOn(deliveryPath, std::string("SELECT COUNT(*) FROM scrobble_bridge_pending_op"));
        NT_COMPARE(pendingOps, 0);
    }
}

void TestListenHistory::scrobbleQueueAndStoresEnforceDeliverySettlementContract()
{
    nt::TempDir dir("muzaiten-lh-");
    NT_VERIFY(dir.isValid());
    const std::string historyPath = dir.filePathString("history.sqlite");
    const std::string deliveryPath = dir.filePathString("scrobble-delivery.sqlite");
    const std::string dst = ListenHistoryStore::ListenBrainz;
    const Track bridgedTrack = makeTrack("BridgedContract");
    const Track nativeTrack = makeTrack("NativeContract");

    auto execSql = [](const std::string &dbPath, const std::string &sql) {
        return execSqlOn(dbPath, sql);
    };

    ListenHistoryStore writer(historyPath);
    NT_VERIFY(writer.isOpen());
    const std::int64_t bridgedId = writer.recordListen(bridgedTrack, 1001, {dst});
    const std::int64_t nativeId = writer.recordListen(nativeTrack, 1002, {dst});
    const std::int64_t clearedNativeId = writer.recordListen(makeTrack("ClearedNative"), 1003, {dst});
    NT_VERIFY(bridgedId > 0 && nativeId > 0 && clearedNativeId > 0);
    {
        ScrobbleDeliveryStore ledger({makeStoreFile(deliveryPath), ScrobbleDeliveryStore::legacyGeneration});
        NT_VERIFY(ledger.isOpen());
        NT_VERIFY(ledger.seedLegacy(bridgedId, 1001, bridgedTrack, dst, false));
    }

    ScrobbleQueue queue;
    queue.select(makeStoreFile(historyPath), {makeStoreFile(deliveryPath), {}, true});
    NT_VERIFY(queue.isOpen());

    // Direct markSent rejects nonexistent bridged and native IDs.
    NT_VERIFY(!queue.markSent(dst, {"legacy:999999"}));
    NT_VERIFY(!queue.markSent(dst, {"999999"}));

    // A BEFORE UPDATE OF sent RAISE(IGNORE) trigger on scrobble_delivery leaves
    // the obligation unsent; both markSent and settleDelivered must report failure.
    NT_VERIFY(execSql(deliveryPath, std::string(
        "CREATE TRIGGER ignore_delivery_sent BEFORE UPDATE OF sent ON scrobble_delivery "
        "BEGIN SELECT RAISE(IGNORE); END")));
    NT_VERIFY(!queue.markSent(dst, {"legacy:" + std::to_string(bridgedId)}));
    int settledCount = -1;
    NT_COMPARE(queue.settleDelivered(dst, {"legacy:" + std::to_string(bridgedId)}, &settledCount),
             DeliverySettlement::Failed);
    NT_COMPARE(settledCount, 0);
    NT_VERIFY(execSql(deliveryPath, std::string("DROP TRIGGER ignore_delivery_sent")));

    // After removing the trigger, settlement marks the bridged row sent, and a
    // repeat settlement reports ClearedOrAlreadySent while markSent stays true.
    NT_COMPARE(queue.settleDelivered(dst, {"legacy:" + std::to_string(bridgedId)}, &settledCount),
             DeliverySettlement::Settled);
    NT_COMPARE(settledCount, 1);
    NT_COMPARE(queue.settleDelivered(dst, {"legacy:" + std::to_string(bridgedId)}, &settledCount),
             DeliverySettlement::ClearedOrAlreadySent);
    NT_COMPARE(settledCount, 0);
    NT_VERIFY(queue.markSent(dst, {"legacy:" + std::to_string(bridgedId)}));

    // A BEFORE UPDATE OF sent RAISE(IGNORE) trigger on listen_deliveries also
    // fails both markSent and settleDelivered on the native store.
    NT_VERIFY(execSql(historyPath, std::string(
        "CREATE TRIGGER ignore_history_sent BEFORE UPDATE OF sent ON listen_deliveries "
        "BEGIN SELECT RAISE(IGNORE); END")));
    NT_VERIFY(!writer.markSent(dst, {nativeId}));
    NT_COMPARE(writer.settleDelivered(dst, {nativeId}, &settledCount), DeliverySettlement::Failed);
    NT_COMPARE(settledCount, 0);
    NT_VERIFY(execSql(historyPath, std::string("DROP TRIGGER ignore_history_sent")));

    // Settle nativeId cleanly, then bind the bridged ledger and clear
    // clearedNativeId; verify settleDelivered distinguishes intentional
    // cancellation from failure on both native and bridged stores.
    NT_VERIFY(writer.bindBridgedDeliveries(deliveryPath));
    NT_COMPARE(writer.settleDelivered(dst, {nativeId}, &settledCount), DeliverySettlement::Settled);
    NT_COMPARE(settledCount, 1);
    NT_COMPARE(writer.clearPending(dst), 1);
    NT_VERIFY(!writer.markSent(dst, {clearedNativeId}));
    NT_COMPARE(writer.settleDelivered(dst, {clearedNativeId}, &settledCount), DeliverySettlement::ClearedOrAlreadySent);
    NT_COMPARE(settledCount, 0);

    // Clear a bridged legacy obligation (ready=0, sent=0) and verify the
    // delivery store rejects strict markSent while settleDelivered reports
    // ClearedOrAlreadySent instead of Failed.
    const std::int64_t clearedBridgedId = writer.recordListen(makeTrack("ClearedBridged"), 1004, {dst});
    NT_VERIFY(clearedBridgedId > 0);
    {
        ScrobbleDeliveryStore ledger({makeStoreFile(deliveryPath), ScrobbleDeliveryStore::legacyGeneration});
        NT_VERIFY(ledger.isOpen());
        NT_VERIFY(ledger.seedLegacy(clearedBridgedId, 1004, makeTrack("ClearedBridged"), dst, false));
    }
    NT_COMPARE(writer.clearPending(dst), 1);
    const std::string clearedBridgedKey = "legacy:" + std::to_string(clearedBridgedId);
    NT_VERIFY(!queue.markSent(dst, {clearedBridgedKey}));
    NT_COMPARE(queue.settleDelivered(dst, {clearedBridgedKey}, &settledCount), DeliverySettlement::ClearedOrAlreadySent);
    NT_COMPARE(settledCount, 0);
}

void TestListenHistory::bridgedRaiseIgnoreTriggersRejectDirectBatchedAndReplayedMutations()
{
    auto execSql = [](const std::string &dbPath, const std::string &sql) {
        return execSqlOn(dbPath, sql);
    };
    auto countSql = [](const std::string &dbPath, const std::string &sql) {
        return countSqlOn(dbPath, sql);
    };

    // (a) Direct and batched forgetDestination, clearPending, and mixed markOwed
    // must reject RAISE(IGNORE) triggers on main.listen_deliveries without
    // publishing Phase 1 or retiring any intent.
    for (const bool batched : {false, true}) {
        nt::TempDir dir("muzaiten-lh-");
        NT_VERIFY(dir.isValid());
        const std::string historyPath = dir.filePathString("history.sqlite");
        const std::string deliveryPath = dir.filePathString("scrobble-delivery.sqlite");
        const std::string dst = "4f32f046-df07-4be8-9d8b-6d7a8e6f1b2c";

        ListenHistoryStore store(historyPath);
        NT_VERIFY(store.isOpen());
        const std::int64_t bridgedSent = store.recordListen(makeTrack("BridgedSent"), 1001, {dst});
        const std::int64_t bridgedPending = store.recordListen(makeTrack("BridgedPending"), 1002, {dst});
        const std::int64_t nativePending = store.recordListen(makeTrack("NativePending"), 1003, {dst});
        NT_VERIFY(bridgedSent > 0 && bridgedPending > 0 && nativePending > 0);
        {
            ScrobbleDeliveryStore ledger({makeStoreFile(deliveryPath), ScrobbleDeliveryStore::legacyGeneration});
            NT_VERIFY(ledger.isOpen());
            NT_VERIFY(ledger.seedLegacy(bridgedSent, 1001, makeTrack("BridgedSent"), dst, true));
            NT_VERIFY(ledger.seedLegacy(bridgedPending, 1002, makeTrack("BridgedPending"), dst, false));
        }
        NT_VERIFY(store.bindBridgedDeliveries(deliveryPath));

        // 1. forgetDestination with BEFORE DELETE RAISE(IGNORE)
        NT_VERIFY(execSql(historyPath, std::string(
            "CREATE TRIGGER skip_forget BEFORE DELETE ON listen_deliveries BEGIN SELECT RAISE(IGNORE); END")));
        if (batched) NT_VERIFY(store.beginBatch());
        NT_COMPARE(store.forgetDestination(dst), -1);
        if (batched) store.rollbackBatch();
        NT_VERIFY(execSql(historyPath, std::string("DROP TRIGGER skip_forget")));

        NT_COMPARE(countSql(deliveryPath, std::string("SELECT COUNT(*) FROM scrobble_bridge_pending_op")), 0);
        NT_COMPARE(store.pendingCount(dst), 2);
        NT_COMPARE(store.sentCount(dst), 1);

        // 2. clearPending with BEFORE DELETE RAISE(IGNORE)
        NT_VERIFY(execSql(historyPath, std::string(
            "CREATE TRIGGER skip_clear BEFORE DELETE ON listen_deliveries BEGIN SELECT RAISE(IGNORE); END")));
        if (batched) NT_VERIFY(store.beginBatch());
        NT_COMPARE(store.clearPending(dst), -1);
        if (batched) store.rollbackBatch();
        NT_VERIFY(execSql(historyPath, std::string("DROP TRIGGER skip_clear")));

        NT_COMPARE(countSql(deliveryPath, std::string("SELECT COUNT(*) FROM scrobble_bridge_pending_op")), 0);
        NT_COMPARE(store.pendingCount(dst), 2);
        NT_COMPARE(store.sentCount(dst), 1);

        // Clear cleanly so we can exercise mixed markOwed with BEFORE INSERT RAISE(IGNORE).
        NT_COMPARE(store.clearPending(dst), 2);
        NT_COMPARE(store.pendingCount(dst), 0);

        // 3. Mixed markOwed with BEFORE INSERT RAISE(IGNORE) on main.listen_deliveries
        NT_VERIFY(execSql(historyPath, std::string(
            "CREATE TRIGGER skip_mark_owed BEFORE INSERT ON listen_deliveries BEGIN SELECT RAISE(IGNORE); END")));
        if (batched) NT_VERIFY(store.beginBatch());
        NT_COMPARE(store.markOwed(dst, {bridgedPending, nativePending}), -1);
        if (batched) store.rollbackBatch();
        NT_VERIFY(execSql(historyPath, std::string("DROP TRIGGER skip_mark_owed")));

        NT_COMPARE(countSql(deliveryPath, std::string("SELECT COUNT(*) FROM scrobble_bridge_pending_op")), 0);
        NT_COMPARE(store.pendingCount(dst), 0);
        NT_COMPARE(countSql(deliveryPath, "SELECT COUNT(*) FROM scrobble_delivery WHERE generation_id='legacy-installation' AND destination_id='" + dst + "' AND sent=0 AND ready=1"), 0);
    }

    // (b) reconcilePendingBridgedOps replay must refuse to retire forget_destination,
    // clear_pending, or mark_owed intents when a RAISE(IGNORE) trigger suppresses
    // the required main.listen_deliveries mutation.
    enum class ReplayKind { Forget, Clear, MarkOwed };
    for (const ReplayKind kind : {ReplayKind::Forget, ReplayKind::Clear, ReplayKind::MarkOwed}) {
        nt::TempDir dir("muzaiten-lh-");
        NT_VERIFY(dir.isValid());
        const std::string historyPath = dir.filePathString("history.sqlite");
        const std::string deliveryPath = dir.filePathString("scrobble-delivery.sqlite");
        const std::string dst = ListenHistoryStore::LastFm;

        ListenHistoryStore writer(historyPath);
        NT_VERIFY(writer.isOpen());
        const std::int64_t bridged = writer.recordListen(makeTrack("ReplayBridged"), 2001, {dst});
        const std::int64_t native = writer.recordListen(makeTrack("ReplayNative"), 2002, {dst});
        NT_VERIFY(bridged > 0 && native > 0);
        {
            ScrobbleDeliveryStore ledger({makeStoreFile(deliveryPath), ScrobbleDeliveryStore::legacyGeneration});
            NT_VERIFY(ledger.isOpen());
            NT_VERIFY(ledger.seedLegacy(bridged, 2001, makeTrack("ReplayBridged"), dst, false));
        }
        writer.setBridgedDeliveriesPath(deliveryPath);

        if (kind == ReplayKind::MarkOwed) {
            NT_COMPARE(writer.clearPending(dst), 2);
        }

        // Roll back Phase 2 so Phase 1's durable intent remains pending in delivery.sqlite.
        NT_VERIFY(writer.beginBatch());
        if (kind == ReplayKind::Forget) {
            NT_VERIFY(writer.forgetDestination(dst) > 0);
        } else if (kind == ReplayKind::Clear) {
            NT_COMPARE(writer.clearPending(dst), 2);
        } else {
            NT_COMPARE(writer.markOwed(dst, {bridged, native}), 2);
        }
        writer.rollbackBatch();
        NT_COMPARE(countSql(deliveryPath, std::string("SELECT COUNT(*) FROM scrobble_bridge_pending_op")), 1);

        if (kind == ReplayKind::MarkOwed) {
            NT_VERIFY(execSql(historyPath, "CREATE TRIGGER skip_replay BEFORE INSERT ON listen_deliveries WHEN NEW.listen_id = " + std::to_string(native) + " BEGIN SELECT RAISE(IGNORE); END"));
        } else {
            NT_VERIFY(execSql(historyPath, std::string(
                "CREATE TRIGGER skip_replay BEFORE DELETE ON listen_deliveries "
                "BEGIN SELECT RAISE(IGNORE); END")));
        }

        {
            ListenHistoryStore reconciler(historyPath);
            NT_VERIFY(reconciler.isOpen());
            NT_VERIFY(!reconciler.bindBridgedDeliveries(deliveryPath));
        }
        NT_COMPARE(countSql(deliveryPath, std::string("SELECT COUNT(*) FROM scrobble_bridge_pending_op")), 1);

        NT_VERIFY(execSql(historyPath, std::string("DROP TRIGGER skip_replay")));

        {
            ListenHistoryStore reconciler(historyPath);
            NT_VERIFY(reconciler.isOpen());
            NT_VERIFY(reconciler.bindBridgedDeliveries(deliveryPath));
            NT_COMPARE(countSql(deliveryPath, std::string("SELECT COUNT(*) FROM scrobble_bridge_pending_op")), 0);
            if (kind == ReplayKind::MarkOwed) {
                NT_COMPARE(reconciler.pendingCount(dst), 2);
                NT_COMPARE(countSql(historyPath, "SELECT COUNT(*) FROM listen_deliveries WHERE destination_id='" + dst + "' AND listen_id=" + std::to_string(native) + " AND sent=0"), 1);
            } else {
                NT_COMPARE(reconciler.pendingCount(dst), 0);
                NT_COMPARE(countSql(historyPath, "SELECT COUNT(*) FROM listen_deliveries WHERE destination_id='" + dst + "' AND listen_id=" + std::to_string(native)), 0);
            }
        }
    }
}

void TestListenHistory::bridgedPhaseOneRejectsSkippedPendingOpAndPendingListenInserts()
{
    auto execSql = [](const std::string &dbPath, const std::string &sql) {
        return execSqlOn(dbPath, sql);
    };
    auto countSql = [](const std::string &dbPath, const std::string &sql) {
        return countSqlOn(dbPath, sql);
    };

    for (const bool batched : {false, true}) {
        nt::TempDir dir("muzaiten-lh-");
        NT_VERIFY(dir.isValid());
        const std::string historyPath = dir.filePathString("history.sqlite");
        const std::string deliveryPath = dir.filePathString("scrobble-delivery.sqlite");
        const std::string dst = ListenHistoryStore::LastFm;

        ListenHistoryStore store(historyPath);
        NT_VERIFY(store.isOpen());
        const std::int64_t bridged = store.recordListen(makeTrack("P1Bridged"), 4001, {dst});
        const std::int64_t native = store.recordListen(makeTrack("P1Native"), 4002, {dst});
        NT_VERIFY(bridged > 0 && native > 0);
        {
            ScrobbleDeliveryStore ledger({makeStoreFile(deliveryPath), ScrobbleDeliveryStore::legacyGeneration});
            NT_VERIFY(ledger.isOpen());
            NT_VERIFY(ledger.seedLegacy(bridged, 4001, makeTrack("P1Bridged"), dst, false));
        }
        NT_VERIFY(store.bindBridgedDeliveries(deliveryPath));

        // 1. clearPending rejects skipped pending_op header INSERT without publishing adopted ready=0.
        NT_VERIFY(execSql(deliveryPath, std::string(
            "CREATE TRIGGER skip_p1_op_ins BEFORE INSERT ON scrobble_bridge_pending_op "
            "BEGIN SELECT RAISE(IGNORE); END")));
        if (batched) NT_VERIFY(store.beginBatch());
        NT_COMPARE(store.clearPending(dst), -1);
        if (batched) store.rollbackBatch();

        NT_COMPARE(countSql(deliveryPath, std::string("SELECT COUNT(*) FROM scrobble_bridge_pending_op")), 0);
        NT_COMPARE(store.pendingCount(dst), 2);
        NT_COMPARE(countSql(deliveryPath, "SELECT COUNT(*) FROM scrobble_delivery WHERE generation_id='legacy-installation' AND destination_id='" + dst + "' AND ready=1 AND sent=0"), 1);

        // 2. forgetDestination rejects skipped pending_op header INSERT without deleting adopted rows.
        if (batched) NT_VERIFY(store.beginBatch());
        NT_COMPARE(store.forgetDestination(dst), -1);
        if (batched) store.rollbackBatch();

        NT_COMPARE(countSql(deliveryPath, std::string("SELECT COUNT(*) FROM scrobble_bridge_pending_op")), 0);
        NT_COMPARE(store.pendingCount(dst), 2);
        NT_COMPARE(countSql(deliveryPath, "SELECT COUNT(*) FROM scrobble_delivery WHERE destination_id='" + dst + "'"), 1);

        NT_VERIFY(execSql(deliveryPath, std::string("DROP TRIGGER skip_p1_op_ins")));

        // Clear cleanly so mixed markOwed can exercise both header and member INSERT suppression.
        NT_COMPARE(store.clearPending(dst), 2);
        NT_COMPARE(store.pendingCount(dst), 0);

        // 3a. Mixed markOwed rejects skipped pending_op header INSERT.
        NT_VERIFY(execSql(deliveryPath, std::string(
            "CREATE TRIGGER skip_p1_owed_op BEFORE INSERT ON scrobble_bridge_pending_op "
            "BEGIN SELECT RAISE(IGNORE); END")));
        if (batched) NT_VERIFY(store.beginBatch());
        NT_COMPARE(store.markOwed(dst, {bridged, native}), -1);
        if (batched) store.rollbackBatch();
        NT_VERIFY(execSql(deliveryPath, std::string("DROP TRIGGER skip_p1_owed_op")));

        NT_COMPARE(countSql(deliveryPath, std::string("SELECT COUNT(*) FROM scrobble_bridge_pending_op")), 0);
        NT_COMPARE(countSql(deliveryPath, std::string("SELECT COUNT(*) FROM scrobble_bridge_pending_listen")), 0);
        NT_COMPARE(store.pendingCount(dst), 0);
        NT_COMPARE(countSql(deliveryPath, "SELECT COUNT(*) FROM scrobble_delivery WHERE generation_id='legacy-installation' AND destination_id='" + dst + "' AND ready=1 AND sent=0"), 0);

        // 3b. Mixed markOwed rejects skipped native member INSERT into scrobble_bridge_pending_listen.
        NT_VERIFY(execSql(deliveryPath, "CREATE TRIGGER skip_p1_owed_member BEFORE INSERT ON scrobble_bridge_pending_listen WHEN NEW.listen_id = " + std::to_string(native) + " BEGIN SELECT RAISE(IGNORE); END"));
        if (batched) NT_VERIFY(store.beginBatch());
        NT_COMPARE(store.markOwed(dst, {bridged, native}), -1);
        if (batched) store.rollbackBatch();
        NT_VERIFY(execSql(deliveryPath, std::string("DROP TRIGGER skip_p1_owed_member")));

        NT_COMPARE(countSql(deliveryPath, std::string("SELECT COUNT(*) FROM scrobble_bridge_pending_op")), 0);
        NT_COMPARE(countSql(deliveryPath, std::string("SELECT COUNT(*) FROM scrobble_bridge_pending_listen")), 0);
        NT_COMPARE(store.pendingCount(dst), 0);
        NT_COMPARE(countSql(deliveryPath, "SELECT COUNT(*) FROM scrobble_delivery WHERE generation_id='legacy-installation' AND destination_id='" + dst + "' AND ready=1 AND sent=0"), 0);

        // Control: once triggers are absent, batched mixed markOwed publishes both members and recovers cleanly.
        if (batched) {
            NT_VERIFY(store.beginBatch());
            NT_COMPARE(store.markOwed(dst, {bridged, native}), 2);
            store.rollbackBatch();
            NT_COMPARE(countSql(deliveryPath, std::string("SELECT COUNT(*) FROM scrobble_bridge_pending_op")), 1);
            NT_COMPARE(countSql(deliveryPath, std::string("SELECT COUNT(*) FROM scrobble_bridge_pending_listen")), 2);

            ListenHistoryStore reopened(historyPath);
            NT_VERIFY(reopened.isOpen());
            NT_VERIFY(reopened.bindBridgedDeliveries(deliveryPath));
            NT_COMPARE(countSql(deliveryPath, std::string("SELECT COUNT(*) FROM scrobble_bridge_pending_op")), 0);
            NT_COMPARE(reopened.pendingCount(dst), 2);
        }
    }
}

void TestListenHistory::bridgedReplayForgetPreservesNewerAdoptedGenerationDeliveries()
{
    nt::TempDir dir("muzaiten-lh-");
    NT_VERIFY(dir.isValid());
    const std::string historyPath = dir.filePathString("history.sqlite");
    const std::string deliveryPath = dir.filePathString("scrobble-delivery.sqlite");
    const std::string dst = "4f32f046-df07-4be8-9d8b-6d7a8e6f1b2c";

    {
        ListenHistoryStore seed(historyPath);
        NT_VERIFY(seed.isOpen());
        const std::int64_t bridged = seed.recordListen(makeTrack("OldBridged"), 1001, {dst});
        const std::int64_t native = seed.recordListen(makeTrack("OldNative"), 1002, {dst});
        NT_VERIFY(bridged > 0 && native > 0);
        ScrobbleDeliveryStore ledger({makeStoreFile(deliveryPath), ScrobbleDeliveryStore::legacyGeneration});
        NT_VERIFY(ledger.isOpen());
        NT_VERIFY(ledger.seedLegacy(bridged, 1001, makeTrack("OldBridged"), dst, false));
    }

    // Phase 1 commits forget_destination with adopted_applied=1; outer History batch rolls back.
    {
        ListenHistoryStore writer(historyPath);
        NT_VERIFY(writer.isOpen());
        writer.setBridgedDeliveriesPath(deliveryPath);
        NT_VERIFY(writer.beginBatch());
        NT_VERIFY(writer.forgetDestination(dst) > 0);
        writer.rollbackBatch();
    }

    // Second connection in an adopted generation owes two newer listens and marks one sent.
    const std::string newerSentId = "listen_0123456789abcdef0123456789";
    const std::string newerPendingId = "listen_1123456789abcdef0123456789";
    {
        ScrobbleDeliveryStore adopted({makeStoreFile(deliveryPath), "adopted-gen-1", true});
        NT_VERIFY(adopted.isOpen());
        NT_COMPARE(adopted.owe({newerSentId, 2001, makeTrack("AdoptedSent")}, {dst}, true), 1);
        NT_COMPARE(adopted.owe({newerPendingId, 2002, makeTrack("AdoptedPending")}, {dst}, true), 1);
        NT_VERIFY(adopted.markSent(dst, {newerSentId}));
        NT_COMPARE(adopted.count(dst, false), 1);
        NT_COMPARE(adopted.count(dst, true), 1);
    }

    // Third connection binds legacy History: replay retires the forget intent and
    // clears legacy History while preserving both newer adopted-generation deliveries.
    {
        ListenHistoryStore reconciler(historyPath);
        NT_VERIFY(reconciler.isOpen());
        NT_VERIFY(reconciler.bindBridgedDeliveries(deliveryPath));
        NT_COMPARE(reconciler.pendingCount(dst), 0);
        NT_COMPARE(reconciler.sentCount(dst), 0);
    }

    ScrobbleDeliveryStore verifyAdopted({makeStoreFile(deliveryPath), "adopted-gen-1", true});
    NT_VERIFY(verifyAdopted.isOpen());
    NT_COMPARE(verifyAdopted.count(dst, false), 1);
    NT_COMPARE(verifyAdopted.count(dst, true), 1);
    const auto unsent = verifyAdopted.unsent(dst, 10);
    NT_COMPARE(unsent.size(), std::size_t(1));
    NT_COMPARE(unsent.front().id, newerPendingId);
}

void TestListenHistory::bridgedReplayMarkOwedPreservesNewerAdoptedClearPending()
{
    nt::TempDir dir("muzaiten-lh-");
    NT_VERIFY(dir.isValid());
    const std::string historyPath = dir.filePathString("history.sqlite");
    const std::string deliveryPath = dir.filePathString("scrobble-delivery.sqlite");
    const std::string dst = ListenHistoryStore::LastFm;

    std::int64_t bridged = 0;
    std::int64_t native = 0;
    {
        ListenHistoryStore seed(historyPath);
        NT_VERIFY(seed.isOpen());
        bridged = seed.recordListen(makeTrack("BridgedClear"), 1001, {dst});
        native = seed.recordListen(makeTrack("NativeMaterialize"), 1002, {dst});
        NT_VERIFY(bridged > 0 && native > 0);
        ScrobbleDeliveryStore ledger({makeStoreFile(deliveryPath), ScrobbleDeliveryStore::legacyGeneration});
        NT_VERIFY(ledger.isOpen());
        NT_VERIFY(ledger.seedLegacy(bridged, 1001, makeTrack("BridgedClear"), dst, false));
        NT_VERIFY(seed.bindBridgedDeliveries(deliveryPath));
        NT_COMPARE(seed.clearPending(dst), 2);
    }

    // Phase 1 commits mixed mark_owed with adopted_applied=1; outer History batch rolls back.
    {
        ListenHistoryStore writer(historyPath);
        NT_VERIFY(writer.isOpen());
        writer.setBridgedDeliveriesPath(deliveryPath);
        NT_VERIFY(writer.beginBatch());
        NT_COMPARE(writer.markOwed(dst, {bridged, native}), 2);
        writer.rollbackBatch();
    }

    // Second connection in an adopted generation clears the bridged obligation back to ready=0.
    {
        ScrobbleDeliveryStore adopted({makeStoreFile(deliveryPath), "adopted-gen-1", true});
        NT_VERIFY(adopted.isOpen());
        NT_COMPARE(adopted.countWithLegacy(dst, false), 1);
        NT_COMPARE(adopted.clearPending(dst), 1);
        NT_COMPARE(adopted.countWithLegacy(dst, false), 0);
    }

    // Third connection binds legacy History: replay retires the mark_owed intent,
    // materializes the native listen in History, and keeps the adopted bridged row cleared.
    {
        ListenHistoryStore reconciler(historyPath);
        NT_VERIFY(reconciler.isOpen());
        NT_VERIFY(reconciler.bindBridgedDeliveries(deliveryPath));
        NT_COMPARE(reconciler.pendingCount(dst), 1);
        const auto pending = reconciler.unsent(dst, 10);
        NT_COMPARE(pending.size(), std::size_t(1));
        NT_COMPARE(pending.front().id, native);
    }

    ScrobbleDeliveryStore verifyAdopted({makeStoreFile(deliveryPath), "adopted-gen-1", true});
    NT_VERIFY(verifyAdopted.isOpen());
    NT_COMPARE(verifyAdopted.countWithLegacy(dst, false), 0);
}

void TestListenHistory::bridgedLegacyMarkOwedRefusesIncompleteMembersAndRecoversCompleteSet()
{
    auto execSql = [](const std::string &dbPath, const std::string &sql) {
        return execSqlOn(dbPath, sql);
    };
    auto countSql = [](const std::string &dbPath, const std::string &sql) {
        return countSqlOn(dbPath, sql);
    };

    nt::TempDir dir("muzaiten-lh-");
    NT_VERIFY(dir.isValid());
    const std::string historyPath = dir.filePathString("history.sqlite");
    const std::string deliveryPath = dir.filePathString("scrobble-delivery.sqlite");
    const std::string dst = ListenHistoryStore::LastFm;

    std::int64_t id1 = 0;
    std::int64_t id2 = 0;
    std::int64_t id3 = 0;
    std::int64_t idSent = 0;
    {
        ListenHistoryStore seed(historyPath);
        NT_VERIFY(seed.isOpen());
        id1 = seed.recordListen(makeTrack("OneBridged"), 1001, {dst});
        idSent = seed.recordListen(makeTrack("AlreadySent"), 1002, {dst});
        id2 = seed.recordListen(makeTrack("TwoNative"), 1003, {dst});
        id3 = seed.recordListen(makeTrack("ThreeNative"), 1004, {dst});
        NT_VERIFY(id1 > 0 && idSent > 0 && id2 > 0 && id3 > 0);
        NT_VERIFY(seed.markSent(dst, {idSent}));
        ScrobbleDeliveryStore ledger({makeStoreFile(deliveryPath), ScrobbleDeliveryStore::legacyGeneration});
        NT_VERIFY(ledger.isOpen());
        NT_VERIFY(ledger.seedLegacy(id1, 1001, makeTrack("OneBridged"), dst, false));
        NT_VERIFY(seed.bindBridgedDeliveries(deliveryPath));
        NT_COMPARE(seed.clearPending(dst), 3);
        NT_COMPARE(seed.pendingCount(dst), 0);
        NT_COMPARE(seed.sentCount(dst), 1);
    }

    // Downgrade scrobble_bridge_pending_op to the legacy 4-column schema and seed
    // an incomplete mark_owed record (cutoff = id3, members = {id1, id3}, missing id2)
    // where adopted.scrobble_delivery already restored id1 to ready=1.
    NT_VERIFY(execSql(deliveryPath, std::string("DROP TABLE scrobble_bridge_pending_op")));
    NT_VERIFY(execSql(deliveryPath, std::string(R"(CREATE TABLE scrobble_bridge_pending_op(
        op_id TEXT PRIMARY KEY,
        kind TEXT NOT NULL CHECK(kind IN('clear_pending','forget_destination','mark_owed')),
        destination_id TEXT NOT NULL,
        cutoff_listen_id INTEGER NOT NULL) WITHOUT ROWID)")));
    NT_VERIFY(execSql(deliveryPath, "UPDATE scrobble_delivery SET ready = 1 WHERE generation_id='legacy-installation' AND listen_id='legacy:" + std::to_string(id1) + "' AND destination_id='" + dst + "'"));
    NT_VERIFY(execSql(deliveryPath, "INSERT INTO scrobble_bridge_pending_op(op_id, kind, destination_id, cutoff_listen_id) VALUES('op-leg-inc', 'mark_owed', '" + dst + "', " + std::to_string(id3) + ")"));
    for (std::int64_t memberId : {id1, id3}) {
        NT_VERIFY(execSql(deliveryPath, "INSERT INTO scrobble_bridge_pending_listen(op_id, destination_id, listen_id) VALUES('op-leg-inc', '" + dst + "', " + std::to_string(memberId) + ")"));
    }

    // Upgrading the 4-column table keeps legacy columns NULL and refuses the incomplete record.
    {
        ListenHistoryStore blocked(historyPath);
        NT_VERIFY(blocked.isOpen());
        NT_VERIFY(!blocked.bindBridgedDeliveries(deliveryPath));
    }
    NT_COMPARE(countSql(deliveryPath, std::string("SELECT COUNT(*) FROM scrobble_bridge_pending_op")), 1);
    NT_COMPARE(countSql(deliveryPath, std::string("SELECT COUNT(*) FROM scrobble_bridge_pending_listen")), 2);
    NT_COMPARE(countSql(historyPath, "SELECT COUNT(*) FROM listen_deliveries WHERE destination_id='" + dst + "' AND listen_id=" + std::to_string(id3)), 0);

    // Complete legacy control: supplying missing id2 accounts for every unsent listen <= cutoff
    // (while already-sent idSent is legitimately omitted) and recovers all three cleanly.
    NT_VERIFY(execSql(deliveryPath, "INSERT INTO scrobble_bridge_pending_listen(op_id, destination_id, listen_id) VALUES('op-leg-inc', '" + dst + "', " + std::to_string(id2) + ")"));
    {
        ListenHistoryStore recovered(historyPath);
        NT_VERIFY(recovered.isOpen());
        NT_VERIFY(recovered.bindBridgedDeliveries(deliveryPath));
        NT_COMPARE(countSql(deliveryPath, std::string("SELECT COUNT(*) FROM scrobble_bridge_pending_op")), 0);
        NT_COMPARE(countSql(deliveryPath, std::string("SELECT COUNT(*) FROM scrobble_bridge_pending_listen")), 0);
        NT_COMPARE(recovered.pendingCount(dst), 3);
        NT_COMPARE(recovered.sentCount(dst), 1);
    }
}

void TestListenHistory::bridgedVerifiedMarkOwedRecoversExplicitSubsetAndRejectsTampering()
{
    auto execSql = [](const std::string &dbPath, const std::string &sql) {
        return execSqlOn(dbPath, sql);
    };
    auto countSql = [](const std::string &dbPath, const std::string &sql) {
        return countSqlOn(dbPath, sql);
    };

    nt::TempDir dir("muzaiten-lh-");
    NT_VERIFY(dir.isValid());
    const std::string historyPath = dir.filePathString("history.sqlite");
    const std::string deliveryPath = dir.filePathString("scrobble-delivery.sqlite");
    const std::string dst = ListenHistoryStore::LastFm;

    std::int64_t id1 = 0;
    std::int64_t id2 = 0;
    std::int64_t id3 = 0;
    {
        ListenHistoryStore seed(historyPath);
        NT_VERIFY(seed.isOpen());
        id1 = seed.recordListen(makeTrack("SubOne"), 1001, {dst});
        id2 = seed.recordListen(makeTrack("SubTwoSkipped"), 1002, {dst});
        id3 = seed.recordListen(makeTrack("SubThree"), 1003, {dst});
        NT_VERIFY(id1 > 0 && id2 > 0 && id3 > 0);
        ScrobbleDeliveryStore ledger({makeStoreFile(deliveryPath), ScrobbleDeliveryStore::legacyGeneration});
        NT_VERIFY(ledger.isOpen());
        NT_VERIFY(ledger.seedLegacy(id1, 1001, makeTrack("SubOne"), dst, false));
        NT_VERIFY(seed.bindBridgedDeliveries(deliveryPath));
        NT_COMPARE(seed.clearPending(dst), 3);
    }

    // Explicitly mark only subset {id1, id3} owed (omitting unsent id2) and roll back Phase 2.
    {
        ListenHistoryStore writer(historyPath);
        NT_VERIFY(writer.isOpen());
        writer.setBridgedDeliveriesPath(deliveryPath);
        NT_VERIFY(writer.beginBatch());
        NT_COMPARE(writer.markOwed(dst, {id3, id1}), 2);
        writer.rollbackBatch();
    }

    const std::string expectedChecksum = nt::sha256Hex(std::to_string(id1) + "," + std::to_string(id3));
    std::string opId;
    {
        auto db = SqliteDb::open(deliveryPath, rawOpenOptions());
        NT_VERIFY(db.has_value());
        auto q = db->prepare(
            "SELECT op_id, adopted_applied, member_count, member_checksum, cutoff_listen_id "
            "FROM scrobble_bridge_pending_op");
        NT_VERIFY(q.has_value());
        auto step = q->step();
        NT_VERIFY(step.has_value() && *step);
        opId = q->columnText(0);
        NT_COMPARE(q->columnInt(1), 1);
        NT_COMPARE(static_cast<std::int64_t>(q->columnInt64(2)), 2);
        NT_COMPARE(q->columnText(3), expectedChecksum);
        NT_COMPARE(static_cast<std::int64_t>(q->columnInt64(4)), id3);
    }

    auto assertRefused = [&] {
        ListenHistoryStore blocked(historyPath);
        NT_VERIFY(blocked.isOpen());
        NT_VERIFY(!blocked.bindBridgedDeliveries(deliveryPath));
        NT_COMPARE(countSql(deliveryPath, std::string("SELECT COUNT(*) FROM scrobble_bridge_pending_op")), 1);
    };

    // 1. Tampered member_count refuses and preserves intent.
    NT_VERIFY(execSql(deliveryPath, "UPDATE scrobble_bridge_pending_op SET member_count = 3 WHERE op_id = '" + opId + "'"));
    assertRefused();
    NT_VERIFY(execSql(deliveryPath, "UPDATE scrobble_bridge_pending_op SET member_count = 2 WHERE op_id = '" + opId + "'"));

    // 2. Tampered member_checksum refuses and preserves intent.
    NT_VERIFY(execSql(deliveryPath, "UPDATE scrobble_bridge_pending_op SET member_checksum = 'deadbeef' WHERE op_id = '" + opId + "'"));
    assertRefused();
    NT_VERIFY(execSql(deliveryPath, "UPDATE scrobble_bridge_pending_op SET member_checksum = '" + expectedChecksum + "' WHERE op_id = '" + opId + "'"));

    // 3. Deleted member row refuses and preserves intent.
    NT_VERIFY(execSql(deliveryPath, "DELETE FROM scrobble_bridge_pending_listen WHERE op_id = '" + opId + "' AND listen_id = " + std::to_string(id1)));
    assertRefused();
    NT_VERIFY(execSql(deliveryPath, "INSERT INTO scrobble_bridge_pending_listen(op_id, destination_id, listen_id) VALUES('" + opId + "', '" + dst + "', " + std::to_string(id1) + ")"));

    // 4. Invalid adopted_applied refuses and preserves intent.
    NT_VERIFY(execSql(deliveryPath, "UPDATE scrobble_bridge_pending_op SET adopted_applied = 0 WHERE op_id = '" + opId + "'"));
    assertRefused();
    NT_VERIFY(execSql(deliveryPath, "UPDATE scrobble_bridge_pending_op SET adopted_applied = 1 WHERE op_id = '" + opId + "'"));

    // Untampered verified subset recovers {id1, id3} cleanly while leaving id2 unqueued.
    {
        ListenHistoryStore recovered(historyPath);
        NT_VERIFY(recovered.isOpen());
        NT_VERIFY(recovered.bindBridgedDeliveries(deliveryPath));
        NT_COMPARE(countSql(deliveryPath, std::string("SELECT COUNT(*) FROM scrobble_bridge_pending_op")), 0);
        NT_COMPARE(countSql(deliveryPath, std::string("SELECT COUNT(*) FROM scrobble_bridge_pending_listen")), 0);
        NT_COMPARE(recovered.pendingCount(dst), 2);
        const auto nativePending = recovered.unsent(dst, 10);
        NT_COMPARE(nativePending.size(), std::size_t(1));
        NT_COMPARE(nativePending.front().id, id3);
        NT_COMPARE(countSql(historyPath, "SELECT COUNT(*) FROM listen_deliveries WHERE destination_id='" + dst + "' AND listen_id=" + std::to_string(id2)), 0);
    }
}

void TestListenHistory::bridgedLegacyIntentsRefuseUnappliedAdoptedStateWithoutOverwriting()
{
    auto execSql = [](const std::string &dbPath, const std::string &sql) {
        return execSqlOn(dbPath, sql);
    };
    auto countSql = [](const std::string &dbPath, const std::string &sql) {
        return countSqlOn(dbPath, sql);
    };

    const std::string dst = ListenHistoryStore::LastFm;

    // 1. Legacy clear_pending where adopted still has ready=1, sent=0 must refuse
    // without modifying adopted.scrobble_delivery or retiring the intent.
    {
        nt::TempDir dir("muzaiten-lh-");
        NT_VERIFY(dir.isValid());
        const std::string historyPath = dir.filePathString("history.sqlite");
        const std::string deliveryPath = dir.filePathString("scrobble-delivery.sqlite");

        ListenHistoryStore seed(historyPath);
        NT_VERIFY(seed.isOpen());
        const std::int64_t bridged = seed.recordListen(makeTrack("LegClrBr"), 1001, {dst});
        const std::int64_t native = seed.recordListen(makeTrack("LegClrNat"), 1002, {dst});
        NT_VERIFY(bridged > 0 && native > 0);
        {
            ScrobbleDeliveryStore ledger({makeStoreFile(deliveryPath), ScrobbleDeliveryStore::legacyGeneration});
            NT_VERIFY(ledger.isOpen());
            NT_VERIFY(ledger.seedLegacy(bridged, 1001, makeTrack("LegClrBr"), dst, false));
        }
        NT_VERIFY(execSql(deliveryPath, "INSERT INTO scrobble_bridge_pending_op(op_id, kind, destination_id, cutoff_listen_id) VALUES('op-leg-clr', 'clear_pending', '" + dst + "', " + std::to_string(native) + ")"));

        {
            ListenHistoryStore blocked(historyPath);
            NT_VERIFY(blocked.isOpen());
            NT_VERIFY(!blocked.bindBridgedDeliveries(deliveryPath));
        }
        NT_COMPARE(countSql(deliveryPath, std::string("SELECT COUNT(*) FROM scrobble_bridge_pending_op")), 1);
        NT_COMPARE(countSql(deliveryPath, "SELECT COUNT(*) FROM scrobble_delivery WHERE generation_id='legacy-installation' AND destination_id='" + dst + "' AND ready=1 AND sent=0"), 1);
    }

    // 2. Legacy forget_destination where adopted still has rows for destination must
    // refuse without deleting adopted rows or retiring the intent.
    {
        nt::TempDir dir("muzaiten-lh-");
        NT_VERIFY(dir.isValid());
        const std::string historyPath = dir.filePathString("history.sqlite");
        const std::string deliveryPath = dir.filePathString("scrobble-delivery.sqlite");

        ListenHistoryStore seed(historyPath);
        NT_VERIFY(seed.isOpen());
        const std::int64_t bridged = seed.recordListen(makeTrack("LegFgtBr"), 2001, {dst});
        const std::int64_t native = seed.recordListen(makeTrack("LegFgtNat"), 2002, {dst});
        NT_VERIFY(bridged > 0 && native > 0);
        {
            ScrobbleDeliveryStore ledger({makeStoreFile(deliveryPath), ScrobbleDeliveryStore::legacyGeneration});
            NT_VERIFY(ledger.isOpen());
            NT_VERIFY(ledger.seedLegacy(bridged, 2001, makeTrack("LegFgtBr"), dst, false));
        }
        NT_VERIFY(execSql(deliveryPath, "INSERT INTO scrobble_bridge_pending_op(op_id, kind, destination_id, cutoff_listen_id) VALUES('op-leg-fgt', 'forget_destination', '" + dst + "', " + std::to_string(native) + ")"));

        {
            ListenHistoryStore blocked(historyPath);
            NT_VERIFY(blocked.isOpen());
            NT_VERIFY(!blocked.bindBridgedDeliveries(deliveryPath));
        }
        NT_COMPARE(countSql(deliveryPath, std::string("SELECT COUNT(*) FROM scrobble_bridge_pending_op")), 1);
        NT_COMPARE(countSql(deliveryPath, "SELECT COUNT(*) FROM scrobble_delivery WHERE destination_id='" + dst + "'"), 1);
    }

    // 3. Legacy mark_owed where adopted bridged row is still ready=0, sent=0 must
    // refuse without flipping adopted to ready=1 or retiring the intent.
    {
        nt::TempDir dir("muzaiten-lh-");
        NT_VERIFY(dir.isValid());
        const std::string historyPath = dir.filePathString("history.sqlite");
        const std::string deliveryPath = dir.filePathString("scrobble-delivery.sqlite");

        ListenHistoryStore seed(historyPath);
        NT_VERIFY(seed.isOpen());
        const std::int64_t bridged = seed.recordListen(makeTrack("LegOwedBr"), 3001, {dst});
        const std::int64_t native = seed.recordListen(makeTrack("LegOwedNat"), 3002, {dst});
        NT_VERIFY(bridged > 0 && native > 0);
        {
            ScrobbleDeliveryStore ledger({makeStoreFile(deliveryPath), ScrobbleDeliveryStore::legacyGeneration});
            NT_VERIFY(ledger.isOpen());
            NT_VERIFY(ledger.seedLegacy(bridged, 3001, makeTrack("LegOwedBr"), dst, false));
            NT_VERIFY(seed.bindBridgedDeliveries(deliveryPath));
            NT_COMPARE(seed.clearPending(dst), 2);
        }
        NT_VERIFY(execSql(deliveryPath, "INSERT INTO scrobble_bridge_pending_op(op_id, kind, destination_id, cutoff_listen_id) VALUES('op-leg-owed', 'mark_owed', '" + dst + "', " + std::to_string(native) + ")"));
        for (std::int64_t memberId : {bridged, native}) {
            NT_VERIFY(execSql(deliveryPath, "INSERT INTO scrobble_bridge_pending_listen(op_id, destination_id, listen_id) VALUES('op-leg-owed', '" + dst + "', " + std::to_string(memberId) + ")"));
        }

        {
            ListenHistoryStore blocked(historyPath);
            NT_VERIFY(blocked.isOpen());
            NT_VERIFY(!blocked.bindBridgedDeliveries(deliveryPath));
        }
        NT_COMPARE(countSql(deliveryPath, std::string("SELECT COUNT(*) FROM scrobble_bridge_pending_op")), 1);
        NT_COMPARE(countSql(deliveryPath, "SELECT COUNT(*) FROM scrobble_delivery WHERE generation_id='legacy-installation' AND destination_id='" + dst + "' AND ready=0 AND sent=0"), 1);
    }
}

void TestListenHistory::bridgedOldFormatSparseMarkOwedIsolatesDestinationAndUnblocksUnrelatedQueues()
{
    auto execSql = [](const std::string &dbPath, const std::string &sql) {
        return execSqlOn(dbPath, sql);
    };
    auto countSql = [](const std::string &dbPath, const std::string &sql) {
        return countSqlOn(dbPath, sql);
    };

    nt::TempDir dir("muzaiten-lh-");
    NT_VERIFY(dir.isValid());
    const std::string historyPath = dir.filePathString("history.sqlite");
    const std::string deliveryPath = dir.filePathString("scrobble-delivery.sqlite");
    const std::string dstBlocked = ListenHistoryStore::LastFm;
    const std::string dstHealthy = ListenHistoryStore::ListenBrainz;

    std::int64_t id1OtherOnly = 0;
    std::int64_t id2Bridged = 0;
    std::int64_t id3Native = 0;
    {
        ListenHistoryStore seed(historyPath);
        NT_VERIFY(seed.isOpen());
        id1OtherOnly = seed.recordListen(makeTrack("EarlierUnrelated"), 1001, {dstHealthy});
        id2Bridged = seed.recordListen(makeTrack("LaterBridged"), 1002, {dstBlocked, dstHealthy});
        id3Native = seed.recordListen(makeTrack("LaterNative"), 1003, {dstBlocked, dstHealthy});
        NT_VERIFY(id1OtherOnly > 0 && id2Bridged > 0 && id3Native > 0);
        ScrobbleDeliveryStore ledger({makeStoreFile(deliveryPath), ScrobbleDeliveryStore::legacyGeneration});
        NT_VERIFY(ledger.isOpen());
        NT_VERIFY(ledger.seedLegacy(id2Bridged, 1002, makeTrack("LaterBridged"), dstBlocked, false));
        NT_VERIFY(ledger.seedLegacy(id2Bridged, 1002, makeTrack("LaterBridged"), dstHealthy, false));
        NT_VERIFY(seed.bindBridgedDeliveries(deliveryPath));
        NT_COMPARE(seed.clearPending(dstBlocked), 2);
    }

    // Create a valid old-format sparse mark_owed selecting {id2Bridged, id3Native}
    // for dstBlocked while older listen id1OtherOnly had no obligation for dstBlocked.
    NT_VERIFY(execSql(deliveryPath, std::string("DROP TABLE scrobble_bridge_pending_op")));
    NT_VERIFY(execSql(deliveryPath, std::string(R"(CREATE TABLE scrobble_bridge_pending_op(
        op_id TEXT PRIMARY KEY,
        kind TEXT NOT NULL CHECK(kind IN('clear_pending','forget_destination','mark_owed')),
        destination_id TEXT NOT NULL,
        cutoff_listen_id INTEGER NOT NULL) WITHOUT ROWID)")));
    NT_VERIFY(execSql(deliveryPath, "UPDATE scrobble_delivery SET ready = 1 WHERE generation_id='legacy-installation' AND listen_id='legacy:" + std::to_string(id2Bridged) + "' AND destination_id='" + dstBlocked + "'"));
    NT_VERIFY(execSql(deliveryPath, "INSERT INTO scrobble_bridge_pending_op(op_id, kind, destination_id, cutoff_listen_id) VALUES('op-sparse-old', 'mark_owed', '" + dstBlocked + "', " + std::to_string(id3Native) + ")"));
    for (std::int64_t memberId : {id2Bridged, id3Native}) {
        NT_VERIFY(execSql(deliveryPath, "INSERT INTO scrobble_bridge_pending_listen(op_id, destination_id, listen_id) VALUES('op-sparse-old', '" + dstBlocked + "', " + std::to_string(memberId) + ")"));
    }

    // Global unscoped bind and blocked-destination bind still refuse and preserve evidence.
    {
        ListenHistoryStore globalCheck(historyPath);
        NT_VERIFY(globalCheck.isOpen());
        NT_VERIFY(!globalCheck.bindBridgedDeliveries(deliveryPath));
        NT_VERIFY(!globalCheck.bindBridgedDeliveries(deliveryPath, dstBlocked));
        NT_VERIFY(globalCheck.bindBridgedDeliveries(deliveryPath, dstHealthy));
    }

    // ReadOnly readers must not project unverified old-format mark_owed members.
    {
        ListenHistoryStore ro(historyPath, ListenHistoryStore::Access::ReadOnly);
        NT_VERIFY(ro.isOpen());
        NT_VERIFY(ro.bindBridgedDeliveries(deliveryPath));
        NT_VERIFY(ro.unsent(dstBlocked, 10).empty());
        NT_COMPARE(ro.unsent(dstHealthy, 10).size(), std::size_t(2));
    }

    // Destination-scoped ScrobbleQueue opens cleanly for dstHealthy while refusing dstBlocked.
    {
        ScrobbleQueue healthyQueue;
        healthyQueue.select(makeStoreFile(historyPath),
                            {makeStoreFile(deliveryPath), {}, true}, dstHealthy);
        NT_VERIFY(healthyQueue.isOpen());
        NT_COMPARE(healthyQueue.pendingCount(dstHealthy), 3);
        NT_COMPARE(healthyQueue.unsent(dstHealthy, 10).size(), std::size_t(3));

        ScrobbleQueue blockedQueue;
        blockedQueue.select(makeStoreFile(historyPath),
                            {makeStoreFile(deliveryPath), {}, true}, dstBlocked);
        NT_VERIFY(!blockedQueue.isOpen());
    }

    // Unscoped ScrobbleQueue isolates dstBlocked so dstHealthy opens, drains, and settles cleanly
    // while dstBlocked's ambiguous members stay safely withheld and evidence remains intact.
    {
        ScrobbleQueue queue;
        queue.select(makeStoreFile(historyPath), {makeStoreFile(deliveryPath), {}, true});
        NT_VERIFY(queue.isOpen());
        NT_VERIFY(queue.isDestinationIsolated(dstBlocked));
        NT_VERIFY(!queue.isDestinationIsolated(dstHealthy));

        NT_VERIFY(queue.unsent(dstBlocked, 10).empty());
        NT_COMPARE(queue.settleDelivered(dstBlocked, {"legacy:" + std::to_string(id2Bridged)}),
                 DeliverySettlement::Failed);

        const auto healthyUnsent = queue.unsent(dstHealthy, 10);
        NT_COMPARE(healthyUnsent.size(), std::size_t(3));
        std::vector<std::string> healthyIds;
        for (const auto &row : healthyUnsent) healthyIds.push_back(row.id);
        int settled = 0;
        NT_COMPARE(queue.settleDelivered(dstHealthy, healthyIds, &settled), DeliverySettlement::Settled);
        NT_COMPARE(settled, 3);
        NT_COMPARE(queue.pendingCount(dstHealthy), 0);
    }

    // Direct ScrobbleDeliveryStore also withholds bridged members for dstBlocked.
    {
        ScrobbleDeliveryStore ledger({makeStoreFile(deliveryPath), ScrobbleDeliveryStore::legacyGeneration});
        NT_VERIFY(ledger.isOpen());
        NT_VERIFY(ledger.unsent(dstBlocked, 10).empty());
    }

    // Evidence for dstBlocked remains preserved and unmaterialized until destination repair.
    NT_COMPARE(countSql(deliveryPath, std::string("SELECT COUNT(*) FROM scrobble_bridge_pending_op")), 1);
    NT_COMPARE(countSql(deliveryPath, std::string("SELECT COUNT(*) FROM scrobble_bridge_pending_listen")), 2);
    NT_COMPARE(countSql(historyPath, "SELECT COUNT(*) FROM listen_deliveries WHERE destination_id='" + dstBlocked + "' AND listen_id=" + std::to_string(id3Native)), 0);

    // Destination-scoped repair: upgrading the sparse intent with verified digest recovers {id2Bridged, id3Native}
    // without disturbing id1OtherOnly or already-settled dstHealthy.
    const std::string checksum = nt::sha256Hex(std::to_string(id2Bridged) + "," + std::to_string(id3Native));
    NT_VERIFY(execSql(deliveryPath, "UPDATE scrobble_bridge_pending_op SET adopted_applied = 1, member_count = 2, member_checksum = '" + checksum + "' WHERE op_id = 'op-sparse-old'"));
    {
        ScrobbleQueue repaired;
        repaired.select(makeStoreFile(historyPath),
                        {makeStoreFile(deliveryPath), {}, true}, dstBlocked);
        NT_VERIFY(repaired.isOpen());
        NT_COMPARE(repaired.pendingCount(dstBlocked), 2);
        NT_COMPARE(repaired.unsent(dstBlocked, 10).size(), std::size_t(2));

        ListenHistoryStore verify(historyPath);
        NT_VERIFY(verify.isOpen());
        NT_VERIFY(verify.bindBridgedDeliveries(deliveryPath));
        NT_COMPARE(verify.pendingCount(dstBlocked), 2);
        NT_COMPARE(verify.pendingCount(dstHealthy), 0);
        NT_COMPARE(verify.sentCount(dstHealthy), 3);
        NT_COMPARE(countSql(historyPath, "SELECT COUNT(*) FROM listen_deliveries WHERE destination_id='" + dstBlocked + "' AND listen_id=" + std::to_string(id1OtherOnly)), 0);
    }
}

void TestListenHistory::largePathForgetAndHistoryRowsChunkSafely()
{
    nt::TempDir dir("muzaiten-lh-");
    NT_VERIFY(dir.isValid());
    const std::string historyPath = dir.filePathString("history.sqlite");
    ListenHistoryStore store(historyPath);
    NT_VERIFY(store.isOpen());

    constexpr int kCount = 1050;
    std::vector<std::string> paths;
    paths.reserve(kCount);
    NT_VERIFY(store.beginBatch());
    for (int i = 0; i < kCount; ++i) {
        Track t = makeTrack("Track " + std::to_string(i));
        t.path = "/music/chunk/" + std::to_string(i) + ".flac";
        paths.push_back(t.path);
        NT_VERIFY(store.recordListen(t, 10000 + i, {ListenHistoryStore::ListenBrainz}) > 0);
        ListenHistoryStore::PlayEvent ev;
        ev.startedAtSecs = 10000 + i;
        ev.endedAtSecs = 10050 + i;
        ev.playedMs = 50000;
        ev.durationMs = 200000;
        ev.outcome = "skipped";
        ev.source = "radio";
        ev.sessionId = "chunk-sess";
        ev.track = t;
        NT_VERIFY(store.recordPlayEvent(ev) > 0);
    }
    NT_VERIFY(store.commitBatch());

    const auto rows = store.historyRows(kCount, 0);
    NT_COMPARE(rows.size(), std::size_t(kCount));
    for (const auto &row : rows) {
        NT_COMPARE(row.deliveries.size(), std::size_t(1));
        NT_COMPARE(row.deliveries.front().destinationId, ListenHistoryStore::ListenBrainz);
    }

    const int forgotten = store.forgetTrackBehavior(paths, /*includeImportedListens=*/true);
    NT_COMPARE(forgotten, kCount);
}

void TestListenHistory::skipsFollowTheListeningThreshold()
{
    nt::TempDir dir;
    ListenHistoryStore store(dir.filePathString("history.sqlite"));
    NT_VERIFY(store.isOpen());
    const auto skippedAt = [&](const std::string &path, std::int64_t durationMs, std::int64_t playedMs) {
        ListenHistoryStore::PlayEvent event;
        event.track = makeTrack(path);
        event.track.path = path;
        event.startedAtSecs = 1000;
        event.durationMs = durationMs;
        event.playedMs = playedMs;
        event.outcome = "skipped";
        event.source = "queue_auto";
        event.sessionId = "s1";
        return store.recordPlayEvent(event) > 0;
    };
    // A 4 minute song left after a minute, and a song of unknown length left
    // after 100 seconds.
    NT_VERIFY(skippedAt("/music/known.flac", 240'000, 60'000));
    NT_VERIFY(skippedAt("/music/unknown.flac", 0, 100'000));

    const auto skips = [&](ListenTracker::Policy threshold) {
        const auto rows = store.trackAffinities(threshold);
        return std::pair{rows.at("/music/known.flac").skipped, rows.at("/music/unknown.flac").skipped};
    };
    NT_VERIFY((skips({}) == std::pair{1, 1}));
    // The threshold is reached at 20% (48 s), or at 90 s when the length is unknown.
    NT_VERIFY((skips({20, 90}) == std::pair{0, 0}));
    // 26% is 62.4 s, and 101 s is just past the second play.
    NT_VERIFY((skips({26, 101}) == std::pair{1, 1}));
    // The seconds limit applies to the known length too.
    NT_VERIFY((skips({100, 60}) == std::pair{0, 0}));
    // An invalid threshold means the default one.
    NT_VERIFY((skips({0, 0}) == std::pair{1, 1}));

    // The default gives the results of half the song or 4 minutes.
    for (const std::int64_t durationMs : {200'001, 200'003, 600'000}) {
        const std::int64_t limit = std::min<std::int64_t>(durationMs / 2, 240'000);
        const std::string base = "/music/" + std::to_string(durationMs);
        NT_VERIFY(skippedAt(base + "-before.flac", durationMs, limit - 1));
        NT_VERIFY(skippedAt(base + "-at.flac", durationMs, limit));
        const auto rows = store.trackAffinities();
        NT_COMPARE(rows.at(base + "-before.flac").skipped, 1);
        NT_COMPARE(rows.at(base + "-at.flac").skipped, 0);
    }
}

NT_MAIN(TestListenHistory)

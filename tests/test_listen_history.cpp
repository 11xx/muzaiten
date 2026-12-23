#include "StoreFixtureFile.h"
#include "native/SqliteDb.h"
#include "scrobble/ListenHistoryStore.h"
#include "scrobble/ScrobbleDeliveryStore.h"

#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QScopeGuard>
#include <QTemporaryDir>
#include <QUuid>
#include <QVariant>
#include <QtTest>

#include <array>
#include <barrier>
#include <thread>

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

bool execSqlOn(const QString &dbPath, const QString &sql)
{
    auto db = SqliteDb::open(dbPath.toStdString(), rawOpenOptions());
    return db && static_cast<bool>(db->exec(sql.toStdString()));
}

int countSqlOn(const QString &dbPath, const QString &sql)
{
    auto db = SqliteDb::open(dbPath.toStdString(), rawOpenOptions());
    if (!db) return -1;
    auto stmt = db->prepare(sql.toStdString());
    if (!stmt) return -1;
    auto step = stmt->step();
    if (!step || !*step) return -1;
    return stmt->columnInt(0);
}

bool isWriteLocked(const QString &dbPath)
{
    auto opts = rawOpenOptions();
    opts.busyTimeoutMs = 10;
    auto db = SqliteDb::open(dbPath.toStdString(), opts);
    if (!db) return false;
    if (db->exec("BEGIN IMMEDIATE")) {
        (void)db->exec("ROLLBACK");
        return false;
    }
    return true;
}

} // namespace

class TestListenHistory final : public QObject {
    Q_OBJECT

private slots:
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

private:
    // A history database as an earlier build left it: fixed owed_*/sent_*
    // columns, no delivery rows, and no migration marker.
    static void writeLegacyHistory(const QString &path)
    {
        auto db = SqliteDb::open(path.toStdString(), rawOpenOptions());
        QVERIFY(db.has_value());

        QVERIFY(db->exec(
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
        QVERIFY(db->exec("CREATE TABLE meta (key TEXT PRIMARY KEY, value TEXT NOT NULL)").has_value());
        QVERIFY(db->exec("INSERT INTO meta(key, value) VALUES('schemaVersion', '7')").has_value());

        // Owed to both, delivered to neither; delivered to Last.fm only;
        // owed to ListenBrainz only; owed to nobody.
        const QList<std::array<int, 5>> rows = {
            {1000, 1, 0, 1, 0},
            {2000, 1, 1, 0, 0},
            {3000, 0, 0, 1, 0},
            {4000, 0, 0, 0, 0},
        };
        auto insert = db->prepare(
            "INSERT INTO listens(listened_at, title, artist, album, path, duration_ms, track_json,"
            " owed_lastfm, sent_lastfm, owed_listenbrainz, sent_listenbrainz)"
            " VALUES(?, ?, 'Artist', 'Album', '/music/a.flac', 200000, '{\"title\":\"Song\"}', ?, ?, ?, ?)");
        QVERIFY(insert.has_value());
        for (const auto &row : rows) {
            insert->resetAndClear();
            insert->bind(1, row[0]);
            insert->bind(2, QStringLiteral("Song %1").arg(row[0]).toStdString());
            insert->bind(3, row[1]);
            insert->bind(4, row[2]);
            insert->bind(5, row[3]);
            insert->bind(6, row[4]);
            QVERIFY(insert->exec().has_value());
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
    static QStringList rawRadioPickRows(const QString &path)
    {
        QStringList rows;
        if (auto db = SqliteDb::open(path.toStdString(), rawOpenOptions(/*readOnly=*/true))) {
            if (auto query = db->prepare(
                    "SELECT quote(id) || '|' || quote(occurred_at) || '|' || quote(track_path) || '|' || "
                    "quote(mb_recording_id) || '|' || quote(session_kind) || '|' || quote(exploration) || '|' || "
                    "quote(weights_json) || '|' || quote(components_json) || '|' || quote(score) "
                    "FROM radio_picks ORDER BY id")) {
                while (auto step = query->step()) {
                    if (!*step) break;
                    rows << QString::fromStdString(query->columnText(0));
                }
            }
        }
        return rows;
    }

    static ListenHistoryStore::RadioPickEvent radioPick(qint64 occurredAtSecs, const std::string &path, double score)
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
    QTemporaryDir dir;
    const QString path = dir.filePath(QStringLiteral("history.sqlite"));
    { ListenHistoryStore seed(path.toStdString()); QVERIFY2(seed.isOpen(), seed.lastError().c_str()); }
    std::barrier start(4);
    std::array<std::string, 4> errors;
    std::array<std::jthread, 4> workers;
    for (size_t i = 0; i < workers.size(); ++i) {
        workers[i] = std::jthread([&, i] {
            for (int round = 0; round < 20; ++round) {
                start.arrive_and_wait();
                ListenHistoryStore store(path.toStdString());
                if (!store.isOpen()) errors[i] = store.lastError();
            }
        });
    }
    for (auto &worker : workers) worker.join();
    for (const auto &error : errors) QVERIFY2(error.empty(), error.c_str());
}

void TestListenHistory::recordAndQueryUnsent()
{
    QTemporaryDir dir;
    ListenHistoryStore store(dir.filePath(QStringLiteral("history.sqlite")).toStdString());
    QVERIFY(store.isOpen());

    QVERIFY(store.recordListen(makeTrack(), 1000, {ListenHistoryStore::LastFm, ListenHistoryStore::ListenBrainz}) > 0);
    QVERIFY(store.recordListen(makeTrack("Other"), 2000, {ListenHistoryStore::LastFm, ListenHistoryStore::ListenBrainz}) > 0);
    QCOMPARE(store.totalCount(), 2);
    QCOMPARE(store.pendingCount(ListenHistoryStore::LastFm), 2);
    QCOMPARE(store.pendingCount(ListenHistoryStore::ListenBrainz), 2);

    const auto listens = store.unsent(ListenHistoryStore::LastFm, 10);
    QCOMPARE(listens.size(), std::size_t(2));
    // Oldest first, and the round-tripped snapshot keeps the track fields.
    QCOMPARE(listens.front().listenedAtSecs, 1000);
    QCOMPARE(listens.front().track.title, std::string("Song"));
    QCOMPARE(listens.front().track.artistName, std::string("Artist"));
    QCOMPARE(listens.front().track.albumTitle, std::string("Album"));
    QCOMPARE(listens.front().track.durationMs, 200000);
    QCOMPARE(listens.front().track.trackNumber, 3);
    QCOMPARE(listens.front().track.musicBrainz.recordingId, std::string("rec-mbid"));
}

void TestListenHistory::recordOnlyOwesEnabledServices()
{
    QTemporaryDir dir;
    ListenHistoryStore store(dir.filePath(QStringLiteral("history.sqlite")).toStdString());

    QVERIFY(store.recordListen(makeTrack(), 1000, {ListenHistoryStore::LastFm}) > 0);
    QCOMPARE(store.totalCount(), 1);
    QCOMPARE(store.pendingCount(ListenHistoryStore::LastFm), 1);
    QCOMPARE(store.pendingCount(ListenHistoryStore::ListenBrainz), 0);

    const auto rows = store.historyRows(10);
    QCOMPARE(rows.size(), std::size_t(1));
    QVERIFY(rows.front().owedTo(ListenHistoryStore::LastFm));
    QVERIFY(!rows.front().owedTo(ListenHistoryStore::ListenBrainz));
    QCOMPARE(rows.front().owedCount(), 1);
}

void TestListenHistory::recordWithNoServicesKeepsHistoryOnly()
{
    QTemporaryDir dir;
    ListenHistoryStore store(dir.filePath(QStringLiteral("history.sqlite")).toStdString());

    QVERIFY(store.recordListen(makeTrack(), 1000, {}) > 0);
    QCOMPARE(store.totalCount(), 1);
    QCOMPARE(store.pendingCount(ListenHistoryStore::LastFm), 0);
    QCOMPARE(store.pendingCount(ListenHistoryStore::ListenBrainz), 0);
}

void TestListenHistory::recordDeduplicatesNonEmptyObligations()
{
    QTemporaryDir dir;
    ListenHistoryStore store(dir.filePath(QStringLiteral("history.sqlite")).toStdString());

    QVERIFY(store.recordListen(makeTrack(), 1000,
                               {ListenHistoryStore::LastFm, "  ", ListenHistoryStore::LastFm})
            > 0);
    QCOMPARE(store.totalCount(), 1);
    QCOMPARE(store.pendingCount(ListenHistoryStore::LastFm), 1);
}

void TestListenHistory::recordRollsBackWhenDeliveryInsertFails()
{
    QTemporaryDir dir;
    const QString path = dir.filePath(QStringLiteral("history.sqlite"));
    ListenHistoryStore store(path.toStdString());
    QVERIFY(store.isOpen());

    QVERIFY(execSqlOn(path, QStringLiteral(
        "CREATE TRIGGER reject_delivery BEFORE INSERT ON listen_deliveries "
        "BEGIN SELECT RAISE(ABORT, 'delivery rejected'); END")));

    QCOMPARE(store.recordListen(makeTrack(), 1000, {ListenHistoryStore::LastFm}), -1);
    QCOMPARE(store.totalCount(), 0);
    QCOMPARE(store.pendingCount(ListenHistoryStore::LastFm), 0);
}

void TestListenHistory::duplicateTimestampCollapses()
{
    QTemporaryDir dir;
    ListenHistoryStore store(dir.filePath(QStringLiteral("history.sqlite")).toStdString());

    QVERIFY(store.recordListen(makeTrack(), 1000, {ListenHistoryStore::LastFm, ListenHistoryStore::ListenBrainz}) > 0);
    QCOMPARE(store.recordListen(makeTrack(), 1000, {ListenHistoryStore::LastFm, ListenHistoryStore::ListenBrainz}), -1);
    QCOMPARE(store.totalCount(), 1);
}

void TestListenHistory::markSentPerService()
{
    QTemporaryDir dir;
    ListenHistoryStore store(dir.filePath(QStringLiteral("history.sqlite")).toStdString());

    const qint64 id = store.recordListen(makeTrack(), 1000, {ListenHistoryStore::LastFm, ListenHistoryStore::ListenBrainz});
    store.markSent(ListenHistoryStore::LastFm, {id});
    QCOMPARE(store.pendingCount(ListenHistoryStore::LastFm), 0);
    QCOMPARE(store.pendingCount(ListenHistoryStore::ListenBrainz), 1);
}

void TestListenHistory::clearPendingPreservesHistory()
{
    QTemporaryDir dir;
    ListenHistoryStore store(dir.filePath(QStringLiteral("history.sqlite")).toStdString());

    QVERIFY(store.recordListen(makeTrack(), 1000, {ListenHistoryStore::LastFm}) > 0);
    QCOMPARE(store.clearPending(ListenHistoryStore::LastFm), 1);
    QCOMPARE(store.totalCount(), 1);
    QCOMPARE(store.pendingCount(ListenHistoryStore::LastFm), 0);
    const auto rows = store.historyRows(10);
    QCOMPARE(rows.size(), std::size_t(1));
    QVERIFY(!rows.front().owedTo(ListenHistoryStore::LastFm));
    QVERIFY(!rows.front().sentTo(ListenHistoryStore::LastFm));
}

void TestListenHistory::markOwedSkipsAlreadyOwedRows()
{
    QTemporaryDir dir;
    ListenHistoryStore store(dir.filePath(QStringLiteral("history.sqlite")).toStdString());

    const qint64 unsentId = store.recordListen(makeTrack(), 1000, {});
    const qint64 sentId = store.recordListen(makeTrack("Other"), 2000, {ListenHistoryStore::LastFm});
    store.markSent(ListenHistoryStore::LastFm, {sentId});

    QCOMPARE(store.markOwed(ListenHistoryStore::LastFm, {unsentId, sentId}), 1);
    QCOMPARE(store.pendingCount(ListenHistoryStore::LastFm), 1);
}

void TestListenHistory::invalidListensRejected()
{
    QTemporaryDir dir;
    ListenHistoryStore store(dir.filePath(QStringLiteral("history.sqlite")).toStdString());

    QCOMPARE(store.recordListen(makeTrack(), 0, {ListenHistoryStore::LastFm, ListenHistoryStore::ListenBrainz}), -1);
    Track untitled;
    QCOMPARE(store.recordListen(untitled, 1000, {ListenHistoryStore::LastFm, ListenHistoryStore::ListenBrainz}), -1);
    // A title-less track still records under its filename (local history keeps
    // everything; per-service metadata rules apply only at upload time).
    Track fileOnly;
    fileOnly.filename = "a.flac";
    QVERIFY(store.recordListen(fileOnly, 1000, {ListenHistoryStore::LastFm, ListenHistoryStore::ListenBrainz}) > 0);
}

void TestListenHistory::recordAndQueryRatingEvents()
{
    QTemporaryDir dir;
    ListenHistoryStore store(dir.filePath(QStringLiteral("history.sqlite")).toStdString());
    QVERIFY(store.isOpen());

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
    QVERIFY(store.recordRatingEvent(set));

    ListenHistoryStore::RatingEvent change;
    change.occurredAtSecs = 1001;
    change.track = track;
    change.hasOldUserRating = true;
    change.oldUserRating0To100 = 80;
    change.oldEffectiveRating0To100 = 80;
    change.newRating0To100 = 40;
    change.sourceSurface = "player_bar";
    QVERIFY(store.recordRatingEvent(change));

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
    QVERIFY(store.recordRatingEvent(clear));

    const std::vector<ListenHistoryStore::RatingEvent> events = store.ratingEvents();
    QCOMPARE(events.size(), std::size_t(3));
    QCOMPARE(events.at(0).occurredAtSecs, 1000);
    QCOMPARE(events.at(0).track.path, track.path);
    QCOMPARE(events.at(0).track.title, track.title);
    QCOMPARE(events.at(0).track.musicBrainz.recordingId, std::string("rec-mbid"));
    QVERIFY(!events.at(0).hasOldUserRating);
    QCOMPARE(events.at(0).oldUserRating0To100, -1);
    QCOMPARE(events.at(0).oldEffectiveRating0To100, 55);
    QCOMPARE(events.at(0).newRating0To100, 80);
    QCOMPARE(events.at(0).sourceSurface, std::string("track_table"));
    QCOMPARE(events.at(0).playingTrackPath, std::string("/music/playing.flac"));
    QCOMPARE(events.at(0).playingSource, std::string("radio"));
    QVERIFY(events.at(0).radioActive);

    QVERIFY(events.at(1).hasOldUserRating);
    QCOMPARE(events.at(1).oldUserRating0To100, 80);
    QCOMPARE(events.at(1).oldEffectiveRating0To100, 80);
    QCOMPARE(events.at(1).newRating0To100, 40);
    QCOMPARE(events.at(1).sourceSurface, std::string("player_bar"));
    QVERIFY(events.at(1).playingTrackPath.empty());
    QVERIFY(events.at(1).playingSource.empty());
    QVERIFY(!events.at(1).radioActive);

    QCOMPARE(events.at(2).oldUserRating0To100, 40);
    QCOMPARE(events.at(2).oldEffectiveRating0To100, 40);
    QCOMPARE(events.at(2).newRating0To100, -1);
    QCOMPARE(events.at(2).sourceSurface, std::string("ipc"));

    const std::vector<ListenHistoryStore::RatingEvent> limited = store.ratingEvents(2);
    QCOMPARE(limited.size(), std::size_t(2));
    QCOMPARE(limited.at(0).newRating0To100, 80);
    QCOMPARE(limited.at(1).newRating0To100, 40);
}

void TestListenHistory::ratingEventsDoNotAffectAffinities()
{
    QTemporaryDir dir;
    ListenHistoryStore store(dir.filePath(QStringLiteral("history.sqlite")).toStdString());
    QVERIFY(store.isOpen());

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
    QVERIFY(store.recordPlayEvent(play) > 0);
    QVERIFY(store.recordListen(track, 1000, {}) > 0);

    const auto before = store.trackAffinities();
    QVERIFY(before.contains(track.path));

    ListenHistoryStore::RatingEvent sameTrack;
    sameTrack.occurredAtSecs = 1300;
    sameTrack.track = track;
    sameTrack.newRating0To100 = 100;
    sameTrack.sourceSurface = "playlist";
    QVERIFY(store.recordRatingEvent(sameTrack));

    Track other = makeTrack("Other", "Other Artist");
    other.path = "/music/other.flac";
    ListenHistoryStore::RatingEvent otherTrack;
    otherTrack.occurredAtSecs = 1301;
    otherTrack.track = other;
    otherTrack.oldEffectiveRating0To100 = 20;
    otherTrack.newRating0To100 = 60;
    otherTrack.sourceSurface = "music_explorer";
    QVERIFY(store.recordRatingEvent(otherTrack));

    const auto after = store.trackAffinities();
    QCOMPARE(after.size(), before.size());
    QVERIFY(after.contains(track.path));
    QCOMPARE(after.at(track.path).playEvents, before.at(track.path).playEvents);
    QCOMPARE(after.at(track.path).finished, before.at(track.path).finished);
    QCOMPARE(after.at(track.path).skipped, before.at(track.path).skipped);
    QCOMPARE(after.at(track.path).lastPlayedAtSecs, before.at(track.path).lastPlayedAtSecs);
    QCOMPARE(after.at(track.path).listenCount, before.at(track.path).listenCount);
    QCOMPARE(after.at(track.path).baselineMax, before.at(track.path).baselineMax);
    QVERIFY(!after.contains(other.path));
}

void TestListenHistory::recordAndQueryQueueRemovals()
{
    QTemporaryDir dir;
    ListenHistoryStore store(dir.filePath(QStringLiteral("history.sqlite")).toStdString());
    QVERIFY(store.isOpen());

    Track radio = makeTrack();
    ListenHistoryStore::QueueRemovalEvent radioEvent;
    radioEvent.occurredAtSecs = 1000;
    radioEvent.track = radio;
    radioEvent.wasRadioPick = true;
    radioEvent.wasUnheard = true;
    radioEvent.radioActive = true;
    QVERIFY(store.recordQueueRemoval(radioEvent));

    Track manual = makeTrack("Manual", "Other Artist");
    manual.path = "/music/manual.flac";
    manual.musicBrainz.recordingId.clear();
    ListenHistoryStore::QueueRemovalEvent manualEvent;
    manualEvent.occurredAtSecs = 1001;
    manualEvent.track = manual;
    manualEvent.wasUnheard = false;
    QVERIFY(store.recordQueueRemoval(manualEvent));

    const std::vector<ListenHistoryStore::QueueRemovalEvent> events = store.queueRemovalEvents();
    QCOMPARE(events.size(), std::size_t(2));
    QCOMPARE(events.at(0).occurredAtSecs, 1000);
    QCOMPARE(events.at(0).track.path, radio.path);
    QCOMPARE(events.at(0).track.musicBrainz.recordingId, std::string("rec-mbid"));
    QVERIFY(events.at(0).wasRadioPick);
    QVERIFY(events.at(0).wasUnheard);
    QVERIFY(events.at(0).radioActive);

    QCOMPARE(events.at(1).occurredAtSecs, 1001);
    QCOMPARE(events.at(1).track.path, std::string("/music/manual.flac"));
    QVERIFY(events.at(1).track.musicBrainz.recordingId.empty());
    QVERIFY(!events.at(1).wasRadioPick);
    QVERIFY(!events.at(1).wasUnheard);
    QVERIFY(!events.at(1).radioActive);

    const std::vector<ListenHistoryStore::QueueRemovalEvent> limited = store.queueRemovalEvents(1);
    QCOMPARE(limited.size(), std::size_t(1));
    QCOMPARE(limited.front().track.path, radio.path);
}

void TestListenHistory::queueRemovalsDoNotAffectAffinities()
{
    QTemporaryDir dir;
    ListenHistoryStore store(dir.filePath(QStringLiteral("history.sqlite")).toStdString());
    QVERIFY(store.isOpen());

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
    QVERIFY(store.recordPlayEvent(play) > 0);
    QVERIFY(store.recordListen(track, 1000, {}) > 0);

    const auto before = store.trackAffinities();
    QVERIFY(before.contains(track.path));

    ListenHistoryStore::QueueRemovalEvent sameTrack;
    sameTrack.occurredAtSecs = 1300;
    sameTrack.track = track;
    sameTrack.wasRadioPick = true;
    sameTrack.wasUnheard = true;
    sameTrack.radioActive = true;
    QVERIFY(store.recordQueueRemoval(sameTrack));

    Track other = makeTrack("Other", "Other Artist");
    other.path = "/music/other.flac";
    ListenHistoryStore::QueueRemovalEvent otherTrack;
    otherTrack.occurredAtSecs = 1301;
    otherTrack.track = other;
    otherTrack.wasUnheard = true;
    QVERIFY(store.recordQueueRemoval(otherTrack));

    const auto after = store.trackAffinities();
    QCOMPARE(after.size(), before.size());
    QVERIFY(after.contains(track.path));
    QCOMPARE(after.at(track.path).playEvents, before.at(track.path).playEvents);
    QCOMPARE(after.at(track.path).finished, before.at(track.path).finished);
    QCOMPARE(after.at(track.path).skipped, before.at(track.path).skipped);
    QCOMPARE(after.at(track.path).lastPlayedAtSecs, before.at(track.path).lastPlayedAtSecs);
    QCOMPARE(after.at(track.path).listenCount, before.at(track.path).listenCount);
    QCOMPARE(after.at(track.path).baselineMax, before.at(track.path).baselineMax);
    QVERIFY(!after.contains(other.path));
}

void TestListenHistory::recordAndQueryRadioPicks()
{
    QTemporaryDir dir;
    ListenHistoryStore store(dir.filePath(QStringLiteral("history.sqlite")).toStdString());
    QVERIFY(store.isOpen());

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
    QVERIFY(store.recordRadioPick(pick));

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
    QVERIFY(store.recordRadioPick(anchorless));

    const std::vector<ListenHistoryStore::RadioPickEvent> events = store.radioPickEvents();
    QCOMPARE(events.size(), std::size_t(2));
    QCOMPARE(events.at(0).occurredAtSecs, 1000);
    QCOMPARE(events.at(0).track.path, std::string("/music/a.flac"));
    QCOMPARE(events.at(0).track.musicBrainz.recordingId, std::string("rec-mbid"));
    QCOMPARE(events.at(0).sessionKind, std::string("seeded"));
    QCOMPARE(events.at(0).exploration0To100, 35);
    QCOMPARE(events.at(0).weightsJson, std::string(R"({"genreWeight":2.5,"ratingWeight":0.5})"));
    QCOMPARE(events.at(0).components.size(), std::size_t(3));
    QCOMPARE(events.at(0).components.at(0).name, std::string("genre"));
    QVERIFY(qFuzzyCompare(events.at(0).components.at(0).value, 1.25));
    QCOMPARE(events.at(0).components.at(2).name, std::string("same-artist"));
    QVERIFY(qFuzzyCompare(events.at(0).components.at(2).value, -0.25));
    QVERIFY(qFuzzyCompare(events.at(0).score, 1.5));

    QCOMPARE(events.at(1).track.path, std::string("/music/other.flac"));
    QVERIFY(events.at(1).track.musicBrainz.recordingId.empty());
    QCOMPARE(events.at(1).sessionKind, std::string("anchorless"));

    const std::vector<ListenHistoryStore::RadioPickEvent> limited = store.radioPickEvents(1);
    QCOMPARE(limited.size(), std::size_t(1));
    QCOMPARE(limited.front().sessionKind, std::string("seeded"));
}

void TestListenHistory::radioPicksDoNotAffectAffinities()
{
    QTemporaryDir dir;
    ListenHistoryStore store(dir.filePath(QStringLiteral("history.sqlite")).toStdString());
    QVERIFY(store.isOpen());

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
    QVERIFY(store.recordPlayEvent(play) > 0);
    QVERIFY(store.recordListen(track, 1000, {}) > 0);

    const auto before = store.trackAffinities();
    QVERIFY(before.contains(track.path));

    ListenHistoryStore::RadioPickEvent sameTrack;
    sameTrack.occurredAtSecs = 1300;
    sameTrack.track = track;
    sameTrack.sessionKind = "seeded";
    sameTrack.exploration0To100 = 30;
    sameTrack.weightsJson = R"({"genreWeight":3.0})";
    sameTrack.components = {{"genre", 1.0}};
    sameTrack.score = 1.0;
    QVERIFY(store.recordRadioPick(sameTrack));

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
    QVERIFY(store.recordRadioPick(otherTrack));

    const auto after = store.trackAffinities();
    QCOMPARE(after.size(), before.size());
    QVERIFY(after.contains(track.path));
    QCOMPARE(after.at(track.path).playEvents, before.at(track.path).playEvents);
    QCOMPARE(after.at(track.path).finished, before.at(track.path).finished);
    QCOMPARE(after.at(track.path).skipped, before.at(track.path).skipped);
    QCOMPARE(after.at(track.path).lastPlayedAtSecs, before.at(track.path).lastPlayedAtSecs);
    QCOMPARE(after.at(track.path).listenCount, before.at(track.path).listenCount);
    QCOMPARE(after.at(track.path).baselineMax, before.at(track.path).baselineMax);
    QVERIFY(!after.contains(other.path));
}

// Claim: opening the store leaves the WAL holding a frame, so the first write
// a session makes appends to an initialized WAL. Rejects an open that commits
// nothing and leaves the WAL empty, which defers the WAL header sync (and the
// new file's directory sync) to whichever write comes first, typically radio
// pick recording on the GUI thread.
void TestListenHistory::openInitializesWalBeforeFirstWrite()
{
    QTemporaryDir dir;
    const QString path = dir.filePath(QStringLiteral("history.sqlite"));
    const QString wal = path + QStringLiteral("-wal");
    {
        ListenHistoryStore store(path.toStdString());
        QVERIFY(store.isOpen());
        QVERIFY(store.recordRadioPick(radioPick(1000, "/music/a.flac", 1.0)));
    }
    QVERIFY2(!QFileInfo::exists(wal), "closing the last connection checkpoints and removes the WAL");

    ListenHistoryStore store(path.toStdString());
    QVERIFY(store.isOpen());
    QVERIFY2(QFileInfo(wal).size() > 0, "the open must leave a WAL frame behind");
    QCOMPARE(store.radioPickEvents().size(), std::size_t(1));
}

// Claim: a run of picks lands as exactly those rows, in call order, and a pick
// the store rejects writes nothing and does not stop the picks after it.
// Rejects any change to the recorded columns' values or types, and recording
// that stops or reorders at a rejected pick.
void TestListenHistory::radioPickRowsKeepOrderPastRejectedPick()
{
    QTemporaryDir dir;
    const QString path = dir.filePath(QStringLiteral("history.sqlite"));
    {
        ListenHistoryStore store(path.toStdString());
        QVERIFY(store.isOpen());
    }
    {
        ListenHistoryStore store(path.toStdString());
        QVERIFY(store.isOpen());
        ListenHistoryStore::RadioPickEvent noMbid = radioPick(2000, "/music/c.flac", 0.5);
        noMbid.track.musicBrainz.recordingId.clear();
        ListenHistoryStore::RadioPickEvent rejected = radioPick(2000, "/music/b.flac", 2.0);
        rejected.sessionKind.clear();
        QVERIFY(store.recordRadioPick(radioPick(2000, "/music/a.flac", 1.25)));
        QVERIFY(!store.recordRadioPick(rejected));
        QVERIFY(store.recordRadioPick(noMbid));
        QVERIFY(store.recordRadioPick(radioPick(2001, "/music/d.flac", -0.75)));
    }
    QCOMPARE(rawRadioPickRows(path), (QStringList{
        QStringLiteral(R"(1|2000|'/music/a.flac'|'rec-mbid'|'seeded'|25|'{"genreWeight":3.0}'|'[{"name":"genre","value":1.25}]'|1.25)"),
        QStringLiteral(R"(2|2000|'/music/c.flac'|NULL|'seeded'|25|'{"genreWeight":3.0}'|'[{"name":"genre","value":0.5}]'|0.5)"),
        QStringLiteral(R"(3|2001|'/music/d.flac'|'rec-mbid'|'seeded'|25|'{"genreWeight":3.0}'|'[{"name":"genre","value":-0.75}]'|-0.75)"),
    }));
}

void TestListenHistory::schemaVersionIsCurrent()
{
    QTemporaryDir dir;
    ListenHistoryStore store(dir.filePath(QStringLiteral("history.sqlite")).toStdString());
    QVERIFY(store.isOpen());

    QCOMPARE(store.metaValue("schemaVersion"), std::string("9"));
}

void TestListenHistory::destinationsDeliverIndependently()
{
    QTemporaryDir dir;
    ListenHistoryStore store(dir.filePath(QStringLiteral("history.sqlite")).toStdString());

    const std::string koito = "4f32f046-df07-4be8-9d8b-6d7a8e6f1b2c";
    const std::string other = "5e97b3c7-5a40-4d1f-bfdc-d9a5cf8e205f";

    const qint64 first = store.recordListen(makeTrack(), 1000, {koito, other});
    const qint64 second = store.recordListen(makeTrack("Two"), 2000, {koito, other});
    const qint64 third = store.recordListen(makeTrack("Three"), 3000, {koito});

    QCOMPARE(store.pendingCount(koito), 3);
    QCOMPARE(store.pendingCount(other), 2);

    // Draining one destination leaves the other's backlog exactly as it was.
    store.markSent(koito, {first, second, third});
    QCOMPARE(store.pendingCount(koito), 0);
    QCOMPARE(store.sentCount(koito), 3);
    QCOMPARE(store.pendingCount(other), 2);
    QCOMPARE(store.sentCount(other), 0);

    // And so does clearing one destination's backlog.
    QCOMPARE(store.clearPending(other), 2);
    QCOMPARE(store.pendingCount(other), 0);
    QCOMPARE(store.sentCount(koito), 3);
    QCOMPARE(store.totalCount(), 3);
}

void TestListenHistory::backlogDrainsOldestFirstPerDestination()
{
    QTemporaryDir dir;
    ListenHistoryStore store(dir.filePath(QStringLiteral("history.sqlite")).toStdString());

    const std::string koito = "4f32f046-df07-4be8-9d8b-6d7a8e6f1b2c";
    store.recordListen(makeTrack("Third"), 3000, {koito});
    store.recordListen(makeTrack("First"), 1000, {koito});
    store.recordListen(makeTrack("Second"), 2000, {koito});

    const auto listens = store.unsent(koito, 10);
    QCOMPARE(listens.size(), std::size_t(3));
    QCOMPARE(listens.at(0).listenedAtSecs, 1000);
    QCOMPARE(listens.at(1).listenedAtSecs, 2000);
    QCOMPARE(listens.at(2).listenedAtSecs, 3000);

    // The batch limit takes the oldest, not an arbitrary slice.
    const auto batch = store.unsent(koito, 2);
    QCOMPARE(batch.size(), std::size_t(2));
    QCOMPARE(batch.at(0).listenedAtSecs, 1000);
    QCOMPARE(batch.at(1).listenedAtSecs, 2000);
}

void TestListenHistory::enablingADestinationDoesNotClaimOldListens()
{
    QTemporaryDir dir;
    ListenHistoryStore store(dir.filePath(QStringLiteral("history.sqlite")).toStdString());

    const std::string koito = "4f32f046-df07-4be8-9d8b-6d7a8e6f1b2c";
    store.recordListen(makeTrack(), 1000, {ListenHistoryStore::LastFm});
    store.recordListen(makeTrack("Two"), 2000, {ListenHistoryStore::LastFm});

    // A destination configured after the fact starts empty: history it never
    // witnessed is not a backlog it is owed.
    QCOMPARE(store.pendingCount(koito), 0);
    QCOMPARE(store.unsent(koito, 10).size(), std::size_t(0));

    // The user can still enqueue specific rows explicitly.
    const auto rows = store.historyRows(10);
    QCOMPARE(store.markOwed(koito, {rows.front().id}), 1);
    QCOMPARE(store.pendingCount(koito), 1);
}

void TestListenHistory::removingADestinationDropsOnlyItsRows()
{
    QTemporaryDir dir;
    ListenHistoryStore store(dir.filePath(QStringLiteral("history.sqlite")).toStdString());

    const std::string koito = "4f32f046-df07-4be8-9d8b-6d7a8e6f1b2c";
    const std::string other = "5e97b3c7-5a40-4d1f-bfdc-d9a5cf8e205f";
    const qint64 id = store.recordListen(makeTrack(), 1000, {koito, other, ListenHistoryStore::LastFm});
    store.recordListen(makeTrack("Two"), 2000, {koito, other});
    store.markSent(koito, {id});

    // Removal takes delivered and pending rows alike, and nothing else.
    QCOMPARE(store.forgetDestination(koito), 2);
    QCOMPARE(store.pendingCount(koito), 0);
    QCOMPARE(store.sentCount(koito), 0);
    QCOMPARE(store.pendingCount(other), 2);
    QCOMPARE(store.pendingCount(ListenHistoryStore::LastFm), 1);
    // Local history is permanent; it is not a scrobbler's to delete.
    QCOMPARE(store.totalCount(), 2);
}

void TestListenHistory::historyRowsSummarizeDeliveryAcrossDestinations()
{
    QTemporaryDir dir;
    ListenHistoryStore store(dir.filePath(QStringLiteral("history.sqlite")).toStdString());

    const std::string koito = "4f32f046-df07-4be8-9d8b-6d7a8e6f1b2c";
    const qint64 id = store.recordListen(makeTrack(), 1000, {koito, ListenHistoryStore::LastFm});
    store.recordListen(makeTrack("Two"), 2000, {});
    store.markSent(koito, {id});

    const auto rows = store.historyRows(10);
    QCOMPARE(rows.size(), std::size_t(2));

    // Newest first, so the listen owed to nobody leads.
    QCOMPARE(rows.at(0).listenedAtSecs, 2000);
    QCOMPARE(rows.at(0).owedCount(), 0);
    QCOMPARE(rows.at(0).sentCount(), 0);

    const ListenHistoryStore::HistoryRow &owed = rows.at(1);
    QCOMPARE(owed.owedCount(), 2);
    QCOMPARE(owed.sentCount(), 1);
    QVERIFY(owed.sentTo(koito));
    QVERIFY(owed.owedTo(ListenHistoryStore::LastFm));
    QVERIFY(!owed.sentTo(ListenHistoryStore::LastFm));
    QVERIFY(!owed.owedTo(ListenHistoryStore::ListenBrainz));
}

void TestListenHistory::migratesLegacyFlagsOnce()
{
    QTemporaryDir dir;
    const QString path = dir.filePath(QStringLiteral("history.sqlite"));
    writeLegacyHistory(path);

    {
        ListenHistoryStore store(path.toStdString());
        QVERIFY(store.isOpen());

        // Each legacy owed flag becomes a delivery row carrying its sent state.
        QCOMPARE(store.totalCount(), 4);
        QCOMPARE(store.pendingCount(ListenHistoryStore::LastFm), 1);
        QCOMPARE(store.sentCount(ListenHistoryStore::LastFm), 1);
        QCOMPARE(store.pendingCount(ListenHistoryStore::ListenBrainz), 2);
        QCOMPARE(store.sentCount(ListenHistoryStore::ListenBrainz), 0);

        // A listen that was owed to nobody stays owed to nobody.
        const auto rows = store.historyRows(10);
        QCOMPARE(rows.size(), std::size_t(4));
        for (const auto &row : rows) {
            if (row.listenedAtSecs == 4000) {
                QCOMPARE(row.owedCount(), 0);
            }
        }
    }

    // Work done after migrating must survive reopening: the marker is what stops
    // a second pass from resurrecting a backlog the user deliberately cleared.
    {
        ListenHistoryStore store(path.toStdString());
        QCOMPARE(store.clearPending(ListenHistoryStore::ListenBrainz), 2);
        store.markSent(ListenHistoryStore::LastFm, {1});
    }
    {
        ListenHistoryStore store(path.toStdString());
        QCOMPARE(store.pendingCount(ListenHistoryStore::ListenBrainz), 0);
        QCOMPARE(store.sentCount(ListenHistoryStore::ListenBrainz), 0);
        QCOMPARE(store.pendingCount(ListenHistoryStore::LastFm), 0);
        QCOMPARE(store.sentCount(ListenHistoryStore::LastFm), 2);
        QCOMPARE(store.totalCount(), 4);
    }
}

void TestListenHistory::migrationLeavesLegacyColumnsInPlace()
{
    QTemporaryDir dir;
    const QString path = dir.filePath(QStringLiteral("history.sqlite"));
    writeLegacyHistory(path);

    {
        ListenHistoryStore store(path.toStdString());
        QVERIFY(store.isOpen());
        // New listens no longer write the legacy flags, but the columns stay:
        // dropping them would mean rewriting the whole listens table.
        store.recordListen(makeTrack("Fresh"), 9000, {ListenHistoryStore::LastFm});
        QCOMPARE(store.pendingCount(ListenHistoryStore::LastFm), 2);
    }

    {
        auto db = SqliteDb::open(path.toStdString(), rawOpenOptions());
        QVERIFY(db.has_value());

        auto columns = db->prepare(
            "SELECT COUNT(*) FROM pragma_table_info('listens') "
            "WHERE name IN ('owed_lastfm','sent_lastfm',"
            "'owed_listenbrainz','sent_listenbrainz')");
        QVERIFY(columns.has_value());
        auto colStep = columns->step();
        QVERIFY(colStep.has_value() && *colStep);
        QCOMPARE(columns->columnInt(0), 4);

        // The fresh listen left them at their defaults rather than writing them.
        auto fresh = db->prepare("SELECT owed_lastfm, sent_lastfm FROM listens WHERE listened_at = 9000");
        QVERIFY(fresh.has_value());
        auto freshStep = fresh->step();
        QVERIFY(freshStep.has_value() && *freshStep);
        QCOMPARE(fresh->columnInt(0), 0);
        QCOMPARE(fresh->columnInt(1), 0);
    }
}

void TestListenHistory::bridgedClearPendingPreservesSentAndAvoidsDoubleCounting()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString historyPath = dir.filePath(QStringLiteral("history.sqlite"));
    const QString deliveryPath = dir.filePath(QStringLiteral("scrobble-delivery.sqlite"));
    const std::string target = "4f32f046-df07-4be8-9d8b-6d7a8e6f1b2c";
    const std::string other = "5e97b3c7-5a40-4d1f-bfdc-d9a5cf8e205f";

    ListenHistoryStore store(historyPath.toStdString());
    QVERIFY(store.isOpen());

    const qint64 bridgedSent = store.recordListen(makeTrack("Bridged Sent"), 1000, {target});
    const qint64 bridgedPending = store.recordListen(makeTrack("Bridged Pending"), 2000, {target, other});
    const qint64 bridgedAlreadyCleared = store.recordListen(makeTrack("Bridged Cleared"), 3000, {target});
    const qint64 legacyPending = store.recordListen(makeTrack("Legacy Pending"), 4000, {target});
    const qint64 legacySent = store.recordListen(makeTrack("Legacy Sent"), 5000, {target});
    QVERIFY(bridgedSent > 0 && bridgedPending > 0 && bridgedAlreadyCleared > 0 && legacyPending > 0 && legacySent > 0);
    store.markSent(target, {legacySent});

    {
        ScrobbleDeliveryStore delivery({StoreFixtureFile::at(deliveryPath), ScrobbleDeliveryStore::legacyGeneration});
        QVERIFY(delivery.isOpen());
        QVERIFY(delivery.seedLegacy(bridgedSent, 1000, makeTrack("Bridged Sent"), target, true));
        QVERIFY(delivery.seedLegacy(bridgedPending, 2000, makeTrack("Bridged Pending"), target, false));
        QVERIFY(delivery.seedLegacy(bridgedPending, 2000, makeTrack("Bridged Pending"), other, false));
        QVERIFY(delivery.seedLegacy(bridgedAlreadyCleared, 3000, makeTrack("Bridged Cleared"), target, false));
    }
    // Simulate a row that was previously cleared while adopted (ready=0, sent=0).
    {
        auto db = SqliteDb::open(deliveryPath.toStdString(), rawOpenOptions());
        QVERIFY(db.has_value());
        auto update = db->prepare(
            "UPDATE scrobble_delivery SET ready=0 WHERE generation_id=? AND listen_id=? AND destination_id=?");
        QVERIFY(update.has_value());
        update->bind(1, ScrobbleDeliveryStore::legacyGeneration);
        update->bind(2, QStringLiteral("legacy:%1").arg(bridgedAlreadyCleared).toStdString());
        update->bind(3, target);
        QVERIFY(update->exec().has_value());
        QCOMPARE(db->changes(), 1);
    }

    QVERIFY(store.bindBridgedDeliveries(deliveryPath.toStdString()));
    QCOMPARE(store.pendingCount(target), 2);
    QCOMPARE(store.sentCount(target), 2);
    QCOMPARE(store.pendingCount(other), 1);

    // Must clear only bridgedPending + legacyPending without double-counting or
    // deleting the legacy row backing bridgedSent.
    QCOMPARE(store.clearPending(target), 2);
    QCOMPARE(store.pendingCount(target), 0);
    QCOMPARE(store.sentCount(target), 2);
    QCOMPARE(store.pendingCount(other), 1);
    QVERIFY(store.unsent(target, 10).empty());

    const auto rows = store.historyRows(10);
    QCOMPARE(rows.size(), std::size_t(5));
    QHash<qint64, ListenHistoryStore::HistoryRow> byId;
    for (const auto &row : rows) byId.insert(row.id, row);

    QVERIFY(byId.value(bridgedSent).owedTo(target));
    QVERIFY(byId.value(bridgedSent).sentTo(target));
    QVERIFY(byId.value(legacySent).owedTo(target));
    QVERIFY(byId.value(legacySent).sentTo(target));
    QVERIFY(!byId.value(bridgedPending).owedTo(target));
    QVERIFY(byId.value(bridgedPending).owedTo(other));
    QVERIFY(!byId.value(bridgedPending).sentTo(other));
    QVERIFY(!byId.value(bridgedAlreadyCleared).owedTo(target));
    QVERIFY(!byId.value(legacyPending).owedTo(target));

    // A second clearPending is an exact no-op.
    QCOMPARE(store.clearPending(target), 0);
}

void TestListenHistory::bridgedClearPendingRollsBackAtomicallyOnError()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString historyPath = dir.filePath(QStringLiteral("history.sqlite"));
    const QString deliveryPath = dir.filePath(QStringLiteral("scrobble-delivery.sqlite"));
    const std::string target = "4f32f046-df07-4be8-9d8b-6d7a8e6f1b2c";

    ListenHistoryStore store(historyPath.toStdString());
    QVERIFY(store.isOpen());
    const qint64 bridgedPending = store.recordListen(makeTrack("Bridged"), 1000, {target});
    const qint64 legacyPending = store.recordListen(makeTrack("Legacy"), 2000, {target});
    QVERIFY(bridgedPending > 0 && legacyPending > 0);
    {
        ScrobbleDeliveryStore delivery({StoreFixtureFile::at(deliveryPath), ScrobbleDeliveryStore::legacyGeneration});
        QVERIFY(delivery.isOpen());
        QVERIFY(delivery.seedLegacy(bridgedPending, 1000, makeTrack("Bridged"), target, false));
    }
    QVERIFY(store.bindBridgedDeliveries(deliveryPath.toStdString()));

    QVERIFY(execSqlOn(historyPath, QStringLiteral(
        "CREATE TRIGGER reject_delivery_delete BEFORE DELETE ON listen_deliveries "
        "BEGIN SELECT RAISE(ABORT, 'delete rejected'); END")));

    QCOMPARE(store.clearPending(target), -1);
    QCOMPARE(store.pendingCount(target), 2);
    ScrobbleDeliveryStore verify({StoreFixtureFile::at(deliveryPath), ScrobbleDeliveryStore::legacyGeneration});
    QVERIFY(verify.isOpen());
    QCOMPARE(verify.count(target, false), 1);
}

void TestListenHistory::bridgedForgetDestinationPurgesAdoptedAndLegacyRows()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString historyPath = dir.filePath(QStringLiteral("history.sqlite"));
    const QString deliveryPath = dir.filePath(QStringLiteral("scrobble-delivery.sqlite"));
    const std::string target = "4f32f046-df07-4be8-9d8b-6d7a8e6f1b2c";
    const std::string other = "5e97b3c7-5a40-4d1f-bfdc-d9a5cf8e205f";

    ListenHistoryStore store(historyPath.toStdString());
    QVERIFY(store.isOpen());
    const qint64 first = store.recordListen(makeTrack("One"), 1000, {target, other});
    const qint64 second = store.recordListen(makeTrack("Two"), 2000, {target, other});
    QVERIFY(first > 0 && second > 0);
    store.markSent(target, {first});

    {
        ScrobbleDeliveryStore legacy({StoreFixtureFile::at(deliveryPath), ScrobbleDeliveryStore::legacyGeneration});
        QVERIFY(legacy.isOpen());
        QVERIFY(legacy.seedLegacy(first, 1000, makeTrack("One"), target, true));
        QVERIFY(legacy.seedLegacy(second, 2000, makeTrack("Two"), target, false));
        QVERIFY(legacy.seedLegacy(second, 2000, makeTrack("Two"), other, false));

        ScrobbleDeliveryStore adopted({StoreFixtureFile::at(deliveryPath), "adopted-gen-1"});
        QVERIFY(adopted.isOpen());
        QCOMPARE(adopted.owe({"listen_0123456789abcdef0123456789", 3000,
                              makeTrack("Adopted Only")}, {target, other}, true), 2);
    }

    QVERIFY(store.bindBridgedDeliveries(deliveryPath.toStdString()));
    QVERIFY(store.forgetDestination(target) > 0);
    QCOMPARE(store.pendingCount(target), 0);
    QCOMPARE(store.sentCount(target), 0);
    QCOMPARE(store.pendingCount(other), 2);
    QCOMPARE(store.totalCount(), 2);

    {
        auto db = SqliteDb::open(deliveryPath.toStdString(), rawOpenOptions());
        QVERIFY(db.has_value());
        auto count = db->prepare("SELECT COUNT(*) FROM scrobble_delivery WHERE destination_id = ?");
        QVERIFY(count.has_value());
        count->bind(1, target);
        auto step = count->step();
        QVERIFY(step.has_value() && *step);
        QCOMPARE(count->columnInt(0), 0);

        count->resetAndClear();
        count->bind(1, other);
        step = count->step();
        QVERIFY(step.has_value() && *step);
        QCOMPARE(count->columnInt(0), 2);
    }
}

void TestListenHistory::bridgedForgetDestinationRollsBackAtomicallyOnError()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString historyPath = dir.filePath(QStringLiteral("history.sqlite"));
    const QString deliveryPath = dir.filePath(QStringLiteral("scrobble-delivery.sqlite"));
    const std::string target = "4f32f046-df07-4be8-9d8b-6d7a8e6f1b2c";

    ListenHistoryStore store(historyPath.toStdString());
    QVERIFY(store.isOpen());
    const qint64 listen = store.recordListen(makeTrack("Keep"), 1000, {target});
    QVERIFY(listen > 0);
    {
        ScrobbleDeliveryStore legacy({StoreFixtureFile::at(deliveryPath), ScrobbleDeliveryStore::legacyGeneration});
        QVERIFY(legacy.isOpen());
        QVERIFY(legacy.seedLegacy(listen, 1000, makeTrack("Keep"), target, false));
    }
    QVERIFY(store.bindBridgedDeliveries(deliveryPath.toStdString()));

    QVERIFY(execSqlOn(historyPath, QStringLiteral(
        "CREATE TRIGGER reject_forget_delete BEFORE DELETE ON listen_deliveries "
        "BEGIN SELECT RAISE(ABORT, 'forget delete rejected'); END")));

    QCOMPARE(store.forgetDestination(target), -1);
    QCOMPARE(store.pendingCount(target), 1);
    ScrobbleDeliveryStore verify({StoreFixtureFile::at(deliveryPath), ScrobbleDeliveryStore::legacyGeneration});
    QVERIFY(verify.isOpen());
    QCOMPARE(verify.count(target, false), 1);
}

void TestListenHistory::bridgedClearAndForgetLeaveBothStoresUntouchedOnAdoptedFailure()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString historyPath = dir.filePath(QStringLiteral("history.sqlite"));
    const QString deliveryPath = dir.filePath(QStringLiteral("scrobble-delivery.sqlite"));
    const std::string target = "4f32f046-df07-4be8-9d8b-6d7a8e6f1b2c";

    qint64 bridgedPending = 0;
    qint64 nativePending = 0;
    {
        ListenHistoryStore seed(historyPath.toStdString());
        QVERIFY(seed.isOpen());
        bridgedPending = seed.recordListen(makeTrack("Bridged"), 1000, {target});
        nativePending = seed.recordListen(makeTrack("Native"), 2000, {target});
        QVERIFY(bridgedPending > 0 && nativePending > 0);
        ScrobbleDeliveryStore delivery({StoreFixtureFile::at(deliveryPath), ScrobbleDeliveryStore::legacyGeneration});
        QVERIFY(delivery.isOpen());
        QVERIFY(delivery.seedLegacy(bridgedPending, 1000, makeTrack("Bridged"), target, false));
        ScrobbleDeliveryStore adopted({StoreFixtureFile::at(deliveryPath), "adopted-gen-1"});
        QVERIFY(adopted.isOpen());
        QCOMPARE(adopted.owe({"listen_0123456789abcdef0123456789", 3000,
                              makeTrack("Adopted Only")}, {target}, true), 1);
    }

    // 1. Mid-transaction Phase 1 failure on adopted after main probe succeeds
    // and after Phase 1 inserts its pending-op intent: neither database nor
    // scrobble_bridge_pending_op may persist any change.
    QVERIFY(execSqlOn(deliveryPath, QStringLiteral(
        "CREATE TRIGGER block_adopted_update BEFORE UPDATE ON scrobble_delivery "
        "BEGIN SELECT RAISE(ABORT, 'simulated adopted update failure'); END")));
    QVERIFY(execSqlOn(deliveryPath, QStringLiteral(
        "CREATE TRIGGER block_adopted_delete BEFORE DELETE ON scrobble_delivery "
        "BEGIN SELECT RAISE(ABORT, 'simulated adopted delete failure'); END")));

    {
        ListenHistoryStore store(historyPath.toStdString());
        QVERIFY(store.isOpen());
        QVERIFY(store.bindBridgedDeliveries(deliveryPath.toStdString()));
        QCOMPARE(store.clearPending(target), -1);
        QCOMPARE(store.forgetDestination(target), -1);
    }

    QCOMPARE(countSqlOn(deliveryPath, QStringLiteral("SELECT COUNT(*) FROM scrobble_bridge_pending_op")), 0);
    QVERIFY(execSqlOn(deliveryPath, QStringLiteral("DROP TRIGGER block_adopted_update")));
    QVERIFY(execSqlOn(deliveryPath, QStringLiteral("DROP TRIGGER block_adopted_delete")));

    // 2. OS-level WAL failure on the adopted ledger while main remains writable:
    // placing a directory at the -wal path forces EISDIR on WAL open without
    // touching main.
    const QString walPath = deliveryPath + QStringLiteral("-wal");
    const auto restoreWal = qScopeGuard([&] {
        QDir().rmdir(walPath);
    });
    QFile::remove(walPath);
    QVERIFY(QDir().mkdir(walPath));

    {
        ListenHistoryStore store(historyPath.toStdString());
        QVERIFY(store.isOpen());
        store.setBridgedDeliveriesPath(deliveryPath.toStdString());
        QCOMPARE(store.clearPending(target), -1);
        QCOMPARE(store.forgetDestination(target), -1);
    }

    QVERIFY(QDir().rmdir(walPath));

    // Reopening both stores must show zero changes persisted to either database.
    ListenHistoryStore reopened(historyPath.toStdString());
    QVERIFY(reopened.isOpen());
    QVERIFY(reopened.bindBridgedDeliveries(deliveryPath.toStdString()));
    QCOMPARE(reopened.pendingCount(target), 2);
    QCOMPARE(reopened.unsent(target, 10).size(), std::size_t(1));
    QCOMPARE(reopened.unsent(target, 10).front().id, nativePending);

    ScrobbleDeliveryStore verifyLegacy({StoreFixtureFile::at(deliveryPath), ScrobbleDeliveryStore::legacyGeneration});
    QVERIFY(verifyLegacy.isOpen());
    QCOMPARE(verifyLegacy.count(target, false), 1);
    ScrobbleDeliveryStore verifyAdopted({StoreFixtureFile::at(deliveryPath), "adopted-gen-1"});
    QVERIFY(verifyAdopted.isOpen());
    QCOMPARE(verifyAdopted.count(target, false), 1);
}

void TestListenHistory::bridgedClearAndForgetRecoverAfterInterruptionBetweenWalCommits()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString historyPath = dir.filePath(QStringLiteral("history.sqlite"));
    const QString deliveryPath = dir.filePath(QStringLiteral("scrobble-delivery.sqlite"));
    const std::string target = "4f32f046-df07-4be8-9d8b-6d7a8e6f1b2c";
    const std::string other = "5e97b3c7-5a40-4d1f-bfdc-d9a5cf8e205f";

    qint64 bridgedPending = 0;
    qint64 bridgedSent = 0;
    qint64 nativePending = 0;
    qint64 nativeSent = 0;
    qint64 newerNative = 0;
    {
        ListenHistoryStore seed(historyPath.toStdString());
        QVERIFY(seed.isOpen());
        bridgedPending = seed.recordListen(makeTrack("Bridged Pending"), 1000, {target, other});
        bridgedSent = seed.recordListen(makeTrack("Bridged Sent"), 2000, {target});
        nativePending = seed.recordListen(makeTrack("Native Pending"), 3000, {target, other});
        nativeSent = seed.recordListen(makeTrack("Native Sent"), 4000, {target});
        newerNative = seed.recordListen(makeTrack("Newer Native"), 5000, {target});
        QVERIFY(bridgedPending > 0 && bridgedSent > 0 && nativePending > 0 && nativeSent > 0 && newerNative > 0);
        seed.markSent(target, {nativeSent});

        ScrobbleDeliveryStore delivery({StoreFixtureFile::at(deliveryPath), ScrobbleDeliveryStore::legacyGeneration});
        QVERIFY(delivery.isOpen());
        QVERIFY(delivery.seedLegacy(bridgedPending, 1000, makeTrack("Bridged Pending"), target, false));
        QVERIFY(delivery.seedLegacy(bridgedPending, 1000, makeTrack("Bridged Pending"), other, false));
        QVERIFY(delivery.seedLegacy(bridgedSent, 2000, makeTrack("Bridged Sent"), target, true));
    }

    auto pendingOpCount = [&]() {
        return countSqlOn(deliveryPath, QStringLiteral("SELECT COUNT(*) FROM scrobble_bridge_pending_op"));
    };

    // Simulate a crash right after Phase 1 (adopted committed clear_pending
    // with cutoff = nativePending) and before Phase 2 deleted nativePending
    // from main.listen_deliveries.
    {
        auto db = SqliteDb::open(deliveryPath.toStdString(), rawOpenOptions());
        QVERIFY(db.has_value());
        auto q = db->prepare(
            "UPDATE scrobble_delivery SET ready=0 WHERE generation_id='legacy-installation'"
            " AND destination_id=? AND sent=0 AND ready=1");
        QVERIFY(q.has_value());
        q->bind(1, target);
        QVERIFY(q->exec().has_value());

        auto ins = db->prepare(
            "INSERT INTO scrobble_bridge_pending_op(op_id, kind, destination_id, cutoff_listen_id) "
            "VALUES('op-clear-1', 'clear_pending', ?, ?)");
        QVERIFY(ins.has_value());
        ins->bind(1, target);
        ins->bind(2, nativePending);
        QVERIFY(ins->exec().has_value());
    }

    // Even a read-only reader sees the consistent post-clear view before
    // reconciliation completes, while leaving newer listens (id > cutoff) visible.
    {
        ListenHistoryStore ro(historyPath.toStdString(), ListenHistoryStore::Access::ReadOnly);
        QVERIFY(ro.isOpen());
        QVERIFY(ro.bindBridgedDeliveries(deliveryPath.toStdString()));
        QCOMPARE(ro.pendingCount(target), 1);
        QCOMPARE(ro.sentCount(target), 2);
        QCOMPARE(ro.pendingCount(other), 2);
        const auto pending = ro.unsent(target, 10);
        QCOMPARE(pending.size(), std::size_t(1));
        QCOMPARE(pending.front().id, newerNative);

        const auto rows = ro.historyRows(10);
        QHash<qint64, ListenHistoryStore::HistoryRow> byId;
        for (const auto &row : rows) byId.insert(row.id, row);
        QVERIFY(!byId.value(bridgedPending).owedTo(target));
        QVERIFY(byId.value(bridgedPending).owedTo(other));
        QVERIFY(byId.value(bridgedSent).sentTo(target));
        QVERIFY(!byId.value(nativePending).owedTo(target));
        QVERIFY(byId.value(nativePending).owedTo(other));
        QVERIFY(byId.value(nativeSent).sentTo(target));
        QVERIFY(byId.value(newerNative).owedTo(target));
        QVERIFY(!byId.value(newerNative).sentTo(target));
    }

    // Opening read-write automatically reconciles main and retires the pending op.
    {
        ListenHistoryStore rw(historyPath.toStdString());
        QVERIFY(rw.isOpen());
        QVERIFY(rw.bindBridgedDeliveries(deliveryPath.toStdString()));
        QCOMPARE(pendingOpCount(), 0);
        QCOMPARE(rw.pendingCount(target), 1);
        QCOMPARE(rw.sentCount(target), 2);
        QCOMPARE(rw.pendingCount(other), 2);
    }

    // Now simulate an interruption right after Phase 1 of forget_destination
    // (adopted rows deleted + durable op recorded with cutoff = nativeSent,
    // before main deleted rows <= cutoff).
    {
        auto db = SqliteDb::open(deliveryPath.toStdString(), rawOpenOptions());
        QVERIFY(db.has_value());
        auto del = db->prepare("DELETE FROM scrobble_delivery WHERE destination_id = ?");
        QVERIFY(del.has_value());
        del->bind(1, target);
        QVERIFY(del->exec().has_value());

        auto ins = db->prepare(
            "INSERT INTO scrobble_bridge_pending_op(op_id, kind, destination_id, cutoff_listen_id) "
            "VALUES('op-forget-1', 'forget_destination', ?, ?)");
        QVERIFY(ins.has_value());
        ins->bind(1, target);
        ins->bind(2, nativeSent);
        QVERIFY(ins->exec().has_value());
    }

    {
        ListenHistoryStore ro(historyPath.toStdString(), ListenHistoryStore::Access::ReadOnly);
        QVERIFY(ro.isOpen());
        QVERIFY(ro.bindBridgedDeliveries(deliveryPath.toStdString()));
        QCOMPARE(ro.pendingCount(target), 1); // newerNative > cutoff survives
        QCOMPARE(ro.sentCount(target), 0);
        QCOMPARE(ro.pendingCount(other), 2);
    }

    {
        ListenHistoryStore rw(historyPath.toStdString());
        QVERIFY(rw.isOpen());
        QVERIFY(rw.bindBridgedDeliveries(deliveryPath.toStdString()));
        QCOMPARE(pendingOpCount(), 0);
        QCOMPARE(rw.pendingCount(target), 1);
        QCOMPARE(rw.sentCount(target), 0);
        QCOMPARE(rw.pendingCount(other), 2);
        QCOMPARE(rw.totalCount(), 5);
    }
}

void TestListenHistory::bridgedMarkOwedRestoresClearedBridgedAndNativeAndPreservesSent()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString historyPath = dir.filePath(QStringLiteral("history.sqlite"));
    const QString deliveryPath = dir.filePath(QStringLiteral("scrobble-delivery.sqlite"));
    const std::string target = ListenHistoryStore::LastFm;

    ListenHistoryStore store(historyPath.toStdString());
    QVERIFY(store.isOpen());
    const qint64 bridgedPending = store.recordListen(makeTrack("Bridged Pending"), 1000, {target});
    const qint64 bridgedSent = store.recordListen(makeTrack("Bridged Sent"), 2000, {target});
    const qint64 nativePending = store.recordListen(makeTrack("Native Pending"), 3000, {target});
    const qint64 nativeSent = store.recordListen(makeTrack("Native Sent"), 4000, {target});
    QVERIFY(bridgedPending > 0 && bridgedSent > 0 && nativePending > 0 && nativeSent > 0);
    store.markSent(target, {nativeSent});

    {
        ScrobbleDeliveryStore delivery({StoreFixtureFile::at(deliveryPath), ScrobbleDeliveryStore::legacyGeneration});
        QVERIFY(delivery.isOpen());
        QVERIFY(delivery.seedLegacy(bridgedPending, 1000, makeTrack("Bridged Pending"), target, false));
        QVERIFY(delivery.seedLegacy(bridgedSent, 2000, makeTrack("Bridged Sent"), target, true));
    }

    QVERIFY(store.bindBridgedDeliveries(deliveryPath.toStdString()));
    QCOMPARE(store.clearPending(target), 2);
    QCOMPARE(store.pendingCount(target), 0);
    QCOMPARE(store.sentCount(target), 2);

    // Re-queueing all four (plus a duplicate of bridgedPending) must restore
    // only bridgedPending and nativePending once each, preserving both sent rows.
    QCOMPARE(store.markOwed(target, {bridgedPending, bridgedPending, bridgedSent, nativePending, nativeSent}), 2);
    QCOMPARE(store.pendingCount(target), 2);
    QCOMPARE(store.sentCount(target), 2);

    // Repeating markOwed is a no-op.
    QCOMPARE(store.markOwed(target, {bridgedPending, bridgedSent, nativePending, nativeSent}), 0);

    ScrobbleDeliveryStore verify({StoreFixtureFile::at(deliveryPath), ScrobbleDeliveryStore::legacyGeneration});
    QVERIFY(verify.isOpen());
    QCOMPARE(verify.count(target, false), 1);
    QCOMPARE(verify.count(target, true), 1);

    const auto rows = store.historyRows(10);
    QHash<qint64, ListenHistoryStore::HistoryRow> byId;
    for (const auto &row : rows) byId.insert(row.id, row);
    QVERIFY(byId.value(bridgedPending).owedTo(target) && !byId.value(bridgedPending).sentTo(target));
    QVERIFY(byId.value(bridgedSent).owedTo(target) && byId.value(bridgedSent).sentTo(target));
    QVERIFY(byId.value(nativePending).owedTo(target) && !byId.value(nativePending).sentTo(target));
    QVERIFY(byId.value(nativeSent).owedTo(target) && byId.value(nativeSent).sentTo(target));
}

void TestListenHistory::bridgedClearForgetAndReconcileSyncHistoryWalBeforeIntentRetirement()
{
    auto mainSyncLevel = [](const ListenHistoryStore &store) {
        return store.mainSynchronousLevel();
    };
    auto copyDbAndSidecars = [](const QString &srcDb, const QString &dstDb) {
        for (const QString &suffix : {QString(), QStringLiteral("-wal"), QStringLiteral("-shm")}) {
            const QString src = srcDb + suffix;
            const QString dst = dstDb + suffix;
            QFile::remove(dst);
            if (QFile::exists(src) && !QFile::copy(src, dst)) return false;
        }
        return true;
    };

    // 1. Direct clearPending and forgetDestination enable PRAGMA main.synchronous=FULL
    // and produce a durable live WAL snapshot before connection close.
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString historyPath = dir.filePath(QStringLiteral("history.sqlite"));
        const QString deliveryPath = dir.filePath(QStringLiteral("scrobble-delivery.sqlite"));
        const std::string target = "4f32f046-df07-4be8-9d8b-6d7a8e6f1b2c";

        ListenHistoryStore store(historyPath.toStdString());
        QVERIFY(store.isOpen());
        QCOMPARE(mainSyncLevel(store), 1); // NORMAL before bridge binding
        const qint64 bridged = store.recordListen(makeTrack("Bridged"), 1000, {target});
        const qint64 native = store.recordListen(makeTrack("Native"), 2000, {target});
        QVERIFY(bridged > 0 && native > 0);
        {
            ScrobbleDeliveryStore delivery({StoreFixtureFile::at(deliveryPath), ScrobbleDeliveryStore::legacyGeneration});
            QVERIFY(delivery.isOpen());
            QVERIFY(delivery.seedLegacy(bridged, 1000, makeTrack("Bridged"), target, false));
        }
        QVERIFY(store.bindBridgedDeliveries(deliveryPath.toStdString()));
        QCOMPARE(mainSyncLevel(store), 2); // FULL once bridged

        QCOMPARE(store.clearPending(target), 2);
        QCOMPARE(mainSyncLevel(store), 2);

        // Snapshot both DBs and WALs BEFORE closing `store`.
        QTemporaryDir snapDir;
        QVERIFY(snapDir.isValid());
        const QString snapHistory = snapDir.filePath(QStringLiteral("history.sqlite"));
        const QString snapDelivery = snapDir.filePath(QStringLiteral("scrobble-delivery.sqlite"));
        QVERIFY(copyDbAndSidecars(historyPath, snapHistory));
        QVERIFY(copyDbAndSidecars(deliveryPath, snapDelivery));
        {
            ListenHistoryStore ro(snapHistory.toStdString(), ListenHistoryStore::Access::ReadOnly);
            QVERIFY(ro.isOpen());
            QVERIFY(ro.bindBridgedDeliveries(snapDelivery.toStdString()));
            QCOMPARE(ro.pendingCount(target), 0);
            QVERIFY(ro.unsent(target, 10).empty());
        }
    }

    // 2. Batched clearPending and forgetDestination enable FULL sync before beginBatch
    // and sync main before commitBatch retires the pending op intent.
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString historyPath = dir.filePath(QStringLiteral("history.sqlite"));
        const QString deliveryPath = dir.filePath(QStringLiteral("scrobble-delivery.sqlite"));
        const std::string target = "4f32f046-df07-4be8-9d8b-6d7a8e6f1b2c";
        {
            ListenHistoryStore seed(historyPath.toStdString());
            QVERIFY(seed.isOpen());
            const qint64 bridged = seed.recordListen(makeTrack("Bridged"), 1000, {target});
            const qint64 native = seed.recordListen(makeTrack("Native"), 2000, {target});
            QVERIFY(bridged > 0 && native > 0);
            ScrobbleDeliveryStore delivery({StoreFixtureFile::at(deliveryPath), ScrobbleDeliveryStore::legacyGeneration});
            QVERIFY(delivery.isOpen());
            QVERIFY(delivery.seedLegacy(bridged, 1000, makeTrack("Bridged"), target, false));
        }

        ListenHistoryStore writer(historyPath.toStdString());
        QVERIFY(writer.isOpen());
        writer.setBridgedDeliveriesPath(deliveryPath.toStdString());
        QCOMPARE(mainSyncLevel(writer), 2);
        QVERIFY(writer.beginBatch());
        QCOMPARE(mainSyncLevel(writer), 2);
        QCOMPARE(writer.forgetDestination(target), 3);
        QVERIFY(writer.commitBatch());
        QCOMPARE(mainSyncLevel(writer), 2);

        QTemporaryDir snapDir;
        QVERIFY(snapDir.isValid());
        const QString snapHistory = snapDir.filePath(QStringLiteral("history.sqlite"));
        const QString snapDelivery = snapDir.filePath(QStringLiteral("scrobble-delivery.sqlite"));
        QVERIFY(copyDbAndSidecars(historyPath, snapHistory));
        QVERIFY(copyDbAndSidecars(deliveryPath, snapDelivery));
        {
            ListenHistoryStore ro(snapHistory.toStdString(), ListenHistoryStore::Access::ReadOnly);
            QVERIFY(ro.isOpen());
            QVERIFY(ro.bindBridgedDeliveries(snapDelivery.toStdString()));
            QCOMPARE(ro.pendingCount(target), 0);
            QCOMPARE(ro.sentCount(target), 0);
        }
    }

    // 3. Reconciliation on reopen uses PRAGMA main.synchronous=FULL before retiring the intent.
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString historyPath = dir.filePath(QStringLiteral("history.sqlite"));
        const QString deliveryPath = dir.filePath(QStringLiteral("scrobble-delivery.sqlite"));
        const std::string target = "4f32f046-df07-4be8-9d8b-6d7a8e6f1b2c";
        qint64 native = 0;
        {
            ListenHistoryStore seed(historyPath.toStdString());
            QVERIFY(seed.isOpen());
            native = seed.recordListen(makeTrack("Native"), 1000, {target});
            QVERIFY(native > 0);
            ScrobbleDeliveryStore delivery({StoreFixtureFile::at(deliveryPath), ScrobbleDeliveryStore::legacyGeneration});
            QVERIFY(delivery.isOpen());
        }
        {
            auto db = SqliteDb::open(deliveryPath.toStdString(), rawOpenOptions());
            QVERIFY(db.has_value());
            auto q = db->prepare(
                "INSERT INTO scrobble_bridge_pending_op(op_id, kind, destination_id, cutoff_listen_id) "
                "VALUES('op-sync-1', 'clear_pending', ?, ?)");
            QVERIFY(q.has_value());
            q->bind(1, target);
            q->bind(2, native);
            QVERIFY(q->exec().has_value());
        }

        ListenHistoryStore reopened(historyPath.toStdString());
        QVERIFY(reopened.isOpen());
        QVERIFY(reopened.bindBridgedDeliveries(deliveryPath.toStdString()));
        QCOMPARE(mainSyncLevel(reopened), 2);
        QCOMPARE(reopened.pendingCount(target), 0);
    }
}

void TestListenHistory::bridgedMixedMarkOwedRecoversCompleteSelectionAfterInterruption()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString historyPath = dir.filePath(QStringLiteral("history.sqlite"));
    const QString deliveryPath = dir.filePath(QStringLiteral("scrobble-delivery.sqlite"));
    const std::string target = ListenHistoryStore::LastFm;

    qint64 bridged = 0;
    qint64 native = 0;
    {
        ListenHistoryStore seed(historyPath.toStdString());
        QVERIFY(seed.isOpen());
        bridged = seed.recordListen(makeTrack("Bridged"), 1000, {target});
        native = seed.recordListen(makeTrack("Native"), 2000, {target});
        QVERIFY(bridged > 0 && native > 0);
        ScrobbleDeliveryStore delivery({StoreFixtureFile::at(deliveryPath), ScrobbleDeliveryStore::legacyGeneration});
        QVERIFY(delivery.isOpen());
        QVERIFY(delivery.seedLegacy(bridged, 1000, makeTrack("Bridged"), target, false));
        QVERIFY(seed.bindBridgedDeliveries(deliveryPath.toStdString()));
        QCOMPARE(seed.clearPending(target), 2);
        QCOMPARE(seed.pendingCount(target), 0);
    }

    auto pendingOpCount = [&](const QString &table) {
        return countSqlOn(deliveryPath, QStringLiteral("SELECT COUNT(*) FROM ") + table);
    };

    // Simulate interruption / EIO on history.sqlite-wal after Phase 1 committed
    // adopted.scrobble_delivery + durable mark_owed intent: rolling back the
    // history batch leaves main without native's delivery row while the intent
    // remains durable in scrobble-delivery.sqlite.
    {
        ListenHistoryStore writer(historyPath.toStdString());
        QVERIFY(writer.isOpen());
        writer.setBridgedDeliveriesPath(deliveryPath.toStdString());
        QVERIFY(writer.beginBatch());
        QCOMPARE(writer.markOwed(target, {bridged, native}), 2);
        writer.rollbackBatch();
    }
    QCOMPARE(pendingOpCount(QStringLiteral("scrobble_bridge_pending_op")), 1);
    QCOMPARE(pendingOpCount(QStringLiteral("scrobble_bridge_pending_listen")), 2);

    // Read-only reopen sees the complete selected set (both bridged and native).
    {
        ListenHistoryStore ro(historyPath.toStdString(), ListenHistoryStore::Access::ReadOnly);
        QVERIFY(ro.isOpen());
        QVERIFY(ro.bindBridgedDeliveries(deliveryPath.toStdString()));
        QCOMPARE(ro.pendingCount(target), 2);
        const auto nativeUnsent = ro.unsent(target, 10);
        QCOMPARE(nativeUnsent.size(), std::size_t(1));
        QCOMPARE(nativeUnsent.front().id, native);

        const auto rows = ro.historyRows(10);
        QHash<qint64, ListenHistoryStore::HistoryRow> byId;
        for (const auto &row : rows) byId.insert(row.id, row);
        QVERIFY(byId.value(bridged).owedTo(target) && !byId.value(bridged).sentTo(target));
        QVERIFY(byId.value(native).owedTo(target) && !byId.value(native).sentTo(target));
    }

    // Read-write reopen reconciles main, retires the mark_owed intent, and
    // preserves both listens as pending.
    {
        ListenHistoryStore rw(historyPath.toStdString());
        QVERIFY(rw.isOpen());
        QVERIFY(rw.bindBridgedDeliveries(deliveryPath.toStdString()));
        QCOMPARE(pendingOpCount(QStringLiteral("scrobble_bridge_pending_op")), 0);
        QCOMPARE(pendingOpCount(QStringLiteral("scrobble_bridge_pending_listen")), 0);
        QCOMPARE(rw.pendingCount(target), 2);
        const auto nativeUnsent = rw.unsent(target, 10);
        QCOMPARE(nativeUnsent.size(), std::size_t(1));
        QCOMPARE(nativeUnsent.front().id, native);
    }
}

void TestListenHistory::bridgedSurvivingClearIntentBlocksLaterMarkOwedUntilRetired()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString historyPath = dir.filePath(QStringLiteral("history.sqlite"));
    const QString deliveryPath = dir.filePath(QStringLiteral("scrobble-delivery.sqlite"));
    const std::string target = ListenHistoryStore::LastFm;

    qint64 bridged = 0;
    qint64 native = 0;
    {
        ListenHistoryStore seed(historyPath.toStdString());
        QVERIFY(seed.isOpen());
        bridged = seed.recordListen(makeTrack("Bridged"), 1000, {target});
        native = seed.recordListen(makeTrack("Native"), 2000, {target});
        QVERIFY(bridged > 0 && native > 0);
        ScrobbleDeliveryStore delivery({StoreFixtureFile::at(deliveryPath), ScrobbleDeliveryStore::legacyGeneration});
        QVERIFY(delivery.isOpen());
        QVERIFY(delivery.seedLegacy(bridged, 1000, makeTrack("Bridged"), target, false));
    }

    auto execDelivery = [&](const QString &sql) {
        return execSqlOn(deliveryPath, sql);
    };

    // Block deletion of scrobble_bridge_pending_op so clearPending leaves its
    // clear_pending intent unretired.
    QVERIFY(execDelivery(QStringLiteral(
        "CREATE TRIGGER reject_pending_op_delete BEFORE DELETE ON scrobble_bridge_pending_op "
        "BEGIN SELECT RAISE(ABORT, 'retire blocked'); END")));

    {
        ListenHistoryStore store(historyPath.toStdString());
        QVERIFY(store.isOpen());
        QVERIFY(store.bindBridgedDeliveries(deliveryPath.toStdString()));
        QCOMPARE(store.clearPending(target), 2);
        QCOMPARE(store.pendingCount(target), 0);

        // Subsequent markOwed must fail while the earlier clear intent cannot retire.
        QCOMPARE(store.markOwed(target, {bridged, native}), -1);
    }

    // Batched writer markOwed must also fail while the stale clear intent cannot retire.
    {
        ListenHistoryStore writer(historyPath.toStdString());
        QVERIFY(writer.isOpen());
        writer.setBridgedDeliveriesPath(deliveryPath.toStdString());
        QVERIFY(writer.beginBatch());
        QCOMPARE(writer.markOwed(target, {bridged, native}), -1);
        writer.rollbackBatch();
    }

    // Reopening read-write cannot report bound while retirement is blocked.
    {
        ListenHistoryStore blocked(historyPath.toStdString());
        QVERIFY(blocked.isOpen());
        QVERIFY(!blocked.bindBridgedDeliveries(deliveryPath.toStdString()));
    }

    // Lift the trigger: recovery retires the stale clear intent cleanly and
    // subsequent markOwed survives all future read-write and read-only binds.
    QVERIFY(execDelivery(QStringLiteral("DROP TRIGGER reject_pending_op_delete")));

    {
        ListenHistoryStore writer(historyPath.toStdString());
        QVERIFY(writer.isOpen());
        writer.setBridgedDeliveriesPath(deliveryPath.toStdString());
        QVERIFY(writer.beginBatch());
        QCOMPARE(writer.markOwed(target, {bridged, native}), 2);
        QVERIFY(writer.commitBatch());
    }

    {
        ListenHistoryStore rw(historyPath.toStdString());
        QVERIFY(rw.isOpen());
        QVERIFY(rw.bindBridgedDeliveries(deliveryPath.toStdString()));
        QCOMPARE(rw.pendingCount(target), 2);
        const auto nativeUnsent = rw.unsent(target, 10);
        QCOMPARE(nativeUnsent.size(), std::size_t(1));
        QCOMPARE(nativeUnsent.front().id, native);
    }
    {
        ListenHistoryStore ro(historyPath.toStdString(), ListenHistoryStore::Access::ReadOnly);
        QVERIFY(ro.isOpen());
        QVERIFY(ro.bindBridgedDeliveries(deliveryPath.toStdString()));
        QCOMPARE(ro.pendingCount(target), 2);
        const auto nativeUnsent = ro.unsent(target, 10);
        QCOMPARE(nativeUnsent.size(), std::size_t(1));
        QCOMPARE(nativeUnsent.front().id, native);
    }
}

void TestListenHistory::bridgedMultiDestinationClearPendingRollsBackAllOnSecondDestinationFailure()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString historyPath = dir.filePath(QStringLiteral("history.sqlite"));
    const QString deliveryPath = dir.filePath(QStringLiteral("scrobble-delivery.sqlite"));
    const std::string lastFm = ListenHistoryStore::LastFm;
    const std::string lb = ListenHistoryStore::ListenBrainz;

    {
        ListenHistoryStore seed(historyPath.toStdString());
        QVERIFY(seed.isOpen());
        const qint64 l1 = seed.recordListen(makeTrack("One"), 1000, {lastFm, lb});
        const qint64 l2 = seed.recordListen(makeTrack("Two"), 2000, {lastFm, lb});
        QVERIFY(l1 > 0 && l2 > 0);
        seed.markSent(lb, {l1});
        ScrobbleDeliveryStore delivery({StoreFixtureFile::at(deliveryPath), ScrobbleDeliveryStore::legacyGeneration});
        QVERIFY(delivery.isOpen());
        QVERIFY(delivery.seedLegacy(l1, 1000, makeTrack("One"), lastFm, false));
        QVERIFY(delivery.seedLegacy(l1, 1000, makeTrack("One"), lb, true));
        QVERIFY(delivery.seedLegacy(l2, 2000, makeTrack("Two"), lb, false));
    }

    auto execDelivery = [&](const QString &sql) {
        return execSqlOn(deliveryPath, sql);
    };

    QVERIFY(execDelivery(QStringLiteral(
        "CREATE TRIGGER reject_lb_update BEFORE UPDATE ON scrobble_delivery "
        "WHEN OLD.destination_id = 'listenbrainz' "
        "BEGIN SELECT RAISE(ABORT, 'second destination rejected'); END")));

    ListenHistoryStore store(historyPath.toStdString());
    QVERIFY(store.isOpen());
    QVERIFY(store.bindBridgedDeliveries(deliveryPath.toStdString()));
    QCOMPARE(store.pendingCount(lastFm), 2);
    QCOMPARE(store.pendingCount(lb), 1);
    QCOMPARE(store.sentCount(lb), 1);

    // Clearing both destinations together must fail atomically with zero
    // pending listens cleared for either Last.fm or ListenBrainz.
    QCOMPARE(store.clearPending(std::vector<std::string>{lastFm, lb}), -1);
    QCOMPARE(store.pendingCount(lastFm), 2);
    QCOMPARE(store.pendingCount(lb), 1);
    QCOMPARE(store.sentCount(lb), 1);

    QVERIFY(execDelivery(QStringLiteral("DROP TRIGGER reject_lb_update")));
    QCOMPARE(store.clearPending(std::vector<std::string>{lastFm, lb}), 3);
    QCOMPARE(store.pendingCount(lastFm), 0);
    QCOMPARE(store.pendingCount(lb), 0);
    QCOMPARE(store.sentCount(lb), 1);
}

void TestListenHistory::scrobbleQueueRetriesAfterTemporaryReconciliationFailure()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString historyPath = dir.filePath(QStringLiteral("history.sqlite"));
    const QString deliveryPath = dir.filePath(QStringLiteral("scrobble-delivery.sqlite"));
    const std::string target = ListenHistoryStore::ListenBrainz;

    qint64 second = 0;
    {
        ListenHistoryStore seed(historyPath.toStdString());
        QVERIFY(seed.isOpen());
        QVERIFY(seed.recordListen(makeTrack("One"), 1000, {target}) > 0);
        second = seed.recordListen(makeTrack("Two"), 2000, {target});
        QVERIFY(second > 0);
        ScrobbleDeliveryStore delivery({StoreFixtureFile::at(deliveryPath), ScrobbleDeliveryStore::legacyGeneration});
        QVERIFY(delivery.isOpen());
    }
    {
        auto db = SqliteDb::open(deliveryPath.toStdString(), rawOpenOptions());
        QVERIFY(db.has_value());
        auto q = db->prepare(
            "INSERT INTO scrobble_bridge_pending_op(op_id, kind, destination_id, cutoff_listen_id) "
            "VALUES('op-queue-1', 'clear_pending', ?, ?)");
        QVERIFY(q.has_value());
        q->bind(1, target);
        q->bind(2, second);
        QVERIFY(q->exec().has_value());
    }
    auto execHistory = [&](const QString &sql) {
        return execSqlOn(historyPath, sql);
    };

    QVERIFY(execHistory(QStringLiteral(
        "CREATE TRIGGER reject_queue_replay_delete BEFORE DELETE ON listen_deliveries "
        "BEGIN SELECT RAISE(ABORT, 'temporary replay refusal'); END")));

    const StoreFile legacyFile = StoreFixtureFile::at(historyPath);
    const ScrobbleDeliveryPath deliverySpec{StoreFixtureFile::at(deliveryPath), {}, /*legacyBridge=*/true};
    ScrobbleQueue queue;
    queue.select(legacyFile, deliverySpec);
    QVERIFY(!queue.isOpen());

    // Lift the fault and record a third listen; reselecting the exact same
    // paths on the existing ScrobbleQueue must retry, reconcile, and reopen.
    QVERIFY(execHistory(QStringLiteral("DROP TRIGGER reject_queue_replay_delete")));
    qint64 third = 0;
    {
        ListenHistoryStore extra(historyPath.toStdString());
        QVERIFY(extra.isOpen());
        third = extra.recordListen(makeTrack("Three"), 3000, {target});
        QVERIFY(third > 0);
    }

    queue.select(legacyFile, deliverySpec);
    QVERIFY(queue.isOpen());
    QCOMPARE(queue.pendingCount(target), 1);
    const auto deliverable = queue.unsent(target, 10);
    QCOMPARE(deliverable.size(), std::size_t(1));
    QCOMPARE(deliverable.front().id, std::to_string(third));
}

void TestListenHistory::bridgedConcurrentReconcileAndMarkOwedDoNotEraseRequeue()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString historyPath = dir.filePath(QStringLiteral("history.sqlite"));
    const QString deliveryPath = dir.filePath(QStringLiteral("scrobble-delivery.sqlite"));
    const std::string target = ListenHistoryStore::LastFm;

    qint64 bridged = 0;
    qint64 native = 0;
    ListenHistoryStore writer(historyPath.toStdString());
    QVERIFY(writer.isOpen());
    bridged = writer.recordListen(makeTrack("Bridged"), 1001, {target});
    native = writer.recordListen(makeTrack("Native"), 1002, {target});
    QVERIFY(bridged > 0 && native > 0);
    {
        ScrobbleDeliveryStore delivery({StoreFixtureFile::at(deliveryPath), ScrobbleDeliveryStore::legacyGeneration});
        QVERIFY(delivery.isOpen());
        QVERIFY(delivery.seedLegacy(bridged, 1001, makeTrack("Bridged"), target, false));
    }
    writer.setBridgedDeliveriesPath(deliveryPath.toStdString());

    auto execSql = [](const QString &dbPath, const QString &sql) {
        return execSqlOn(dbPath, sql);
    };

    // Leave an unretired clear_pending intent in delivery.sqlite while history
    // still has the native row so the concurrent queue reconciler must execute
    // a write on history.sqlite.
    QVERIFY(execSql(deliveryPath, QStringLiteral(
        "CREATE TRIGGER hold_retire BEFORE DELETE ON scrobble_bridge_pending_op "
        "BEGIN SELECT RAISE(ABORT, 'hold'); END")));
    QCOMPARE(writer.clearPending(target), 2);
    QVERIFY(execSql(deliveryPath, QStringLiteral("DROP TRIGGER hold_retire")));
    QVERIFY(execSql(historyPath, QStringLiteral(
        "INSERT OR IGNORE INTO listen_deliveries(listen_id, destination_id, sent) VALUES(%1, '%2', 0)")
                        .arg(native).arg(QString::fromStdString(target))));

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
        ListenHistoryStore queueHistory(historyPath.toStdString());
        opened.arrive_and_wait();
        deliveryLocked.arrive_and_wait();
        if (queueHistory.isOpen()) {
            uploaderBound = queueHistory.bindBridgedDeliveries(deliveryPath.toStdString());
        }
        uploaderDone.store(true);
    });

    std::atomic<bool> writerDone{false};
    int writerCount = -1;
    bool writerCommitted = false;
    std::jthread requeuer([&] {
        ListenHistoryStore concurrentWriter(historyPath.toStdString());
        concurrentWriter.setBridgedDeliveriesPath(deliveryPath.toStdString());
        opened.arrive_and_wait();
        startWriter.arrive_and_wait();
        if (concurrentWriter.isOpen() && concurrentWriter.beginBatch()) {
            writerCount = concurrentWriter.markOwed(target, {bridged, native});
            writerCommitted = writerCount == 2 && concurrentWriter.commitBatch();
        }
        writerDone.store(true);
    });

    opened.arrive_and_wait();

    auto delLock = SqliteDb::open(deliveryPath.toStdString(), rawOpenOptions());
    QVERIFY(delLock.has_value());
    const auto closeDelLock = qScopeGuard([&] {
        if (delLock && delLock->isOpen()) {
            (void)delLock->exec("ROLLBACK");
            delLock->close();
        }
    });
    QVERIFY(delLock->exec("BEGIN IMMEDIATE").has_value());
    deliveryLocked.arrive_and_wait();

    // Wait until the uploader thread holds history.sqlite's write lock (proving
    // main -> adopted lock order) while waiting on delivery.sqlite.
    const auto historyWriteLocked = [&] {
        return isWriteLocked(historyPath);
    };
    QTRY_VERIFY_WITH_TIMEOUT(historyWriteLocked(), 5000);
    QVERIFY(!uploaderDone.load());

    // Release the concurrent History writer requeue while the uploader holds
    // main mid-reconcile. Global main -> adopted ordering holds the writer
    // cleanly behind the uploader's replay and retirement.
    startWriter.arrive_and_wait();
    QTest::qWait(100);
    QVERIFY(!writerDone.load());

    // Release delivery.sqlite so the uploader finishes replay + retirement and
    // the writer then commits the requeue cleanly without losing native.
    QVERIFY(delLock->exec("ROLLBACK").has_value());
    delLock->close();

    uploader.join();
    requeuer.join();

    QVERIFY(uploaderBound);
    QCOMPARE(writerCount, 2);
    QVERIFY(writerCommitted);

    ListenHistoryStore ro(historyPath.toStdString(), ListenHistoryStore::Access::ReadOnly);
    QVERIFY(ro.isOpen());
    QVERIFY(ro.bindBridgedDeliveries(deliveryPath.toStdString()));
    QCOMPARE(ro.pendingCount(target), 2);
    const auto nativeUnsent = ro.unsent(target, 10);
    QCOMPARE(nativeUnsent.size(), std::size_t(1));
    QCOMPARE(nativeUnsent.front().id, native);

    ScrobbleQueue reopened;
    reopened.select(StoreFixtureFile::at(historyPath), {StoreFixtureFile::at(deliveryPath), {}, true});
    QVERIFY(reopened.isOpen());
    QCOMPARE(reopened.pendingCount(target), 2);
    QCOMPARE(reopened.unsent(target, 10).size(), std::size_t(2));
}

void TestListenHistory::bridgedMarkSentMaterializesPendingMarkOwedAndVerifiesAffectedIds()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString historyPath = dir.filePath(QStringLiteral("history.sqlite"));
    const QString deliveryPath = dir.filePath(QStringLiteral("scrobble-delivery.sqlite"));
    const std::string target = ListenHistoryStore::LastFm;

    ListenHistoryStore writer(historyPath.toStdString());
    QVERIFY(writer.isOpen());
    const qint64 bridged = writer.recordListen(makeTrack("Bridged"), 1001, {target});
    const qint64 native = writer.recordListen(makeTrack("Native"), 1002, {target});
    QVERIFY(bridged > 0 && native > 0);
    {
        ScrobbleDeliveryStore delivery({StoreFixtureFile::at(deliveryPath), ScrobbleDeliveryStore::legacyGeneration});
        QVERIFY(delivery.isOpen());
        QVERIFY(delivery.seedLegacy(bridged, 1001, makeTrack("Bridged"), target, false));
    }
    writer.setBridgedDeliveriesPath(deliveryPath.toStdString());
    QCOMPARE(writer.clearPending(target), 2);

    // Acknowledging an unmaterialized / absent native row must fail instead of
    // returning silent success.
    QVERIFY(!writer.markSent(target, {native}));

    // Open the uploader queue BEFORE the rolled-back mixed markOwed creates a
    // durable mark_owed intent in delivery.sqlite without a materialized main row.
    ScrobbleQueue queue;
    queue.select(StoreFixtureFile::at(historyPath), {StoreFixtureFile::at(deliveryPath), {}, true});
    QVERIFY(queue.isOpen());
    QCOMPARE(queue.unsent(target, 10).size(), std::size_t(0));

    QVERIFY(writer.beginBatch());
    QCOMPARE(writer.markOwed(target, {bridged, native}), 2);
    writer.rollbackBatch();

    const auto projected = queue.unsent(target, 10);
    QCOMPARE(projected.size(), std::size_t(2));

    // While pending-op retirement is blocked, acknowledging the projected native
    // listen must fail rather than reporting false success.
    auto execDelivery = [&](const QString &sql) {
        return execSqlOn(deliveryPath, sql);
    };
    QVERIFY(execDelivery(QStringLiteral(
        "CREATE TRIGGER block_mark_owed_retire BEFORE DELETE ON scrobble_bridge_pending_op "
        "BEGIN SELECT RAISE(ABORT, 'retire blocked'); END")));
    QVERIFY(!queue.markSent(target, {"legacy:" + std::to_string(bridged), std::to_string(native)}));
    QVERIFY(execDelivery(QStringLiteral("DROP TRIGGER block_mark_owed_retire")));

    // Retrying markSent after recovery must materialize native into history,
    // retire the mark_owed intent, and mark both bridged and native sent.
    QVERIFY(queue.markSent(target, {"legacy:" + std::to_string(bridged), std::to_string(native)}));
    QCOMPARE(queue.pendingCount(target), 0);
    QVERIFY(queue.unsent(target, 10).empty());

    ListenHistoryStore reopened(historyPath.toStdString());
    QVERIFY(reopened.isOpen());
    QVERIFY(reopened.bindBridgedDeliveries(deliveryPath.toStdString()));
    QCOMPARE(reopened.pendingCount(target), 0);
    QCOMPARE(reopened.sentCount(target), 2);
}

void TestListenHistory::bridgedBatchedMutationsDoNotDeadlockWithConcurrentReconciler()
{
    enum class Mode { Clear, MarkOwed, Forget };
    for (const Mode mode : {Mode::Clear, Mode::MarkOwed, Mode::Forget}) {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString historyPath = dir.filePath(QStringLiteral("history.sqlite"));
        const QString deliveryPath = dir.filePath(QStringLiteral("scrobble-delivery.sqlite"));
        const std::string dst = ListenHistoryStore::LastFm;

        ListenHistoryStore writer(historyPath.toStdString());
        QVERIFY(writer.isOpen());
        const qint64 bridged = writer.recordListen(makeTrack("Bridged"), 1001, {dst});
        const qint64 native = writer.recordListen(makeTrack("Native"), 1002, {dst});
        QVERIFY(bridged > 0 && native > 0);
        {
            ScrobbleDeliveryStore ledger({StoreFixtureFile::at(deliveryPath), ScrobbleDeliveryStore::legacyGeneration});
            QVERIFY(ledger.isOpen());
            QVERIFY(ledger.seedLegacy(bridged, 1001, makeTrack("Bridged"), dst, false));
        }
        writer.setBridgedDeliveriesPath(deliveryPath.toStdString());
        if (mode == Mode::MarkOwed) {
            QCOMPARE(writer.clearPending(dst), 2);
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
            ListenHistoryStore uploader(historyPath.toStdString());
            const bool initialOk = uploader.isOpen() && uploader.bindBridgedDeliveries(deliveryPath.toStdString());
            ready.arrive_and_wait();
            if (!initialOk) {
                reconcilerError = uploader.lastError();
                reconcilerDone.store(true);
                return;
            }
            startReconcile.arrive_and_wait();
            reconcilerEntered.store(true);
            reconcilerOk = uploader.bindBridgedDeliveries(deliveryPath.toStdString());
            reconcilerError = uploader.lastError();
            reconcilerDone.store(true);
        });

        ready.arrive_and_wait();

        const auto deliveryWriteLocked = [&] {
            return isWriteLocked(deliveryPath);
        };

        QElapsedTimer elapsed;
        elapsed.start();
        QVERIFY(writer.beginBatch());
        const int count = mode == Mode::MarkOwed
            ? writer.markOwed(dst, {bridged, native})
            : mode == Mode::Forget ? writer.forgetDestination(dst)
                                   : writer.clearPending(dst);
        QCOMPARE(count, mode == Mode::Forget ? 3 : 2);

        // Release the second connection right after Phase 1 committed its
        // durable intent on delivery.sqlite and while writer still holds main.
        // Because the reconciler acquires main before adopted, it must wait on
        // main without grabbing delivery.sqlite out of order.
        startReconcile.arrive_and_wait();
        QTRY_VERIFY_WITH_TIMEOUT(reconcilerEntered.load(), 2000);
        QTest::qWait(120);
        QVERIFY(!reconcilerDone.load());
        QVERIFY(!deliveryWriteLocked());

        QVERIFY2(writer.commitBatch(), writer.lastError().c_str());
        other.join();

        QVERIFY2(reconcilerOk, reconcilerError.c_str());
        QVERIFY2(elapsed.elapsed() < 3000, "Lock-order inversion caused a busy timeout");

        ListenHistoryStore ro(historyPath.toStdString(), ListenHistoryStore::Access::ReadOnly);
        QVERIFY(ro.isOpen());
        QVERIFY(ro.bindBridgedDeliveries(deliveryPath.toStdString()));
        QCOMPARE(ro.pendingCount(dst), mode == Mode::MarkOwed ? 2 : 0);
        QCOMPARE(ro.sentCount(dst), 0);

        const int pendingOps = countSqlOn(deliveryPath, QStringLiteral("SELECT COUNT(*) FROM scrobble_bridge_pending_op"));
        QCOMPARE(pendingOps, 0);
    }
}

void TestListenHistory::scrobbleQueueAndStoresEnforceDeliverySettlementContract()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString historyPath = dir.filePath(QStringLiteral("history.sqlite"));
    const QString deliveryPath = dir.filePath(QStringLiteral("scrobble-delivery.sqlite"));
    const std::string dst = ListenHistoryStore::ListenBrainz;
    const Track bridgedTrack = makeTrack("BridgedContract");
    const Track nativeTrack = makeTrack("NativeContract");

    auto execSql = [](const QString &dbPath, const QString &sql) {
        return execSqlOn(dbPath, sql);
    };

    ListenHistoryStore writer(historyPath.toStdString());
    QVERIFY(writer.isOpen());
    const qint64 bridgedId = writer.recordListen(bridgedTrack, 1001, {dst});
    const qint64 nativeId = writer.recordListen(nativeTrack, 1002, {dst});
    const qint64 clearedNativeId = writer.recordListen(makeTrack("ClearedNative"), 1003, {dst});
    QVERIFY(bridgedId > 0 && nativeId > 0 && clearedNativeId > 0);
    {
        ScrobbleDeliveryStore ledger({StoreFixtureFile::at(deliveryPath), ScrobbleDeliveryStore::legacyGeneration});
        QVERIFY(ledger.isOpen());
        QVERIFY(ledger.seedLegacy(bridgedId, 1001, bridgedTrack, dst, false));
    }

    ScrobbleQueue queue;
    queue.select(StoreFixtureFile::at(historyPath), {StoreFixtureFile::at(deliveryPath), {}, true});
    QVERIFY(queue.isOpen());

    // Direct markSent rejects nonexistent bridged and native IDs.
    QVERIFY(!queue.markSent(dst, {"legacy:999999"}));
    QVERIFY(!queue.markSent(dst, {"999999"}));

    // A BEFORE UPDATE OF sent RAISE(IGNORE) trigger on scrobble_delivery leaves
    // the obligation unsent; both markSent and settleDelivered must report failure.
    QVERIFY(execSql(deliveryPath, QStringLiteral(
        "CREATE TRIGGER ignore_delivery_sent BEFORE UPDATE OF sent ON scrobble_delivery "
        "BEGIN SELECT RAISE(IGNORE); END")));
    QVERIFY(!queue.markSent(dst, {"legacy:" + std::to_string(bridgedId)}));
    int settledCount = -1;
    QCOMPARE(queue.settleDelivered(dst, {"legacy:" + std::to_string(bridgedId)}, &settledCount),
             DeliverySettlement::Failed);
    QCOMPARE(settledCount, 0);
    QVERIFY(execSql(deliveryPath, QStringLiteral("DROP TRIGGER ignore_delivery_sent")));

    // After removing the trigger, settlement marks the bridged row sent, and a
    // repeat settlement reports ClearedOrAlreadySent while markSent stays true.
    QCOMPARE(queue.settleDelivered(dst, {"legacy:" + std::to_string(bridgedId)}, &settledCount),
             DeliverySettlement::Settled);
    QCOMPARE(settledCount, 1);
    QCOMPARE(queue.settleDelivered(dst, {"legacy:" + std::to_string(bridgedId)}, &settledCount),
             DeliverySettlement::ClearedOrAlreadySent);
    QCOMPARE(settledCount, 0);
    QVERIFY(queue.markSent(dst, {"legacy:" + std::to_string(bridgedId)}));

    // A BEFORE UPDATE OF sent RAISE(IGNORE) trigger on listen_deliveries also
    // fails both markSent and settleDelivered on the native store.
    QVERIFY(execSql(historyPath, QStringLiteral(
        "CREATE TRIGGER ignore_history_sent BEFORE UPDATE OF sent ON listen_deliveries "
        "BEGIN SELECT RAISE(IGNORE); END")));
    QVERIFY(!writer.markSent(dst, {nativeId}));
    QCOMPARE(writer.settleDelivered(dst, {nativeId}, &settledCount), DeliverySettlement::Failed);
    QCOMPARE(settledCount, 0);
    QVERIFY(execSql(historyPath, QStringLiteral("DROP TRIGGER ignore_history_sent")));

    // Settle nativeId cleanly, then bind the bridged ledger and clear
    // clearedNativeId; verify settleDelivered distinguishes intentional
    // cancellation from failure on both native and bridged stores.
    QVERIFY(writer.bindBridgedDeliveries(deliveryPath.toStdString()));
    QCOMPARE(writer.settleDelivered(dst, {nativeId}, &settledCount), DeliverySettlement::Settled);
    QCOMPARE(settledCount, 1);
    QCOMPARE(writer.clearPending(dst), 1);
    QVERIFY(!writer.markSent(dst, {clearedNativeId}));
    QCOMPARE(writer.settleDelivered(dst, {clearedNativeId}, &settledCount), DeliverySettlement::ClearedOrAlreadySent);
    QCOMPARE(settledCount, 0);

    // Clear a bridged legacy obligation (ready=0, sent=0) and verify the
    // delivery store rejects strict markSent while settleDelivered reports
    // ClearedOrAlreadySent instead of Failed.
    const qint64 clearedBridgedId = writer.recordListen(makeTrack("ClearedBridged"), 1004, {dst});
    QVERIFY(clearedBridgedId > 0);
    {
        ScrobbleDeliveryStore ledger({StoreFixtureFile::at(deliveryPath), ScrobbleDeliveryStore::legacyGeneration});
        QVERIFY(ledger.isOpen());
        QVERIFY(ledger.seedLegacy(clearedBridgedId, 1004, makeTrack("ClearedBridged"), dst, false));
    }
    QCOMPARE(writer.clearPending(dst), 1);
    const std::string clearedBridgedKey = "legacy:" + std::to_string(clearedBridgedId);
    QVERIFY(!queue.markSent(dst, {clearedBridgedKey}));
    QCOMPARE(queue.settleDelivered(dst, {clearedBridgedKey}, &settledCount), DeliverySettlement::ClearedOrAlreadySent);
    QCOMPARE(settledCount, 0);
}

void TestListenHistory::bridgedRaiseIgnoreTriggersRejectDirectBatchedAndReplayedMutations()
{
    auto execSql = [](const QString &dbPath, const QString &sql) {
        return execSqlOn(dbPath, sql);
    };
    auto countSql = [](const QString &dbPath, const QString &sql) {
        return countSqlOn(dbPath, sql);
    };

    // (a) Direct and batched forgetDestination, clearPending, and mixed markOwed
    // must reject RAISE(IGNORE) triggers on main.listen_deliveries without
    // publishing Phase 1 or retiring any intent.
    for (const bool batched : {false, true}) {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString historyPath = dir.filePath(QStringLiteral("history.sqlite"));
        const QString deliveryPath = dir.filePath(QStringLiteral("scrobble-delivery.sqlite"));
        const std::string dst = "4f32f046-df07-4be8-9d8b-6d7a8e6f1b2c";

        ListenHistoryStore store(historyPath.toStdString());
        QVERIFY(store.isOpen());
        const qint64 bridgedSent = store.recordListen(makeTrack("BridgedSent"), 1001, {dst});
        const qint64 bridgedPending = store.recordListen(makeTrack("BridgedPending"), 1002, {dst});
        const qint64 nativePending = store.recordListen(makeTrack("NativePending"), 1003, {dst});
        QVERIFY(bridgedSent > 0 && bridgedPending > 0 && nativePending > 0);
        {
            ScrobbleDeliveryStore ledger({StoreFixtureFile::at(deliveryPath), ScrobbleDeliveryStore::legacyGeneration});
            QVERIFY(ledger.isOpen());
            QVERIFY(ledger.seedLegacy(bridgedSent, 1001, makeTrack("BridgedSent"), dst, true));
            QVERIFY(ledger.seedLegacy(bridgedPending, 1002, makeTrack("BridgedPending"), dst, false));
        }
        QVERIFY(store.bindBridgedDeliveries(deliveryPath.toStdString()));

        // 1. forgetDestination with BEFORE DELETE RAISE(IGNORE)
        QVERIFY(execSql(historyPath, QStringLiteral(
            "CREATE TRIGGER skip_forget BEFORE DELETE ON listen_deliveries BEGIN SELECT RAISE(IGNORE); END")));
        if (batched) QVERIFY(store.beginBatch());
        QCOMPARE(store.forgetDestination(dst), -1);
        if (batched) store.rollbackBatch();
        QVERIFY(execSql(historyPath, QStringLiteral("DROP TRIGGER skip_forget")));

        QCOMPARE(countSql(deliveryPath, QStringLiteral("SELECT COUNT(*) FROM scrobble_bridge_pending_op")), 0);
        QCOMPARE(store.pendingCount(dst), 2);
        QCOMPARE(store.sentCount(dst), 1);

        // 2. clearPending with BEFORE DELETE RAISE(IGNORE)
        QVERIFY(execSql(historyPath, QStringLiteral(
            "CREATE TRIGGER skip_clear BEFORE DELETE ON listen_deliveries BEGIN SELECT RAISE(IGNORE); END")));
        if (batched) QVERIFY(store.beginBatch());
        QCOMPARE(store.clearPending(dst), -1);
        if (batched) store.rollbackBatch();
        QVERIFY(execSql(historyPath, QStringLiteral("DROP TRIGGER skip_clear")));

        QCOMPARE(countSql(deliveryPath, QStringLiteral("SELECT COUNT(*) FROM scrobble_bridge_pending_op")), 0);
        QCOMPARE(store.pendingCount(dst), 2);
        QCOMPARE(store.sentCount(dst), 1);

        // Clear cleanly so we can exercise mixed markOwed with BEFORE INSERT RAISE(IGNORE).
        QCOMPARE(store.clearPending(dst), 2);
        QCOMPARE(store.pendingCount(dst), 0);

        // 3. Mixed markOwed with BEFORE INSERT RAISE(IGNORE) on main.listen_deliveries
        QVERIFY(execSql(historyPath, QStringLiteral(
            "CREATE TRIGGER skip_mark_owed BEFORE INSERT ON listen_deliveries BEGIN SELECT RAISE(IGNORE); END")));
        if (batched) QVERIFY(store.beginBatch());
        QCOMPARE(store.markOwed(dst, {bridgedPending, nativePending}), -1);
        if (batched) store.rollbackBatch();
        QVERIFY(execSql(historyPath, QStringLiteral("DROP TRIGGER skip_mark_owed")));

        QCOMPARE(countSql(deliveryPath, QStringLiteral("SELECT COUNT(*) FROM scrobble_bridge_pending_op")), 0);
        QCOMPARE(store.pendingCount(dst), 0);
        QCOMPARE(countSql(deliveryPath, QStringLiteral(
            "SELECT COUNT(*) FROM scrobble_delivery WHERE generation_id='legacy-installation' "
            "AND destination_id='%1' AND sent=0 AND ready=1").arg(QString::fromStdString(dst))), 0);
    }

    // (b) reconcilePendingBridgedOps replay must refuse to retire forget_destination,
    // clear_pending, or mark_owed intents when a RAISE(IGNORE) trigger suppresses
    // the required main.listen_deliveries mutation.
    enum class ReplayKind { Forget, Clear, MarkOwed };
    for (const ReplayKind kind : {ReplayKind::Forget, ReplayKind::Clear, ReplayKind::MarkOwed}) {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString historyPath = dir.filePath(QStringLiteral("history.sqlite"));
        const QString deliveryPath = dir.filePath(QStringLiteral("scrobble-delivery.sqlite"));
        const std::string dst = ListenHistoryStore::LastFm;

        ListenHistoryStore writer(historyPath.toStdString());
        QVERIFY(writer.isOpen());
        const qint64 bridged = writer.recordListen(makeTrack("ReplayBridged"), 2001, {dst});
        const qint64 native = writer.recordListen(makeTrack("ReplayNative"), 2002, {dst});
        QVERIFY(bridged > 0 && native > 0);
        {
            ScrobbleDeliveryStore ledger({StoreFixtureFile::at(deliveryPath), ScrobbleDeliveryStore::legacyGeneration});
            QVERIFY(ledger.isOpen());
            QVERIFY(ledger.seedLegacy(bridged, 2001, makeTrack("ReplayBridged"), dst, false));
        }
        writer.setBridgedDeliveriesPath(deliveryPath.toStdString());

        if (kind == ReplayKind::MarkOwed) {
            QCOMPARE(writer.clearPending(dst), 2);
        }

        // Roll back Phase 2 so Phase 1's durable intent remains pending in delivery.sqlite.
        QVERIFY(writer.beginBatch());
        if (kind == ReplayKind::Forget) {
            QVERIFY(writer.forgetDestination(dst) > 0);
        } else if (kind == ReplayKind::Clear) {
            QCOMPARE(writer.clearPending(dst), 2);
        } else {
            QCOMPARE(writer.markOwed(dst, {bridged, native}), 2);
        }
        writer.rollbackBatch();
        QCOMPARE(countSql(deliveryPath, QStringLiteral("SELECT COUNT(*) FROM scrobble_bridge_pending_op")), 1);

        if (kind == ReplayKind::MarkOwed) {
            QVERIFY(execSql(historyPath, QStringLiteral(
                "CREATE TRIGGER skip_replay BEFORE INSERT ON listen_deliveries "
                "WHEN NEW.listen_id = %1 BEGIN SELECT RAISE(IGNORE); END").arg(native)));
        } else {
            QVERIFY(execSql(historyPath, QStringLiteral(
                "CREATE TRIGGER skip_replay BEFORE DELETE ON listen_deliveries "
                "BEGIN SELECT RAISE(IGNORE); END")));
        }

        {
            ListenHistoryStore reconciler(historyPath.toStdString());
            QVERIFY(reconciler.isOpen());
            QVERIFY(!reconciler.bindBridgedDeliveries(deliveryPath.toStdString()));
        }
        QCOMPARE(countSql(deliveryPath, QStringLiteral("SELECT COUNT(*) FROM scrobble_bridge_pending_op")), 1);

        QVERIFY(execSql(historyPath, QStringLiteral("DROP TRIGGER skip_replay")));

        {
            ListenHistoryStore reconciler(historyPath.toStdString());
            QVERIFY(reconciler.isOpen());
            QVERIFY(reconciler.bindBridgedDeliveries(deliveryPath.toStdString()));
            QCOMPARE(countSql(deliveryPath, QStringLiteral("SELECT COUNT(*) FROM scrobble_bridge_pending_op")), 0);
            if (kind == ReplayKind::MarkOwed) {
                QCOMPARE(reconciler.pendingCount(dst), 2);
                QCOMPARE(countSql(historyPath, QStringLiteral(
                    "SELECT COUNT(*) FROM listen_deliveries WHERE destination_id='%1' AND listen_id=%2 AND sent=0")
                    .arg(QString::fromStdString(dst)).arg(native)), 1);
            } else {
                QCOMPARE(reconciler.pendingCount(dst), 0);
                QCOMPARE(countSql(historyPath, QStringLiteral(
                    "SELECT COUNT(*) FROM listen_deliveries WHERE destination_id='%1' AND listen_id=%2")
                    .arg(QString::fromStdString(dst)).arg(native)), 0);
            }
        }
    }
}

void TestListenHistory::bridgedPhaseOneRejectsSkippedPendingOpAndPendingListenInserts()
{
    auto execSql = [](const QString &dbPath, const QString &sql) {
        return execSqlOn(dbPath, sql);
    };
    auto countSql = [](const QString &dbPath, const QString &sql) {
        return countSqlOn(dbPath, sql);
    };

    for (const bool batched : {false, true}) {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString historyPath = dir.filePath(QStringLiteral("history.sqlite"));
        const QString deliveryPath = dir.filePath(QStringLiteral("scrobble-delivery.sqlite"));
        const std::string dst = ListenHistoryStore::LastFm;

        ListenHistoryStore store(historyPath.toStdString());
        QVERIFY(store.isOpen());
        const qint64 bridged = store.recordListen(makeTrack("P1Bridged"), 4001, {dst});
        const qint64 native = store.recordListen(makeTrack("P1Native"), 4002, {dst});
        QVERIFY(bridged > 0 && native > 0);
        {
            ScrobbleDeliveryStore ledger({StoreFixtureFile::at(deliveryPath), ScrobbleDeliveryStore::legacyGeneration});
            QVERIFY(ledger.isOpen());
            QVERIFY(ledger.seedLegacy(bridged, 4001, makeTrack("P1Bridged"), dst, false));
        }
        QVERIFY(store.bindBridgedDeliveries(deliveryPath.toStdString()));

        // 1. clearPending rejects skipped pending_op header INSERT without publishing adopted ready=0.
        QVERIFY(execSql(deliveryPath, QStringLiteral(
            "CREATE TRIGGER skip_p1_op_ins BEFORE INSERT ON scrobble_bridge_pending_op "
            "BEGIN SELECT RAISE(IGNORE); END")));
        if (batched) QVERIFY(store.beginBatch());
        QCOMPARE(store.clearPending(dst), -1);
        if (batched) store.rollbackBatch();

        QCOMPARE(countSql(deliveryPath, QStringLiteral("SELECT COUNT(*) FROM scrobble_bridge_pending_op")), 0);
        QCOMPARE(store.pendingCount(dst), 2);
        QCOMPARE(countSql(deliveryPath, QStringLiteral(
            "SELECT COUNT(*) FROM scrobble_delivery WHERE generation_id='legacy-installation' "
            "AND destination_id='%1' AND ready=1 AND sent=0").arg(QString::fromStdString(dst))), 1);

        // 2. forgetDestination rejects skipped pending_op header INSERT without deleting adopted rows.
        if (batched) QVERIFY(store.beginBatch());
        QCOMPARE(store.forgetDestination(dst), -1);
        if (batched) store.rollbackBatch();

        QCOMPARE(countSql(deliveryPath, QStringLiteral("SELECT COUNT(*) FROM scrobble_bridge_pending_op")), 0);
        QCOMPARE(store.pendingCount(dst), 2);
        QCOMPARE(countSql(deliveryPath, QStringLiteral(
            "SELECT COUNT(*) FROM scrobble_delivery WHERE destination_id='%1'").arg(QString::fromStdString(dst))), 1);

        QVERIFY(execSql(deliveryPath, QStringLiteral("DROP TRIGGER skip_p1_op_ins")));

        // Clear cleanly so mixed markOwed can exercise both header and member INSERT suppression.
        QCOMPARE(store.clearPending(dst), 2);
        QCOMPARE(store.pendingCount(dst), 0);

        // 3a. Mixed markOwed rejects skipped pending_op header INSERT.
        QVERIFY(execSql(deliveryPath, QStringLiteral(
            "CREATE TRIGGER skip_p1_owed_op BEFORE INSERT ON scrobble_bridge_pending_op "
            "BEGIN SELECT RAISE(IGNORE); END")));
        if (batched) QVERIFY(store.beginBatch());
        QCOMPARE(store.markOwed(dst, {bridged, native}), -1);
        if (batched) store.rollbackBatch();
        QVERIFY(execSql(deliveryPath, QStringLiteral("DROP TRIGGER skip_p1_owed_op")));

        QCOMPARE(countSql(deliveryPath, QStringLiteral("SELECT COUNT(*) FROM scrobble_bridge_pending_op")), 0);
        QCOMPARE(countSql(deliveryPath, QStringLiteral("SELECT COUNT(*) FROM scrobble_bridge_pending_listen")), 0);
        QCOMPARE(store.pendingCount(dst), 0);
        QCOMPARE(countSql(deliveryPath, QStringLiteral(
            "SELECT COUNT(*) FROM scrobble_delivery WHERE generation_id='legacy-installation' "
            "AND destination_id='%1' AND ready=1 AND sent=0").arg(QString::fromStdString(dst))), 0);

        // 3b. Mixed markOwed rejects skipped native member INSERT into scrobble_bridge_pending_listen.
        QVERIFY(execSql(deliveryPath, QStringLiteral(
            "CREATE TRIGGER skip_p1_owed_member BEFORE INSERT ON scrobble_bridge_pending_listen "
            "WHEN NEW.listen_id = %1 BEGIN SELECT RAISE(IGNORE); END").arg(native)));
        if (batched) QVERIFY(store.beginBatch());
        QCOMPARE(store.markOwed(dst, {bridged, native}), -1);
        if (batched) store.rollbackBatch();
        QVERIFY(execSql(deliveryPath, QStringLiteral("DROP TRIGGER skip_p1_owed_member")));

        QCOMPARE(countSql(deliveryPath, QStringLiteral("SELECT COUNT(*) FROM scrobble_bridge_pending_op")), 0);
        QCOMPARE(countSql(deliveryPath, QStringLiteral("SELECT COUNT(*) FROM scrobble_bridge_pending_listen")), 0);
        QCOMPARE(store.pendingCount(dst), 0);
        QCOMPARE(countSql(deliveryPath, QStringLiteral(
            "SELECT COUNT(*) FROM scrobble_delivery WHERE generation_id='legacy-installation' "
            "AND destination_id='%1' AND ready=1 AND sent=0").arg(QString::fromStdString(dst))), 0);

        // Control: once triggers are absent, batched mixed markOwed publishes both members and recovers cleanly.
        if (batched) {
            QVERIFY(store.beginBatch());
            QCOMPARE(store.markOwed(dst, {bridged, native}), 2);
            store.rollbackBatch();
            QCOMPARE(countSql(deliveryPath, QStringLiteral("SELECT COUNT(*) FROM scrobble_bridge_pending_op")), 1);
            QCOMPARE(countSql(deliveryPath, QStringLiteral("SELECT COUNT(*) FROM scrobble_bridge_pending_listen")), 2);

            ListenHistoryStore reopened(historyPath.toStdString());
            QVERIFY(reopened.isOpen());
            QVERIFY(reopened.bindBridgedDeliveries(deliveryPath.toStdString()));
            QCOMPARE(countSql(deliveryPath, QStringLiteral("SELECT COUNT(*) FROM scrobble_bridge_pending_op")), 0);
            QCOMPARE(reopened.pendingCount(dst), 2);
        }
    }
}

void TestListenHistory::bridgedReplayForgetPreservesNewerAdoptedGenerationDeliveries()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString historyPath = dir.filePath(QStringLiteral("history.sqlite"));
    const QString deliveryPath = dir.filePath(QStringLiteral("scrobble-delivery.sqlite"));
    const std::string dst = "4f32f046-df07-4be8-9d8b-6d7a8e6f1b2c";

    {
        ListenHistoryStore seed(historyPath.toStdString());
        QVERIFY(seed.isOpen());
        const qint64 bridged = seed.recordListen(makeTrack("OldBridged"), 1001, {dst});
        const qint64 native = seed.recordListen(makeTrack("OldNative"), 1002, {dst});
        QVERIFY(bridged > 0 && native > 0);
        ScrobbleDeliveryStore ledger({StoreFixtureFile::at(deliveryPath), ScrobbleDeliveryStore::legacyGeneration});
        QVERIFY(ledger.isOpen());
        QVERIFY(ledger.seedLegacy(bridged, 1001, makeTrack("OldBridged"), dst, false));
    }

    // Phase 1 commits forget_destination with adopted_applied=1; outer History batch rolls back.
    {
        ListenHistoryStore writer(historyPath.toStdString());
        QVERIFY(writer.isOpen());
        writer.setBridgedDeliveriesPath(deliveryPath.toStdString());
        QVERIFY(writer.beginBatch());
        QVERIFY(writer.forgetDestination(dst) > 0);
        writer.rollbackBatch();
    }

    // Second connection in an adopted generation owes two newer listens and marks one sent.
    const std::string newerSentId = "listen_0123456789abcdef0123456789";
    const std::string newerPendingId = "listen_1123456789abcdef0123456789";
    {
        ScrobbleDeliveryStore adopted({StoreFixtureFile::at(deliveryPath), "adopted-gen-1", true});
        QVERIFY(adopted.isOpen());
        QCOMPARE(adopted.owe({newerSentId, 2001, makeTrack("AdoptedSent")}, {dst}, true), 1);
        QCOMPARE(adopted.owe({newerPendingId, 2002, makeTrack("AdoptedPending")}, {dst}, true), 1);
        QVERIFY(adopted.markSent(dst, {newerSentId}));
        QCOMPARE(adopted.count(dst, false), 1);
        QCOMPARE(adopted.count(dst, true), 1);
    }

    // Third connection binds legacy History: replay retires the forget intent and
    // clears legacy History while preserving both newer adopted-generation deliveries.
    {
        ListenHistoryStore reconciler(historyPath.toStdString());
        QVERIFY(reconciler.isOpen());
        QVERIFY(reconciler.bindBridgedDeliveries(deliveryPath.toStdString()));
        QCOMPARE(reconciler.pendingCount(dst), 0);
        QCOMPARE(reconciler.sentCount(dst), 0);
    }

    ScrobbleDeliveryStore verifyAdopted({StoreFixtureFile::at(deliveryPath), "adopted-gen-1", true});
    QVERIFY(verifyAdopted.isOpen());
    QCOMPARE(verifyAdopted.count(dst, false), 1);
    QCOMPARE(verifyAdopted.count(dst, true), 1);
    const auto unsent = verifyAdopted.unsent(dst, 10);
    QCOMPARE(unsent.size(), std::size_t(1));
    QCOMPARE(unsent.front().id, newerPendingId);
}

void TestListenHistory::bridgedReplayMarkOwedPreservesNewerAdoptedClearPending()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString historyPath = dir.filePath(QStringLiteral("history.sqlite"));
    const QString deliveryPath = dir.filePath(QStringLiteral("scrobble-delivery.sqlite"));
    const std::string dst = ListenHistoryStore::LastFm;

    qint64 bridged = 0;
    qint64 native = 0;
    {
        ListenHistoryStore seed(historyPath.toStdString());
        QVERIFY(seed.isOpen());
        bridged = seed.recordListen(makeTrack("BridgedClear"), 1001, {dst});
        native = seed.recordListen(makeTrack("NativeMaterialize"), 1002, {dst});
        QVERIFY(bridged > 0 && native > 0);
        ScrobbleDeliveryStore ledger({StoreFixtureFile::at(deliveryPath), ScrobbleDeliveryStore::legacyGeneration});
        QVERIFY(ledger.isOpen());
        QVERIFY(ledger.seedLegacy(bridged, 1001, makeTrack("BridgedClear"), dst, false));
        QVERIFY(seed.bindBridgedDeliveries(deliveryPath.toStdString()));
        QCOMPARE(seed.clearPending(dst), 2);
    }

    // Phase 1 commits mixed mark_owed with adopted_applied=1; outer History batch rolls back.
    {
        ListenHistoryStore writer(historyPath.toStdString());
        QVERIFY(writer.isOpen());
        writer.setBridgedDeliveriesPath(deliveryPath.toStdString());
        QVERIFY(writer.beginBatch());
        QCOMPARE(writer.markOwed(dst, {bridged, native}), 2);
        writer.rollbackBatch();
    }

    // Second connection in an adopted generation clears the bridged obligation back to ready=0.
    {
        ScrobbleDeliveryStore adopted({StoreFixtureFile::at(deliveryPath), "adopted-gen-1", true});
        QVERIFY(adopted.isOpen());
        QCOMPARE(adopted.countWithLegacy(dst, false), 1);
        QCOMPARE(adopted.clearPending(dst), 1);
        QCOMPARE(adopted.countWithLegacy(dst, false), 0);
    }

    // Third connection binds legacy History: replay retires the mark_owed intent,
    // materializes the native listen in History, and keeps the adopted bridged row cleared.
    {
        ListenHistoryStore reconciler(historyPath.toStdString());
        QVERIFY(reconciler.isOpen());
        QVERIFY(reconciler.bindBridgedDeliveries(deliveryPath.toStdString()));
        QCOMPARE(reconciler.pendingCount(dst), 1);
        const auto pending = reconciler.unsent(dst, 10);
        QCOMPARE(pending.size(), std::size_t(1));
        QCOMPARE(pending.front().id, native);
    }

    ScrobbleDeliveryStore verifyAdopted({StoreFixtureFile::at(deliveryPath), "adopted-gen-1", true});
    QVERIFY(verifyAdopted.isOpen());
    QCOMPARE(verifyAdopted.countWithLegacy(dst, false), 0);
}

void TestListenHistory::bridgedLegacyMarkOwedRefusesIncompleteMembersAndRecoversCompleteSet()
{
    auto execSql = [](const QString &dbPath, const QString &sql) {
        return execSqlOn(dbPath, sql);
    };
    auto countSql = [](const QString &dbPath, const QString &sql) {
        return countSqlOn(dbPath, sql);
    };

    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString historyPath = dir.filePath(QStringLiteral("history.sqlite"));
    const QString deliveryPath = dir.filePath(QStringLiteral("scrobble-delivery.sqlite"));
    const std::string dst = ListenHistoryStore::LastFm;

    qint64 id1 = 0;
    qint64 id2 = 0;
    qint64 id3 = 0;
    qint64 idSent = 0;
    {
        ListenHistoryStore seed(historyPath.toStdString());
        QVERIFY(seed.isOpen());
        id1 = seed.recordListen(makeTrack("OneBridged"), 1001, {dst});
        idSent = seed.recordListen(makeTrack("AlreadySent"), 1002, {dst});
        id2 = seed.recordListen(makeTrack("TwoNative"), 1003, {dst});
        id3 = seed.recordListen(makeTrack("ThreeNative"), 1004, {dst});
        QVERIFY(id1 > 0 && idSent > 0 && id2 > 0 && id3 > 0);
        QVERIFY(seed.markSent(dst, {idSent}));
        ScrobbleDeliveryStore ledger({StoreFixtureFile::at(deliveryPath), ScrobbleDeliveryStore::legacyGeneration});
        QVERIFY(ledger.isOpen());
        QVERIFY(ledger.seedLegacy(id1, 1001, makeTrack("OneBridged"), dst, false));
        QVERIFY(seed.bindBridgedDeliveries(deliveryPath.toStdString()));
        QCOMPARE(seed.clearPending(dst), 3);
        QCOMPARE(seed.pendingCount(dst), 0);
        QCOMPARE(seed.sentCount(dst), 1);
    }

    // Downgrade scrobble_bridge_pending_op to the legacy 4-column schema and seed
    // an incomplete mark_owed record (cutoff = id3, members = {id1, id3}, missing id2)
    // where adopted.scrobble_delivery already restored id1 to ready=1.
    QVERIFY(execSql(deliveryPath, QStringLiteral("DROP TABLE scrobble_bridge_pending_op")));
    QVERIFY(execSql(deliveryPath, QStringLiteral(R"(CREATE TABLE scrobble_bridge_pending_op(
        op_id TEXT PRIMARY KEY,
        kind TEXT NOT NULL CHECK(kind IN('clear_pending','forget_destination','mark_owed')),
        destination_id TEXT NOT NULL,
        cutoff_listen_id INTEGER NOT NULL) WITHOUT ROWID)")));
    QVERIFY(execSql(deliveryPath, QStringLiteral(
        "UPDATE scrobble_delivery SET ready = 1 WHERE generation_id='legacy-installation' "
        "AND listen_id='legacy:%1' AND destination_id='%2'").arg(id1).arg(QString::fromStdString(dst))));
    QVERIFY(execSql(deliveryPath, QStringLiteral(
        "INSERT INTO scrobble_bridge_pending_op(op_id, kind, destination_id, cutoff_listen_id) "
        "VALUES('op-leg-inc', 'mark_owed', '%1', %2)").arg(QString::fromStdString(dst)).arg(id3)));
    for (qint64 memberId : {id1, id3}) {
        QVERIFY(execSql(deliveryPath, QStringLiteral(
            "INSERT INTO scrobble_bridge_pending_listen(op_id, destination_id, listen_id) "
            "VALUES('op-leg-inc', '%1', %2)").arg(QString::fromStdString(dst)).arg(memberId)));
    }

    // Upgrading the 4-column table keeps legacy columns NULL and refuses the incomplete record.
    {
        ListenHistoryStore blocked(historyPath.toStdString());
        QVERIFY(blocked.isOpen());
        QVERIFY(!blocked.bindBridgedDeliveries(deliveryPath.toStdString()));
    }
    QCOMPARE(countSql(deliveryPath, QStringLiteral("SELECT COUNT(*) FROM scrobble_bridge_pending_op")), 1);
    QCOMPARE(countSql(deliveryPath, QStringLiteral("SELECT COUNT(*) FROM scrobble_bridge_pending_listen")), 2);
    QCOMPARE(countSql(historyPath, QStringLiteral(
        "SELECT COUNT(*) FROM listen_deliveries WHERE destination_id='%1' AND listen_id=%2").arg(QString::fromStdString(dst)).arg(id3)), 0);

    // Complete legacy control: supplying missing id2 accounts for every unsent listen <= cutoff
    // (while already-sent idSent is legitimately omitted) and recovers all three cleanly.
    QVERIFY(execSql(deliveryPath, QStringLiteral(
        "INSERT INTO scrobble_bridge_pending_listen(op_id, destination_id, listen_id) "
        "VALUES('op-leg-inc', '%1', %2)").arg(QString::fromStdString(dst)).arg(id2)));
    {
        ListenHistoryStore recovered(historyPath.toStdString());
        QVERIFY(recovered.isOpen());
        QVERIFY(recovered.bindBridgedDeliveries(deliveryPath.toStdString()));
        QCOMPARE(countSql(deliveryPath, QStringLiteral("SELECT COUNT(*) FROM scrobble_bridge_pending_op")), 0);
        QCOMPARE(countSql(deliveryPath, QStringLiteral("SELECT COUNT(*) FROM scrobble_bridge_pending_listen")), 0);
        QCOMPARE(recovered.pendingCount(dst), 3);
        QCOMPARE(recovered.sentCount(dst), 1);
    }
}

void TestListenHistory::bridgedVerifiedMarkOwedRecoversExplicitSubsetAndRejectsTampering()
{
    auto execSql = [](const QString &dbPath, const QString &sql) {
        return execSqlOn(dbPath, sql);
    };
    auto countSql = [](const QString &dbPath, const QString &sql) {
        return countSqlOn(dbPath, sql);
    };

    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString historyPath = dir.filePath(QStringLiteral("history.sqlite"));
    const QString deliveryPath = dir.filePath(QStringLiteral("scrobble-delivery.sqlite"));
    const std::string dst = ListenHistoryStore::LastFm;

    qint64 id1 = 0;
    qint64 id2 = 0;
    qint64 id3 = 0;
    {
        ListenHistoryStore seed(historyPath.toStdString());
        QVERIFY(seed.isOpen());
        id1 = seed.recordListen(makeTrack("SubOne"), 1001, {dst});
        id2 = seed.recordListen(makeTrack("SubTwoSkipped"), 1002, {dst});
        id3 = seed.recordListen(makeTrack("SubThree"), 1003, {dst});
        QVERIFY(id1 > 0 && id2 > 0 && id3 > 0);
        ScrobbleDeliveryStore ledger({StoreFixtureFile::at(deliveryPath), ScrobbleDeliveryStore::legacyGeneration});
        QVERIFY(ledger.isOpen());
        QVERIFY(ledger.seedLegacy(id1, 1001, makeTrack("SubOne"), dst, false));
        QVERIFY(seed.bindBridgedDeliveries(deliveryPath.toStdString()));
        QCOMPARE(seed.clearPending(dst), 3);
    }

    // Explicitly mark only subset {id1, id3} owed (omitting unsent id2) and roll back Phase 2.
    {
        ListenHistoryStore writer(historyPath.toStdString());
        QVERIFY(writer.isOpen());
        writer.setBridgedDeliveriesPath(deliveryPath.toStdString());
        QVERIFY(writer.beginBatch());
        QCOMPARE(writer.markOwed(dst, {id3, id1}), 2);
        writer.rollbackBatch();
    }

    const QString expectedChecksum = QString::fromLatin1(
        QCryptographicHash::hash(QStringLiteral("%1,%2").arg(id1).arg(id3).toUtf8(),
                                 QCryptographicHash::Sha256).toHex());
    QString opId;
    {
        auto db = SqliteDb::open(deliveryPath.toStdString(), rawOpenOptions());
        QVERIFY(db.has_value());
        auto q = db->prepare(
            "SELECT op_id, adopted_applied, member_count, member_checksum, cutoff_listen_id "
            "FROM scrobble_bridge_pending_op");
        QVERIFY(q.has_value());
        auto step = q->step();
        QVERIFY(step.has_value() && *step);
        opId = QString::fromStdString(q->columnText(0));
        QCOMPARE(q->columnInt(1), 1);
        QCOMPARE(static_cast<qint64>(q->columnInt64(2)), 2);
        QCOMPARE(QString::fromStdString(q->columnText(3)), expectedChecksum);
        QCOMPARE(static_cast<qint64>(q->columnInt64(4)), id3);
    }

    auto assertRefused = [&] {
        ListenHistoryStore blocked(historyPath.toStdString());
        QVERIFY(blocked.isOpen());
        QVERIFY(!blocked.bindBridgedDeliveries(deliveryPath.toStdString()));
        QCOMPARE(countSql(deliveryPath, QStringLiteral("SELECT COUNT(*) FROM scrobble_bridge_pending_op")), 1);
    };

    // 1. Tampered member_count refuses and preserves intent.
    QVERIFY(execSql(deliveryPath, QStringLiteral(
        "UPDATE scrobble_bridge_pending_op SET member_count = 3 WHERE op_id = '%1'").arg(opId)));
    assertRefused();
    QVERIFY(execSql(deliveryPath, QStringLiteral(
        "UPDATE scrobble_bridge_pending_op SET member_count = 2 WHERE op_id = '%1'").arg(opId)));

    // 2. Tampered member_checksum refuses and preserves intent.
    QVERIFY(execSql(deliveryPath, QStringLiteral(
        "UPDATE scrobble_bridge_pending_op SET member_checksum = 'deadbeef' WHERE op_id = '%1'").arg(opId)));
    assertRefused();
    QVERIFY(execSql(deliveryPath, QStringLiteral(
        "UPDATE scrobble_bridge_pending_op SET member_checksum = '%1' WHERE op_id = '%2'")
        .arg(expectedChecksum, opId)));

    // 3. Deleted member row refuses and preserves intent.
    QVERIFY(execSql(deliveryPath, QStringLiteral(
        "DELETE FROM scrobble_bridge_pending_listen WHERE op_id = '%1' AND listen_id = %2").arg(opId).arg(id1)));
    assertRefused();
    QVERIFY(execSql(deliveryPath, QStringLiteral(
        "INSERT INTO scrobble_bridge_pending_listen(op_id, destination_id, listen_id) "
        "VALUES('%1', '%2', %3)").arg(opId, QString::fromStdString(dst)).arg(id1)));

    // 4. Invalid adopted_applied refuses and preserves intent.
    QVERIFY(execSql(deliveryPath, QStringLiteral(
        "UPDATE scrobble_bridge_pending_op SET adopted_applied = 0 WHERE op_id = '%1'").arg(opId)));
    assertRefused();
    QVERIFY(execSql(deliveryPath, QStringLiteral(
        "UPDATE scrobble_bridge_pending_op SET adopted_applied = 1 WHERE op_id = '%1'").arg(opId)));

    // Untampered verified subset recovers {id1, id3} cleanly while leaving id2 unqueued.
    {
        ListenHistoryStore recovered(historyPath.toStdString());
        QVERIFY(recovered.isOpen());
        QVERIFY(recovered.bindBridgedDeliveries(deliveryPath.toStdString()));
        QCOMPARE(countSql(deliveryPath, QStringLiteral("SELECT COUNT(*) FROM scrobble_bridge_pending_op")), 0);
        QCOMPARE(countSql(deliveryPath, QStringLiteral("SELECT COUNT(*) FROM scrobble_bridge_pending_listen")), 0);
        QCOMPARE(recovered.pendingCount(dst), 2);
        const auto nativePending = recovered.unsent(dst, 10);
        QCOMPARE(nativePending.size(), std::size_t(1));
        QCOMPARE(nativePending.front().id, id3);
        QCOMPARE(countSql(historyPath, QStringLiteral(
            "SELECT COUNT(*) FROM listen_deliveries WHERE destination_id='%1' AND listen_id=%2").arg(QString::fromStdString(dst)).arg(id2)), 0);
    }
}

void TestListenHistory::bridgedLegacyIntentsRefuseUnappliedAdoptedStateWithoutOverwriting()
{
    auto execSql = [](const QString &dbPath, const QString &sql) {
        return execSqlOn(dbPath, sql);
    };
    auto countSql = [](const QString &dbPath, const QString &sql) {
        return countSqlOn(dbPath, sql);
    };

    const std::string dst = ListenHistoryStore::LastFm;

    // 1. Legacy clear_pending where adopted still has ready=1, sent=0 must refuse
    // without modifying adopted.scrobble_delivery or retiring the intent.
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString historyPath = dir.filePath(QStringLiteral("history.sqlite"));
        const QString deliveryPath = dir.filePath(QStringLiteral("scrobble-delivery.sqlite"));

        ListenHistoryStore seed(historyPath.toStdString());
        QVERIFY(seed.isOpen());
        const qint64 bridged = seed.recordListen(makeTrack("LegClrBr"), 1001, {dst});
        const qint64 native = seed.recordListen(makeTrack("LegClrNat"), 1002, {dst});
        QVERIFY(bridged > 0 && native > 0);
        {
            ScrobbleDeliveryStore ledger({StoreFixtureFile::at(deliveryPath), ScrobbleDeliveryStore::legacyGeneration});
            QVERIFY(ledger.isOpen());
            QVERIFY(ledger.seedLegacy(bridged, 1001, makeTrack("LegClrBr"), dst, false));
        }
        QVERIFY(execSql(deliveryPath, QStringLiteral(
            "INSERT INTO scrobble_bridge_pending_op(op_id, kind, destination_id, cutoff_listen_id) "
            "VALUES('op-leg-clr', 'clear_pending', '%1', %2)").arg(QString::fromStdString(dst)).arg(native)));

        {
            ListenHistoryStore blocked(historyPath.toStdString());
            QVERIFY(blocked.isOpen());
            QVERIFY(!blocked.bindBridgedDeliveries(deliveryPath.toStdString()));
        }
        QCOMPARE(countSql(deliveryPath, QStringLiteral("SELECT COUNT(*) FROM scrobble_bridge_pending_op")), 1);
        QCOMPARE(countSql(deliveryPath, QStringLiteral(
            "SELECT COUNT(*) FROM scrobble_delivery WHERE generation_id='legacy-installation' "
            "AND destination_id='%1' AND ready=1 AND sent=0").arg(QString::fromStdString(dst))), 1);
    }

    // 2. Legacy forget_destination where adopted still has rows for destination must
    // refuse without deleting adopted rows or retiring the intent.
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString historyPath = dir.filePath(QStringLiteral("history.sqlite"));
        const QString deliveryPath = dir.filePath(QStringLiteral("scrobble-delivery.sqlite"));

        ListenHistoryStore seed(historyPath.toStdString());
        QVERIFY(seed.isOpen());
        const qint64 bridged = seed.recordListen(makeTrack("LegFgtBr"), 2001, {dst});
        const qint64 native = seed.recordListen(makeTrack("LegFgtNat"), 2002, {dst});
        QVERIFY(bridged > 0 && native > 0);
        {
            ScrobbleDeliveryStore ledger({StoreFixtureFile::at(deliveryPath), ScrobbleDeliveryStore::legacyGeneration});
            QVERIFY(ledger.isOpen());
            QVERIFY(ledger.seedLegacy(bridged, 2001, makeTrack("LegFgtBr"), dst, false));
        }
        QVERIFY(execSql(deliveryPath, QStringLiteral(
            "INSERT INTO scrobble_bridge_pending_op(op_id, kind, destination_id, cutoff_listen_id) "
            "VALUES('op-leg-fgt', 'forget_destination', '%1', %2)").arg(QString::fromStdString(dst)).arg(native)));

        {
            ListenHistoryStore blocked(historyPath.toStdString());
            QVERIFY(blocked.isOpen());
            QVERIFY(!blocked.bindBridgedDeliveries(deliveryPath.toStdString()));
        }
        QCOMPARE(countSql(deliveryPath, QStringLiteral("SELECT COUNT(*) FROM scrobble_bridge_pending_op")), 1);
        QCOMPARE(countSql(deliveryPath, QStringLiteral(
            "SELECT COUNT(*) FROM scrobble_delivery WHERE destination_id='%1'").arg(QString::fromStdString(dst))), 1);
    }

    // 3. Legacy mark_owed where adopted bridged row is still ready=0, sent=0 must
    // refuse without flipping adopted to ready=1 or retiring the intent.
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString historyPath = dir.filePath(QStringLiteral("history.sqlite"));
        const QString deliveryPath = dir.filePath(QStringLiteral("scrobble-delivery.sqlite"));

        ListenHistoryStore seed(historyPath.toStdString());
        QVERIFY(seed.isOpen());
        const qint64 bridged = seed.recordListen(makeTrack("LegOwedBr"), 3001, {dst});
        const qint64 native = seed.recordListen(makeTrack("LegOwedNat"), 3002, {dst});
        QVERIFY(bridged > 0 && native > 0);
        {
            ScrobbleDeliveryStore ledger({StoreFixtureFile::at(deliveryPath), ScrobbleDeliveryStore::legacyGeneration});
            QVERIFY(ledger.isOpen());
            QVERIFY(ledger.seedLegacy(bridged, 3001, makeTrack("LegOwedBr"), dst, false));
            QVERIFY(seed.bindBridgedDeliveries(deliveryPath.toStdString()));
            QCOMPARE(seed.clearPending(dst), 2);
        }
        QVERIFY(execSql(deliveryPath, QStringLiteral(
            "INSERT INTO scrobble_bridge_pending_op(op_id, kind, destination_id, cutoff_listen_id) "
            "VALUES('op-leg-owed', 'mark_owed', '%1', %2)").arg(QString::fromStdString(dst)).arg(native)));
        for (qint64 memberId : {bridged, native}) {
            QVERIFY(execSql(deliveryPath, QStringLiteral(
                "INSERT INTO scrobble_bridge_pending_listen(op_id, destination_id, listen_id) "
                "VALUES('op-leg-owed', '%1', %2)").arg(QString::fromStdString(dst)).arg(memberId)));
        }

        {
            ListenHistoryStore blocked(historyPath.toStdString());
            QVERIFY(blocked.isOpen());
            QVERIFY(!blocked.bindBridgedDeliveries(deliveryPath.toStdString()));
        }
        QCOMPARE(countSql(deliveryPath, QStringLiteral("SELECT COUNT(*) FROM scrobble_bridge_pending_op")), 1);
        QCOMPARE(countSql(deliveryPath, QStringLiteral(
            "SELECT COUNT(*) FROM scrobble_delivery WHERE generation_id='legacy-installation' "
            "AND destination_id='%1' AND ready=0 AND sent=0").arg(QString::fromStdString(dst))), 1);
    }
}

void TestListenHistory::bridgedOldFormatSparseMarkOwedIsolatesDestinationAndUnblocksUnrelatedQueues()
{
    auto execSql = [](const QString &dbPath, const QString &sql) {
        return execSqlOn(dbPath, sql);
    };
    auto countSql = [](const QString &dbPath, const QString &sql) {
        return countSqlOn(dbPath, sql);
    };

    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString historyPath = dir.filePath(QStringLiteral("history.sqlite"));
    const QString deliveryPath = dir.filePath(QStringLiteral("scrobble-delivery.sqlite"));
    const std::string dstBlocked = ListenHistoryStore::LastFm;
    const std::string dstHealthy = ListenHistoryStore::ListenBrainz;

    qint64 id1OtherOnly = 0;
    qint64 id2Bridged = 0;
    qint64 id3Native = 0;
    {
        ListenHistoryStore seed(historyPath.toStdString());
        QVERIFY(seed.isOpen());
        id1OtherOnly = seed.recordListen(makeTrack("EarlierUnrelated"), 1001, {dstHealthy});
        id2Bridged = seed.recordListen(makeTrack("LaterBridged"), 1002, {dstBlocked, dstHealthy});
        id3Native = seed.recordListen(makeTrack("LaterNative"), 1003, {dstBlocked, dstHealthy});
        QVERIFY(id1OtherOnly > 0 && id2Bridged > 0 && id3Native > 0);
        ScrobbleDeliveryStore ledger({StoreFixtureFile::at(deliveryPath), ScrobbleDeliveryStore::legacyGeneration});
        QVERIFY(ledger.isOpen());
        QVERIFY(ledger.seedLegacy(id2Bridged, 1002, makeTrack("LaterBridged"), dstBlocked, false));
        QVERIFY(ledger.seedLegacy(id2Bridged, 1002, makeTrack("LaterBridged"), dstHealthy, false));
        QVERIFY(seed.bindBridgedDeliveries(deliveryPath.toStdString()));
        QCOMPARE(seed.clearPending(dstBlocked), 2);
    }

    // Create a valid old-format sparse mark_owed selecting {id2Bridged, id3Native}
    // for dstBlocked while older listen id1OtherOnly had no obligation for dstBlocked.
    QVERIFY(execSql(deliveryPath, QStringLiteral("DROP TABLE scrobble_bridge_pending_op")));
    QVERIFY(execSql(deliveryPath, QStringLiteral(R"(CREATE TABLE scrobble_bridge_pending_op(
        op_id TEXT PRIMARY KEY,
        kind TEXT NOT NULL CHECK(kind IN('clear_pending','forget_destination','mark_owed')),
        destination_id TEXT NOT NULL,
        cutoff_listen_id INTEGER NOT NULL) WITHOUT ROWID)")));
    QVERIFY(execSql(deliveryPath, QStringLiteral(
        "UPDATE scrobble_delivery SET ready = 1 WHERE generation_id='legacy-installation' "
        "AND listen_id='legacy:%1' AND destination_id='%2'").arg(id2Bridged).arg(QString::fromStdString(dstBlocked))));
    QVERIFY(execSql(deliveryPath, QStringLiteral(
        "INSERT INTO scrobble_bridge_pending_op(op_id, kind, destination_id, cutoff_listen_id) "
        "VALUES('op-sparse-old', 'mark_owed', '%1', %2)").arg(QString::fromStdString(dstBlocked)).arg(id3Native)));
    for (qint64 memberId : {id2Bridged, id3Native}) {
        QVERIFY(execSql(deliveryPath, QStringLiteral(
            "INSERT INTO scrobble_bridge_pending_listen(op_id, destination_id, listen_id) "
            "VALUES('op-sparse-old', '%1', %2)").arg(QString::fromStdString(dstBlocked)).arg(memberId)));
    }

    // Global unscoped bind and blocked-destination bind still refuse and preserve evidence.
    {
        ListenHistoryStore globalCheck(historyPath.toStdString());
        QVERIFY(globalCheck.isOpen());
        QVERIFY(!globalCheck.bindBridgedDeliveries(deliveryPath.toStdString()));
        QVERIFY(!globalCheck.bindBridgedDeliveries(deliveryPath.toStdString(), dstBlocked));
        QVERIFY(globalCheck.bindBridgedDeliveries(deliveryPath.toStdString(), dstHealthy));
    }

    // ReadOnly readers must not project unverified old-format mark_owed members.
    {
        ListenHistoryStore ro(historyPath.toStdString(), ListenHistoryStore::Access::ReadOnly);
        QVERIFY(ro.isOpen());
        QVERIFY(ro.bindBridgedDeliveries(deliveryPath.toStdString()));
        QVERIFY(ro.unsent(dstBlocked, 10).empty());
        QCOMPARE(ro.unsent(dstHealthy, 10).size(), std::size_t(2));
    }

    // Destination-scoped ScrobbleQueue opens cleanly for dstHealthy while refusing dstBlocked.
    {
        ScrobbleQueue healthyQueue;
        healthyQueue.select(StoreFixtureFile::at(historyPath),
                            {StoreFixtureFile::at(deliveryPath), {}, true}, dstHealthy);
        QVERIFY(healthyQueue.isOpen());
        QCOMPARE(healthyQueue.pendingCount(dstHealthy), 3);
        QCOMPARE(healthyQueue.unsent(dstHealthy, 10).size(), std::size_t(3));

        ScrobbleQueue blockedQueue;
        blockedQueue.select(StoreFixtureFile::at(historyPath),
                            {StoreFixtureFile::at(deliveryPath), {}, true}, dstBlocked);
        QVERIFY(!blockedQueue.isOpen());
    }

    // Unscoped ScrobbleQueue isolates dstBlocked so dstHealthy opens, drains, and settles cleanly
    // while dstBlocked's ambiguous members stay safely withheld and evidence remains intact.
    {
        ScrobbleQueue queue;
        queue.select(StoreFixtureFile::at(historyPath), {StoreFixtureFile::at(deliveryPath), {}, true});
        QVERIFY(queue.isOpen());
        QVERIFY(queue.isDestinationIsolated(dstBlocked));
        QVERIFY(!queue.isDestinationIsolated(dstHealthy));

        QVERIFY(queue.unsent(dstBlocked, 10).empty());
        QCOMPARE(queue.settleDelivered(dstBlocked, {"legacy:" + std::to_string(id2Bridged)}),
                 DeliverySettlement::Failed);

        const auto healthyUnsent = queue.unsent(dstHealthy, 10);
        QCOMPARE(healthyUnsent.size(), std::size_t(3));
        std::vector<std::string> healthyIds;
        for (const auto &row : healthyUnsent) healthyIds.push_back(row.id);
        int settled = 0;
        QCOMPARE(queue.settleDelivered(dstHealthy, healthyIds, &settled), DeliverySettlement::Settled);
        QCOMPARE(settled, 3);
        QCOMPARE(queue.pendingCount(dstHealthy), 0);
    }

    // Direct ScrobbleDeliveryStore also withholds bridged members for dstBlocked.
    {
        ScrobbleDeliveryStore ledger({StoreFixtureFile::at(deliveryPath), ScrobbleDeliveryStore::legacyGeneration});
        QVERIFY(ledger.isOpen());
        QVERIFY(ledger.unsent(dstBlocked, 10).empty());
    }

    // Evidence for dstBlocked remains preserved and unmaterialized until destination repair.
    QCOMPARE(countSql(deliveryPath, QStringLiteral("SELECT COUNT(*) FROM scrobble_bridge_pending_op")), 1);
    QCOMPARE(countSql(deliveryPath, QStringLiteral("SELECT COUNT(*) FROM scrobble_bridge_pending_listen")), 2);
    QCOMPARE(countSql(historyPath, QStringLiteral(
        "SELECT COUNT(*) FROM listen_deliveries WHERE destination_id='%1' AND listen_id=%2")
        .arg(QString::fromStdString(dstBlocked)).arg(id3Native)), 0);

    // Destination-scoped repair: upgrading the sparse intent with verified digest recovers {id2Bridged, id3Native}
    // without disturbing id1OtherOnly or already-settled dstHealthy.
    const QString checksum = QString::fromLatin1(
        QCryptographicHash::hash(QStringLiteral("%1,%2").arg(id2Bridged).arg(id3Native).toUtf8(),
                                 QCryptographicHash::Sha256).toHex());
    QVERIFY(execSql(deliveryPath, QStringLiteral(
        "UPDATE scrobble_bridge_pending_op SET adopted_applied = 1, member_count = 2, member_checksum = '%1' "
        "WHERE op_id = 'op-sparse-old'").arg(checksum)));
    {
        ScrobbleQueue repaired;
        repaired.select(StoreFixtureFile::at(historyPath),
                        {StoreFixtureFile::at(deliveryPath), {}, true}, dstBlocked);
        QVERIFY(repaired.isOpen());
        QCOMPARE(repaired.pendingCount(dstBlocked), 2);
        QCOMPARE(repaired.unsent(dstBlocked, 10).size(), std::size_t(2));

        ListenHistoryStore verify(historyPath.toStdString());
        QVERIFY(verify.isOpen());
        QVERIFY(verify.bindBridgedDeliveries(deliveryPath.toStdString()));
        QCOMPARE(verify.pendingCount(dstBlocked), 2);
        QCOMPARE(verify.pendingCount(dstHealthy), 0);
        QCOMPARE(verify.sentCount(dstHealthy), 3);
        QCOMPARE(countSql(historyPath, QStringLiteral(
            "SELECT COUNT(*) FROM listen_deliveries WHERE destination_id='%1' AND listen_id=%2")
            .arg(QString::fromStdString(dstBlocked)).arg(id1OtherOnly)), 0);
    }
}

void TestListenHistory::largePathForgetAndHistoryRowsChunkSafely()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString historyPath = dir.filePath(QStringLiteral("history.sqlite"));
    ListenHistoryStore store(historyPath.toStdString());
    QVERIFY(store.isOpen());

    constexpr int kCount = 1050;
    std::vector<std::string> paths;
    paths.reserve(kCount);
    QVERIFY(store.beginBatch());
    for (int i = 0; i < kCount; ++i) {
        Track t = makeTrack("Track " + std::to_string(i));
        t.path = "/music/chunk/" + std::to_string(i) + ".flac";
        paths.push_back(t.path);
        QVERIFY(store.recordListen(t, 10000 + i, {ListenHistoryStore::ListenBrainz}) > 0);
        ListenHistoryStore::PlayEvent ev;
        ev.startedAtSecs = 10000 + i;
        ev.endedAtSecs = 10050 + i;
        ev.playedMs = 50000;
        ev.durationMs = 200000;
        ev.outcome = "skipped";
        ev.source = "radio";
        ev.sessionId = "chunk-sess";
        ev.track = t;
        QVERIFY(store.recordPlayEvent(ev) > 0);
    }
    QVERIFY(store.commitBatch());

    const auto rows = store.historyRows(kCount, 0);
    QCOMPARE(rows.size(), std::size_t(kCount));
    for (const auto &row : rows) {
        QCOMPARE(row.deliveries.size(), std::size_t(1));
        QCOMPARE(row.deliveries.front().destinationId, ListenHistoryStore::ListenBrainz);
    }

    const int forgotten = store.forgetTrackBehavior(paths, /*includeImportedListens=*/true);
    QCOMPARE(forgotten, kCount);
}

QTEST_GUILESS_MAIN(TestListenHistory)
#include "test_listen_history.moc"

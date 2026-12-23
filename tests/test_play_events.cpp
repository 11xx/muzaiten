#include "StoreFixtureFile.h"
#include "scrobble/HistoryWriter.h"
#include "scrobble/ListenHistoryStore.h"
#include "scrobble/PlayEventRecorder.h"

#include <QTemporaryDir>
#include <QtTest>

#include <memory>
#include <stdexcept>

using PlayEvent = ListenHistoryStore::PlayEvent;

namespace {

Track makeTrack(const std::string &path, std::int64_t durationMs = 200000)
{
    Track track;
    track.path = path;
    track.title = "Song " + path;
    track.artistName = "Artist";
    track.albumTitle = "Album";
    track.durationMs = durationMs;
    track.musicBrainz.recordingId = "rec-" + path;
    return track;
}

// Collects every event a recorder emits, so tests can assert on outcomes.
struct EventSink {
    QList<PlayEvent> events;
    muzaiten::native::ScopedConnection conn;
    explicit EventSink(PlayEventRecorder &rec)
        : conn(rec.playEventReady.connectScoped([this](PlayEvent event) { events.push_back(event); }))
    {
    }
};

} // namespace

class TestPlayEvents final : public QObject {
    Q_OBJECT

private slots:
    void storeRoundTrip();
    void storeRejectsInvalid();
    void historyWriterBarrierReportsTheLatestOutcome();
    void storeForgetBehaviorRemovesPlayEventsAndOptionalImports();
    void recorderNaturalFinish();
    void recorderEarlySkipChainsPrevious();
    void recorderNavigationIsNotARejection();
    void recorderPauseExcludedFromPlayed();
    void recorderStoppedAndSessionEnd();
    void recorderSessionRollover();
    void recorderLongPlayingTrackKeepsSession();
    void recorderCompletionUnknownWhenNoDuration();
    void recorderResumeSeedsElapsed();
};

void TestPlayEvents::storeRoundTrip()
{
    QTemporaryDir dir;
    ListenHistoryStore store(dir.filePath(QStringLiteral("history.sqlite")).toStdString());
    QVERIFY(store.isOpen());

    PlayEvent event;
    event.startedAtSecs = 10000;
    event.endedAtSecs = 10200;
    event.playedMs = 120000;
    event.durationMs = 200000;
    event.completion = 0.6;
    event.outcome = "finished";
    event.userInitiated = true;
    event.source = "queue_manual";
    event.shuffleMode = "queue";
    event.track = makeTrack("/music/a.flac");
    event.previousTrackPath = "/music/z.flac";
    event.sessionId = "sess-1";

    const std::int64_t id = store.recordPlayEvent(event);
    QVERIFY(id > 0);
    QCOMPARE(store.playEventCount(), 1);

    // A second, sparser event to check ordering (newest first) and NULLs.
    PlayEvent second;
    second.startedAtSecs = 20000;
    second.playedMs = 3000;
    second.durationMs = 0;      // duration unknown
    second.completion = -1.0;   // stored NULL, reported as <0
    second.outcome = "skipped";
    second.source = "queue_auto";
    second.track = makeTrack("/music/b.flac", 0);
    second.sessionId = "sess-1";
    QVERIFY(store.recordPlayEvent(second) > 0);
    QCOMPARE(store.playEventCount(), 2);

    const auto rows = store.recentPlayEvents(10);
    QCOMPARE(rows.size(), std::size_t{2});

    // Newest first.
    const PlayEvent &newest = rows.front();
    QCOMPARE(newest.startedAtSecs, std::int64_t{20000});
    QCOMPARE(newest.outcome, std::string("skipped"));
    QVERIFY(newest.completion < 0.0);   // NULL round-trips to unknown
    QCOMPARE(newest.durationMs, std::int64_t{0});

    const PlayEvent &oldest = rows.back();
    QCOMPARE(oldest.startedAtSecs, std::int64_t{10000});
    QCOMPARE(oldest.endedAtSecs, std::int64_t{10200});
    QCOMPARE(oldest.playedMs, std::int64_t{120000});
    QCOMPARE(oldest.durationMs, std::int64_t{200000});
    QVERIFY(qFuzzyCompare(oldest.completion, 0.6));
    QCOMPARE(oldest.outcome, std::string("finished"));
    QVERIFY(oldest.userInitiated);
    QCOMPARE(oldest.source, std::string("queue_manual"));
    QCOMPARE(oldest.shuffleMode, std::string("queue"));
    QCOMPARE(oldest.previousTrackPath, std::string("/music/z.flac"));
    QCOMPARE(oldest.sessionId, std::string("sess-1"));
    // Track restored from track_json.
    QCOMPARE(oldest.track.path, std::string("/music/a.flac"));
    QCOMPARE(oldest.track.albumTitle, std::string("Album"));
    QCOMPARE(oldest.track.durationMs, std::int64_t{200000});
    QCOMPARE(oldest.track.musicBrainz.recordingId, std::string("rec-/music/a.flac"));
}

void TestPlayEvents::storeRejectsInvalid()
{
    QTemporaryDir dir;
    ListenHistoryStore store(dir.filePath(QStringLiteral("history.sqlite")).toStdString());

    PlayEvent base;
    base.outcome = "finished";
    base.source = "queue_auto";
    base.track = makeTrack("/music/a.flac");
    base.sessionId = "sess-1";

    PlayEvent noOutcome = base;
    noOutcome.outcome.clear();
    QCOMPARE(store.recordPlayEvent(noOutcome), std::int64_t{-1});

    PlayEvent noSession = base;
    noSession.sessionId.clear();
    QCOMPARE(store.recordPlayEvent(noSession), std::int64_t{-1});

    PlayEvent noPath = base;
    noPath.track.path.clear();
    QCOMPARE(store.recordPlayEvent(noPath), std::int64_t{-1});

    QCOMPARE(store.playEventCount(), 0);
    // The valid baseline still records.
    QVERIFY(store.recordPlayEvent(base) > 0);
}

// A failed storage transaction fails the barrier until a successful write
// proves recovery. Rejects both a sticky failure flag and a lost failure.
void TestPlayEvents::historyWriterBarrierReportsTheLatestOutcome()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    HistoryWriter writer(StoreFixtureFile::at(dir.filePath(QStringLiteral("history.sqlite"))));
    QObject context;

    struct Write {
        bool done = false;
        Async::Status status = Async::Status::Failed;
    };
    struct Flush {
        bool done = false;
        bool ok = false;
    };
    const auto write = [&writer](const std::string &surface) {
        auto completion = std::make_shared<Write>();
        ListenHistoryStore::RatingEvent event;
        event.occurredAtSecs = 1000;
        event.track = makeTrack("/music/rating.flac");
        event.sourceSurface = surface;
        writer.recordRatingEvent(event, [completion](Async::Result<std::int64_t> result) {
            completion->status = result.status;
            completion->done = true;
        });
        return completion;
    };
    const auto flush = [&writer] {
        auto completion = std::make_shared<Flush>();
        writer.flush([completion](bool ok) {
            completion->ok = ok;
            completion->done = true;
        });
        return completion;
    };
    const auto failWrite = [&writer] {
        auto completion = std::make_shared<Write>();
        writer.write([](ListenHistoryStore &) -> std::int64_t {
            throw std::runtime_error("Injected history write failure");
        }, [completion](Async::Result<std::int64_t> result) {
            completion->status = result.status;
            completion->done = true;
        });
        return completion;
    };

    const auto failedWrite = failWrite();
    QVERIFY(QTest::qWaitFor([&] { return failedWrite->done; }, 5000));
    QCOMPARE(failedWrite->status, Async::Status::Failed);

    const auto accepted = write("queue");
    QVERIFY(QTest::qWaitFor([&] { return accepted->done; }, 5000));
    QCOMPARE(accepted->status, Async::Status::Ok);

    const auto recovered = flush();
    QVERIFY(QTest::qWaitFor([&] { return recovered->done; }, 5000));
    QVERIFY(recovered->ok);

    const auto failedAgain = failWrite();
    QVERIFY(QTest::qWaitFor([&] { return failedAgain->done; }, 5000));
    QCOMPARE(failedAgain->status, Async::Status::Failed);

    const auto failed = flush();
    QVERIFY(QTest::qWaitFor([&] { return failed->done; }, 5000));
    QVERIFY(!failed->ok);

    bool stopped = false;
    auto stopConn = writer.stopped.connectScoped([&stopped] { stopped = true; });
    writer.stop();
    QVERIFY(QTest::qWaitFor([&] { return stopped; }, 5000));
}

void TestPlayEvents::storeForgetBehaviorRemovesPlayEventsAndOptionalImports()
{
    QTemporaryDir dir;
    ListenHistoryStore store(dir.filePath(QStringLiteral("history.sqlite")).toStdString());
    QVERIFY(store.isOpen());

    const Track a = makeTrack("/music/a.flac");
    const Track b = makeTrack("/music/b.flac");
    QVERIFY(store.recordListen(a, 1000, {ListenHistoryStore::LastFm, ListenHistoryStore::ListenBrainz}) > 0);

    PlayEvent eventA;
    eventA.startedAtSecs = 2000;
    eventA.playedMs = 5000;
    eventA.outcome = "skipped";
    eventA.source = "radio";
    eventA.track = a;
    eventA.sessionId = "session";
    QVERIFY(store.recordPlayEvent(eventA) > 0);

    PlayEvent eventB = eventA;
    eventB.startedAtSecs = 3000;
    eventB.track = b;
    QVERIFY(store.recordPlayEvent(eventB) > 0);

    ListenHistoryStore::ImportedListen importedA;
    importedA.source = ListenHistoryStore::LastFm;
    importedA.listenedAtSecs = 4000;
    importedA.title = a.title;
    importedA.artist = a.artistName;
    importedA.matchedTrackPath = a.path;

    ListenHistoryStore::ImportedListen importedB = importedA;
    importedB.listenedAtSecs = 5000;
    importedB.title = b.title;
    importedB.matchedTrackPath = b.path;

    QCOMPARE(store.recordImportedListens({importedA, importedB}), 2);
    QCOMPARE(store.totalCount(), 1);
    QCOMPARE(store.playEventCount(), 2);
    QCOMPARE(store.importedListenCount(ListenHistoryStore::LastFm), 2);

    QCOMPARE(store.forgetTrackBehavior({a.path, a.path}, false), 1);
    QCOMPARE(store.totalCount(), 1);
    QCOMPARE(store.playEventCount(), 1);
    QCOMPARE(store.importedListenCount(ListenHistoryStore::LastFm), 2);

    QCOMPARE(store.forgetTrackBehavior({a.path}, true), 1);
    QCOMPARE(store.totalCount(), 1);
    QCOMPARE(store.playEventCount(), 1);
    QCOMPARE(store.importedListenCount(ListenHistoryStore::LastFm), 1);
}

void TestPlayEvents::recorderNaturalFinish()
{
    std::int64_t clock = 1'000'000;
    PlayEventRecorder rec;
    rec.setClock([&clock] { return clock; });
    EventSink sink(rec);

    const Track a = makeTrack("/a", 200000);
    rec.trackStarted(a, true, "queue_manual");
    clock += 250000;   // played past the end
    rec.trackFinishedNaturally(a);

    QCOMPARE(sink.events.size(), 1);
    const PlayEvent &e = sink.events.first();
    QCOMPARE(e.outcome, std::string("finished"));
    QCOMPARE(e.playedMs, std::int64_t{250000});          // playedMs == wall-clock elapsed
    QVERIFY(qFuzzyCompare(e.completion, 1.0));   // capped at 1.0
    QVERIFY(e.userInitiated);
    QCOMPARE(e.source, std::string("queue_manual"));
    QCOMPARE(e.startedAtSecs, std::int64_t{1000});
}

void TestPlayEvents::recorderEarlySkipChainsPrevious()
{
    std::int64_t clock = 5'000'000;
    PlayEventRecorder rec;
    rec.setClock([&clock] { return clock; });
    EventSink sink(rec);

    const Track a = makeTrack("/a");
    const Track b = makeTrack("/b");
    rec.trackStarted(a, true, "queue_manual");
    clock += 5000;
    rec.trackStarted(b, false, "queue_auto");   // finalizes A as skipped

    QCOMPARE(sink.events.size(), 1);
    QCOMPARE(sink.events.first().outcome, std::string("skipped"));
    QCOMPARE(sink.events.first().playedMs, std::int64_t{5000});
    QCOMPARE(sink.events.first().track.path, std::string("/a"));

    clock += 1000;
    rec.trackFinishedNaturally(b);
    QCOMPARE(sink.events.size(), 2);
    // B carries A as its previous track (same session).
    QCOMPARE(sink.events.at(1).track.path, std::string("/b"));
    QCOMPARE(sink.events.at(1).previousTrackPath, std::string("/a"));
    // A had no predecessor.
    QVERIFY(sink.events.at(0).previousTrackPath.empty());
}

void TestPlayEvents::recorderNavigationIsNotARejection()
{
    std::int64_t clock = 5'000'000;
    PlayEventRecorder rec;
    rec.setClock([&clock] { return clock; });
    EventSink sink(rec);

    rec.trackStarted(makeTrack("/radio-a"), false, "radio");
    clock += 5000;
    rec.trackStarted(makeTrack("/radio-b"), true, "radio", "navigated");

    QCOMPARE(sink.events.size(), 1);
    QCOMPARE(sink.events.first().outcome, std::string("navigated"));
    QCOMPARE(sink.events.first().source, std::string("radio"));
}

void TestPlayEvents::recorderPauseExcludedFromPlayed()
{
    std::int64_t clock = 2'000'000;
    PlayEventRecorder rec;
    rec.setClock([&clock] { return clock; });
    EventSink sink(rec);

    const Track a = makeTrack("/a");
    rec.trackStarted(a, true, "queue_manual");
    clock += 3000;                       // played
    rec.playbackStateChanged(false);     // pause
    clock += 10000;                      // paused, excluded
    rec.playbackStateChanged(true);      // resume
    clock += 2000;                       // played
    rec.trackFinishedNaturally(a);

    QCOMPARE(sink.events.size(), 1);
    QCOMPARE(sink.events.first().playedMs, std::int64_t{5000});   // 3000 + 2000, pause excluded
}

void TestPlayEvents::recorderStoppedAndSessionEnd()
{
    std::int64_t clock = 3'000'000;
    PlayEventRecorder rec;
    rec.setClock([&clock] { return clock; });
    EventSink sink(rec);

    rec.trackStarted(makeTrack("/a"), true, "queue_manual");
    clock += 4000;
    rec.playbackCleared();
    QCOMPARE(sink.events.size(), 1);
    QCOMPARE(sink.events.first().outcome, std::string("stopped"));

    rec.trackStarted(makeTrack("/b"), true, "queue_manual");
    clock += 1000;
    rec.flushSessionEnd();
    QCOMPARE(sink.events.size(), 2);
    QCOMPARE(sink.events.at(1).outcome, std::string("session_end"));

    // A second flush with nothing open emits nothing.
    rec.flushSessionEnd();
    QCOMPARE(sink.events.size(), 2);
}

void TestPlayEvents::recorderSessionRollover()
{
    std::int64_t clock = 10'000'000;
    PlayEventRecorder rec;
    rec.setClock([&clock] { return clock; });
    EventSink sink(rec);

    const Track a = makeTrack("/a");
    const Track b = makeTrack("/b");
    const Track c = makeTrack("/c");

    rec.trackStarted(a, true, "queue_manual");
    clock += 10 * 60 * 1000;                     // 10 min, within the gap
    rec.trackStarted(b, false, "queue_auto");   // emits A
    clock += 2000;
    rec.playbackStateChanged(false);             // pause: idleness starts here
    clock += 40 * 60 * 1000;                     // 40 min paused, past the gap
    rec.trackStarted(c, false, "queue_auto");   // emits B, rolls session
    rec.flushSessionEnd();                                      // emits C

    QCOMPARE(sink.events.size(), 3);
    const PlayEvent &ea = sink.events.at(0);
    const PlayEvent &eb = sink.events.at(1);
    const PlayEvent &ec = sink.events.at(2);

    // Within-gap starts share a session and chain previousTrackPath.
    QCOMPARE(ea.sessionId, eb.sessionId);
    QVERIFY(!ea.sessionId.empty());
    QCOMPARE(eb.previousTrackPath, std::string("/a"));

    // The >30 min idle gap rolls a fresh session and breaks the chain.
    QVERIFY(ec.sessionId != eb.sessionId);
    QVERIFY(ec.previousTrackPath.empty());
}

void TestPlayEvents::recorderLongPlayingTrackKeepsSession()
{
    std::int64_t clock = 20'000'000;
    PlayEventRecorder rec;
    rec.setClock([&clock] { return clock; });
    EventSink sink(rec);

    // A track longer than the idle gap plays continuously: skipping out of it
    // afterwards is one uninterrupted listening session, not a return from
    // idleness.
    const Track mix = makeTrack("/mix", 45 * 60 * 1000);
    const Track b = makeTrack("/b");
    rec.trackStarted(mix, true, "queue_manual");
    clock += 40 * 60 * 1000;                     // played 40 min, no other events
    rec.trackStarted(b, false, "queue_auto");   // emits mix as skipped
    rec.flushSessionEnd();                                      // emits B

    QCOMPARE(sink.events.size(), 2);
    QCOMPARE(sink.events.at(0).track.path, std::string("/mix"));
    QCOMPARE(sink.events.at(1).sessionId, sink.events.at(0).sessionId);
    QCOMPARE(sink.events.at(1).previousTrackPath, std::string("/mix"));
}

void TestPlayEvents::recorderCompletionUnknownWhenNoDuration()
{
    std::int64_t clock = 4'000'000;
    PlayEventRecorder rec;
    rec.setClock([&clock] { return clock; });
    EventSink sink(rec);

    const Track a = makeTrack("/a", 0);   // duration unknown
    rec.trackStarted(a, true, "queue_manual");
    clock += 30000;
    rec.trackFinishedNaturally(a);

    QCOMPARE(sink.events.size(), 1);
    QVERIFY(sink.events.first().completion < 0.0);
    QCOMPARE(sink.events.first().playedMs, std::int64_t{30000});
}

void TestPlayEvents::recorderResumeSeedsElapsed()
{
    std::int64_t clock = 6'000'000;
    PlayEventRecorder rec;
    rec.setClock([&clock] { return clock; });
    EventSink sink(rec);

    const Track a = makeTrack("/a");
    rec.resumeTrack(a, 45000, true, "resume");
    clock += 5000;
    rec.trackFinishedNaturally(a);

    QCOMPARE(sink.events.size(), 1);
    const PlayEvent &e = sink.events.first();
    QCOMPARE(e.playedMs, std::int64_t{50000});        // 45000 seed + 5000 live
    QCOMPARE(e.source, std::string("resume"));
    QVERIFY(!e.userInitiated);
    // startedAt anchored to when the track originally began (now - elapsed).
    QCOMPARE(e.startedAtSecs, std::int64_t{(6'000'000 - 45000) / 1000});
}

QTEST_GUILESS_MAIN(TestPlayEvents)
#include "test_play_events.moc"

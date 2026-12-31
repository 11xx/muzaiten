#include "NativeTest.h"
#include "NativeTestSupport.h"
#include "app/StoreFile.h"
#include "scrobble/HistoryWriter.h"

class StoreFixtureFile {
public:
    static StoreFile at(std::string path) { return StoreFile(std::move(path)); }
};
#include "scrobble/ListenHistoryStore.h"
#include "scrobble/PlayEventRecorder.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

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
    std::vector<PlayEvent> events;
    muzaiten::native::ScopedConnection conn;
    explicit EventSink(PlayEventRecorder &rec)
        : conn(rec.playEventReady.connectScoped([this](PlayEvent event) { events.push_back(std::move(event)); }))
    {
    }
};

} // namespace

class TestPlayEvents final {
public:
    NT_SUITE(TestPlayEvents)
        NT_CASE(storeRoundTrip)
        NT_CASE(storeRejectsInvalid)
        NT_CASE(historyWriterBarrierReportsTheLatestOutcome)
        NT_CASE(storeForgetBehaviorRemovesPlayEventsAndOptionalImports)
        NT_CASE(recorderNaturalFinish)
        NT_CASE(recorderEarlySkipChainsPrevious)
        NT_CASE(recorderNavigationIsNotARejection)
        NT_CASE(recorderPauseExcludedFromPlayed)
        NT_CASE(recorderSleepIsNotPlayingTime)
        NT_CASE(recorderStoppedAndSessionEnd)
        NT_CASE(recorderSessionRollover)
        NT_CASE(recorderLongPlayingTrackKeepsSession)
        NT_CASE(recorderCompletionUnknownWhenNoDuration)
        NT_CASE(recorderResumeSeedsElapsed)
    NT_END_SUITE()

    void storeRoundTrip()
    {
        nt::TempDir dir("play-events-");
        NT_VERIFY(dir.isValid());
        ListenHistoryStore store(dir.filePathString("history.sqlite"));
        NT_VERIFY(store.isOpen());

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
        NT_VERIFY(id > 0);
        NT_COMPARE(store.playEventCount(), 1);

        // A second, sparser event to check ordering (newest first) and NULLs.
        PlayEvent second;
        second.startedAtSecs = 20000;
        second.playedMs = 3000;
        second.durationMs = 0;    // duration unknown
        second.completion = -1.0; // stored NULL, reported as <0
        second.outcome = "skipped";
        second.source = "queue_auto";
        second.track = makeTrack("/music/b.flac", 0);
        second.sessionId = "sess-1";
        NT_VERIFY(store.recordPlayEvent(second) > 0);
        NT_COMPARE(store.playEventCount(), 2);

        const auto rows = store.recentPlayEvents(10);
        NT_COMPARE(rows.size(), std::size_t{2});

        // Newest first.
        const PlayEvent &newest = rows.front();
        NT_COMPARE(newest.startedAtSecs, std::int64_t{20000});
        NT_COMPARE(newest.outcome, std::string("skipped"));
        NT_VERIFY(newest.completion < 0.0); // NULL round-trips to unknown
        NT_COMPARE(newest.durationMs, std::int64_t{0});

        const PlayEvent &oldest = rows.back();
        NT_COMPARE(oldest.startedAtSecs, std::int64_t{10000});
        NT_COMPARE(oldest.endedAtSecs, std::int64_t{10200});
        NT_COMPARE(oldest.playedMs, std::int64_t{120000});
        NT_COMPARE(oldest.durationMs, std::int64_t{200000});
        NT_FUZZY_COMPARE(oldest.completion, 0.6, 1e-12);
        NT_COMPARE(oldest.outcome, std::string("finished"));
        NT_VERIFY(oldest.userInitiated);
        NT_COMPARE(oldest.source, std::string("queue_manual"));
        NT_COMPARE(oldest.shuffleMode, std::string("queue"));
        NT_COMPARE(oldest.previousTrackPath, std::string("/music/z.flac"));
        NT_COMPARE(oldest.sessionId, std::string("sess-1"));
        // Track restored from track_json.
        NT_COMPARE(oldest.track.path, std::string("/music/a.flac"));
        NT_COMPARE(oldest.track.albumTitle, std::string("Album"));
        NT_COMPARE(oldest.track.durationMs, std::int64_t{200000});
        NT_COMPARE(oldest.track.musicBrainz.recordingId, std::string("rec-/music/a.flac"));
    }

    void storeRejectsInvalid()
    {
        nt::TempDir dir("play-events-");
        NT_VERIFY(dir.isValid());
        ListenHistoryStore store(dir.filePathString("history.sqlite"));

        PlayEvent base;
        base.outcome = "finished";
        base.source = "queue_auto";
        base.track = makeTrack("/music/a.flac");
        base.sessionId = "sess-1";

        PlayEvent noOutcome = base;
        noOutcome.outcome.clear();
        NT_COMPARE(store.recordPlayEvent(noOutcome), std::int64_t{-1});

        PlayEvent noSession = base;
        noSession.sessionId.clear();
        NT_COMPARE(store.recordPlayEvent(noSession), std::int64_t{-1});

        PlayEvent noPath = base;
        noPath.track.path.clear();
        NT_COMPARE(store.recordPlayEvent(noPath), std::int64_t{-1});

        NT_COMPARE(store.playEventCount(), 0);
        // The valid baseline still records.
        NT_VERIFY(store.recordPlayEvent(base) > 0);
    }

    // A failed storage transaction fails the barrier until a successful write
    // proves recovery. Rejects both a sticky failure flag and a lost failure.
    void historyWriterBarrierReportsTheLatestOutcome()
    {
        nt::TempDir dir("play-events-");
        NT_VERIFY(dir.isValid());
        HistoryWriter writer(StoreFixtureFile::at(dir.filePathString("history.sqlite")));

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
        NT_VERIFY(nt::waitFor([&] { return failedWrite->done; }, 5000));
        NT_COMPARE(failedWrite->status, Async::Status::Failed);

        const auto accepted = write("queue");
        NT_VERIFY(nt::waitFor([&] { return accepted->done; }, 5000));
        NT_COMPARE(accepted->status, Async::Status::Ok);

        const auto recovered = flush();
        NT_VERIFY(nt::waitFor([&] { return recovered->done; }, 5000));
        NT_VERIFY(recovered->ok);

        const auto failedAgain = failWrite();
        NT_VERIFY(nt::waitFor([&] { return failedAgain->done; }, 5000));
        NT_COMPARE(failedAgain->status, Async::Status::Failed);

        const auto failed = flush();
        NT_VERIFY(nt::waitFor([&] { return failed->done; }, 5000));
        NT_VERIFY(!failed->ok);

        bool stopped = false;
        auto stopConn = writer.stopped.connectScoped([&stopped] { stopped = true; });
        writer.stop();
        NT_VERIFY(nt::waitFor([&] { return stopped; }, 5000));
    }

    void storeForgetBehaviorRemovesPlayEventsAndOptionalImports()
    {
        nt::TempDir dir("play-events-");
        NT_VERIFY(dir.isValid());
        ListenHistoryStore store(dir.filePathString("history.sqlite"));
        NT_VERIFY(store.isOpen());

        const Track a = makeTrack("/music/a.flac");
        const Track b = makeTrack("/music/b.flac");
        NT_VERIFY(store.recordListen(a, 1000, {ListenHistoryStore::LastFm, ListenHistoryStore::ListenBrainz}) > 0);

        PlayEvent eventA;
        eventA.startedAtSecs = 2000;
        eventA.playedMs = 5000;
        eventA.outcome = "skipped";
        eventA.source = "radio";
        eventA.track = a;
        eventA.sessionId = "session";
        NT_VERIFY(store.recordPlayEvent(eventA) > 0);

        PlayEvent eventB = eventA;
        eventB.startedAtSecs = 3000;
        eventB.track = b;
        NT_VERIFY(store.recordPlayEvent(eventB) > 0);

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

        NT_COMPARE(store.recordImportedListens({importedA, importedB}), 2);
        NT_COMPARE(store.totalCount(), 1);
        NT_COMPARE(store.playEventCount(), 2);
        NT_COMPARE(store.importedListenCount(ListenHistoryStore::LastFm), 2);

        NT_COMPARE(store.forgetTrackBehavior({a.path, a.path}, false), 1);
        NT_COMPARE(store.totalCount(), 1);
        NT_COMPARE(store.playEventCount(), 1);
        NT_COMPARE(store.importedListenCount(ListenHistoryStore::LastFm), 2);

        NT_COMPARE(store.forgetTrackBehavior({a.path}, true), 1);
        NT_COMPARE(store.totalCount(), 1);
        NT_COMPARE(store.playEventCount(), 1);
        NT_COMPARE(store.importedListenCount(ListenHistoryStore::LastFm), 1);
    }

    void recorderNaturalFinish()
    {
        std::int64_t clock = 1'000'000;
        PlayEventRecorder rec;
        rec.setClock([&clock] { return clock; });
        EventSink sink(rec);

        const Track a = makeTrack("/a", 200000);
        rec.trackStarted(a, true, "queue_manual");
        clock += 250000; // played past the end
        rec.trackFinishedNaturally(a);

        NT_COMPARE(sink.events.size(), std::size_t{1});
        const PlayEvent &e = sink.events.front();
        NT_COMPARE(e.outcome, std::string("finished"));
        NT_COMPARE(e.playedMs, std::int64_t{250000}); // playedMs == wall-clock elapsed
        NT_FUZZY_COMPARE(e.completion, 1.0, 1e-12);   // capped at 1.0
        NT_VERIFY(e.userInitiated);
        NT_COMPARE(e.source, std::string("queue_manual"));
        NT_COMPARE(e.startedAtSecs, std::int64_t{1000});
    }

    void recorderEarlySkipChainsPrevious()
    {
        std::int64_t clock = 5'000'000;
        PlayEventRecorder rec;
        rec.setClock([&clock] { return clock; });
        EventSink sink(rec);

        const Track a = makeTrack("/a");
        const Track b = makeTrack("/b");
        rec.trackStarted(a, true, "queue_manual");
        clock += 5000;
        rec.trackStarted(b, false, "queue_auto"); // finalizes A as skipped

        NT_COMPARE(sink.events.size(), std::size_t{1});
        NT_COMPARE(sink.events.front().outcome, std::string("skipped"));
        NT_COMPARE(sink.events.front().playedMs, std::int64_t{5000});
        NT_COMPARE(sink.events.front().track.path, std::string("/a"));

        clock += 1000;
        rec.trackFinishedNaturally(b);
        NT_COMPARE(sink.events.size(), std::size_t{2});
        // B carries A as its previous track (same session).
        NT_COMPARE(sink.events.at(1).track.path, std::string("/b"));
        NT_COMPARE(sink.events.at(1).previousTrackPath, std::string("/a"));
        // A had no predecessor.
        NT_VERIFY(sink.events.at(0).previousTrackPath.empty());
    }

    void recorderNavigationIsNotARejection()
    {
        std::int64_t clock = 5'000'000;
        PlayEventRecorder rec;
        rec.setClock([&clock] { return clock; });
        EventSink sink(rec);

        rec.trackStarted(makeTrack("/radio-a"), false, "radio");
        clock += 5000;
        rec.trackStarted(makeTrack("/radio-b"), true, "radio", "navigated");

        NT_COMPARE(sink.events.size(), std::size_t{1});
        NT_COMPARE(sink.events.front().outcome, std::string("navigated"));
        NT_COMPARE(sink.events.front().source, std::string("radio"));
    }

    void recorderPauseExcludedFromPlayed()
    {
        std::int64_t clock = 2'000'000;
        PlayEventRecorder rec;
        rec.setClock([&clock] { return clock; });
        EventSink sink(rec);

        const Track a = makeTrack("/a");
        rec.trackStarted(a, true, "queue_manual");
        clock += 3000;                   // played
        rec.playbackStateChanged(false); // pause
        clock += 10000;                  // paused, excluded
        rec.playbackStateChanged(true);  // resume
        clock += 2000;                   // played
        rec.trackFinishedNaturally(a);

        NT_COMPARE(sink.events.size(), std::size_t{1});
        NT_COMPARE(sink.events.front().playedMs, std::int64_t{5000}); // 3000 + 2000, pause excluded
    }

    void recorderSleepIsNotPlayingTime()
    {
        // Real clocks: only the wall clock moves while the computer sleeps, so
        // the two sources are injected separately.
        std::int64_t wall = 2'000'000;
        std::int64_t playing = 500;
        PlayEventRecorder rec;
        rec.setClock([&wall] { return wall; }, [&playing] { return playing; });
        EventSink sink(rec);

        rec.trackStarted(makeTrack("/a"), true, "queue_manual");
        wall += 10'000;
        playing += 10'000;
        wall += 3'600'000; // an hour asleep
        rec.trackStarted(makeTrack("/b"), true, "queue_manual");

        // A clock correction during playback takes nothing away either.
        wall -= 7'200'000;
        playing += 4'000;
        rec.playbackStateChanged(false);
        rec.playbackCleared();

        NT_COMPARE(sink.events.size(), std::size_t{2});
        NT_COMPARE(sink.events.at(0).outcome, std::string("skipped"));
        NT_COMPARE(sink.events.at(0).playedMs, std::int64_t{10'000});
        NT_FUZZY_COMPARE(sink.events.at(0).completion, 0.05, 1e-12);
        NT_COMPARE(sink.events.at(0).endedAtSecs, std::int64_t{5'610});
        NT_COMPARE(sink.events.at(1).playedMs, std::int64_t{4'000});
    }

    void recorderStoppedAndSessionEnd()
    {
        std::int64_t clock = 3'000'000;
        PlayEventRecorder rec;
        rec.setClock([&clock] { return clock; });
        EventSink sink(rec);

        rec.trackStarted(makeTrack("/a"), true, "queue_manual");
        clock += 4000;
        rec.playbackCleared();
        NT_COMPARE(sink.events.size(), std::size_t{1});
        NT_COMPARE(sink.events.front().outcome, std::string("stopped"));

        rec.trackStarted(makeTrack("/b"), true, "queue_manual");
        clock += 1000;
        rec.flushSessionEnd();
        NT_COMPARE(sink.events.size(), std::size_t{2});
        NT_COMPARE(sink.events.at(1).outcome, std::string("session_end"));

        // A second flush with nothing open emits nothing.
        rec.flushSessionEnd();
        NT_COMPARE(sink.events.size(), std::size_t{2});
    }

    void recorderSessionRollover()
    {
        std::int64_t clock = 10'000'000;
        PlayEventRecorder rec;
        rec.setClock([&clock] { return clock; });
        EventSink sink(rec);

        const Track a = makeTrack("/a");
        const Track b = makeTrack("/b");
        const Track c = makeTrack("/c");

        rec.trackStarted(a, true, "queue_manual");
        clock += 10 * 60 * 1000;                 // 10 min, within the gap
        rec.trackStarted(b, false, "queue_auto"); // emits A
        clock += 2000;
        rec.playbackStateChanged(false);         // pause: idleness starts here
        clock += 40 * 60 * 1000;                 // 40 min paused, past the gap
        rec.trackStarted(c, false, "queue_auto"); // emits B, rolls session
        rec.flushSessionEnd();                   // emits C

        NT_COMPARE(sink.events.size(), std::size_t{3});
        const PlayEvent &ea = sink.events.at(0);
        const PlayEvent &eb = sink.events.at(1);
        const PlayEvent &ec = sink.events.at(2);

        // Within-gap starts share a session and chain previousTrackPath.
        NT_COMPARE(ea.sessionId, eb.sessionId);
        NT_VERIFY(!ea.sessionId.empty());
        NT_COMPARE(eb.previousTrackPath, std::string("/a"));

        // The >30 min idle gap rolls a fresh session and breaks the chain.
        NT_VERIFY(ec.sessionId != eb.sessionId);
        NT_VERIFY(ec.previousTrackPath.empty());
    }

    void recorderLongPlayingTrackKeepsSession()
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
        clock += 40 * 60 * 1000;                 // played 40 min, no other events
        rec.trackStarted(b, false, "queue_auto"); // emits mix as skipped
        rec.flushSessionEnd();                   // emits B

        NT_COMPARE(sink.events.size(), std::size_t{2});
        NT_COMPARE(sink.events.at(0).track.path, std::string("/mix"));
        NT_COMPARE(sink.events.at(1).sessionId, sink.events.at(0).sessionId);
        NT_COMPARE(sink.events.at(1).previousTrackPath, std::string("/mix"));
    }

    void recorderCompletionUnknownWhenNoDuration()
    {
        std::int64_t clock = 4'000'000;
        PlayEventRecorder rec;
        rec.setClock([&clock] { return clock; });
        EventSink sink(rec);

        const Track a = makeTrack("/a", 0); // duration unknown
        rec.trackStarted(a, true, "queue_manual");
        clock += 30000;
        rec.trackFinishedNaturally(a);

        NT_COMPARE(sink.events.size(), std::size_t{1});
        NT_VERIFY(sink.events.front().completion < 0.0);
        NT_COMPARE(sink.events.front().playedMs, std::int64_t{30000});
    }

    void recorderResumeSeedsElapsed()
    {
        std::int64_t clock = 6'000'000;
        PlayEventRecorder rec;
        rec.setClock([&clock] { return clock; });
        EventSink sink(rec);

        const Track a = makeTrack("/a");
        rec.resumeTrack(a, 45000, true, "resume");
        clock += 5000;
        rec.trackFinishedNaturally(a);

        NT_COMPARE(sink.events.size(), std::size_t{1});
        const PlayEvent &e = sink.events.front();
        NT_COMPARE(e.playedMs, std::int64_t{50000}); // 45000 seed + 5000 live
        NT_COMPARE(e.source, std::string("resume"));
        NT_VERIFY(!e.userInitiated);
        // startedAt anchored to when the track originally began (now - elapsed).
        NT_COMPARE(e.startedAtSecs, std::int64_t{(6'000'000 - 45000) / 1000});
    }
};

NT_MAIN(TestPlayEvents)

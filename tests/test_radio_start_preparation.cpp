#include <any>
#include <sstream>
#define private public
#include "app/AppCore.h"
#undef private

#include "core/GenreTags.h"
#include "core/MetadataBlob.h"
#include "db/Database.h"
#include "db/SettingsStore.h"
#include "features/FeatureStore.h"
#include "ipc/IpcServer.h"
#include "native/Json.h"
#include "db/SqlUtil.h"
#include "playback/PlaybackBackend.h"
#include "player/PlayerCore.h"
#include "reco/ArtistRadio.h"
#include "reco/RadioSession.h"
#include "reco/TasteProfile.h"
#include "scrobble/ListenHistoryStore.h"

#include "native_test/NativeRuntimeFixture.h"
#include "native_test/NativeSockets.h"
#include "native_test/NativeTest.h"
#include "native_test/NativeTestSupport.h"

#include <unistd.h>

#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <iomanip>
#include <memory>
#include <mutex>
#include <optional>
#include <random>
#include <span>
#include <string>
#include <thread>
#include <vector>

extern char **environ;

namespace {

using muzaiten::native::Json;

class FakePlayback final : public PlaybackBackend {
public:
    void setProfile(const PlaybackProfile &) override {}
    void play(const std::string &url) override { m_source = url; m_state = State::Playing; }
    void prepareNext(const std::string &) override {}
    void pause() override { m_state = State::Paused; }
    void resume() override { m_state = State::Playing; }
    void stop() override { m_source.clear(); m_state = State::Stopped; }
    void seek(std::int64_t) override {}
    void setVolume(double) override {}
    State state() const override { return m_state; }
    bool hasSource() const override { return !m_source.empty(); }
    std::int64_t position() const override { return 0; }
    std::int64_t duration() const override { return 180000; }
private:
    std::string m_source;
    State m_state = State::Stopped;
};

constexpr int kArtists = 6;
constexpr int kTracksPerArtist = 8;

std::string artistName(int artist)
{
    return "Preparation artist " + std::to_string(artist);
}

std::vector<std::string> componentList(const std::vector<TrackScorer::Component> &components)
{
    std::vector<std::string> listed;
    for (const TrackScorer::Component &component : components) {
        std::ostringstream oss;
        oss << component.name << '=' << std::setprecision(17) << component.value;
        listed.push_back(oss.str());
    }
    return listed;
}

std::int64_t nowEpochSecs()
{
    return std::chrono::duration_cast<std::chrono::seconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
}

std::string trimCopy(std::string_view sv)
{
    while (!sv.empty() && std::isspace(static_cast<unsigned char>(sv.front()))) sv.remove_prefix(1);
    while (!sv.empty() && std::isspace(static_cast<unsigned char>(sv.back()))) sv.remove_suffix(1);
    return std::string(sv);
}

} // namespace

// Radio starts prepare their session on a worker. These tests pin what that
// must not change: the picks a seeded start makes, and that a preparation
// overtaken by a later start, a Stop or a library change never reaches the
// queue or the listening history. A library that changes on every completion
// (a scan importing tracks) still starts after a bounded number of
// preparations, and what the start queues at once is checked live.
class RadioStartPreparationTest final {
public:
    NT_SUITE(RadioStartPreparationTest)
        NT_CASE(seededStartMatchesSynchronousPreparation)
        NT_CASE(secondStartDiscardsEarlierPreparation)
        NT_CASE(stopDiscardsPreparation)
        NT_CASE(libraryChangeDiscardsArtistPreparation)
        NT_CASE(libraryChangeDiscardsSeededPreparation)
        NT_CASE(stopDuringRestoreKeepsRadioOff)
        NT_CASE(seededStartFinishesWhileLibraryKeepsChanging)
        NT_CASE(artistStartFinishesWhileLibraryKeepsChanging)
        NT_CASE(seedRemovedAfterLastSnapshotEndsStart)
        NT_CASE(openingPickRemovedAfterSnapshotIsNotQueued)
        NT_CASE(restoreFinishesWhileLibraryKeepsChanging)
        NT_CASE(delayedIpcStartSucceedsBeyondDefaultCliTimeout)
        NT_CASE(disconnectedOrTimedOutIpcStartNeverReplacesQueue)
        NT_CASE(expandedNeighborCandidatePathsFindsTwoHopNeighborsAndPrefersSonicPool)
        NT_CASE(seedWithUnreadableOriginalDateUsesReleaseYear)
        NT_CASE(artistRadioPreparationAndRestoreShareMultiRecordingCentroidAndFallbacks)
        NT_CASE(mixFindsTheOneFavoriteInALargeLibrary)
        NT_CASE(untaggedFilesWithOneNameAreSeparateSongs)
    NT_END_SUITE()

    void initTestCase()
    {
        std::vector<std::string> toUnset;
        for (char **env = environ; env && *env; ++env) {
            std::string_view entry(*env);
            const auto eq = entry.find('=');
            if (eq != std::string_view::npos) {
                const auto key = entry.substr(0, eq);
                if (key.starts_with("MUZAITEN_")) {
                    toUnset.emplace_back(key);
                }
            }
        }
        for (const auto &key : toUnset) {
            ::unsetenv(key.c_str());
        }
    }

    void init()
    {
        m_root = std::make_unique<nt::TempDir>("radio-preparation-");
        NT_VERIFY(m_root->isValid());
        ::setenv("MUZAITEN_STATE_ROOT", m_root->pathString().c_str(), 1);
    }

    void cleanup()
    {
        m_root.reset();
    }

    // Claim: a seeded start prepared on the worker queues the same first picks,
    // with the same explanations, as the synchronous preparation of the same
    // seed and library with the generator in the same state. Rejects a worker
    // preparation that reads a different library view or drops one of its
    // inputs (seed genres, aliases, neighbours), which moves picks or scores.
    void seededStartMatchesSynchronousPreparation()
    {
        nt::RuntimeFixture runtime([] { return new FakePlayback; });
        NT_VERIFY2(runtime.start(), runtime.startupError().c_str());
        AppCore &core = runtime.core();
        std::vector<Track> tracks;
        populateLibrary(core, &tracks);
        core.database()->setSetting("radio.batchSize", "6");
        const Track seed = core.database()->trackForPath(tracks.at(3).path);
        NT_VERIFY(!seed.path.empty());

        // The synchronous preparation, step for step as Start Radio ran it on
        // the GUI thread.
        const RadioSources sources = core.radioSources();
        const std::unordered_map<std::string, std::string> genreAliases = core.database()->genreAliases();
        const std::unordered_set<std::string> ignoredRadioGenres = core.database()->ignoredRadioGenres();
        const std::unordered_map<std::string, std::string> resolvedSongKeys = sources.resolvedSongKeys();
        const std::vector<std::string> seedGenres = sources.foldedGenresForTrack(seed.path, genreAliases, ignoredRadioGenres);
        const TrackScorer::Candidate anchor = sources.seedCandidate(seed, seedGenres, resolvedSongKeys);
        std::vector<std::string> informativeSeedGenres;
        for (const std::string &g : seedGenres) {
            if (!GenreTags::isNonGenre(g)) informativeSeedGenres.push_back(g);
        }
        std::vector<TrackScorer::Candidate> pool = sources.candidatePool(
            informativeSeedGenres, genreAliases, ignoredRadioGenres, resolvedSongKeys, {seed.path});
        std::unordered_map<std::int64_t, std::vector<float>> embeddings = sources.embeddingsForSession(pool, {anchor});
        std::mt19937_64 synchronousRng(20261019);
        RadioSession synchronous(std::move(pool), sources.affinities(resolvedSongKeys),
                                 sources.genreIdf(genreAliases, ignoredRadioGenres), anchor, core.radioExploration(),
                                 nowEpochSecs(), &synchronousRng, core.radioScoringWeights(),
                                 std::move(embeddings), core.radioSessionDecay());
        synchronous.notePlayed(seed);
        const std::vector<Track> expected = synchronous.nextTracks(5, {seed.path}, [&sources, &seed](const std::string &path) {
            return sources.resolvePick(path, {seed.path});
        });
        NT_COMPARE(expected.size(), std::size_t(5));

        {
            // The worker reads the same library snapshot through its own
            // read-only connections.
            const RadioWorkerStores stores(core.radioStorePaths());
            NT_VERIFY2(stores.isOpen(), stores.error().c_str());
            NT_COMPARE(stores.libraryRevision(), core.liveLibraryRevision());
        }
        std::mt19937_64 workerRng(20261019);
        core.m_radioSessionFactory.makeSeeded = [&workerRng](
            std::vector<TrackScorer::Candidate> sessionPool, std::unordered_map<std::string, TrackScorer::Affinity> sessionAffinities,
            std::unordered_map<std::string, double> sessionGenreIdf, TrackScorer::Candidate sessionSeed, int exploration,
            std::int64_t nowSecs, TrackScorer::Weights weights, std::unordered_map<std::int64_t, std::vector<float>> sessionEmbeddings,
            TrackScorer::RadioSessionDecay decay) {
            return std::make_unique<RadioSession>(
                std::move(sessionPool), std::move(sessionAffinities), std::move(sessionGenreIdf),
                std::move(sessionSeed), exploration, nowSecs, &workerRng, weights,
                std::move(sessionEmbeddings), decay);
        };
        NT_VERIFY(core.startRadio(seed.path));
        NT_TRY_VERIFY_WITH_TIMEOUT(core.m_radioSession != nullptr && !core.radioLoading()
                                     && core.player()->queue().size() == 6, 10000);
        const std::vector<Track> queue = core.player()->queue();
        NT_COMPARE(queue.front().path, seed.path);
        for (std::size_t index = 0; index < expected.size(); ++index) {
            const std::string &path = expected.at(index).path;
            NT_COMPARE(queue.at(index + 1).path, path);
            NT_COMPARE(componentList(core.m_radioSession->reasonComponentsFor(path)),
                     componentList(synchronous.reasonComponentsFor(path)));
        }
        core.stopRadio();
        core.m_radioSessionFactory = {};
    }

    // Claim: when a second start supersedes one still preparing, only the
    // second replaces the queue and records picks; the first reports Canceled.
    // Rejects a superseded preparation that still installs its session.
    void secondStartDiscardsEarlierPreparation()
    {
        nt::RuntimeFixture runtime([] { return new FakePlayback; });
        NT_VERIFY2(runtime.start(), runtime.startupError().c_str());
        AppCore &core = runtime.core();
        populateLibrary(core);
        core.database()->setSetting("radio.batchSize", "3");
        const Track sentinel = sentinelQueue(core);

        Outcome first;
        Outcome second;
        NT_VERIFY(core.startArtistRadio(artistName(0), first.hooks()));
        NT_VERIFY(core.startArtistRadio(artistName(4), second.hooks()));
        NT_TRY_VERIFY_WITH_TIMEOUT(first.outcome && second.outcome && !core.radioLoading(), 10000);

        NT_COMPARE(*first.outcome, AppCore::RadioStartOutcome::Canceled);
        NT_COMPARE(first.queueReplacements, 0);
        NT_COMPARE(*second.outcome, AppCore::RadioStartOutcome::Started);
        NT_COMPARE(second.queueReplacements, 1);
        NT_COMPARE(core.m_radioSessionArtistName, artistName(4));
        const std::vector<Track> queue = core.player()->queue();
        NT_VERIFY(queue.front().path != sentinel.path);
        NT_COMPARE(queue.front().artistName, artistName(4));
        NT_VERIFY(runtime.flushHistory());
        const auto events = core.listenHistory()->radioPickEvents();
        NT_VERIFY(!events.empty());
        for (const auto &event : events) {
            NT_VERIFY2(!core.m_radioSession->reasonComponentsFor(event.track.path).empty(),
                     event.track.path.c_str());
        }
        core.stopRadio();
    }

    // Claim: Stop discards a start still preparing: the queue, playback and
    // history stay as they were and the start reports Canceled. Rejects a
    // preparation that installs after Stop.
    void stopDiscardsPreparation()
    {
        nt::RuntimeFixture runtime([] { return new FakePlayback; });
        NT_VERIFY2(runtime.start(), runtime.startupError().c_str());
        AppCore &core = runtime.core();
        populateLibrary(core);
        const Track sentinel = sentinelQueue(core);

        Outcome start;
        NT_VERIFY(core.startArtistRadio(artistName(1), start.hooks()));
        NT_VERIFY(core.radioLoading());
        core.stopRadio();
        NT_VERIFY(!core.radioLoading());
        NT_TRY_VERIFY_WITH_TIMEOUT(start.outcome.has_value(), 10000);

        NT_COMPARE(*start.outcome, AppCore::RadioStartOutcome::Canceled);
        NT_COMPARE(start.queueReplacements, 0);
        NT_VERIFY(!core.player()->radioActive());
        NT_VERIFY(core.m_radioSession == nullptr);
        NT_COMPARE(core.player()->queue().size(), std::size_t(1));
        NT_COMPARE(core.player()->queue().front().path, sentinel.path);
        NT_VERIFY(runtime.flushHistory());
        NT_VERIFY(core.listenHistory()->radioPickEvents().empty());
    }

    // Claim: a library change after an artist start's preparation read its
    // snapshot discards that preparation and prepares again from the changed
    // library; with the artist gone the start ends Unavailable and nothing
    // reaches the queue or history. Rejects installing the stale preparation,
    // which would queue tracks that have left the library.
    void libraryChangeDiscardsArtistPreparation()
    {
        nt::RuntimeFixture runtime([] { return new FakePlayback; });
        NT_VERIFY2(runtime.start(), runtime.startupError().c_str());
        AppCore &core = runtime.core();
        std::vector<Track> tracks;
        populateLibrary(core, &tracks);
        const Track sentinel = sentinelQueue(core);

        Outcome start;
        NT_VERIFY(core.startArtistRadio(artistName(2), start.hooks()));
        // The preparation has read its snapshot and finished; its completion
        // waits for the event loop.
        NT_VERIFY(nt::RuntimeFixture::waitForThreads(core.m_radioWorkers));
        NT_VERIFY(!start.outcome);
        removeArtist(core, tracks, artistName(2));
        NT_TRY_VERIFY_WITH_TIMEOUT(start.outcome.has_value(), 10000);

        NT_COMPARE(*start.outcome, AppCore::RadioStartOutcome::Unavailable);
        NT_COMPARE(start.queueReplacements, 0);
        NT_VERIFY(!core.radioLoading());
        NT_VERIFY(!core.player()->radioActive());
        NT_COMPARE(core.player()->queue().size(), std::size_t(1));
        NT_COMPARE(core.player()->queue().front().path, sentinel.path);
        NT_VERIFY(runtime.flushHistory());
        NT_VERIFY(core.listenHistory()->radioPickEvents().empty());
    }

    // Claim: a seeded start whose seed leaves the library after the
    // preparation's snapshot never queues picks from that snapshot: it is
    // prepared again, finds the seed gone, and ends. Rejects installing the
    // stale preparation, which would queue and record picks.
    void libraryChangeDiscardsSeededPreparation()
    {
        nt::RuntimeFixture runtime([] { return new FakePlayback; });
        NT_VERIFY2(runtime.start(), runtime.startupError().c_str());
        AppCore &core = runtime.core();
        std::vector<Track> tracks;
        populateLibrary(core, &tracks);
        core.database()->setSetting("radio.batchSize", "4");
        const Track seed = tracks.at(9);

        NT_VERIFY(core.startRadio(seed.path));
        NT_VERIFY(nt::RuntimeFixture::waitForThreads(core.m_radioWorkers));
        NT_VERIFY(core.m_radioSession == nullptr);
        NT_COMPARE(core.database()->markTracksMissing({seed.path}), 1);
        NT_COMPARE(core.database()->removeMissingTracks(), 1);
        NT_TRY_VERIFY_WITH_TIMEOUT(!core.player()->radioActive(), 10000);

        NT_VERIFY(core.m_radioSession == nullptr);
        NT_VERIFY(!core.radioLoading());
        NT_COMPARE(core.player()->queue().size(), std::size_t(1));
        NT_COMPARE(core.player()->queue().front().path, seed.path);
        NT_VERIFY(runtime.flushHistory());
        NT_VERIFY(core.listenHistory()->radioPickEvents().empty());
    }

    // Claim: Stop while the saved session is still being rebuilt at startup
    // wins: radio stays off and the saved state stays cleared. Rejects a late
    // restore that brings back the session the user just stopped.
    void stopDuringRestoreKeepsRadioOff()
    {
        std::vector<Track> tracks;
        {
            nt::RuntimeFixture runtime([] { return new FakePlayback; });
            NT_VERIFY2(runtime.start(), runtime.startupError().c_str());
            AppCore &core = runtime.core();
            populateLibrary(core, &tracks);
        }
        const Json saved{
            {"active", true},
            {"kind", "seeded"},
            {"seedPaths", Json::array({tracks.at(1).path})},
        };
        {
            SettingsStore state(m_root->filePathString("state/state.sqlite"));
            NT_VERIFY(state.isOpen());
            NT_VERIFY(state.setSetting("radio.session.state", saved.dump()));
            NT_VERIFY(nt::RuntimeFixture::flushSettings(state));
        }

        {
            // Control: left alone, the saved session comes back.
            nt::RuntimeFixture runtime([] { return new FakePlayback; });
            NT_VERIFY2(runtime.start(), runtime.startupError().c_str());
            AppCore &core = runtime.core();
            NT_TRY_VERIFY_WITH_TIMEOUT(core.player()->radioActive(), 10000);
            NT_COMPARE(core.m_radioSessionSeedPaths, (std::vector<std::string>{tracks.at(1).path}));
        }

        nt::RuntimeFixture runtime([] { return new FakePlayback; });
        bool preparationPending = false;
        NT_VERIFY2(runtime.start([&preparationPending](AppCore &value) {
            preparationPending = value.m_radioSession == nullptr && !value.m_radioWorkers.empty();
            value.stopRadio();
        }), runtime.startupError().c_str());
        AppCore &core = runtime.core();
        NT_VERIFY(preparationPending);
        NT_VERIFY(nt::RuntimeFixture::waitForThreads(core.m_radioWorkers));
        NT_WAIT(50);

        NT_VERIFY(!core.player()->radioActive());
        NT_VERIFY(core.m_radioSession == nullptr);
        NT_VERIFY(core.settings()->setting("radio.session.state").empty());
    }

    // Claim: a seeded start finishes after kRadioPreparationRetries
    // re-preparations even when the library changes on every completion, as
    // it does while a scan imports tracks. Rejects an unbounded retry, which
    // discards every preparation and never queues the tail.
    void seededStartFinishesWhileLibraryKeepsChanging()
    {
        int completions = 0;
        nt::RuntimeFixture runtime([] { return new FakePlayback; });
        NT_VERIFY2(runtime.start(), runtime.startupError().c_str());
        AppCore &core = runtime.core();
        std::vector<Track> tracks;
        populateLibrary(core, &tracks);
        core.database()->setSetting("radio.batchSize", "4");
        core.m_radioPreparationFinishedHook = [this, &core, &completions]() {
            ++completions;
            addTrack(core, completions);
        };

        NT_VERIFY(core.startRadio(tracks.at(5).path));
        NT_TRY_VERIFY_WITH_TIMEOUT(core.m_radioSession != nullptr && !core.radioLoading(), 10000);

        NT_COMPARE(completions, AppCore::kRadioPreparationRetries + 1);
        NT_VERIFY(core.player()->radioActive());
        NT_COMPARE(core.player()->queue().front().path, tracks.at(5).path);
        NT_VERIFY(core.player()->queue().size() > 1);
        core.m_radioPreparationFinishedHook = {};
        core.stopRadio();
    }

    // Claim: an artist start finishes after kRadioPreparationRetries
    // re-preparations even when the library changes on every completion.
    // Rejects an unbounded retry, which never starts.
    void artistStartFinishesWhileLibraryKeepsChanging()
    {
        int completions = 0;
        nt::RuntimeFixture runtime([] { return new FakePlayback; });
        NT_VERIFY2(runtime.start(), runtime.startupError().c_str());
        AppCore &core = runtime.core();
        populateLibrary(core);
        sentinelQueue(core);
        core.m_radioPreparationFinishedHook = [this, &core, &completions]() {
            ++completions;
            addTrack(core, completions);
        };

        Outcome start;
        NT_VERIFY(core.startArtistRadio(artistName(3), start.hooks()));
        NT_TRY_VERIFY_WITH_TIMEOUT(start.outcome.has_value(), 10000);

        NT_COMPARE(*start.outcome, AppCore::RadioStartOutcome::Started);
        NT_COMPARE(completions, AppCore::kRadioPreparationRetries + 1);
        NT_COMPARE(core.player()->queue().front().artistName, artistName(3));
        core.m_radioPreparationFinishedHook = {};
        core.stopRadio();
    }

    // Claim: a seed removed after the last preparation's snapshot still ends
    // the start, although that preparation installs without another retry.
    // Rejects installing the snapshot unchecked, which queues and records
    // picks for a seed that has left the library, and an unbounded retry,
    // which never ends.
    void seedRemovedAfterLastSnapshotEndsStart()
    {
        int completions = 0;
        nt::RuntimeFixture runtime([] { return new FakePlayback; });
        NT_VERIFY2(runtime.start(), runtime.startupError().c_str());
        AppCore &core = runtime.core();
        std::vector<Track> tracks;
        populateLibrary(core, &tracks);
        core.database()->setSetting("radio.batchSize", "4");
        const Track seed = tracks.at(11);
        core.m_radioPreparationFinishedHook = [this, &core, &completions, &seed]() {
            ++completions;
            if (completions == AppCore::kRadioPreparationRetries + 1) {
                NT_COMPARE(core.database()->markTracksMissing({seed.path}), 1);
                NT_COMPARE(core.database()->removeMissingTracks(), 1);
            } else {
                addTrack(core, completions);
            }
        };

        NT_VERIFY(core.startRadio(seed.path));
        NT_TRY_VERIFY_WITH_TIMEOUT(!core.player()->radioActive(), 10000);

        NT_COMPARE(completions, AppCore::kRadioPreparationRetries + 1);
        NT_VERIFY(core.m_radioSession == nullptr);
        NT_VERIFY(!core.radioLoading());
        NT_COMPARE(core.player()->queue().size(), std::size_t(1));
        NT_COMPARE(core.player()->queue().front().path, seed.path);
        NT_VERIFY(runtime.flushHistory());
        NT_VERIFY(core.listenHistory()->radioPickEvents().empty());
        core.m_radioPreparationFinishedHook = {};
    }

    // Claim: a pool start's opening picks, drawn on the worker, are resolved
    // again against the live library, so a pick removed after the last
    // snapshot is never queued or recorded. Rejects queueing the worker's
    // picks unchecked, and an unbounded retry, which never starts.
    void openingPickRemovedAfterSnapshotIsNotQueued()
    {
        int completions = 0;
        nt::RuntimeFixture runtime([] { return new FakePlayback; });
        NT_VERIFY2(runtime.start(), runtime.startupError().c_str());
        AppCore &core = runtime.core();
        std::vector<Track> tracks;
        populateLibrary(core, &tracks);
        sentinelQueue(core);
        core.database()->setSetting("radio.batchSize", "15");
        core.setRadioRefillThreshold(0);
        TasteProfile taste;
        taste.genres = {{"bebop", 0.5}, {"krautrock", 0.5}};
        const std::string name = "Preparation seed";
        std::string error;
        NT_VERIFY2(TasteProfiles::importProfile(name, taste, false, false, &error), error.c_str());
        std::mt19937_64 rng(20261019);
        core.m_radioSessionFactory.makeAnchorless = [&rng](
            std::vector<TrackScorer::Candidate> sessionPool, std::unordered_map<std::string, TrackScorer::Affinity> sessionAffinities,
            std::unordered_map<std::string, double> sessionGenreIdf, int exploration, std::int64_t nowSecs,
            TrackScorer::Weights weights, std::unordered_map<std::int64_t, std::vector<float>> sessionEmbeddings,
            TrackScorer::RadioSessionDecay decay) {
            return std::make_shared<RadioSession>(
                std::move(sessionPool), std::move(sessionAffinities), std::move(sessionGenreIdf),
                exploration, nowSecs, &rng, weights, std::move(sessionEmbeddings), decay);
        };
        // The last preparation's 15 picks come from 48 tracks of 6 artists;
        // removing all but one artist's 8 leaves at least 7 of them gone.
        core.m_radioPreparationFinishedHook = [this, &core, &completions, &tracks]() {
            ++completions;
            if (completions == AppCore::kRadioPreparationRetries + 1) {
                for (int artist = 1; artist < kArtists; ++artist) {
                    removeArtist(core, tracks, artistName(artist));
                }
            } else {
                addTrack(core, completions);
            }
        };

        Outcome start;
        NT_COMPARE(core.startTasteRadio(name, start.hooks()), AppCore::TasteRadioStart::Started);
        NT_TRY_VERIFY_WITH_TIMEOUT(start.outcome.has_value(), 10000);

        NT_COMPARE(completions, AppCore::kRadioPreparationRetries + 1);
        NT_COMPARE(*start.outcome, AppCore::RadioStartOutcome::Started);
        const std::vector<Track> queue = core.player()->queue();
        NT_VERIFY(!queue.empty());
        for (const Track &track : queue) {
            NT_VERIFY2(!core.database()->trackForPath(track.path).path.empty(), track.path.c_str());
        }
        NT_VERIFY(runtime.flushHistory());
        const auto events = core.listenHistory()->radioPickEvents();
        NT_COMPARE(events.size(), queue.size());
        for (const auto &event : events) {
            NT_VERIFY2(!core.database()->trackForPath(event.track.path).path.empty(), event.track.path.c_str());
        }
        core.m_radioPreparationFinishedHook = {};
        core.stopRadio();
        core.m_radioSessionFactory = {};
    }

    // Claim: the saved session comes back after kRadioPreparationRetries
    // re-preparations even when the library changes on every completion.
    // Rejects an unbounded retry, which never resumes radio.
    void restoreFinishesWhileLibraryKeepsChanging()
    {
        std::vector<Track> tracks;
        {
            nt::RuntimeFixture runtime([] { return new FakePlayback; });
            NT_VERIFY2(runtime.start(), runtime.startupError().c_str());
            AppCore &core = runtime.core();
            populateLibrary(core, &tracks);
        }
        const Json saved{
            {"active", true},
            {"kind", "seeded"},
            {"seedPaths", Json::array({tracks.at(2).path})},
        };
        {
            SettingsStore state(m_root->filePathString("state/state.sqlite"));
            NT_VERIFY(state.isOpen());
            NT_VERIFY(state.setSetting("radio.session.state", saved.dump()));
            NT_VERIFY(nt::RuntimeFixture::flushSettings(state));
        }

        int completions = 0;
        nt::RuntimeFixture runtime([] { return new FakePlayback; });
        NT_VERIFY2(runtime.start([this, &completions](AppCore &value) {
            value.m_radioPreparationFinishedHook = [this, &value, &completions] {
                ++completions;
                addTrack(value, completions);
            };
        }), runtime.startupError().c_str());
        AppCore &core = runtime.core();
        NT_TRY_VERIFY_WITH_TIMEOUT(core.player()->radioActive(), 10000);

        NT_COMPARE(completions, AppCore::kRadioPreparationRetries + 1);
        NT_COMPARE(core.m_radioSessionSeedPaths, std::vector<std::string>{tracks.at(2).path});
        core.m_radioPreparationFinishedHook = {};
        core.stopRadio();
    }

    // Claim: a delayed radio start taking longer than the generic 5s CLI reply
    // timeout still completes cleanly through muzaiten with a matching
    // queue replacement.
    void delayedIpcStartSucceedsBeyondDefaultCliTimeout()
    {
        nt::RuntimeFixture runtime([] { return new FakePlayback; });
        NT_VERIFY2(runtime.start(), runtime.startupError().c_str());
        AppCore &core = runtime.core();
        if (core.ipc() == nullptr || core.ipc()->serverPath().empty()) {
            NT_SKIP("IPC server socket is unavailable in this environment");
        }
        populateLibrary(core);
        const Track sentinel = sentinelQueue(core);

        std::mutex gateMutex;
        std::condition_variable gateCv;
        bool abortDelay = false;
        const auto releaseDelay = nt::makeScopeGuard([&] {
            {
                std::lock_guard lock(gateMutex);
                abortDelay = true;
            }
            gateCv.notify_all();
            core.m_radioPreparationWorkerHook = {};
        });
        core.m_radioPreparationWorkerHook = [&]() {
            std::unique_lock lock(gateMutex);
            gateCv.wait_for(lock, std::chrono::milliseconds(5300), [&] { return abortDelay; });
        };

        const auto cliBinary = (nt::executableDir() / "../muzaiten").lexically_normal();
        NT_VERIFY2(nt::fileExists(cliBinary), cliBinary.string().c_str());

        nt::AsyncProcess cli;
        NT_VERIFY(cli.start(cliBinary.string(), {"--json", "start-artist-radio", artistName(0)},
                            {{"MUZAITEN_STATE_ROOT", m_root->pathString()}}));
        NT_VERIFY(cli.waitForStarted(5000));
        NT_TRY_VERIFY_WITH_TIMEOUT(cli.hasFinished(), 20000);

        const std::string stdoutBytes = trimCopy(cli.readAllStandardOutput());
        const std::string stderrBytes = trimCopy(cli.readAllStandardError());
        NT_VERIFY2(cli.exitedNormally() && cli.exitCode() == 0,
                 ("exit=" + std::to_string(cli.exitCode()) + " stdout=" + stdoutBytes + " stderr=" + stderrBytes).c_str());
        const auto reply = muzaiten::native::parseJsonObject(stdoutBytes).value_or(Json::object());
        NT_VERIFY(muzaiten::native::getBool(reply, "ok"));
        NT_COMPARE(muzaiten::native::getString(reply, "radio"), std::string("started"));
        NT_VERIFY(core.player()->radioActive());
        NT_VERIFY(!core.player()->queue().empty());
        NT_VERIFY(core.player()->queue().front().path != sentinel.path);
        NT_COMPARE(core.player()->queue().front().artistName, artistName(0));
        core.stopRadio();
    }

    // Claim: when an IPC client disconnects or its server deadline expires
    // before deferred radio preparation finishes, the late preparation is
    // canceled and never mutates the queue or history.
    void disconnectedOrTimedOutIpcStartNeverReplacesQueue()
    {
        nt::RuntimeFixture runtime([] { return new FakePlayback; });
        NT_VERIFY2(runtime.start(), runtime.startupError().c_str());
        AppCore &core = runtime.core();
        if (core.ipc() == nullptr || core.ipc()->serverPath().empty()) {
            NT_SKIP("IPC server socket is unavailable in this environment");
        }
        populateLibrary(core);
        const Track sentinel = sentinelQueue(core);
        const std::string serverPath = core.ipc()->serverPath();
        const auto cliBinary = (nt::executableDir() / "../muzaiten").lexically_normal();
        NT_VERIFY2(nt::fileExists(cliBinary), cliBinary.string().c_str());

        struct Gate {
            std::mutex mutex;
            std::condition_variable cv;
            bool arrived = false;
            bool released = false;

            void reset()
            {
                std::lock_guard lock(mutex);
                arrived = false;
                released = false;
            }
            void enter()
            {
                std::unique_lock lock(mutex);
                arrived = true;
                cv.notify_all();
                cv.wait(lock, [this] { return released; });
            }
            bool waitArrived()
            {
                return nt::waitFor([this] {
                    std::lock_guard lock(mutex);
                    return arrived;
                }, 5000);
            }
            void release()
            {
                {
                    std::lock_guard lock(mutex);
                    released = true;
                }
                cv.notify_all();
            }
        } gate;

        const auto cleanupHook = nt::makeScopeGuard([&] {
            gate.release();
            core.m_radioPreparationWorkerHook = {};
        });
        core.m_radioPreparationWorkerHook = [&gate]() { gate.enter(); };

        // 1. Real muzaiten terminated mid-preparation: disconnect cancels
        // preparation and late worker completion never touches the queue.
        {
            gate.reset();
            nt::AsyncProcess cli;
            NT_VERIFY(cli.start(cliBinary.string(), {"--json", "start-artist-radio", artistName(1)},
                                {{"MUZAITEN_STATE_ROOT", m_root->pathString()}}));
            NT_VERIFY(cli.waitForStarted(5000));
            NT_VERIFY(gate.waitArrived());
            NT_VERIFY(core.radioLoading());

            cli.kill();
            NT_VERIFY(cli.waitForFinished(5000));
            NT_TRY_VERIFY_WITH_TIMEOUT(!core.radioLoading(), 5000);

            gate.release();
            NT_VERIFY(nt::RuntimeFixture::waitForThreads(core.m_radioWorkers));
            NT_WAIT(50);

            NT_VERIFY(!core.player()->radioActive());
            NT_VERIFY(core.m_radioSession == nullptr);
            NT_COMPARE(core.player()->queue().size(), std::size_t(1));
            NT_COMPARE(core.player()->queue().front().path, sentinel.path);
            NT_VERIFY(runtime.flushHistory());
            NT_VERIFY(core.listenHistory()->radioPickEvents().empty());
        }

        // 2. Disconnect race before the event loop delivers disconnected():
        // synchronous socket liveness check blocks late queue replacement.
        {
            gate.reset();
            nt::TestSocket socket;
            socket.connectToServer(serverPath);
            NT_VERIFY(nt::waitFor([&] { return socket.isConnected(); }, 2000));
            const Json req{
                {"command", "start-mix"},
                {"args", Json{{"mode", "rediscovery"}}},
            };
            socket.write(req.dump() + '\n');
            socket.flush();
            NT_VERIFY(gate.waitArrived());

            socket.abort();
            gate.release();
            NT_VERIFY(nt::RuntimeFixture::waitForThreads(core.m_radioWorkers));
            NT_WAIT(50);

            NT_VERIFY(!core.player()->radioActive());
            NT_VERIFY(core.m_radioSession == nullptr);
            NT_VERIFY(!core.radioLoading());
            NT_COMPARE(core.player()->queue().size(), std::size_t(1));
            NT_COMPARE(core.player()->queue().front().path, sentinel.path);
            NT_VERIFY(runtime.flushHistory());
            NT_VERIFY(core.listenHistory()->radioPickEvents().empty());
        }

        // 3. Server-side deadline expires before worker finishes: client gets a
        // definitive timeout error and late completion leaves the queue intact.
        {
            gate.reset();
            nt::TestSocket socket;
            socket.connectToServer(serverPath);
            NT_VERIFY(nt::waitFor([&] { return socket.isConnected(); }, 2000));
            const Json req{
                {"command", "start-artist-radio"},
                {"args", Json{
                    {"artist", artistName(2)},
                    {"timeout_ms", 150},
                }},
            };
            socket.write(req.dump() + '\n');
            socket.flush();
            NT_VERIFY(gate.waitArrived());

            std::string rawReply;
            NT_VERIFY(nt::waitFor([&] {
                rawReply += socket.readAll();
                return rawReply.find('\n') != std::string::npos;
            }, 3000));
            const auto reply = muzaiten::native::parseJsonObject(rawReply.substr(0, rawReply.find('\n'))).value_or(Json::object());
            NT_VERIFY(!muzaiten::native::getBool(reply, "ok", true));
            NT_COMPARE(muzaiten::native::getString(reply, "error"), std::string("radio start timed out"));
            NT_VERIFY(!core.radioLoading());

            gate.release();
            NT_VERIFY(nt::RuntimeFixture::waitForThreads(core.m_radioWorkers));
            NT_WAIT(50);

            NT_VERIFY(!core.player()->radioActive());
            NT_VERIFY(core.m_radioSession == nullptr);
            NT_COMPARE(core.player()->queue().size(), std::size_t(1));
            NT_COMPARE(core.player()->queue().front().path, sentinel.path);
            NT_VERIFY(runtime.flushHistory());
            NT_VERIFY(core.listenHistory()->radioPickEvents().empty());
        }

        // 4. Completion dispatched after the monotonic deadline elapsed before
        // the overdue timer fires: final boundary rejects queue mutation and
        // replies with the timeout error.
        {
            core.m_radioPreparationWorkerHook = {};
            const auto clearFinishedHook = nt::makeScopeGuard([&] { core.m_radioPreparationFinishedHook = {}; });
            core.m_radioPreparationFinishedHook = []() {
                std::this_thread::sleep_for(std::chrono::milliseconds(220));
            };
            nt::TestSocket socket;
            socket.connectToServer(serverPath);
            NT_VERIFY(nt::waitFor([&] { return socket.isConnected(); }, 2000));
            const Json req{
                {"command", "start-artist-radio"},
                {"args", Json{
                    {"artist", artistName(3)},
                    {"timeout_ms", 120},
                }},
            };
            socket.write(req.dump() + '\n');
            socket.flush();

            std::string rawReply;
            NT_VERIFY(nt::waitFor([&] {
                rawReply += socket.readAll();
                return rawReply.find('\n') != std::string::npos;
            }, 5000));
            const auto reply = muzaiten::native::parseJsonObject(rawReply.substr(0, rawReply.find('\n'))).value_or(Json::object());
            NT_VERIFY(!muzaiten::native::getBool(reply, "ok", true));
            NT_COMPARE(muzaiten::native::getString(reply, "error"), std::string("radio start timed out"));
            NT_VERIFY(nt::RuntimeFixture::waitForThreads(core.m_radioWorkers));
            NT_WAIT(50);

            NT_VERIFY(!core.radioLoading());
            NT_VERIFY(!core.player()->radioActive());
            NT_VERIFY(core.m_radioSession == nullptr);
            NT_COMPARE(core.player()->queue().size(), std::size_t(1));
            NT_COMPARE(core.player()->queue().front().path, sentinel.path);
            NT_VERIFY(runtime.flushHistory());
            NT_VERIFY(core.listenHistory()->radioPickEvents().empty());
        }

        // 5. Invalid timeout_ms overrides (non-numeric, non-positive, oversized)
        // are rejected explicitly without starting preparation or touching the queue.
        {
            core.m_radioPreparationWorkerHook = {};
            const std::vector<Json> badTimeouts{
                Json(0),
                Json(-50),
                Json("500"),
                Json(nullptr),
                Json(true),
                Json(9999999),
            };
            for (const Json &bad : badTimeouts) {
                nt::TestSocket socket;
                socket.connectToServer(serverPath);
                NT_VERIFY(nt::waitFor([&] { return socket.isConnected(); }, 2000));
                const Json req{
                    {"command", "start-artist-radio"},
                    {"args", Json{
                        {"artist", artistName(4)},
                        {"timeout_ms", bad},
                    }},
                };
                socket.write(req.dump() + '\n');
                socket.flush();

                std::string rawReply;
                NT_VERIFY(nt::waitFor([&] {
                    rawReply += socket.readAll();
                    return rawReply.find('\n') != std::string::npos;
                }, 3000));
                const auto reply = muzaiten::native::parseJsonObject(rawReply.substr(0, rawReply.find('\n'))).value_or(Json::object());
                NT_VERIFY(!muzaiten::native::getBool(reply, "ok", true));
                NT_VERIFY(!muzaiten::native::getString(reply, "error").empty());
                NT_VERIFY(!core.radioLoading());
                NT_VERIFY(!core.player()->radioActive());
                NT_COMPARE(core.player()->queue().size(), std::size_t(1));
                NT_COMPARE(core.player()->queue().front().path, sentinel.path);
            }
        }

        // 6. Omitted timeout_ms still enforces a bounded server-side deadline timer.
        {
            gate.reset();
            core.m_radioPreparationWorkerHook = [&gate]() { gate.enter(); };
            nt::TestSocket socket;
            socket.connectToServer(serverPath);
            NT_VERIFY(nt::waitFor([&] { return socket.isConnected(); }, 2000));
            const Json req{
                {"command", "start-artist-radio"},
                {"args", Json{
                    {"artist", artistName(4)},
                }},
            };
            socket.write(req.dump() + '\n');
            socket.flush();
            NT_VERIFY(gate.waitArrived());

            bool foundBoundedTimer = false;
            for (const auto &[prepId, intervalMs] : core.m_activeDeferredRadioDeadlines) {
                (void)prepId;
                if (intervalMs > 0 && intervalMs <= 30000) {
                    foundBoundedTimer = true;
                    break;
                }
            }
            NT_VERIFY2(foundBoundedTimer, "Expected bounded default deadline timer when timeout_ms is omitted");

            gate.release();
            std::string rawReply;
            NT_VERIFY(nt::waitFor([&] {
                rawReply += socket.readAll();
                return rawReply.find('\n') != std::string::npos;
            }, 5000));
            const auto reply = muzaiten::native::parseJsonObject(rawReply.substr(0, rawReply.find('\n'))).value_or(Json::object());
            NT_VERIFY(muzaiten::native::getBool(reply, "ok"));
            NT_COMPARE(muzaiten::native::getString(reply, "radio"), std::string("started"));
            core.stopRadio();
        }

        // 7. Deadline crossed after the outer acceptance check and before the
        // installation commit boundary: rejects queue replacement and replies
        // with the timeout error.
        {
            core.m_radioPreparationWorkerHook = {};
            const Track freshSentinel = sentinelQueue(core);
            const auto clearCommitHook = nt::makeScopeGuard([&] { core.m_radioPreparationBeforeCommitHook = {}; });
            core.m_radioPreparationBeforeCommitHook = []() {
                std::this_thread::sleep_for(std::chrono::milliseconds(220));
            };
            nt::TestSocket socket;
            socket.connectToServer(serverPath);
            NT_VERIFY(nt::waitFor([&] { return socket.isConnected(); }, 2000));
            const Json req{
                {"command", "start-artist-radio"},
                {"args", Json{
                    {"artist", artistName(1)},
                    {"timeout_ms", 120},
                }},
            };
            socket.write(req.dump() + '\n');
            socket.flush();

            std::string rawReply;
            NT_VERIFY(nt::waitFor([&] {
                rawReply += socket.readAll();
                return rawReply.find('\n') != std::string::npos;
            }, 5000));
            const auto reply = muzaiten::native::parseJsonObject(rawReply.substr(0, rawReply.find('\n'))).value_or(Json::object());
            NT_VERIFY(!muzaiten::native::getBool(reply, "ok", true));
            NT_COMPARE(muzaiten::native::getString(reply, "error"), std::string("radio start timed out"));
            NT_VERIFY(nt::RuntimeFixture::waitForThreads(core.m_radioWorkers));
            NT_WAIT(50);

            NT_VERIFY(!core.radioLoading());
            NT_VERIFY(!core.player()->radioActive());
            NT_VERIFY(core.m_radioSession == nullptr);
            NT_COMPARE(core.player()->queue().size(), std::size_t(1));
            NT_COMPARE(core.player()->queue().front().path, freshSentinel.path);
        }

        // 8. Deadline crossed inside a synchronous observer after the commit
        // boundary (radioActiveChanged(true) before clearAll): once committed,
        // the queue replacement and IPC reply stay consistent ("started",
        // never "radio start timed out").
        {
            core.m_radioPreparationWorkerHook = {};
            core.m_radioPreparationBeforeCommitHook = {};
            const Track freshSentinel = sentinelQueue(core);
            bool stalledOnActivate = false;
            const auto stallConn = core.player()->radioActiveChanged.connectScoped(
                [&stalledOnActivate](bool active) {
                    if (active && !stalledOnActivate) {
                        stalledOnActivate = true;
                        std::this_thread::sleep_for(std::chrono::milliseconds(220));
                    }
                });

            nt::TestSocket socket;
            socket.connectToServer(serverPath);
            NT_VERIFY(nt::waitFor([&] { return socket.isConnected(); }, 2000));
            const Json req{
                {"command", "start-artist-radio"},
                {"args", Json{
                    {"artist", artistName(2)},
                    {"timeout_ms", 120},
                }},
            };
            socket.write(req.dump() + '\n');
            socket.flush();

            std::string rawReply;
            NT_VERIFY(nt::waitFor([&] {
                rawReply += socket.readAll();
                return rawReply.find('\n') != std::string::npos;
            }, 5000));
            const auto reply = muzaiten::native::parseJsonObject(rawReply.substr(0, rawReply.find('\n'))).value_or(Json::object());
            NT_VERIFY(stalledOnActivate);
            NT_VERIFY(muzaiten::native::getBool(reply, "ok"));
            NT_COMPARE(muzaiten::native::getString(reply, "radio"), std::string("started"));
            NT_VERIFY(core.player()->radioActive());
            NT_VERIFY(!core.player()->queue().empty());
            NT_VERIFY(core.player()->queue().front().path != freshSentinel.path);
            core.stopRadio();
        }
    }

    void expandedNeighborCandidatePathsFindsTwoHopNeighborsAndPrefersSonicPool()
    {
        nt::TempDir dir;
        NT_VERIFY(dir.isValid());
        Database db("radio-two-hop-" + nt::randomUuid());
        NT_VERIFY2(db.open(dir.filePathString("library.sqlite")), db.lastError().c_str());

        const auto addFileTrack = [&](const std::string &name, const std::vector<std::string> &genres,
                                      const std::string &rgMbid = {}) -> Track {
            Track t;
            t.parentDir = dir.pathString();
            t.filename = name;
            t.path = dir.filePathString(name);
            t.title = name;
            t.artistName = t.albumArtistName = "Artist " + name;
            t.albumTitle = "Album " + name;
            t.musicBrainz.releaseGroupId = rgMbid;
            t.codec = "flac";
            t.durationMs = 180000;
            MetadataBlob::FullMetadata md;
            if (!genres.empty()) {
                md.tags.emplace("GENRE", genres);
            }
            const auto enc = MetadataBlob::encode(md);
            t.fullMetadataBlob = enc.data;
            t.fullMetadataRawSize = enc.rawSize;
            if (!nt::writeFile(t.path, "x")) return {};
            if (!db.upsertTrack(t)) return {};
            return t;
        };

        const Track anchor = addFileTrack("anchor.flac", {"Rock"}, "rg-anchor");
        const Track hop1 = addFileTrack("hop1.flac", {});
        const Track hop2 = addFileTrack("hop2.flac", {});
        const Track unrelated = addFileTrack("unrelated.flac", {"Rock"});
        NT_VERIFY(!anchor.path.empty() && !hop1.path.empty() && !hop2.path.empty() && !unrelated.path.empty());

        // Build a minimal v3 FeatureStore with 1-hop (100 -> 200) and 2-hop (200 -> 300) edges.
        const auto featuresPath = dir.filePath("features.sqlite");
        {
            auto fdb = muzaiten::native::SqliteDb::open(featuresPath);
            NT_VERIFY(fdb.has_value());
            NT_VERIFY(fdb->exec("CREATE TABLE meta(key TEXT PRIMARY KEY, value TEXT)").has_value());
            NT_VERIFY(fdb->exec("INSERT INTO meta VALUES('schema_version','3')").has_value());
            NT_VERIFY(fdb->exec("CREATE TABLE content_groups(id INTEGER PRIMARY KEY)").has_value());
            NT_VERIFY(fdb->exec("CREATE TABLE files(path TEXT PRIMARY KEY, content_group_id INTEGER, status TEXT DEFAULT 'ok')").has_value());
            NT_VERIFY(fdb->exec("CREATE TABLE track_neighbors(content_group_id INTEGER, neighbor_group_id INTEGER, rank INTEGER, cosine REAL, PRIMARY KEY(content_group_id, neighbor_group_id))").has_value());
            for (int g : {100, 200, 300, 400}) {
                NT_VERIFY(fdb->exec("INSERT INTO content_groups VALUES(" + std::to_string(g) + ")").has_value());
            }
            const std::vector<std::pair<std::string, int>> fileGroups{
                {anchor.path, 100}, {hop1.path, 200}, {hop2.path, 300}, {unrelated.path, 400},
            };
            auto q = fdb->prepare("INSERT INTO files(path, content_group_id, status) VALUES(?, ?, 'ok')");
            NT_VERIFY(q.has_value());
            for (const auto &[p, g] : fileGroups) {
                q->resetAndClear();
                q->bind(1, p);
                q->bind(2, g);
                NT_VERIFY(q->exec().has_value());
            }
            q->reset();
            NT_VERIFY(fdb->exec("INSERT INTO track_neighbors VALUES(100, 200, 1, 0.92)").has_value());
            NT_VERIFY(fdb->exec("INSERT INTO track_neighbors VALUES(200, 100, 1, 0.92)").has_value());
            NT_VERIFY(fdb->exec("INSERT INTO track_neighbors VALUES(200, 300, 2, 0.85)").has_value());
        }

        FeatureStore features(featuresPath.string());
        NT_VERIFY(features.isOpen());
        const RadioSources sources(&db, &features, static_cast<const ListenHistoryStore *>(nullptr));

        // 1-hop helper stays 1-hop; expanded helper reaches hop2 via hop1.
        NT_COMPARE(sources.neighborCandidatePaths({anchor.path}), (std::vector<std::string>{hop1.path}));
        NT_COMPARE(sources.expandedNeighborCandidatePaths({anchor.path}, 10),
                 (std::vector<std::string>{hop1.path, hop2.path}));

        // seedCandidate uses unified albumGroupKey (rg:<mbid>).
        const TrackScorer::Candidate seedCand = sources.seedCandidate(anchor, {"rock"}, {});
        NT_COMPARE(seedCand.albumKey, std::string("rg:rg-anchor"));

        // candidatePool puts 1-hop + 2-hop sonic neighbors ahead of genre rows.
        const std::vector<TrackScorer::Candidate> pool = sources.candidatePool(
            {"rock"}, {}, {}, {}, {anchor.path});
        NT_VERIFY(pool.size() >= 2);
        NT_COMPARE(pool.at(0).path, hop1.path);
        NT_COMPARE(pool.at(1).path, hop2.path);
    }

    // Claim: the song Radio starts from takes its year from the release date
    // when the original date holds no year, as the candidates do.
    void seedWithUnreadableOriginalDateUsesReleaseYear()
    {
        const RadioSources sources(nullptr, nullptr, static_cast<const ListenHistoryStore *>(nullptr));
        const auto yearOf = [&](const char *originalDate, const char *date) {
            Track seed;
            seed.path = "/music/seed.flac";
            seed.originalDate = originalDate;
            seed.date = date;
            return sources.seedCandidate(seed, {}, {}).year;
        };
        NT_COMPARE(yearOf("1972-05-01", "2004"), 1972);
        NT_COMPARE(yearOf("ca. 1972", "2004"), 2004);
        NT_COMPARE(yearOf("0000", "2004-02"), 2004);
        NT_COMPARE(yearOf("72", "2004"), 2004);
        NT_COMPARE(yearOf("0000", "unknown"), 0);
    }

    // Claim: prepareArtistRadio and prepareRestoredRadio both build the same
    // L2-normalized multi-recording CLAP centroid from up to 8 distinct eligible
    // analyzed artist audio groups (honoring NeverRadio and duplicate copies),
    // shift scoring on a contrasting synthetic example in both pinned and drift
    // modes, keep synthetic seed identity and artist song eligibility intact,
    // and fall back cleanly when embeddings are absent or mixed incompatible.
    void artistRadioPreparationAndRestoreShareMultiRecordingCentroidAndFallbacks()
    {
        nt::TempDir dir;
        NT_VERIFY(dir.isValid());
        Database db("artist-centroid-prep-" + nt::randomUuid());
        NT_VERIFY2(db.open(dir.filePathString("library.sqlite")), db.lastError().c_str());

        const auto encodeFloats = [](std::initializer_list<float> values) {
            std::vector<std::uint8_t> blob;
            blob.reserve(values.size() * sizeof(float));
            for (float v : values) {
                std::uint32_t bits = 0;
                std::memcpy(&bits, &v, sizeof(bits));
                blob.push_back(static_cast<std::uint8_t>(bits & 0xFFu));
                blob.push_back(static_cast<std::uint8_t>((bits >> 8) & 0xFFu));
                blob.push_back(static_cast<std::uint8_t>((bits >> 16) & 0xFFu));
                blob.push_back(static_cast<std::uint8_t>((bits >> 24) & 0xFFu));
            }
            return blob;
        };

        const auto addFileTrack = [&](const std::string &name, const std::string &artist, const std::string &title,
                                      int rating, bool userRating, const std::string &genre = "Rock",
                                      const std::string &mbid = {}) -> Track {
            Track t;
            t.parentDir = dir.pathString();
            t.filename = name;
            t.path = dir.filePathString(name);
            t.title = title;
            t.artistName = t.albumArtistName = artist;
            t.albumTitle = "Album " + name;
            t.date = "2005";
            t.musicBrainz.recordingId = mbid;
            t.codec = "flac";
            t.durationMs = 200000;
            t.rating0To100 = rating;
            t.effectiveRating0To100 = rating;
            t.hasUserRating = userRating;
            MetadataBlob::FullMetadata md;
            md.tags.emplace("GENRE", std::vector<std::string>{genre});
            const auto enc = MetadataBlob::encode(md);
            t.fullMetadataBlob = enc.data;
            t.fullMetadataRawSize = enc.rawSize;
            if (!nt::writeFile(t.path, name)) return {};
            if (!db.upsertTrack(t)) return {};
            if (userRating && rating >= 0) {
                if (!db.setUserTrackRating(t.path, rating)) return {};
            }
            return db.trackForPath(t.path);
        };

        const std::string targetArtist = "Centroid Band";
        // Representative (rating 100) is an outlier along [1, 0], duplicated by repDup in the same group.
        const Track rep = addFileTrack("a-rep.flac", targetArtist, "Ballad Intro", 100, true, "Rock", "mbid-rep");
        const Track repDup = addFileTrack("a-rep-dup.flac", targetArtist, "Ballad Intro", 98, true, "Rock", "mbid-rep");
        // NeverRadio track (rating 99) points along [1, 0] and must be excluded from the centroid.
        const Track neverTrack = addFileTrack("a-never.flac", targetArtist, "Excluded Skit", 99, true);
        NT_VERIFY(db.setTrackFlag(neverTrack.path, Database::TrackFlag::NeverRadio, true));
        // Unanalyzed sparse track (rating 97) must not block analyzed lower-rated tracks.
        const Track sparseTrack = addFileTrack("a-sparse.flac", targetArtist, "Unanalyzed", 97, true);
        // Three core tracks point along [0, 1].
        const Track core1 = addFileTrack("a-core1.flac", targetArtist, "Core 1", 95, true);
        const Track core2 = addFileTrack("a-core2.flac", targetArtist, "Core 2", 90, true);
        const Track core3 = addFileTrack("a-core3.flac", targetArtist, "Core 3", 85, true);

        // Two contrasting candidate pool tracks with identical metadata/ratings:
        const Track outlierCandidate = addFileTrack("cand-outlier.flac", "Other Outlier", "Outlier Match", 70, false);
        const Track coreCandidate = addFileTrack("cand-core.flac", "Other Core", "Core Match", 70, false);
        NT_VERIFY(!rep.path.empty() && !repDup.path.empty() && !neverTrack.path.empty()
                && !sparseTrack.path.empty() && !core1.path.empty() && !core2.path.empty()
                && !core3.path.empty() && !outlierCandidate.path.empty() && !coreCandidate.path.empty());

        const auto featuresPath = dir.filePath("features.sqlite");
        {
            auto fdb = muzaiten::native::SqliteDb::open(featuresPath);
            NT_VERIFY(fdb.has_value());
            NT_VERIFY(fdb->exec("CREATE TABLE meta(key TEXT PRIMARY KEY, value TEXT)").has_value());
            NT_VERIFY(fdb->exec("INSERT INTO meta VALUES('schema_version','5')").has_value());
            NT_VERIFY(fdb->exec("CREATE TABLE content_groups(id INTEGER PRIMARY KEY)").has_value());
            NT_VERIFY(fdb->exec(
                "CREATE TABLE files(path TEXT PRIMARY KEY, mtime INTEGER NOT NULL DEFAULT 0,"
                " size INTEGER NOT NULL DEFAULT 0, content_group_id INTEGER,"
                " analyzed_at INTEGER NOT NULL DEFAULT 0, status TEXT NOT NULL DEFAULT 'ok')").has_value());
            NT_VERIFY(fdb->exec(
                "CREATE TABLE features(content_group_id INTEGER PRIMARY KEY, tempo_bpm REAL, loudness_lufs REAL,"
                " spectral_centroid_mean_hz REAL, energy REAL, extractor TEXT NOT NULL, version TEXT NOT NULL)").has_value());
            NT_VERIFY(fdb->exec(
                "CREATE TABLE semantic_generations(id INTEGER PRIMARY KEY, capability TEXT, model TEXT,"
                " checkpoint_sha256 TEXT, feature_revision TEXT, vector_dim INTEGER, active INTEGER)").has_value());
            NT_VERIFY(fdb->exec(
                "CREATE TABLE embeddings(content_group_id INTEGER, generation_id INTEGER, dim INTEGER,"
                " vector BLOB, PRIMARY KEY(content_group_id, generation_id))").has_value());
            NT_VERIFY(fdb->exec(
                "CREATE TABLE track_neighbors(content_group_id INTEGER, neighbor_group_id INTEGER, rank INTEGER,"
                " cosine REAL, generation_id INTEGER, algorithm_revision TEXT, top_k INTEGER,"
                " PRIMARY KEY(content_group_id, generation_id, rank))").has_value());
            const std::string sha(64, 'a');
            {
                auto q = fdb->prepare(
                    "INSERT INTO semantic_generations VALUES(1, 'clap', 'fixture-clap', ?, 'rev1', 2, 1)");
                NT_VERIFY(q.has_value());
                NT_VERIFY(q->bind(1, sha));
                NT_VERIFY(q->exec().has_value());
            }

            for (int g : {10, 11, 12, 13, 14, 100, 200}) {
                NT_VERIFY(fdb->exec("INSERT INTO content_groups VALUES(" + std::to_string(g) + ")").has_value());
            }
            const std::vector<std::pair<std::string, int>> fileGroups{
                {rep.path, 10},
                {repDup.path, 10},
                {neverTrack.path, 11},
                {core1.path, 12},
                {core2.path, 13},
                {core3.path, 14},
                {outlierCandidate.path, 100},
                {coreCandidate.path, 200},
            };
            {
                auto q = fdb->prepare("INSERT INTO files(path, content_group_id, status) VALUES(?, ?, 'ok')");
                NT_VERIFY(q.has_value());
                for (const auto &[p, g] : fileGroups) {
                    q->resetAndClear();
                    q->bind(1, p);
                    q->bind(2, g);
                    NT_VERIFY(q->exec().has_value());
                }
            }
            const std::vector<std::pair<int, std::vector<std::uint8_t>>> embRows{
                {10, encodeFloats({2.0F, 0.0F})},  // non-unit outlier rep
                {11, encodeFloats({1.0F, 0.0F})},  // NeverRadio excluded
                {12, encodeFloats({0.0F, 3.0F})},  // non-unit core 1
                {13, encodeFloats({0.0F, 1.0F})},  // core 2
                {14, encodeFloats({0.0F, 1.0F})},  // core 3
                {100, encodeFloats({1.0F, 0.0F})}, // outlier pool match
                {200, encodeFloats({0.0F, 1.0F})}, // core pool match
            };
            {
                auto q = fdb->prepare("INSERT INTO embeddings VALUES(?, 1, 2, ?)");
                NT_VERIFY(q.has_value());
                for (const auto &[g, blob] : embRows) {
                    q->resetAndClear();
                    q->bind(1, g);
                    NT_VERIFY(q->bindBlob(2, std::span<const std::uint8_t>(blob)));
                    NT_VERIFY(q->exec().has_value());
                }
            }
        }

        const auto audioComponent = [](const std::vector<TrackScorer::Component> &components) {
            for (const auto &c : components) {
                if (c.name == "audio") return c.value;
            }
            return 0.0;
        };
        const auto resolve = [&](const std::string &path) { return db.trackForPath(path); };

        // 1. Fresh preparation produces the normalized 4-group centroid ([1, 3] / sqrt(10)),
        //    preserves synthetic seed identity, and scores coreCandidate above outlierCandidate.
        FeatureStore features(featuresPath.string());
        NT_VERIFY(features.isOpen());
        const RadioSources sources(&db, &features, static_cast<const ListenHistoryStore *>(nullptr));
        const ArtistRadioInputs inputs = prepareArtistRadio(sources, targetArtist);
        NT_COMPARE(inputs.representative.path, rep.path);
        NT_VERIFY(inputs.seedCandidate.path.empty());
        NT_VERIFY(inputs.seedCandidate.songKey.empty());
        NT_COMPARE(inputs.seedCandidate.contentGroupId, std::int64_t(-1));
        NT_COMPARE(inputs.seedCandidate.audioCentroid.size(), std::size_t(2));
        const float expectedX = static_cast<float>(1.0 / std::sqrt(10.0));
        const float expectedY = static_cast<float>(3.0 / std::sqrt(10.0));
        NT_VERIFY(std::abs(inputs.seedCandidate.audioCentroid.at(0) - expectedX) < 1e-5F);
        NT_VERIFY(std::abs(inputs.seedCandidate.audioCentroid.at(1) - expectedY) < 1e-5F);

        // Compare matching session modes. A drifting session updates its
        // musical context as it selects tracks, unlike a pinned session.
        const Json savedArtistState{
            {"active", true},
            {"kind", "artist"},
            {"artistName", targetArtist},
        };
        for (const std::string &anchorMode : {std::string("pinned"), std::string("drift")}) {
            RestoredRadioRequest req;
            req.state = savedArtistState;
            req.kind = "artist";
            req.anchorMode = anchorMode;
            req.exploration = 0;
            req.nowSecs = 1'700'000'000;
            req.weights = TrackScorer::defaultWeights();
            req.sessionDecay = TrackScorer::defaultSessionDecay();
            std::mt19937_64 rng(777u);
            auto fresh = anchorMode == "pinned"
                ? std::make_unique<RadioSession>(inputs.pool, inputs.affinities, inputs.genreIdf,
                    inputs.seedCandidate, req.exploration, req.nowSecs, &rng, req.weights,
                    inputs.embeddings, req.sessionDecay)
                : std::make_unique<RadioSession>(inputs.pool, inputs.affinities, inputs.genreIdf,
                    std::vector<TrackScorer::Candidate>{inputs.seedCandidate}, RadioSession::ContextMode::MovingContext,
                    req.exploration, req.nowSecs, &rng, req.weights, inputs.embeddings, req.sessionDecay);
            NT_COMPARE(fresh->nextTracks(2, {}, resolve).size(), std::size_t(2));
            const double freshCoreAudio = audioComponent(fresh->reasonComponentsFor(coreCandidate.path));
            const double freshOutlierAudio = audioComponent(fresh->reasonComponentsFor(outlierCandidate.path));
            NT_VERIFY(freshCoreAudio > freshOutlierAudio + 0.5);
            const RestoredRadio restored = prepareRestoredRadio(sources, req);
            NT_VERIFY2(restored.session != nullptr, restored.discardReason.c_str());
            NT_COMPARE(restored.representativePath, rep.path);
            const std::vector<Track> picks = restored.session->nextTracks(2, {}, resolve);
            NT_COMPARE(picks.size(), std::size_t(2));
            const double restoredCoreAudio = audioComponent(restored.session->reasonComponentsFor(coreCandidate.path));
            const double restoredOutlierAudio = audioComponent(restored.session->reasonComponentsFor(outlierCandidate.path));
            NT_VERIFY(restoredCoreAudio > restoredOutlierAudio + 0.5);
            NT_VERIFY(std::abs(restoredCoreAudio - freshCoreAudio) < 1e-5);
            NT_VERIFY(std::abs(restoredOutlierAudio - freshOutlierAudio) < 1e-5);
        }

        // 3. Mixed incompatible active generations in v5 fall back cleanly to genre/era scoring.
        {
            auto fdb = muzaiten::native::SqliteDb::open(featuresPath);
            NT_VERIFY(fdb.has_value());
            NT_VERIFY(fdb->exec(
                "INSERT INTO semantic_generations VALUES(2, 'clap', 'other-clap', '"
                + std::string(64, 'b') + "', 'rev2', 2, 1)").has_value());
        }
        {
            FeatureStore mixedFeatures(featuresPath.string());
            NT_VERIFY(mixedFeatures.isOpen());
            const RadioSources mixedSources(&db, &mixedFeatures, static_cast<const ListenHistoryStore *>(nullptr));
            const ArtistRadioInputs fallbackInputs = prepareArtistRadio(mixedSources, targetArtist);
            NT_COMPARE(fallbackInputs.representative.path, rep.path);
            NT_VERIFY(fallbackInputs.seedCandidate.audioCentroid.empty());
            NT_COMPARE(fallbackInputs.seedCandidate.contentGroupId, std::int64_t(-1));
        }
    }

private:
    struct Outcome {
        std::optional<AppCore::RadioStartOutcome> outcome;
        int queueReplacements = 0;

        AppCore::RadioStartHooks hooks()
        {
            AppCore::RadioStartHooks hooks;
            hooks.beforeQueueReplaced = [this]() { ++queueReplacements; };
            hooks.finished = [this](AppCore::RadioStartOutcome finished) { outcome = finished; };
            return hooks;
        }
    };

    // Claim: Rediscovery chooses from the whole library, however large, both
    // when it starts and when a restart restores it. Rejects filtering a random
    // part of the library, which misses most favorites and changes from one
    // start to the next.
    void mixFindsTheOneFavoriteInALargeLibrary()
    {
        nt::RuntimeFixture runtime([] { return new FakePlayback; });
        NT_VERIFY2(runtime.start(), runtime.startupError().c_str());
        AppCore &core = runtime.core();
        constexpr int songs = 10000;
        Track favorite;
        NT_VERIFY(core.database()->beginTransaction());
        for (int number = 0; number < songs; ++number) {
            Track track;
            track.parentDir = m_root->filePathString("music");
            track.filename = "large-" + std::to_string(number) + ".flac";
            track.path = track.parentDir + "/" + track.filename;
            track.title = "Song " + std::to_string(number);
            track.artistName = track.albumArtistName = "Large artist " + std::to_string(number % 500);
            track.durationMs = 180000;
            track.codec = "flac";
            NT_VERIFY2(core.database()->upsertTrack(track), core.database()->lastError().c_str());
            if (number == songs / 2) favorite = track;
        }
        NT_VERIFY(core.database()->commitTransaction());
        const std::int64_t now = nowEpochSecs();
        for (int listen = 0; listen < 6; ++listen) {
            NT_VERIFY(core.listenHistory()->recordListen(favorite, now - 400LL * 86400 + listen * 600, {}) > 0);
        }

        PoolRadioRequest request;
        request.mode = "rediscovery";
        request.batchSize = 1;
        request.nowSecs = now;
        RestoredRadioRequest restore;
        restore.kind = "rediscovery";
        restore.nowSecs = now;
        restore.state = Json::object();
        // A sample of half the library would miss the song every other time.
        for (int attempt = 0; attempt < 8; ++attempt) {
            const PoolRadioStart start = preparePoolRadio(core.radioSources(), request);
            NT_VERIFY2(start.session != nullptr, "attempt " + std::to_string(attempt));
            NT_COMPARE(start.picks.size(), std::size_t(1));
            NT_COMPARE(start.picks.front().path, favorite.path);
            const RestoredRadio restored = prepareRestoredRadio(core.radioSources(), restore);
            NT_VERIFY2(restored.session != nullptr, restored.discardReason);
        }
    }

    // Claim: two files without tags are two songs, even when both are called
    // "01": Radio can pick both, and a choice made for one leaves the other
    // alone. Two copies of a tagged song still count as one.
    void untaggedFilesWithOneNameAreSeparateSongs()
    {
        nt::RuntimeFixture runtime([] { return new FakePlayback; });
        NT_VERIFY2(runtime.start(), runtime.startupError().c_str());
        AppCore &core = runtime.core();
        const auto add = [&](const std::string &folder, const std::string &artist, const std::string &title) {
            Track track;
            track.parentDir = m_root->filePathString("music/" + folder);
            track.filename = "01.flac";
            track.path = track.parentDir + "/" + track.filename;
            track.artistName = track.albumArtistName = artist;
            track.title = title;
            track.albumTitle = folder;
            track.durationMs = 180000;
            track.codec = "flac";
            NT_VERIFY2(core.database()->upsertTrack(track), core.database()->lastError().c_str());
            return track.path;
        };
        // What the scanner stores for a file without tags.
        const std::string first = add("disc1", "[unknown artist]", "01");
        const std::string second = add("disc2", "[unknown artist]", "01");
        const std::string original = add("album", "Tagged artist", "Tagged song");
        const std::string copy = add("best of", "Tagged artist", "Tagged song");

        const auto keys = core.radioSources().resolvedSongKeys();
        NT_VERIFY2(keys.at(first) != keys.at(second), keys.at(first));
        NT_COMPARE(keys.at(original), keys.at(copy));

        NT_VERIFY(core.setTrackFlagForSong(first, "never_radio", true));
        NT_VERIFY(core.setTrackFlagForSong(original, "never_radio", true));
        const auto blocked = core.radioSources().flaggedPaths(Database::TrackFlag::NeverRadio);
        NT_VERIFY(blocked.contains(first));
        NT_VERIFY(!blocked.contains(second));
        NT_VERIFY(blocked.contains(original));
        NT_VERIFY(blocked.contains(copy));
    }

    void populateLibrary(AppCore &core, std::vector<Track> *tracks = nullptr)
    {
        const std::vector<std::string> genres{"Bebop", "Hard Bop", "Krautrock"};
        NT_VERIFY(m_root->mkpath("music"));
        for (int artist = 0; artist < kArtists; ++artist) {
            for (int number = 0; number < kTracksPerArtist; ++number) {
                Track track;
                track.parentDir = m_root->filePathString("music");
                track.filename = "a" + std::to_string(artist) + "-t" + std::to_string(number) + ".flac";
                track.path = track.parentDir + "/" + track.filename;
                track.title = "Track " + std::to_string(number) + " by " + std::to_string(artist);
                track.artistName = track.albumArtistName = artistName(artist);
                track.albumTitle = "Album " + std::to_string(artist) + "-" + std::to_string(number % 2);
                track.trackNumber = number + 1;
                track.date = std::to_string(1960 + artist * 7 + number);
                track.durationMs = 180000 + number * 1000;
                track.codec = "flac";
                MetadataBlob::FullMetadata metadata;
                std::vector<std::string> trackGenres{genres.at(static_cast<std::size_t>(artist) % genres.size())};
                if (number % 3 == 0) {
                    trackGenres.push_back(genres.at(static_cast<std::size_t>(artist + 1) % genres.size()));
                }
                metadata.tags.emplace("GENRE", std::move(trackGenres));
                const auto encoded = MetadataBlob::encode(metadata);
                track.fullMetadataBlob = encoded.data;
                track.fullMetadataRawSize = encoded.rawSize;
                NT_VERIFY(nt::writeFile(track.path, ""));
                NT_VERIFY2(core.database()->upsertTrack(track), core.database()->lastError().c_str());
                if (tracks != nullptr) {
                    tracks->push_back(track);
                }
            }
        }
        NT_VERIFY(core.database()->setGenreAlias("hard bop", "bebop"));
    }

    // A track the library did not have, which moves its revision.
    void addTrack(AppCore &core, int number)
    {
        Track track;
        track.parentDir = m_root->filePathString("music");
        track.filename = "added-" + std::to_string(number) + ".flac";
        track.path = track.parentDir + "/" + track.filename;
        track.title = "Added track " + std::to_string(number);
        track.artistName = track.albumArtistName = "Added artist";
        track.durationMs = 180000;
        track.codec = "flac";
        NT_VERIFY2(core.database()->upsertTrack(track), core.database()->lastError().c_str());
    }

    Track sentinelQueue(AppCore &core)
    {
        Track sentinel;
        sentinel.path = "/radio-preparation-sentinel.flac";
        core.player()->resetQueue({sentinel}, 0);
        return sentinel;
    }

    void removeArtist(AppCore &core, const std::vector<Track> &tracks, const std::string &artist)
    {
        std::vector<std::string> paths;
        for (const Track &track : tracks) {
            if (track.artistName == artist) {
                paths.push_back(track.path);
            }
        }
        NT_COMPARE(core.database()->markTracksMissing(paths), static_cast<int>(paths.size()));
        NT_COMPARE(core.database()->removeMissingTracks(), static_cast<int>(paths.size()));
    }

    std::unique_ptr<nt::TempDir> m_root;
};
NT_MAIN(RadioStartPreparationTest)

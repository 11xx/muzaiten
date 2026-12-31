// Just-in-time radio through the real AppCore provider: one pick per played
// track. A pick prepared ahead of a track boundary is the one that plays, and
// a pick that never plays leaves no history event and no constraint state.
#include <any>
#include <sstream>
#define private public
#include "app/AppCore.h"
#include "player/PlayerCore.h"
#undef private

#include "core/FoldKey.h"
#include "db/Database.h"
#include "native/Json.h"
#include "native_test/NativeRuntimeFixture.h"
#include "native_test/NativeTest.h"
#include "native_test/NativeTestSupport.h"
#include "playback/PlaybackBackend.h"
#include "reco/RadioSession.h"
#include "scrobble/ListenHistoryStore.h"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <random>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

extern char **environ;

namespace {

class FakePlayback final : public PlaybackBackend {
public:
    void setProfile(const PlaybackProfile &) override {}
    void setOutputMode(OutputMode mode, const std::string &device = {}) override
    {
        outputMode = mode;
        outputDevice = device;
    }
    void play(const std::string &url) override
    {
        m_source = url;
        m_state = State::Playing;
        stateChanged(m_state);
    }
    void prepareNext(const std::string &) override {}
    void pause() override
    {
        m_state = State::Paused;
        stateChanged(m_state);
    }
    void resume() override
    {
        m_state = State::Playing;
        stateChanged(m_state);
    }
    void stop() override
    {
        m_source.clear();
        m_state = State::Stopped;
        stateChanged(m_state);
    }
    void seek(std::int64_t) override {}
    void setVolume(double) override {}
    State state() const override { return m_state; }
    bool hasSource() const override { return !m_source.empty(); }
    std::int64_t position() const override { return 0; }
    std::int64_t duration() const override { return 180000; }

    OutputMode outputMode = OutputMode::Normal;
    std::string outputDevice;

private:
    std::string m_source;
    State m_state = State::Stopped;
};

constexpr std::int64_t kNowSecs = 1'000'000'000;
constexpr std::uint32_t kSessionSeed = 20261019;

struct LibraryTrack {
    Track track;
    TrackScorer::Candidate candidate;
};

std::vector<std::string> pathsOf(const std::vector<Track> &tracks, int from = 0)
{
    std::vector<std::string> paths;
    for (std::size_t row = static_cast<std::size_t>(from); row < tracks.size(); ++row) {
        paths.push_back(tracks.at(row).path);
    }
    return paths;
}

std::vector<std::string> historyPaths(nt::RuntimeFixture &runtime)
{
    if (!runtime.flushHistory()) {
        NT_FAIL("Listening history did not commit");
    }
    AppCore &core = runtime.core();
    std::vector<std::string> paths;
    for (const ListenHistoryStore::RadioPickEvent &event : core.listenHistory()->radioPickEvents()) {
        paths.push_back(event.track.path);
    }
    return paths;
}

std::vector<std::string> usedPaths(AppCore &core)
{
    std::vector<std::string> paths = muzaiten::native::getStringList(core.m_radioSession->constraintState(), "usedPaths");
    std::ranges::sort(paths);
    return paths;
}

std::unordered_set<std::string> toStdSet(const std::vector<std::string> &items)
{
    return std::unordered_set<std::string>(items.begin(), items.end());
}

std::string pad2(int value)
{
    char buf[16];
    std::snprintf(buf, sizeof(buf), "%02d", value);
    return buf;
}

} // namespace

class RadioJitTest final {
public:
    NT_SUITE(RadioJitTest)
        NT_CASE(historyRecordsOnlyPlayedPicks)
        NT_DATA_CASE(discardedPickDoesNotConstrainLaterPicks)
        NT_CASE(fixedSeedPlaysThePickSequence)
        NT_CASE(pickPreparedBeforeSessionChangeIsReplaced)
        NT_CASE(pickExcludedBeforeItsBoundaryNeverPlays)
        NT_CASE(songExcludedWhileRadioRunsIsSkippedNotFatal)
        NT_CASE(songExcludedWhileRadioRunsStaysOutOfRefill)
        NT_CASE(skippedPickLeavesHistoryAndConstraintsUntouched)
        NT_CASE(deferredDsdTakeoverCommitsOnlyWhenAccepted)
        NT_CASE(unresolvedPinnedJitCandidateLeavesConstraintsUntouched)
    NT_END_SUITE()

    void initTestCase()
    {
        std::vector<std::string> toUnset;
        if (environ != nullptr) {
            for (char **p = environ; *p != nullptr; ++p) {
                const std::string_view entry(*p);
                const std::size_t eq = entry.find('=');
                if (eq == std::string_view::npos) {
                    continue;
                }
                const std::string_view key = entry.substr(0, eq);
                if (key.starts_with("MUZAITEN_")) {
                    toUnset.emplace_back(key);
                }
            }
        }
        for (const std::string &key : toUnset) {
            ::unsetenv(key.c_str());
        }
    }

    void init()
    {
        m_root = std::make_unique<nt::TempDir>("radio-jit-");
        NT_VERIFY(m_root->isValid());
        ::setenv("MUZAITEN_STATE_ROOT", m_root->pathString().c_str(), 1);
        NT_VERIFY(m_root->mkpath("music"));
        m_runtime = std::make_unique<nt::RuntimeFixture>([this] {
            m_playback = new FakePlayback;
            return m_playback;
        });
        NT_VERIFY2(m_runtime->start(), m_runtime->startupError());
        m_core = &m_runtime->core();
    }

    void cleanup()
    {
        if (m_runtime) {
            NT_VERIFY(m_runtime->shutdown());
        }
        m_runtime.reset();
        m_core = nullptr;
        m_playback = nullptr;
        m_root.reset();
    }

    // Caller-visible claim: the radio-pick history names exactly the picks
    // that played. Rejects a history that also records the pick prepared
    // ahead of each boundary and then discarded.
    void historyRecordsOnlyPlayedPicks()
    {
        startSession(pool(12));
        for (int step = 0; step < 5; ++step) {
            m_playback->finished();
        }

        const auto played = pathsOf(m_core->player()->queue(), 1);
        NT_COMPARE(played.size(), std::size_t{5});
        NT_COMPARE(historyPaths(*m_runtime), played);
        NT_VERIFY(m_core->m_radioPickPaths == toStdSet(played));
    }

    // Caller-visible claim: a pick that never plays leaves the repeat and
    // artist constraints untouched, so the next pick can still choose it or
    // its artist. Rejects a session that stops early because a discarded
    // pick used up the only candidate (repeat) or throttled the only
    // remaining artist (artist).
    void discardedPickDoesNotConstrainLaterPicks_data()
    {
        nt::addRow("repeat", 1, false);
        nt::addRow("artist", 2, true);
    }

    void discardedPickDoesNotConstrainLaterPicks()
    {
        const auto &[candidates, sharedArtist] = nt::fetch<int, bool>();
        const auto library = pool(candidates, sharedArtist);
        startSession(library);

        m_playback->finished();

        const auto played = pathsOf(m_core->player()->queue(), 1);
        NT_COMPARE(played.size(), std::size_t{1});
        NT_COMPARE(historyPaths(*m_runtime), played);
        std::vector<std::string> expectedUsed{m_seed.path, played.front()};
        std::ranges::sort(expectedUsed);
        NT_COMPARE(usedPaths(*m_core), expectedUsed);
    }

    // Caller-visible claim: for a fixed session seed, radio plays the same
    // sequence a session produces when every pick it makes is played. Rejects
    // an owned RNG that advances for a discarded pick, which shifts every
    // later draw.
    void fixedSeedPlaysThePickSequence()
    {
        const auto library = pool(12);
        startSession(library);
        for (int step = 0; step < 6; ++step) {
            m_playback->finished();
        }

        std::mt19937_64 referenceRng(kSessionSeed);
        RadioSession reference = session(library, &referenceRng);
        reference.notePlayed(m_seed);
        std::unordered_set<std::string> exclude{m_seed.path};
        std::vector<std::string> expected;
        for (int step = 0; step < 6; ++step) {
            const std::vector<Track> picks = reference.nextTracks(1, exclude, [this](const std::string &path) {
                return m_core->database()->trackForPath(path);
            });
            NT_COMPARE(picks.size(), std::size_t{1});
            expected.push_back(picks.front().path);
            exclude.insert(picks.front().path);
            reference.notePlayed(picks.front());
        }

        NT_COMPARE(pathsOf(m_core->player()->queue(), 1), expected);
    }

    // Caller-visible claim: a pick prepared before the session changed is
    // replaced at the boundary by one drawn from the changed session, and
    // only the replacement is recorded. Rejects playing a pick scored against
    // settings the user has since changed, and recording both.
    void pickPreparedBeforeSessionChangeIsReplaced()
    {
        startSession(pool(12));
        int proposals = 0;
        countProposals(&proposals);
        m_core->setRadioExploration(90, /*persist=*/false);

        m_playback->finished();

        // The replacement, then the pick prepared for the next boundary.
        NT_COMPARE(proposals, 2);
        const auto played = pathsOf(m_core->player()->queue(), 1);
        NT_COMPARE(played.size(), std::size_t{1});
        NT_COMPARE(historyPaths(*m_runtime), played);
        std::vector<std::string> expectedUsed{m_seed.path, played.front()};
        std::ranges::sort(expectedUsed);
        NT_COMPARE(usedPaths(*m_core), expectedUsed);
    }

    // Caller-visible claim: a track excluded from radio after it was drawn
    // never plays as the prepared pick. Rejects playing a pick the user has
    // since marked Never play on radio.
    void pickExcludedBeforeItsBoundaryNeverPlays()
    {
        const auto library = pool(2);
        startSession(library);
        for (const LibraryTrack &entry : library) {
            NT_VERIFY(m_core->setTrackFlagForSong(entry.track.path, "never_radio", true));
        }

        m_playback->finished();

        NT_COMPARE(pathsOf(m_core->player()->queue()), (std::vector<std::string>{m_seed.path}));
        NT_VERIFY(historyPaths(*m_runtime).empty());
    }

    // Caller-visible claim: marking most of the pool Never play on radio while
    // a session runs leaves the rest playable. Rejects a draw that lands on an
    // excluded track, is refused at the boundary and ends the session early.
    void songExcludedWhileRadioRunsIsSkippedNotFatal()
    {
        const auto library = pool(10);
        startSession(library);
        std::vector<std::string> allowed;
        for (std::size_t index = 0; index < library.size(); ++index) {
            const std::string &path = library.at(index).track.path;
            if (index < 8) NT_VERIFY(m_core->setTrackFlagForSong(path, "never_radio", true));
            else allowed.push_back(path);
        }

        for (std::size_t step = 0; step < allowed.size(); ++step) {
            m_playback->finished();
        }

        auto played = pathsOf(m_core->player()->queue(), 1);
        std::ranges::sort(played);
        NT_COMPARE(played, allowed);
    }

    // Caller-visible claim: a refill of the queue adds none of the tracks
    // marked Never play on radio since the session started, and still adds the
    // others.
    void songExcludedWhileRadioRunsStaysOutOfRefill()
    {
        const auto library = pool(10);
        startSession(library);
        std::vector<std::string> allowed;
        for (std::size_t index = 0; index < library.size(); ++index) {
            const std::string &path = library.at(index).track.path;
            if (index < 8) NT_VERIFY(m_core->setTrackFlagForSong(path, "never_radio", true));
            else allowed.push_back(path);
        }

        m_core->appendRadioBatch(static_cast<int>(library.size()));
        NT_TRY_VERIFY_WITH_TIMEOUT(!m_core->m_radioTopUpInProgress, 5000);

        auto queued = pathsOf(m_core->player()->queue(), 1);
        std::ranges::sort(queued);
        NT_COMPARE(queued, allowed);
    }

    // Caller-visible claim: a JIT pick rejected by PlaybackStartPlan::Skip
    // leaves no radio pick history and does not consume repeat or artist
    // constraints. A later playable pick by the same artist, or the skipped
    // pick once playable, still plays and commits once.
    void skippedPickLeavesHistoryAndConstraintsUntouched()
    {
        // Single candidate skipped: stops cleanly with zero history/constraints,
        // and remains eligible once the planner admits it.
        const auto single = pool(1);
        startSession(single);
        bool skipCandidate = true;
        m_core->player()->setPlaybackStartPlanner([&](const Track &track) {
            PlayerCore::PlaybackStartPlan plan;
            if (skipCandidate && track.path == single.front().track.path) {
                plan.action = PlayerCore::PlaybackStartPlan::Action::Skip;
                plan.reason = "output policy skipped track";
            }
            return plan;
        });

        nt::SignalSpy skippedSpy(m_core->player()->trackStartSkipped);
        m_playback->finished();

        NT_COMPARE(skippedSpy.count(), std::size_t{1});
        NT_COMPARE(skippedSpy.arg<0>(0).path, single.front().track.path);
        NT_COMPARE(pathsOf(m_core->player()->queue()), (std::vector<std::string>{m_seed.path}));
        NT_COMPARE(m_playback->state(), PlaybackBackend::State::Stopped);
        NT_VERIFY(historyPaths(*m_runtime).empty());
        NT_COMPARE(usedPaths(*m_core), (std::vector<std::string>{m_seed.path}));
        NT_VERIFY(m_core->m_radioPickPaths.empty());

        skipCandidate = false;
        m_core->player()->playAt(0);
        m_playback->finished();

        const std::string singlePath = single.front().track.path;
        NT_COMPARE(pathsOf(m_core->player()->queue(), 1), (std::vector<std::string>{singlePath}));
        NT_COMPARE(historyPaths(*m_runtime), (std::vector<std::string>{singlePath}));
        std::vector<std::string> expectedSingle{m_seed.path, singlePath};
        std::ranges::sort(expectedSingle);
        NT_COMPARE(usedPaths(*m_core), expectedSingle);
        NT_VERIFY(m_core->m_radioPickPaths == toStdSet({singlePath}));

        // Two same-artist candidates: skipping the prepared pick leaves the
        // artist unthrottled so the fallback plays and commits once.
        const auto pair = pool(2, /*sharedArtist=*/true, "pair");
        auto historyBeforePair = historyPaths(*m_runtime);
        m_core->player()->setPlaybackStartPlanner({});
        startSession(pair);
        const std::string firstPrepared = m_core->player()->m_preparedNext.injected.path;
        NT_VERIFY(!firstPrepared.empty());
        const std::string fallbackPath = pair.at(0).track.path == firstPrepared
            ? pair.at(1).track.path : pair.at(0).track.path;
        m_core->player()->setPlaybackStartPlanner([firstPrepared](const Track &track) {
            PlayerCore::PlaybackStartPlan plan;
            if (track.path == firstPrepared) {
                plan.action = PlayerCore::PlaybackStartPlan::Action::Skip;
                plan.reason = "skipped for fallback test";
            }
            return plan;
        });

        m_playback->finished();

        NT_COMPARE(pathsOf(m_core->player()->queue(), 1), (std::vector<std::string>{fallbackPath}));
        NT_COMPARE(m_core->player()->currentTrack().path, fallbackPath);
        auto expectedHistory = historyBeforePair;
        expectedHistory.push_back(fallbackPath);
        NT_COMPARE(historyPaths(*m_runtime), expectedHistory);
        std::vector<std::string> expectedFallback{m_seed.path, fallbackPath};
        std::ranges::sort(expectedFallback);
        NT_COMPARE(usedPaths(*m_core), expectedFallback);
        NT_VERIFY(m_core->m_radioPickPaths == toStdSet({fallbackPath}));
    }

    // Caller-visible claim: a JIT pick deferred for DSD takeover is not
    // committed while waiting, on decline, or on supersession; accepting it
    // commits cleanly once and switches to native DSD.
    void deferredDsdTakeoverCommitsOnlyWhenAccepted()
    {
        auto makeDsdPair = [this](const std::string &prefix) {
            std::vector<LibraryTrack> pair;
            LibraryTrack dsd;
            dsd.track = libraryTrack(prefix + "-dsd", "DSD Artist", "dsf", "dsf");
            dsd.candidate.path = dsd.track.path;
            dsd.candidate.songKey = "song:" + prefix + "-dsd";
            dsd.candidate.artistFolded = FoldKey::fold(dsd.track.artistName);
            dsd.candidate.albumKey = "album:" + prefix + "-dsd";
            dsd.candidate.genresFolded = {"rock"};
            dsd.candidate.effectiveRating0To100 = 100;
            dsd.candidate.hasUserRating = true;
            pair.push_back(dsd);

            LibraryTrack pcm;
            pcm.track = libraryTrack(prefix + "-pcm", "DSD Artist");
            pcm.candidate.path = pcm.track.path;
            pcm.candidate.songKey = "song:" + prefix + "-pcm";
            pcm.candidate.artistFolded = FoldKey::fold(pcm.track.artistName);
            pcm.candidate.albumKey = "album:" + prefix + "-pcm";
            pcm.candidate.genresFolded = {"rock"};
            pcm.candidate.effectiveRating0To100 = 0;
            pcm.candidate.hasUserRating = true;
            pair.push_back(pcm);
            return pair;
        };

        auto installDsdPlanner = [this](const std::string &dsdPath) {
            m_core->player()->setPlaybackStartPlanner([dsdPath](const Track &track) {
                PlayerCore::PlaybackStartPlan plan;
                if (track.path == dsdPath) {
                    plan.action = PlayerCore::PlaybackStartPlan::Action::DeferForDsdTakeover;
                    plan.device = "hw:0,0";
                }
                return plan;
            });
        };

        // 1. Declined takeover: nothing committed for the DSD pick; same-artist
        // PCM fallback plays and commits once.
        const auto declinePair = makeDsdPair("decline");
        startSession(declinePair, /*exploration=*/0);
        NT_COMPARE(m_core->player()->m_preparedNext.injected.path, declinePair.at(0).track.path);
        installDsdPlanner(declinePair.at(0).track.path);

        m_playback->finished();
        const auto pendingDecline = m_core->player()->pendingDsdTakeoverRequest();
        NT_VERIFY(pendingDecline.has_value());
        NT_COMPARE(pendingDecline->track.path, declinePair.at(0).track.path);
        NT_COMPARE(pathsOf(m_core->player()->queue()), (std::vector<std::string>{m_seed.path}));
        NT_VERIFY(historyPaths(*m_runtime).empty());
        NT_COMPARE(usedPaths(*m_core), (std::vector<std::string>{m_seed.path}));
        NT_VERIFY(m_core->m_radioPickPaths.empty());

        m_core->player()->resolveDsdTakeover(false);

        const std::string declinePcm = declinePair.at(1).track.path;
        NT_COMPARE(m_core->player()->currentTrack().path, declinePcm);
        NT_COMPARE(pathsOf(m_core->player()->queue(), 1), (std::vector<std::string>{declinePcm}));
        NT_COMPARE(historyPaths(*m_runtime), (std::vector<std::string>{declinePcm}));
        std::vector<std::string> expectedDecline{m_seed.path, declinePcm};
        std::ranges::sort(expectedDecline);
        NT_COMPARE(usedPaths(*m_core), expectedDecline);
        NT_VERIFY(m_core->m_radioPickPaths == toStdSet({declinePcm}));

        // 2. Accepted takeover control: commits once and plays in NativeDsd mode.
        m_core->player()->setPlaybackStartPlanner({});
        const auto acceptPair = makeDsdPair("accept");
        startSession(acceptPair, /*exploration=*/0);
        NT_COMPARE(m_core->player()->m_preparedNext.injected.path, acceptPair.at(0).track.path);
        installDsdPlanner(acceptPair.at(0).track.path);
        const std::size_t historyBeforeAccept = historyPaths(*m_runtime).size();

        m_playback->finished();
        NT_VERIFY(m_core->player()->pendingDsdTakeoverRequest().has_value());
        NT_COMPARE(historyPaths(*m_runtime).size(), historyBeforeAccept);
        NT_COMPARE(usedPaths(*m_core), (std::vector<std::string>{m_seed.path}));
        NT_VERIFY(m_core->m_radioPickPaths.empty());

        m_core->player()->resolveDsdTakeover(true);

        const std::string acceptDsd = acceptPair.at(0).track.path;
        NT_COMPARE(m_core->player()->currentTrack().path, acceptDsd);
        NT_COMPARE(m_playback->outputMode, PlaybackBackend::OutputMode::NativeDsd);
        NT_COMPARE(m_playback->outputDevice, std::string("hw:0,0"));
        NT_COMPARE(pathsOf(m_core->player()->queue(), 1), (std::vector<std::string>{acceptDsd}));
        const auto historyAfterAccept = historyPaths(*m_runtime);
        NT_COMPARE(historyAfterAccept.size(), historyBeforeAccept + 1);
        NT_COMPARE(historyAfterAccept.back(), acceptDsd);
        std::vector<std::string> expectedAccept{m_seed.path, acceptDsd};
        std::ranges::sort(expectedAccept);
        NT_COMPARE(usedPaths(*m_core), expectedAccept);
        NT_VERIFY(m_core->m_radioPickPaths == toStdSet({acceptDsd}));

        // 3. Superseded while deferred: stop() cancels pending takeover and late
        // resolveDsdTakeover(true) is a no-op with zero commit.
        m_core->player()->setPlaybackStartPlanner({});
        const auto supersedePair = makeDsdPair("supersede");
        startSession(supersedePair, /*exploration=*/0);
        NT_COMPARE(m_core->player()->m_preparedNext.injected.path, supersedePair.at(0).track.path);
        installDsdPlanner(supersedePair.at(0).track.path);
        const std::size_t historyBeforeSupersede = historyPaths(*m_runtime).size();

        m_playback->finished();
        NT_VERIFY(m_core->player()->pendingDsdTakeoverRequest().has_value());
        m_core->player()->stop();
        NT_VERIFY(!m_core->player()->pendingDsdTakeoverRequest().has_value());
        m_core->player()->resolveDsdTakeover(true);

        NT_COMPARE(pathsOf(m_core->player()->queue()), (std::vector<std::string>{m_seed.path}));
        NT_COMPARE(historyPaths(*m_runtime).size(), historyBeforeSupersede);
        NT_COMPARE(usedPaths(*m_core), (std::vector<std::string>{m_seed.path}));
        NT_VERIFY(m_core->m_radioPickPaths.empty());
    }

    // Caller-visible claim: in a permanent single-anchor JIT session, an
    // unresolvable candidate neither consumes repeat/song-key/artist/album
    // constraints nor persists a mutated clone when all candidates fail.
    void unresolvedPinnedJitCandidateLeavesConstraintsUntouched()
    {
        m_seed = libraryTrack("pinned-seed", "Seed artist");
        TrackScorer::Candidate seedCandidate;
        seedCandidate.path = m_seed.path;
        seedCandidate.songKey = "song:pinned-seed";
        seedCandidate.artistFolded = FoldKey::fold(m_seed.artistName);
        seedCandidate.albumKey = "album:pinned-seed";
        seedCandidate.genresFolded = {"rock"};

        LibraryTrack missing;
        missing.track = libraryTrack("pinned-missing", "Shared Pinned Artist");
        missing.candidate.path = missing.track.path;
        missing.candidate.songKey = "song:pinned-missing";
        missing.candidate.artistFolded = FoldKey::fold(missing.track.artistName);
        missing.candidate.albumKey = "album:shared-pinned";
        missing.candidate.genresFolded = {"rock"};
        missing.candidate.effectiveRating0To100 = 100;
        missing.candidate.hasUserRating = true;

        LibraryTrack playable;
        playable.track = libraryTrack("pinned-playable", "Shared Pinned Artist");
        playable.candidate.path = playable.track.path;
        playable.candidate.songKey = "song:pinned-playable";
        playable.candidate.artistFolded = FoldKey::fold(playable.track.artistName);
        playable.candidate.albumKey = "album:shared-pinned";
        playable.candidate.genresFolded = {"rock"};
        playable.candidate.effectiveRating0To100 = 40;
        playable.candidate.hasUserRating = true;

        // First mark the highest-rated candidate unresolvable by removing it from the DB.
        NT_COMPARE(m_core->database()->markTracksMissing({missing.track.path}), 1);
        NT_COMPARE(m_core->database()->removeMissingTracks(), 1);

        std::vector<TrackScorer::Candidate> candidates{missing.candidate, playable.candidate};
        m_core->m_radioPickPaths.clear();
        m_core->player()->resetQueue({m_seed}, 0);
        m_rng.seed(kSessionSeed);
        auto pinnedSession = std::make_unique<RadioSession>(
            candidates, std::unordered_map<std::string, TrackScorer::Affinity>{},
            std::unordered_map<std::string, double>{},
            seedCandidate, /*exploration0To100=*/0, kNowSecs, &m_rng);
        // Pre-populate album count to 1 so consuming an album slot on the missing
        // candidate would hit kAlbumCap (2) and block the same-album fallback.
        muzaiten::native::Json preState = pinnedSession->constraintState();
        preState["albumGroupCounts"] = muzaiten::native::Json{{"album:shared-pinned", 1}};
        pinnedSession->restoreConstraintState(preState);
        m_core->m_radioSession = std::move(pinnedSession);
        m_core->m_radioSessionKind = "seeded";
        m_core->m_radioSessionSeedPath = m_seed.path;
        m_core->m_radioSessionSeedPaths = {m_seed.path};
        m_core->m_radioSessionAnchorMode = "pinned";
        m_core->setRadioBatchSize(1);
        m_core->player()->setRadioActive(true);
        m_core->installRadioProvider(/*markPicksAsRadio=*/true);
        m_core->player()->playAt(0);

        // Next falls through to the same-artist, same-album playable candidate.
        m_playback->finished();
        const std::string playablePath = playable.track.path;
        const std::string missingPath = missing.track.path;
        NT_COMPARE(pathsOf(m_core->player()->queue(), 1), (std::vector<std::string>{playablePath}));
        NT_COMPARE(m_core->player()->currentTrack().path, playablePath);

        const muzaiten::native::Json stateAfter = m_core->m_radioSession->constraintState();
        const auto usedAfter = usedPaths(*m_core);
        NT_VERIFY(std::ranges::find(usedAfter, missingPath) == usedAfter.end());
        NT_VERIFY(std::ranges::find(usedAfter, playablePath) != usedAfter.end());
        const auto usedKeys = muzaiten::native::getStringList(stateAfter, "usedSongKeys");
        NT_VERIFY(std::ranges::find(usedKeys, missing.candidate.songKey) == usedKeys.end());
        NT_VERIFY(std::ranges::find(usedKeys, playable.candidate.songKey) != usedKeys.end());
        NT_COMPARE(muzaiten::native::getInt(muzaiten::native::getObjectOrEmpty(stateAfter, "albumGroupCounts"),
                     "album:shared-pinned"), 2);
        NT_VERIFY(m_core->m_radioSession->reasonFor(missing.track.path).empty());

        // When every candidate fails to resolve, proposeRadioPicks must not
        // mutate or persist constraint state, so once a track returns it can still play.
        LibraryTrack sole;
        sole.track = libraryTrack("pinned-sole", "Sole Pinned Artist");
        sole.candidate.path = sole.track.path;
        sole.candidate.songKey = "song:pinned-sole";
        sole.candidate.artistFolded = FoldKey::fold(sole.track.artistName);
        sole.candidate.albumKey = "album:pinned-sole";
        sole.candidate.genresFolded = {"rock"};
        NT_COMPARE(m_core->database()->markTracksMissing({sole.track.path}), 1);
        NT_COMPARE(m_core->database()->removeMissingTracks(), 1);

        m_core->m_radioPickPaths.clear();
        m_core->player()->resetQueue({m_seed}, 0);
        m_rng.seed(kSessionSeed);
        m_core->m_radioSession = std::make_unique<RadioSession>(
            std::vector<TrackScorer::Candidate>{sole.candidate},
            std::unordered_map<std::string, TrackScorer::Affinity>{},
            std::unordered_map<std::string, double>{},
            seedCandidate, /*exploration0To100=*/0, kNowSecs, &m_rng);
        m_core->installRadioProvider(/*markPicksAsRadio=*/true);
        m_core->player()->playAt(0);

        const muzaiten::native::Json beforeEmpty = m_core->m_radioSession->constraintState();
        m_playback->finished();
        NT_COMPARE(pathsOf(m_core->player()->queue()), (std::vector<std::string>{m_seed.path}));
        NT_VERIFY(m_core->m_radioSession->constraintState() == beforeEmpty);
        NT_VERIFY(m_core->m_radioSession->reasonFor(sole.track.path).empty());

        // Restore sole track to DB: because constraints were untouched, it now plays.
        NT_VERIFY(m_core->database()->upsertTrack(sole.track));
        m_core->player()->playAt(0);
        m_playback->finished();
        NT_COMPARE(pathsOf(m_core->player()->queue(), 1), (std::vector<std::string>{sole.track.path}));
    }

private:
    // Counts the provider's proposals from here on.
    void countProposals(int *proposals)
    {
        PlayerCore *player = m_core->player();
        player->m_radioTracks = [inner = player->m_radioTracks, proposals](int count, const std::unordered_set<std::string> &exclude) {
            ++*proposals;
            return inner(count, exclude);
        };
    }

    Track libraryTrack(const std::string &name, const std::string &artist,
                       const std::string &extension = "flac",
                       const std::string &codec = "flac")
    {
        const std::string rel = "music/" + name + "." + extension;
        const auto fullPath = m_root->filePath(rel);
        Track track;
        track.path = fullPath.string();
        track.parentDir = m_root->filePathString("music");
        track.filename = fullPath.filename().string();
        track.title = name;
        track.artistName = track.albumArtistName = artist;
        track.albumTitle = "Album " + name;
        track.durationMs = 180000;
        track.codec = codec;
        NT_VERIFY2(m_root->writeFile(rel, "fake playback fixture\n"), "cannot write fixture " + track.path);
        NT_VERIFY2(m_core->database()->upsertTrack(track), "cannot store fixture " + m_core->database()->lastError());
        return m_core->database()->trackForPath(track.path);
    }

    std::vector<LibraryTrack> pool(int count, bool sharedArtist = false, const std::string &prefix = "pick")
    {
        std::vector<LibraryTrack> library;
        for (int index = 0; index < count; ++index) {
            const std::string name = prefix + "-" + pad2(index);
            const std::string artist = sharedArtist ? std::string("Shared artist") : ("Artist " + name);
            LibraryTrack entry;
            entry.track = libraryTrack(name, artist);
            entry.candidate.path = entry.track.path;
            entry.candidate.songKey = "song:" + name;
            entry.candidate.artistFolded = FoldKey::fold(artist);
            entry.candidate.albumKey = "album:" + name;
            entry.candidate.genresFolded = {"rock"};
            library.push_back(std::move(entry));
        }
        return library;
    }

    static RadioSession session(const std::vector<LibraryTrack> &library, std::mt19937_64 *rng,
                                int exploration = 30)
    {
        std::vector<TrackScorer::Candidate> candidates;
        for (const LibraryTrack &entry : library) {
            candidates.push_back(entry.candidate);
        }
        return RadioSession(candidates, {}, {}, std::vector<TrackScorer::Candidate>{},
                            RadioSession::ContextMode::MovingContext, exploration, kNowSecs, rng);
    }

    // A drifting just-in-time session whose seed is current at the queue end.
    void startSession(const std::vector<LibraryTrack> &library, int exploration = 30)
    {
        m_seed = libraryTrack("seed", "Seed artist");
        m_core->m_radioPickPaths.clear();
        m_core->player()->resetQueue({m_seed}, 0);
        m_rng.seed(kSessionSeed);
        m_core->m_radioSession = std::make_unique<RadioSession>(session(library, &m_rng, exploration));
        m_core->m_radioSessionKind = "seeded";
        m_core->m_radioSessionSeedPath = m_seed.path;
        m_core->m_radioSessionSeedPaths = {m_seed.path};
        m_core->m_radioSessionAnchorMode = "drift";
        m_core->setRadioBatchSize(1);
        m_core->player()->setRadioActive(true);
        m_core->installRadioProvider(/*markPicksAsRadio=*/true);
        m_core->player()->playAt(0);
        NT_COMPARE(m_core->player()->currentTrack().path, m_seed.path);
    }

    std::unique_ptr<nt::TempDir> m_root;
    std::unique_ptr<nt::RuntimeFixture> m_runtime;
    AppCore *m_core = nullptr;
    FakePlayback *m_playback = nullptr;
    std::mt19937_64 m_rng;
    Track m_seed;
};

NT_MAIN(RadioJitTest)

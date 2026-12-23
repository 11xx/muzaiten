#include "native_test/NativeAudioDeviceFixtures.h"
#include "native_test/NativeTest.h"
#include "native_test/NativeTestSupport.h"

#include "app/AppCore.h"
#include "core/MediaRef.h"
#include "core/RuntimeIdentity.h"
#include "harness/ContractFakeBackend.h"
#include "harness/ContractFakeMediaResolver.h"
#include "harness/FaultInjectingTransport.h"
#include "harness/ManualClock.h"
#include "player/PlaybackSessionTracker.h"
#include "player/PlayerCore.h"
#include "runtime/CoreClient.h"
#include "runtime/OutputController.h"
#include "runtime/RuntimeHost.h"
#include "runtime/SnapshotPublisher.h"

#include <algorithm>
#include <cassert>
#include <chrono>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

using namespace muzaiten;
using namespace muzaiten::p4;

namespace {

Track makeLocalTrack(const std::string &name, const std::string &occurrenceId = {})
{
    Track t;
    t.path = "/music/" + name + ".flac";
    t.title = name;
    t.artistName = "Artist";
    t.durationMs = 180000;
    t.queueOccurrenceId = occurrenceId;
    return t;
}

Track makeDsdTrack(const std::string &name, const std::string &occurrenceId = {})
{
    Track t;
    t.path = "/music/" + name + ".dsf";
    t.title = name;
    t.artistName = "DSD Artist";
    t.codec = "dsf";
    t.durationMs = 240000;
    t.queueOccurrenceId = occurrenceId;
    return t;
}

Track makeServiceTrack(const std::string &item, const std::string &occurrenceId = {})
{
    Track t;
    t.path = MediaRef{"example.provider", item}.toUri();
    t.title = item;
    t.artistName = "Service Artist";
    t.durationMs = 200000;
    t.extensionConnectionId = "conn-1";
    t.queueOccurrenceId = occurrenceId;
    return t;
}

} // namespace

class P4PlaybackInstanceTest final {
public:
    NT_SUITE(P4PlaybackInstanceTest)
        NT_CASE(sessionTrackerInjectableClockControlsAudibleAndGaplessTiming)
        NT_CASE(mintsPlayInstanceAtAcceptedStartBeforeResolve)
        NT_CASE(preservesPlayInstanceAcrossRevalidationAndWithdrawal)
        NT_CASE(mintsNewPlayInstanceOnReplayAndRepeatOne)
        NT_CASE(gaplessMintsAtCommitNeverAtPrepare)
        NT_CASE(derivedReplacementRetainingActivePreservesHandoffAndLease)
        NT_CASE(playInstanceFenceRefusesStaleSessionAllowsGlobal)
        NT_CASE(timebasePublishesActualPositionAndZeroRateOnStall)
        NT_CASE(admissionSyncAndDistinctMilestonesWithWatermarks)
        NT_CASE(promptCarriesMonotonicDeadlineAndSafeDefault)
        NT_CASE(firstAuthorizedResponseWinsSecondGetsAlreadyResolved)
        NT_CASE(semanticAgentRefusedAndHeadlessDefaultsAtDeadline)
        NT_CASE(snapshotPublisherCachesQueueAndSkipsWhenUnsubscribed)
    NT_END_SUITE()

    void initTestCase()
    {
        m_stateRoot = std::make_unique<nt::TempDir>();
        NT_VERIFY(m_stateRoot->isValid());
        m_stateRootEnv = std::make_unique<nt::ScopedEnv>("MUZAITEN_STATE_ROOT", m_stateRoot->pathString());

        m_host = std::make_unique<RuntimeHost>(RuntimeHost::Mode::Inline, [this]() -> PlaybackBackend * {
            m_backend = new ContractFakeBackend();
            return m_backend;
        });
        m_client = std::make_unique<CoreClient>(*m_host, std::string("desktop-1"));

        std::string startupErr;
        auto failConn = m_host->startupFailed.connectScoped(
            [&startupErr](const StartupStorage::Report &r) {
                startupErr = r.summary();
            });

        m_host->setClock(m_clock.monotonicProvider());
        m_host->setStoreGeneration("gen-1");
        m_host->start(StoreGeneration::select());
        (void)nt::waitFor([&] { return m_client->isReady() || !startupErr.empty(); }, 10000);
        NT_VERIFY2(m_client->isReady(), startupErr);
        NT_VERIFY(drain(*m_client));
        player().setClock(m_clock.monotonicProvider());
        player().setSessionClock(m_clock.monotonicProvider(), m_clock.wallProvider());
        player().setPathResolver([](const Track &t) { return t.path; });
        output().setClock(m_clock.monotonicProvider());
        output().setTakeoverSettleDelayMs(0);
    }

    void cleanupTestCase()
    {
        if (m_host) {
            bool stopped = false;
            auto stopConn = m_host->stopped.connectScoped([&stopped](bool) {
                stopped = true;
            });
            m_host->shutdown(std::chrono::milliseconds(5000));
            (void)nt::waitFor([&] { return stopped; }, 6000);
            NT_VERIFY(stopped);
        }
        m_client.reset();
        m_host.reset();
        m_stateRootEnv.reset();
        m_stateRoot.reset();
    }

    void init()
    {
        m_clock.setNowMs(10000);
        m_clock.setWallMs(1700000000000LL);
        m_host->setStoreGeneration("gen-1");
        m_host->setDedupPolicy(60000, 256);
        m_host->bumpIncarnation();
        m_client->setActorId("desktop-1");
        m_client->setAccessTier(ClientAccessTier::Interactive);
        m_client->setStateSubscribed(true);
        m_client->setAutoStampGeneration(true);

        player().setMediaResolver(nullptr);
        player().setPlaybackStartPlanner({});
        player().setQualityPolicy({});
        player().setLongPauseThresholdMs(60000);
        player().setRepeatMode(RepeatMode::Off);
        player().setShuffleMode(ShuffleMode::Off);
        player().stop();
        player().resetQueue({}, -1, -1, PlayerCore::QueueResetIntent::IntentionalReplace, {}, false);
        player().clearQueueUndoHistory();

        output().setClock(m_clock.monotonicProvider());
        output().setPromptTimeoutMs(10000);
        output().setTakeoverSettleDelayMs(0);

        m_backend->autoEmitFirstAudio = true;
        m_backend->allowServiceHandoff = false;
        m_backend->commitOnStabilize = false;
        m_backend->commitOnSuppression = false;
        m_backend->clearSourceStartPendingOverride();
        m_backend->setDuration(180000);
        m_backend->setPosition(0);
        m_backend->resetCallCounters();
        NT_VERIFY(drain(*m_client));
    }

private:
    std::unique_ptr<nt::TempDir> m_stateRoot;
    std::unique_ptr<nt::ScopedEnv> m_stateRootEnv;
    std::unique_ptr<RuntimeHost> m_host;
    std::unique_ptr<CoreClient> m_client;
    ContractFakeBackend *m_backend = nullptr;
    ManualClock m_clock{10000, 1700000000000LL};

    AppCore &core() const
    {
        AppCore *c = m_host->inlineRuntime();
        assert(c != nullptr);
        return *c;
    }

    PlayerCore &player() const { return *core().player(); }
    OutputController &output() const { return *core().outputController(); }

    SnapshotPublisher &publisher() const
    {
        SnapshotPublisher *p = m_host->inlinePublisher();
        assert(p != nullptr);
        return *p;
    }

    void flushEvents()
    {
        NT_WAIT(0);
    }

    bool drain(CoreClient &client)
    {
        bool done = false;
        client.barrier(client.aliveToken(), [&done] { done = true; });
        return nt::waitFor([&] { return done; }, 5000);
    }

    CommandReply submitAndAwait(CoreClient &client, CoreCommand cmd)
    {
        std::optional<CommandReply> received;
        const Async::RequestId reqId = client.post(std::move(cmd));
        auto conn = client.commandFinished.connectScoped(
            [reqId, &received](const CommandReply &reply) {
                if (reply.request == reqId) {
                    received = reply;
                }
            });
        (void)nt::waitFor([&] { return received.has_value(); }, 5000);
        conn.disconnect();
        assert(received.has_value());
        drain(client);
        return *received;
    }

    // Injectable monotonic/wall clock seam on PlaybackSessionTracker (zero real sleeps).
    void sessionTrackerInjectableClockControlsAudibleAndGaplessTiming()
    {
        ManualClock clock{5000, 1750000000000LL};
        PlaybackSessionTracker tracker;
        tracker.setClock(clock.monotonicProvider(), clock.wallProvider());

        std::vector<PlaybackSessionEvent> events;
        auto trackerConn = tracker.eventReady.connectScoped(
            [&events](const PlaybackSessionEvent &ev) { events.push_back(ev); });

        Track a = makeServiceTrack("clock-a", "occ-clock-a");
        Track b = makeServiceTrack("clock-b", "occ-clock-b");
        PlayableSource srcA;
        srcA.mediaPath = a.path;
        srcA.connectionId = "conn-1";
        PlayableSource srcB;
        srcB.mediaPath = b.path;
        srcB.connectionId = "conn-1";

        tracker.stage(a, srcA, true, 1);
        const auto durableA = tracker.prepareDurableStart();
        NT_COMPARE(durableA.atMs, std::int64_t{1750000000000LL});
        NT_VERIFY(tracker.currentSessionId().empty()); // m_admitting keeps reporting session hidden
        tracker.publishDurableStart(durableA);
        NT_COMPARE(tracker.currentSessionId(), durableA.sessionId);

        tracker.stateChanged(PlaybackBackend::State::Playing);
        tracker.sample(0);

        // Advance ManualClock smoothly by 16s in 1s increments -> emits Progress with zero real sleep.
        for (int sec = 1; sec <= 16; ++sec) {
            clock.advanceMs(1000);
            tracker.sample(sec * 1000);
        }
        bool sawProgress = false;
        for (const auto &ev : events) {
            if (ev.kind == PlaybackSessionEvent::Kind::Progress) {
                sawProgress = true;
                NT_VERIFY(ev.audibleMs >= 15000);
                NT_COMPARE(ev.atMs, std::int64_t{1750000015000LL});
            }
        }
        NT_VERIFY(sawProgress);

        // Prospective gapless start inherits the injected wall clock.
        clock.advanceMs(500);
        const auto prospectiveB = tracker.prepareGaplessStart(b, srcB, 2);
        NT_COMPARE(prospectiveB.atMs, clock.wallMs());
        NT_COMPARE(prospectiveB.gaplessFrom, durableA.sessionId);

        // Gapless handoff baseline window honors ManualClock: trailing outgoing poll within 1500ms is ignored.
        tracker.gapless(b, srcB, 2, &prospectiveB);
        clock.advanceMs(400);
        tracker.sample(15900); // trailing outgoing position inside 1500ms window
        clock.advanceMs(200);
        tracker.sample(200); // successor baseline
        const int seeksAfterGapless = static_cast<int>(std::ranges::count_if(events, [](const auto &ev) {
            return ev.kind == PlaybackSessionEvent::Kind::Seeked;
        }));
        NT_COMPARE(seeksAfterGapless, 0);
    }

    // I3 + I9: Cold-start synchronous minting BEFORE MediaResolver::resolve() and m_admitting.
    void mintsPlayInstanceAtAcceptedStartBeforeResolve()
    {
        ContractFakeMediaResolver resolver;
        resolver.autoResolve = false;
        resolver.requireAdmission = true;
        resolver.holdAdmissions = true;
        player().setMediaResolver(&resolver);
        const auto clearResolver = nt::makeScopeGuard([this] { player().setMediaResolver(nullptr); });
        m_backend->autoEmitFirstAudio = false;

        Track a = makeLocalTrack("track-a", "occ-a");
        Track b = makeServiceTrack("cold-b", "occ-b");
        Track c = makeLocalTrack("track-c", "occ-c");
        player().resetQueue({a, b, c}, 0, -1, PlayerCore::QueueResetIntent::IntentionalReplace, {}, false);

        // Track A becomes audible (P1).
        player().playAt(0);
        const PlayInstanceId p1 = player().playInstanceId();
        NT_VERIFY(p1.starts_with("play_instance_"));
        NT_COMPARE(player().playInstanceState(), PlayInstanceState::Pending);
        NT_COMPARE(player().timebaseSnapshot().rate, 0.0);
        m_backend->emitFirstAudio();
        m_backend->setPosition(45000);
        NT_COMPARE(player().playInstanceId(), p1);
        NT_COMPARE(player().playInstanceState(), PlayInstanceState::Audible);
        NT_COMPARE(player().timebaseSnapshot().positionMs, std::int64_t{45000});
        NT_COMPARE(player().timebaseSnapshot().rate, 1.0);
        NT_VERIFY(drain(*m_client));
        NT_COMPARE(m_client->player()->playInstanceId(), p1);
        NT_COMPARE(m_client->player()->playInstanceState(), PlayInstanceState::Audible);

        // Issue cold extension playOccurrence(B) synchronously via RuntimeHost::admitCommand.
        CoreCommand playB;
        playB.kind = CoreCommand::Kind::PlayAt;
        playB.row.occurrenceId = "occ-b";
        const CommandAdmission adm = m_client->submit(std::move(playB));
        NT_VERIFY(adm.admitted());

        // Immediately after admission: BEFORE resolve() replies and BEFORE m_admitting starts:
        NT_COMPARE(resolver.resolveCountByPurpose(ResolvePurpose::Play), 1);
        NT_COMPARE(resolver.resolveRequests.back().purpose, ResolvePurpose::Play);
        NT_VERIFY(!resolver.resolveRequests.back().completed);
        NT_VERIFY(resolver.admissionRequests.empty());
        NT_VERIFY(!player().sessionTracker()->isAdmitting());

        const PlayInstanceId p2 = player().playInstanceId();
        NT_VERIFY(!p2.empty());
        NT_VERIFY(p2 != p1);
        NT_COMPARE(adm.playInstanceId, p2);
        NT_COMPARE(player().playInstanceState(), PlayInstanceState::Pending);
        NT_COMPARE(player().playInstanceOccurrenceId(), std::string("occ-b"));
        NT_VERIFY(player().currentPlaybackSessionId().empty());

        // Timebase for Pending B never leaks A's 45s position or invents audible time.
        const auto tbPending1 = player().timebaseSnapshot();
        NT_COMPARE(tbPending1.playInstanceId, p2);
        NT_COMPARE(tbPending1.occurrenceId, std::string("occ-b"));
        NT_COMPARE(tbPending1.state, PlayInstanceState::Pending);
        NT_COMPARE(tbPending1.positionMs, std::int64_t{0});
        NT_COMPARE(tbPending1.rate, 0.0);

        m_clock.advanceMs(5000);
        const auto tbPending2 = player().timebaseSnapshot();
        NT_COMPARE(tbPending2.positionMs, std::int64_t{0});
        NT_COMPARE(tbPending2.rate, 0.0);

        NT_VERIFY(drain(*m_client));
        NT_COMPARE(m_client->snapshot().playInstanceId, p2);
        NT_COMPARE(m_client->snapshot().playInstanceState, PlayInstanceState::Pending);
        NT_COMPARE(m_client->snapshot().timebase.positionMs, std::int64_t{0});
        NT_COMPARE(m_client->snapshot().timebase.rate, 0.0);

        // Delayed track-targeted commands naming P1 are refused while B is Pending.
        CoreCommand stalePause;
        stalePause.kind = CoreCommand::Kind::Pause;
        stalePause.expectedPlayInstanceId = p1;
        const auto stalePauseReply = submitAndAwait(*m_client, stalePause);
        NT_COMPARE(stalePauseReply.status, Async::Status::Failed);
        NT_COMPARE(stalePauseReply.error.code, "stale-play-instance");

        CoreCommand staleNext;
        staleNext.kind = CoreCommand::Kind::Next;
        staleNext.expectedPlayInstanceId = p1;
        const auto staleNextReply = submitAndAwait(*m_client, staleNext);
        NT_COMPARE(staleNextReply.status, Async::Status::Failed);
        NT_COMPARE(staleNextReply.error.code, "stale-play-instance");
        NT_COMPARE(player().playInstanceId(), p2);

        // Track-targeted pause naming P2 targets Pending B cleanly.
        CoreCommand pauseP2;
        pauseP2.kind = CoreCommand::Kind::Pause;
        pauseP2.expectedPlayInstanceId = p2;
        NT_COMPARE(submitAndAwait(*m_client, pauseP2).status, Async::Status::Ok);
        // Clear pending pause back to play via global transport so B finishes audible.
        CoreCommand globalPlay;
        globalPlay.kind = CoreCommand::Kind::Play;
        globalPlay.globalTransport = true;
        NT_COMPARE(submitAndAwait(*m_client, globalPlay).status, Async::Status::Ok);
        NT_COMPARE(player().playInstanceId(), p2);

        // Complete resolve(), hold admitPlayback (m_admitting == true).
        NT_VERIFY(resolver.completeResolve(resolver.resolveRequests.back().id));
        NT_COMPARE(resolver.admissionRequests.size(), std::size_t{1});
        NT_VERIFY(player().sessionTracker()->isAdmitting());
        NT_VERIFY(player().currentPlaybackSessionId().empty()); // reporting ID stays empty during m_admitting
        NT_COMPARE(player().playInstanceId(), p2);
        NT_COMPARE(player().playInstanceState(), PlayInstanceState::Pending);
        NT_COMPARE(player().timebaseSnapshot().positionMs, std::int64_t{0});
        NT_COMPARE(player().timebaseSnapshot().rate, 0.0);

        // Complete admitPlayback -> durable reporting session ID is separate from P2; still Pending until firstAudio.
        NT_VERIFY(resolver.completeAdmission(0, true));
        NT_VERIFY(!player().currentPlaybackSessionId().empty());
        NT_VERIFY(player().currentPlaybackSessionId() != p2);
        NT_COMPARE(player().playInstanceId(), p2);
        NT_COMPARE(player().playInstanceState(), PlayInstanceState::Pending);

        // firstAudioRendered transitions P2 Pending -> Audible without changing ID.
        m_backend->emitFirstAudio();
        NT_COMPARE(player().playInstanceId(), p2);
        NT_COMPARE(player().playInstanceState(), PlayInstanceState::Audible);
        NT_COMPARE(player().timebaseSnapshot().rate, 1.0);
        NT_VERIFY(drain(*m_client));
        NT_COMPARE(m_client->snapshot().playInstanceId, p2);
        NT_COMPARE(m_client->snapshot().playInstanceState, PlayInstanceState::Audible);
    }

    // I3: play_instance preserved identically while m_startGeneration increments across all recovery paths.
    void preservesPlayInstanceAcrossRevalidationAndWithdrawal()
    {
        ContractFakeMediaResolver resolver;
        resolver.autoResolve = false;
        resolver.requireAdmission = false;
        resolver.holdLeaseChecks = true;
        player().setMediaResolver(&resolver);
        const auto clearResolver = nt::makeScopeGuard([this] { player().setMediaResolver(nullptr); });
        m_backend->autoEmitFirstAudio = true;

        Track svc = makeServiceTrack("recover-1", "occ-rec");
        player().resetQueue({svc}, 0, -1, PlayerCore::QueueResetIntent::IntentionalReplace, {}, false);
        player().playAt(0);
        NT_COMPARE(resolver.resolveRequests.size(), std::size_t{1});
        NT_VERIFY(resolver.completeResolve(resolver.resolveRequests.back().id, std::nullopt, m_clock.nowMs() + 300000));

        const PlayInstanceId p1 = player().playInstanceId();
        NT_VERIFY(!p1.empty());
        NT_COMPARE(player().playInstanceState(), PlayInstanceState::Audible);
        m_backend->setPosition(30000);
        const std::string initialLease = player().activeSource().lease.leaseId;
        NT_VERIFY(!initialLease.empty());

        // (1) Lease invalidation + revalidateAndResumeActive().
        const std::uint64_t genBeforeLease = player().startGeneration();
        resolver.fireLeaseInvalidated("example.provider", "conn-1", initialLease, "revoked");
        NT_VERIFY(player().startGeneration() > genBeforeLease);
        NT_COMPARE(player().playInstanceId(), p1);
        NT_COMPARE(player().timebaseSnapshot().rate, 0.0);
        NT_COMPARE(resolver.resolveRequests.back().purpose, ResolvePurpose::Revalidate);
        NT_VERIFY(resolver.completeResolve(resolver.resolveRequests.back().id, std::nullopt, m_clock.nowMs() + 300000));
        NT_COMPARE(player().playInstanceId(), p1);
        NT_COMPARE(player().playInstanceState(), PlayInstanceState::Audible);
        NT_COMPARE(player().timebaseSnapshot().rate, 1.0);
        NT_COMPARE(player().timebaseSnapshot().positionMs, std::int64_t{30000});

        // (2) withdrawPendingServiceSource() + recoverServiceSource() via play().
        const std::uint64_t genBeforeWithdraw = player().startGeneration();
        m_backend->setSourceStartPending(true);
        resolver.fireLeaseInvalidated("example.provider", "conn-1",
                                      player().activeSource().lease.leaseId, "revoked");
        // Buffering/pending source gets withdrawn rather than starting a new play_instance.
        NT_COMPARE(player().playInstanceId(), p1);
        NT_COMPARE(player().timebaseSnapshot().rate, 0.0);
        m_backend->clearSourceStartPendingOverride();
        // Recover via play() (calls revalidateAndResumeActive on withdrawn position).
        player().play();
        NT_VERIFY(player().startGeneration() > genBeforeWithdraw);
        NT_VERIFY(resolver.completeResolve(resolver.resolveRequests.back().id, std::nullopt, m_clock.nowMs() + 300000));
        NT_COMPARE(player().playInstanceId(), p1);
        NT_COMPARE(player().playInstanceState(), PlayInstanceState::Audible);
        NT_COMPARE(player().timebaseSnapshot().rate, 1.0);

        // (3) setQualityPolicy() in-place re-resolve while playing.
        const std::uint64_t genBeforeQuality = player().startGeneration();
        QualityPolicy highQuality;
        highQuality.requested.codec = "flac";
        highQuality.requested.sampleRateHz = 96000;
        highQuality.requested.bitDepth = 24;
        player().setQualityPolicy(highQuality);
        NT_VERIFY(player().startGeneration() > genBeforeQuality);
        NT_COMPARE(player().playInstanceId(), p1);
        NT_VERIFY(resolver.completeResolve(resolver.resolveRequests.back().id, std::nullopt, m_clock.nowMs() + 300000));
        NT_COMPARE(player().playInstanceId(), p1);
        NT_COMPARE(player().playInstanceState(), PlayInstanceState::Audible);

        // (4) Output switch (beginOutputSwitch / finishOutputSwitch via resumeCurrentAfterOutputSwitch).
        m_backend->setPosition(35000);
        player().resumeCurrentAfterOutputSwitch(0, 35000, /*playing=*/true);
        NT_COMPARE(player().playInstanceId(), p1);
        NT_COMPARE(player().playInstanceState(), PlayInstanceState::Audible);
        NT_COMPARE(player().timebaseSnapshot().positionMs, std::int64_t{35000});
        NT_COMPARE(player().timebaseSnapshot().rate, 1.0);

        // (5) Ordinary pause/resume + long-pause lease revalidation via ManualClock.
        player().pause();
        NT_COMPARE(player().playInstanceId(), p1);
        NT_COMPARE(player().playInstanceState(), PlayInstanceState::Paused);
        NT_COMPARE(player().timebaseSnapshot().rate, 0.0);

        // Advance ManualClock past long-pause threshold (60s) -> play() triggers checkLease -> fail -> revalidate.
        m_clock.advanceMs(75000);
        const std::uint64_t genBeforeLongPause = player().startGeneration();
        player().play();
        NT_COMPARE(resolver.leaseCheckRequests.size(), std::size_t{1});
        NT_COMPARE(player().playInstanceId(), p1);
        NT_VERIFY(resolver.completeLeaseCheck(resolver.leaseCheckRequests.back().id, /*ok=*/false));
        NT_VERIFY(player().startGeneration() > genBeforeLongPause);
        NT_VERIFY(resolver.completeResolve(resolver.resolveRequests.back().id, std::nullopt, m_clock.nowMs() + 300000));
        NT_COMPARE(player().playInstanceId(), p1);
        NT_COMPARE(player().playInstanceState(), PlayInstanceState::Audible);
        NT_COMPARE(player().timebaseSnapshot().rate, 1.0);
    }

    // I3 + I9: Replay & RepeatMode::One mint a NEW play_instance while keeping occurrence_id identical.
    void mintsNewPlayInstanceOnReplayAndRepeatOne()
    {
        Track a = makeLocalTrack("replay-a", "occ-replay-a");
        player().resetQueue({a}, 0, -1, PlayerCore::QueueResetIntent::IntentionalReplace, {}, false);

        player().playAt(0);
        const PlayInstanceId p1 = player().playInstanceId();
        NT_VERIFY(!p1.empty());
        NT_COMPARE(player().playInstanceOccurrenceId(), std::string("occ-replay-a"));
        NT_COMPARE(player().playInstanceState(), PlayInstanceState::Audible);

        // Explicit replay of same occurrence mints P2 != P1 with identical occurrence_id.
        player().playAt(0);
        const PlayInstanceId p2 = player().playInstanceId();
        NT_VERIFY(!p2.empty());
        NT_VERIFY(p2 != p1);
        NT_COMPARE(player().playInstanceOccurrenceId(), std::string("occ-replay-a"));

        // Stale command referencing P1 is refused cleanly.
        CoreCommand staleP1;
        staleP1.kind = CoreCommand::Kind::Pause;
        staleP1.expectedPlayInstanceId = p1;
        const auto r1 = submitAndAwait(*m_client, staleP1);
        NT_COMPARE(r1.status, Async::Status::Failed);
        NT_COMPARE(r1.error.code, "stale-play-instance");

        // RepeatMode::One wrap mints P3 != P2 with identical occurrence_id.
        player().setRepeatMode(RepeatMode::One);
        m_backend->triggerFinished();
        const PlayInstanceId p3 = player().playInstanceId();
        NT_VERIFY(!p3.empty());
        NT_VERIFY(p3 != p2);
        NT_VERIFY(p3 != p1);
        NT_COMPARE(player().playInstanceOccurrenceId(), std::string("occ-replay-a"));
        NT_COMPARE(player().playInstanceState(), PlayInstanceState::Audible);

        // Stale command referencing P2 is refused; command referencing P3 succeeds.
        CoreCommand staleP2;
        staleP2.kind = CoreCommand::Kind::Seek;
        staleP2.number = 5000;
        staleP2.expectedPlayInstanceId = p2;
        const auto r2 = submitAndAwait(*m_client, staleP2);
        NT_COMPARE(r2.status, Async::Status::Failed);
        NT_COMPARE(r2.error.code, "stale-play-instance");

        CoreCommand validP3;
        validP3.kind = CoreCommand::Kind::Seek;
        validP3.number = 5000;
        validP3.expectedPlayInstanceId = p3;
        const auto r3 = submitAndAwait(*m_client, validP3);
        NT_COMPARE(r3.status, Async::Status::Ok);
        NT_COMPARE(m_backend->position(), std::int64_t{5000});
    }

    // I3 + I11: Gapless never mints at prepareNext/arming, discarded handoff leaves zero orphan play_instance
    // and settles prospective report, and commit mints incoming P4 with separate reporting sessions.
    void gaplessMintsAtCommitNeverAtPrepare()
    {
        ContractFakeMediaResolver resolver;
        resolver.autoResolve = false;
        resolver.requireAdmission = true;
        resolver.holdAdmissions = false;
        player().setMediaResolver(&resolver);
        const auto clearResolver = nt::makeScopeGuard([this] { player().setMediaResolver(nullptr); });
        m_backend->autoEmitFirstAudio = true;
        m_backend->allowServiceHandoff = true;
        m_backend->setDuration(200000);

        std::vector<PlaybackSessionEvent> sessionEvents;
        auto sessionConn = player().playbackSessionEvent.connectScoped(
            [&sessionEvents](const PlaybackSessionEvent &ev) { sessionEvents.push_back(ev); });

        Track a = makeServiceTrack("gap-a", "occ-gap-a");
        Track b = makeServiceTrack("gap-b", "occ-gap-b");
        Track c = makeServiceTrack("gap-c", "occ-gap-c");
        player().resetQueue({a, b, c}, 0, -1, PlayerCore::QueueResetIntent::IntentionalReplace, {}, false);

        // Start A -> P1 (Audible), triggers PrepareNext resolve for B.
        player().playAt(0);
        NT_COMPARE(resolver.resolveRequests.size(), std::size_t{1});
        NT_VERIFY(resolver.completeResolve(resolver.resolveRequests.back().id, std::nullopt, m_clock.nowMs() + 300000));
        const PlayInstanceId p1 = player().playInstanceId();
        const std::string sessionA = player().currentPlaybackSessionId();
        NT_VERIFY(!p1.empty());
        NT_VERIFY(!sessionA.empty());
        NT_VERIFY(p1 != sessionA);
        const std::uint64_t mintCountAfterA = player().playInstanceMintCount();

        // Complete PrepareNext resolve for B.
        NT_COMPARE(resolver.resolveRequests.size(), std::size_t{2});
        NT_COMPARE(resolver.resolveRequests.back().purpose, ResolvePurpose::PrepareNext);
        NT_VERIFY(resolver.completeResolve(resolver.resolveRequests.back().id, std::nullopt, m_clock.nowMs() + 300000));
        const std::string leaseB = player().preparedSource().lease.leaseId;
        NT_VERIFY(!leaseB.empty());
        NT_COMPARE(player().playInstanceMintCount(), mintCountAfterA);
        NT_COMPARE(player().playInstanceId(), p1);

        // Advance A near end (remaining <= 8000ms) -> arms service handoff & submits prospective durable start for B.
        m_backend->setPosition(195000);
        NT_VERIFY(player().hasArmedServiceHandoff());
        NT_VERIFY(m_backend->handoffArmed);
        NT_COMPARE(player().playInstanceMintCount(), mintCountAfterA); // ZERO play_instance minted at arming!
        NT_COMPARE(player().playInstanceId(), p1);
        NT_COMPARE(resolver.admissionRequests.size(), std::size_t{2}); // A + prospective B
        const std::string prospectiveSessionB = resolver.admissionRequests.back().event.sessionId;
        NT_VERIFY(!prospectiveSessionB.empty());
        NT_COMPARE(resolver.admissionRequests.back().event.gaplessFrom, sessionA);

        // Unrelated tail append preserves armed handoff, prepared lease, and opening key (I11).
        const int prepareResolvesBeforeAppend = resolver.resolveCountByPurpose(ResolvePurpose::PrepareNext);
        player().appendTracks({makeServiceTrack("gap-tail", "occ-gap-tail")});
        NT_VERIFY(player().hasArmedServiceHandoff());
        NT_COMPARE(player().preparedSource().lease.leaseId, leaseB);
        NT_COMPARE(resolver.resolveCountByPurpose(ResolvePurpose::PrepareNext), prepareResolvesBeforeAppend);
        NT_COMPARE(player().playInstanceMintCount(), mintCountAfterA);

        // Disarming handoff by removing B leaves ZERO orphan play_instance and cleanly settles prospective report!
        player().removeRows({1});
        NT_VERIFY(!player().hasArmedServiceHandoff());
        NT_COMPARE(player().playInstanceMintCount(), mintCountAfterA);
        NT_COMPARE(player().playInstanceId(), p1);
        const bool settledProspectiveB = std::ranges::any_of(sessionEvents, [&](const PlaybackSessionEvent &ev) {
            return ev.sessionId == prospectiveSessionB
                && ev.kind == PlaybackSessionEvent::Kind::Ended
                && ev.endReason == PlaybackSessionEvent::EndReason::Replaced;
        });
        NT_VERIFY(settledProspectiveB);

        // PrepareNext now prepares C (shifted into index 1); arm handoff for C.
        NT_COMPARE(resolver.resolveRequests.back().purpose, ResolvePurpose::PrepareNext);
        NT_COMPARE(resolver.resolveRequests.back().track.queueOccurrenceId, std::string("occ-gap-c"));
        NT_VERIFY(resolver.completeResolve(resolver.resolveRequests.back().id, std::nullopt, m_clock.nowMs() + 300000));
        m_backend->setPosition(196000);
        NT_VERIFY(player().hasArmedServiceHandoff());
        NT_COMPARE(player().playInstanceMintCount(), mintCountAfterA); // Still zero minted before commit!

        // Commit gapless advance via preparedTrackStarted() -> mints P4 at commit!
        const std::string prospectiveSessionC = resolver.admissionRequests.back().event.sessionId;
        sessionEvents.clear();
        m_backend->triggerPreparedTrackStarted();

        const PlayInstanceId p4 = player().playInstanceId();
        NT_VERIFY(!p4.empty());
        NT_VERIFY(p4 != p1);
        NT_COMPARE(player().playInstanceMintCount(), mintCountAfterA + 1);
        NT_COMPARE(player().playInstanceState(), PlayInstanceState::Audible);
        NT_COMPARE(player().playInstanceOccurrenceId(), std::string("occ-gap-c"));
        NT_COMPARE(player().currentPlaybackSessionId(), prospectiveSessionC);
        NT_VERIFY(p4 != prospectiveSessionC);

        // PlaybackSessionTracker emitted separate Ended(Natural) for A and Started(gapless_from=sessionA) for C.
        const bool endedANatural = std::ranges::any_of(sessionEvents, [&](const PlaybackSessionEvent &ev) {
            return ev.sessionId == sessionA
                && ev.kind == PlaybackSessionEvent::Kind::Ended
                && ev.endReason == PlaybackSessionEvent::EndReason::Natural;
        });
        const bool startedCGapless = std::ranges::any_of(sessionEvents, [&](const PlaybackSessionEvent &ev) {
            return ev.sessionId == prospectiveSessionC
                && ev.kind == PlaybackSessionEvent::Kind::Started
                && ev.gaplessFrom == sessionA;
        });
        NT_VERIFY(endedANatural);
        NT_VERIFY(startedCGapless);
    }

    // I11: Derived queue replacement retaining active + successor preserves armed handoff, lease & play_instance.
    void derivedReplacementRetainingActivePreservesHandoffAndLease()
    {
        ContractFakeMediaResolver resolver;
        resolver.autoResolve = false;
        resolver.requireAdmission = true;
        resolver.holdAdmissions = false;
        player().setMediaResolver(&resolver);
        const auto clearResolver = nt::makeScopeGuard([this] { player().setMediaResolver(nullptr); });
        m_backend->autoEmitFirstAudio = true;
        m_backend->allowServiceHandoff = true;
        m_backend->setDuration(200000);

        Track a = makeServiceTrack("der-a", "occ-der-a");
        Track b = makeServiceTrack("der-b", "occ-der-b");
        Track c = makeServiceTrack("der-c", "occ-der-c");
        Track d = makeServiceTrack("der-d", "occ-der-d");
        player().resetQueue({a, b, c}, 0, -1, PlayerCore::QueueResetIntent::IntentionalReplace, {}, false);

        player().playAt(0);
        NT_VERIFY(resolver.completeResolve(resolver.resolveRequests.back().id, std::nullopt, m_clock.nowMs() + 300000));
        NT_VERIFY(resolver.completeResolve(resolver.resolveRequests.back().id, std::nullopt, m_clock.nowMs() + 300000));
        m_backend->setPosition(195000);
        NT_VERIFY(player().hasArmedServiceHandoff());

        const PlayInstanceId p1 = player().playInstanceId();
        const std::string leaseB = player().preparedSource().lease.leaseId;
        const std::size_t resolvesBefore = resolver.resolveRequests.size();
        const Async::Revision qRev = player().queueRevision();

        CoreCommand derived;
        derived.kind = CoreCommand::Kind::ReplaceQueueDerived;
        derived.tracks = {a, b, d};
        derived.expectedQueueRevision = qRev;
        derived.resetIntent = PlayerCore::QueueResetIntent::DerivedEdit;
        const auto reply = submitAndAwait(*m_client, derived);
        NT_COMPARE(reply.status, Async::Status::Ok);

        NT_COMPARE(player().playInstanceId(), p1);
        NT_VERIFY(player().hasArmedServiceHandoff());
        NT_COMPARE(player().preparedSource().lease.leaseId, leaseB);
        NT_COMPARE(resolver.resolveRequests.size(), resolvesBefore);
    }

    // I9: Track-targeted commands refuse stale play_instance while global hardware transport stays accepted.
    void playInstanceFenceRefusesStaleSessionAllowsGlobal()
    {
        Track a = makeLocalTrack("fence-a", "occ-fence-a");
        Track b = makeLocalTrack("fence-b", "occ-fence-b");
        Track c = makeLocalTrack("fence-c", "occ-fence-c");
        player().resetQueue({a, b, c}, 0, -1, PlayerCore::QueueResetIntent::IntentionalReplace, {}, false);

        player().playAt(0);
        const PlayInstanceId p1 = player().playInstanceId();
        player().playAt(1);
        const PlayInstanceId p2 = player().playInstanceId();
        NT_VERIFY(p1 != p2);
        NT_VERIFY(drain(*m_client));
        m_backend->resetCallCounters();

        // Stale pause, next, and seek targeting P1 all refuse cleanly with zero backend side effects.
        {
            CoreCommand cmd{.kind = CoreCommand::Kind::Pause};
            cmd.expectedPlayInstanceId = p1;
            const auto r = submitAndAwait(*m_client, cmd);
            NT_COMPARE(r.status, Async::Status::Failed);
            NT_COMPARE(r.error.code, "stale-play-instance");
        }
        {
            CoreCommand cmd{.kind = CoreCommand::Kind::Next};
            cmd.expectedPlayInstanceId = p1;
            const auto r = submitAndAwait(*m_client, cmd);
            NT_COMPARE(r.status, Async::Status::Failed);
            NT_COMPARE(r.error.code, "stale-play-instance");
        }
        {
            CoreCommand cmd{.kind = CoreCommand::Kind::Seek};
            cmd.number = 12000;
            cmd.expectedPlayInstanceId = p1;
            const auto r = submitAndAwait(*m_client, cmd);
            NT_COMPARE(r.status, Async::Status::Failed);
            NT_COMPARE(r.error.code, "stale-play-instance");
        }
        NT_COMPARE(m_backend->pauseCalls, 0);
        NT_COMPARE(m_backend->seekCalls, 0);
        NT_COMPARE(player().queueIndex(), 1);
        NT_COMPARE(player().playInstanceId(), p2);

        // Track-targeted seek & pause targeting active P2 succeed.
        {
            CoreCommand cmd{.kind = CoreCommand::Kind::Seek};
            cmd.number = 12000;
            cmd.expectedPlayInstanceId = p2;
            NT_COMPARE(submitAndAwait(*m_client, cmd).status, Async::Status::Ok);
            NT_COMPARE(m_backend->position(), std::int64_t{12000});
        }
        {
            CoreCommand cmd{.kind = CoreCommand::Kind::Pause};
            cmd.expectedPlayInstanceId = p2;
            NT_COMPARE(submitAndAwait(*m_client, cmd).status, Async::Status::Ok);
            NT_COMPARE(player().playInstanceState(), PlayInstanceState::Paused);
        }

        // Expressly global hardware transport (`globalTransport = true`) succeeds without play_instance fence.
        {
            CoreCommand cmd{.kind = CoreCommand::Kind::Play};
            cmd.globalTransport = true;
            NT_COMPARE(submitAndAwait(*m_client, cmd).status, Async::Status::Ok);
            NT_COMPARE(player().playInstanceState(), PlayInstanceState::Audible);
        }
        {
            CoreCommand cmd{.kind = CoreCommand::Kind::Next};
            cmd.globalTransport = true;
            NT_COMPARE(submitAndAwait(*m_client, cmd).status, Async::Status::Ok);
            NT_COMPARE(player().queueIndex(), 2);
            NT_VERIFY(player().playInstanceId() != p2);
        }

        // After stop(), ended play_instance is no longer addressable by track-targeted commands.
        const PlayInstanceId p3 = player().playInstanceId();
        player().stop();
        NT_COMPARE(player().playInstanceState(), PlayInstanceState::Ended);
        {
            CoreCommand cmd{.kind = CoreCommand::Kind::Seek};
            cmd.number = 3000;
            cmd.expectedPlayInstanceId = p3;
            const auto r = submitAndAwait(*m_client, cmd);
            NT_COMPARE(r.status, Async::Status::Failed);
            NT_COMPARE(r.error.code, "stale-play-instance");
        }
    }

    // I3: Buffering and terminal continuation stall immediately publish rate=0.0 without extrapolating position.
    void timebasePublishesActualPositionAndZeroRateOnStall()
    {
        ContractFakeMediaResolver resolver;
        resolver.autoResolve = true;
        resolver.requireAdmission = false;
        player().setMediaResolver(&resolver);
        const auto clearResolver = nt::makeScopeGuard([this] { player().setMediaResolver(nullptr); });
        m_backend->autoEmitFirstAudio = true;

        Track svc = makeServiceTrack("stall-track", "occ-stall");
        player().resetQueue({svc}, 0, -1, PlayerCore::QueueResetIntent::IntentionalReplace, {}, false);
        player().playAt(0);

        const PlayInstanceId p1 = player().playInstanceId();
        m_backend->setPosition(22500);
        NT_COMPARE(player().timebaseSnapshot().playInstanceId, p1);
        NT_COMPARE(player().timebaseSnapshot().occurrenceId, "occ-stall");
        NT_COMPARE(player().timebaseSnapshot().positionMs, std::int64_t{22500});
        NT_COMPARE(player().timebaseSnapshot().rate, 1.0);

        // Buffering immediately publishes rate = 0.0 without extrapolating position across clock advance.
        nt::SignalSpy tbSpy(player().timebaseChanged);
        m_backend->setBuffering(true);
        NT_VERIFY(tbSpy.size() >= 1);
        const auto tbBuffering = player().timebaseSnapshot();
        NT_COMPARE(tbBuffering.playInstanceId, p1);
        NT_COMPARE(tbBuffering.occurrenceId, "occ-stall");
        NT_COMPARE(tbBuffering.positionMs, std::int64_t{22500});
        NT_COMPARE(tbBuffering.rate, 0.0);

        m_clock.advanceMs(15000);
        NT_COMPARE(player().timebaseSnapshot().positionMs, std::int64_t{22500});
        NT_COMPARE(player().timebaseSnapshot().rate, 0.0);

        // Resuming restores rate = 1.0.
        m_backend->setBuffering(false);
        NT_COMPARE(player().timebaseSnapshot().rate, 1.0);
        NT_COMPARE(player().timebaseSnapshot().positionMs, std::int64_t{22500});

        // Terminal continuation stall (two stalls at the same spot exhausts recovery -> terminal).
        m_backend->emitContinuationStalled(true); // recovery attempt 1 (auto-resolves)
        m_backend->setPosition(22500);
        tbSpy.clear();
        m_backend->emitContinuationStalled(true); // same-spot repeat -> terminal stall!
        NT_VERIFY(!player().playbackStallReason().empty());
        NT_VERIFY(tbSpy.size() >= 1);
        const auto tbTerminal = player().timebaseSnapshot();
        NT_COMPARE(tbTerminal.playInstanceId, p1);
        NT_COMPARE(tbTerminal.occurrenceId, std::string("occ-stall"));
        NT_COMPARE(tbTerminal.positionMs, std::int64_t{22500});
        NT_COMPARE(tbTerminal.rate, 0.0);

        // Advancing ManualClock never extrapolates stalled position.
        m_clock.advanceMs(20000);
        NT_COMPARE(player().timebaseSnapshot().positionMs, std::int64_t{22500});
        NT_COMPARE(player().timebaseSnapshot().rate, 0.0);
        NT_VERIFY(drain(*m_client));
        NT_COMPARE(m_client->snapshot().timebase.rate, 0.0);
        NT_COMPARE(m_client->snapshot().timebase.positionMs, std::int64_t{22500});
        NT_COMPARE(m_client->snapshot().timebase.playInstanceId, p1);
    }

    // I10: Synchronous admission + causal Executed/Durable/FirstAudible/Superseded/Failed milestones with watermarks,
    // covering state ahead of completion on subscribed channels, and unblocked completion on unsubscribed/paged channels.
    void admissionSyncAndDistinctMilestonesWithWatermarks()
    {
        ContractFakeMediaResolver resolver;
        resolver.autoResolve = false;
        resolver.requireAdmission = true;
        resolver.holdAdmissions = true;
        player().setMediaResolver(&resolver);
        const auto clearResolver = nt::makeScopeGuard([this] { player().setMediaResolver(nullptr); });
        m_backend->autoEmitFirstAudio = false;

        Track a = makeLocalTrack("m-a", "occ-m-a");
        Track b = makeServiceTrack("m-b", "occ-m-b");
        Track c = makeServiceTrack("m-c", "occ-m-c");
        Track d = makeServiceTrack("m-d", "occ-m-d");
        player().resetQueue({a, b, c, d}, 0, -1, PlayerCore::QueueResetIntent::IntentionalReplace, {}, false);
        NT_VERIFY(drain(*m_client));

        // Subscribed interactive client tracks exact causal arrival order of snapshots vs milestones.
        struct OrderedDelivery {
            bool isSnapshot = false;
            Async::Revision revision = 0;
            CommandMilestone milestone{};
        };
        std::vector<OrderedDelivery> subscribedLog;
        Async::Revision lastSubscribedRev = 0;
        auto snapConn = m_client->snapshotChanged.connectScoped(
            [&subscribedLog, &lastSubscribedRev](const PlayerSnapshot &snap) {
                lastSubscribedRev = snap.revision;
                subscribedLog.push_back({true, snap.revision, {}});
            });
        auto msConn = m_client->commandMilestone.connectScoped(
            [&subscribedLog, &lastSubscribedRev](const CommandMilestone &ms) {
                // Covering state publication MUST already be observed on subscribed channel!
                NT_VERIFY2(lastSubscribedRev >= ms.effectWatermark,
                           "Observed snapshot rev " + std::to_string(lastSubscribedRev)
                           + " < milestone watermark " + std::to_string(ms.effectWatermark));
                subscribedLog.push_back({false, ms.effectWatermark, ms});
            });

        // Unsubscribed / paged client holds a stalled page read on FaultInjectingTransport.
        CoreClient pagedClient(*m_host, std::string("paged-agent"));
        pagedClient.setStateSubscribed(false);
        FaultInjectingTransport pagedTransport("gen-1");
        pagedTransport.setRowPageLatencyEnabled(true);
        pagedTransport.seedRow("occ-m-b", b);
        const auto stalledPage = pagedTransport.fetchRow("occ-m-b");
        NT_COMPARE(stalledPage.state, muzaiten::projections::RowState::Pending);
        NT_COMPARE(pagedTransport.pendingTicketCount(), 1);

        int pagedSnapshotCount = 0;
        std::vector<CommandMilestone> pagedMilestones;
        auto pagedSnapConn = pagedClient.snapshotChanged.connectScoped([&pagedSnapshotCount](const PlayerSnapshot &) { ++pagedSnapshotCount; });
        auto pagedMsConn = pagedClient.commandMilestone.connectScoped(
            [&pagedMilestones](const CommandMilestone &ms) { pagedMilestones.push_back(ms); });

        // Submit cold extension playOccurrence(B) synchronously!
        CoreCommand playB;
        playB.kind = CoreCommand::Kind::PlayAt;
        playB.row.occurrenceId = "occ-m-b";
        playB.envelope.commandId = 101;
        const Async::Revision epochBefore = publisher().revision();
        const CommandAdmission admB = m_client->submit(std::move(playB));
        NT_VERIFY(admB.admitted());
        NT_COMPARE(admB.commandId, std::uint64_t{101});
        NT_COMPARE(admB.atEpoch, epochBefore);
        NT_VERIFY(!admB.playInstanceId.empty());
        NT_COMPARE(resolver.resolveRequests.size(), std::size_t{1});
        NT_VERIFY(!resolver.resolveRequests.front().completed);

        // Flush events: Executed milestone arrives after covering snapshot (P2 Pending) and unblocked on paged client.
        flushEvents();
        NT_COMPARE(pagedSnapshotCount, 0);
        NT_COMPARE(pagedTransport.pendingTicketCount(), 1); // page read still stalled!
        NT_COMPARE(pagedMilestones.size(), std::size_t{1});
        NT_COMPARE(pagedMilestones.back().commandId, std::uint64_t{101});
        NT_COMPARE(pagedMilestones.back().stage, CommandMilestone::Stage::Executed);
        NT_VERIFY(pagedMilestones.back().effectWatermark > epochBefore);
        NT_COMPARE(m_client->snapshot().playInstanceId, admB.playInstanceId);
        NT_COMPARE(m_client->snapshot().playInstanceState, PlayInstanceState::Pending);
        const Async::Revision wExecuted = pagedMilestones.back().effectWatermark;

        // Complete resolve(), then commit admitPlayback -> Durable milestone arrives.
        NT_VERIFY(resolver.completeResolve(resolver.resolveRequests.back().id));
        flushEvents();
        NT_COMPARE(pagedMilestones.size(), std::size_t{1}); // Still awaiting admitPlayback commit!
        NT_VERIFY(resolver.completeAdmission(0, true));
        flushEvents();
        NT_COMPARE(pagedMilestones.size(), std::size_t{2});
        NT_COMPARE(pagedMilestones.back().commandId, std::uint64_t{101});
        NT_COMPARE(pagedMilestones.back().stage, CommandMilestone::Stage::Durable);
        NT_VERIFY(!pagedMilestones.back().reportingSessionId.empty());
        NT_VERIFY(pagedMilestones.back().effectWatermark >= wExecuted);
        const Async::Revision wDurable = pagedMilestones.back().effectWatermark;

        // Emit firstAudioRendered -> FirstAudible milestone arrives after covering Audible snapshot.
        m_backend->emitFirstAudio();
        flushEvents();
        NT_COMPARE(pagedMilestones.size(), std::size_t{3});
        NT_COMPARE(pagedMilestones.back().commandId, std::uint64_t{101});
        NT_COMPARE(pagedMilestones.back().stage, CommandMilestone::Stage::FirstAudible);
        NT_VERIFY(pagedMilestones.back().effectWatermark >= wDurable);
        NT_COMPARE(m_client->snapshot().playInstanceState, PlayInstanceState::Audible);
        NT_COMPARE(pagedTransport.pendingTicketCount(), 1); // Delivered without waiting on stalled page!

        // Superseded milestone: start C (cmd 102), supersede with D (cmd 103) while C is Pending.
        CoreCommand playC;
        playC.kind = CoreCommand::Kind::PlayAt;
        playC.row.occurrenceId = "occ-m-c";
        playC.envelope.commandId = 102;
        const CommandAdmission admC = m_client->submit(std::move(playC));
        NT_VERIFY(admC.admitted());
        flushEvents();

        CoreCommand playD;
        playD.kind = CoreCommand::Kind::PlayAt;
        playD.row.occurrenceId = "occ-m-d";
        playD.envelope.commandId = 103;
        const CommandAdmission admD = m_client->submit(std::move(playD));
        NT_VERIFY(admD.admitted());
        flushEvents();

        const bool sawSupersededC = std::ranges::any_of(pagedMilestones, [&](const CommandMilestone &ms) {
            return ms.commandId == 102
                && ms.stage == CommandMilestone::Stage::Superseded
                && ms.playInstanceId == admC.playInstanceId
                && ms.supersededByPlayInstanceId == admD.playInstanceId
                && ms.supersededByCommandId == 103;
        });
        NT_VERIFY(sawSupersededC);

        // Failed milestone: fail resolve for D (cmd 103).
        NT_VERIFY(resolver.failResolve(resolver.resolveRequests.back().id,
                                       {"upstream_unavailable", "Stream unavailable"}));
        flushEvents();
        const bool sawFailedD = std::ranges::any_of(pagedMilestones, [&](const CommandMilestone &ms) {
            return ms.commandId == 103
                && ms.stage == CommandMilestone::Stage::Failed
                && ms.playInstanceId == admD.playInstanceId
                && ms.error.code == "upstream_unavailable";
        });
        NT_VERIFY(sawFailedD);
    }

    // I13: DSD takeover prompt carries unique request_id, monotonic deadline_ms, safe default = decline,
    // zero per-second SnapshotPublisher countdown churn, and deterministic ManualClock expiry.
    void promptCarriesMonotonicDeadlineAndSafeDefault()
    {
        nt::FakeAudioGraph graph;
        graph.cards = {{42, 3, "alsa_card.dsd", "Reference DAC", true, true}};

        output().setFrontendAvailable(true);
        PlaybackProfile prof;
        prof.mode = "shared";
        prof.deviceId = "alsa_card.dsd";
        prof.device = "hw:3";
        prof.allowResample = false;
        output().initializeProfile(prof);

        player().setPlaybackStartPlanner([](const Track &t) {
            PlayerCore::PlaybackStartPlan plan;
            if (isDsdTrack(t)) {
                plan.action = PlayerCore::PlaybackStartPlan::Action::DeferForDsdTakeover;
                plan.device = "hw:3";
            }
            return plan;
        });

        Track dsd = makeDsdTrack("sonata", "occ-dsd-1");
        Track pcm = makeLocalTrack("after-dsd", "occ-pcm-after");
        player().resetQueue({dsd, pcm}, 0, -1, PlayerCore::QueueResetIntent::IntentionalReplace, {}, false);
        NT_VERIFY(drain(*m_client));

        const std::int64_t openedAtMs = m_clock.nowMs();
        player().playAt(0);
        NT_VERIFY(drain(*m_client));

        const auto prompt = m_client->snapshot().activePrompt;
        NT_VERIFY(prompt.has_value());
        NT_VERIFY(prompt->requestId != 0);
        NT_COMPARE(prompt->kind, RuntimePrompt::Kind::DsdTakeover);
        NT_COMPARE(prompt->deviceLabel, "Reference DAC");
        NT_COMPARE(prompt->deadlineMonotonicMs, openedAtMs + 10000);
        NT_COMPARE(prompt->defaultAction, RuntimePrompt::Action::Decline);
        NT_VERIFY(prompt->allowsTier(ClientAccessTier::Interactive));
        NT_VERIFY(!prompt->allowsTier(ClientAccessTier::Semantic));
        NT_COMPARE(m_client->snapshot().takeoverRequestId, prompt->requestId);
        NT_COMPARE(m_client->snapshot().takeoverDeadlineMonotonicMs, openedAtMs + 10000);

        // Zero per-second SnapshotPublisher churn across 9 seconds of ManualClock advance!
        nt::SignalSpy pubSpy(publisher().snapshotChanged);
        for (int sec = 1; sec <= 9; ++sec) {
            m_clock.advanceMs(1000);
            NT_VERIFY(!m_host->pollPromptDeadlines());
            flushEvents();
        }
        NT_COMPARE(pubSpy.size(), std::size_t{0});
        NT_COMPARE(output().takeoverRequestId(), prompt->requestId);

        // Advancing ManualClock past deadline deterministically applies safe default = decline (zero sleeps!).
        m_clock.advanceMs(1000);
        NT_VERIFY(m_host->pollPromptDeadlines());
        NT_VERIFY(drain(*m_client));

        NT_COMPARE(output().takeoverRequestId(), std::uint64_t{0});
        NT_VERIFY(!m_client->snapshot().activePrompt.has_value());
        NT_VERIFY(!player().pendingDsdTakeoverRequest().has_value());
        // Declining DSD skipped forward to the PCM track.
        NT_COMPARE(player().currentOccurrenceId(), std::string("occ-pcm-after"));
    }

    // I13: First authorized interactive client wins; second interactive responder gets already-resolved;
    // semantic-tier agent gets unauthorized-tier without closing the prompt.
    void firstAuthorizedResponseWinsSecondGetsAlreadyResolved()
    {
        nt::FakeAudioGraph graph;
        graph.cards = {{42, 3, "alsa_card.dsd", "Reference DAC", true, true}};

        output().setFrontendAvailable(true);
        PlaybackProfile prof;
        prof.mode = "shared";
        prof.deviceId = "alsa_card.dsd";
        prof.device = "hw:3";
        prof.allowResample = false;
        output().initializeProfile(prof);

        player().setPlaybackStartPlanner([](const Track &t) {
            PlayerCore::PlaybackStartPlan plan;
            if (isDsdTrack(t)) {
                plan.action = PlayerCore::PlaybackStartPlan::Action::DeferForDsdTakeover;
                plan.device = "hw:3";
            }
            return plan;
        });

        CoreClient clientB(*m_host, std::string("desktop-2"));
        clientB.setAccessTier(ClientAccessTier::Interactive);
        CoreClient semanticAgent(*m_host, std::string("agent:cli-1"));
        semanticAgent.setAccessTier(ClientAccessTier::Semantic);

        Track dsd = makeDsdTrack("concerto", "occ-dsd-2");
        player().resetQueue({dsd}, 0, -1, PlayerCore::QueueResetIntent::IntentionalReplace, {}, false);
        player().playAt(0);
        NT_VERIFY(drain(*m_client));

        const std::uint64_t reqId = output().takeoverRequestId();
        NT_VERIFY(reqId != 0);

        // Semantic-tier agent responds first -> refused (`unauthorized-tier`), prompt stays open!
        {
            CoreCommand cmd{.kind = CoreCommand::Kind::ResolveDsdTakeover};
            cmd.number = static_cast<std::int64_t>(reqId);
            cmd.flag = true;
            const CommandAdmission adm = semanticAgent.submit(std::move(cmd));
            NT_VERIFY(!adm.admitted());
            NT_COMPARE(adm.error.code, "unauthorized-tier");
            NT_COMPARE(output().takeoverRequestId(), reqId);
        }

        // Interactive Client A responds first -> accepted & resolves prompt!
        {
            CoreCommand cmd{.kind = CoreCommand::Kind::ResolveDsdTakeover};
            cmd.number = static_cast<std::int64_t>(reqId);
            cmd.flag = true;
            const CommandAdmission adm = m_client->submit(std::move(cmd));
            NT_VERIFY(adm.admitted());
            NT_COMPARE(output().takeoverRequestId(), std::uint64_t{0});
        }

        // Interactive Client B responds second for same request_id -> already-resolved!
        {
            CoreCommand cmd{.kind = CoreCommand::Kind::ResolveDsdTakeover};
            cmd.number = static_cast<std::int64_t>(reqId);
            cmd.flag = false;
            const CommandAdmission adm = clientB.submit(std::move(cmd));
            NT_VERIFY(!adm.admitted());
            NT_COMPARE(adm.error.code, "already-resolved");
        }

        // Confirm DSD track started playing after Client A's acceptance.
        NT_COMPARE(player().playInstanceState(), PlayInstanceState::Audible);
        NT_COMPARE(player().currentOccurrenceId(), std::string("occ-dsd-2"));
    }

    // I13: Headless / semantic-tier agent only -> agent approval refused (`unauthorized-tier`) and
    // safe default (`decline`) applies at deadline (and immediately when interactive frontend detaches).
    void semanticAgentRefusedAndHeadlessDefaultsAtDeadline()
    {
        nt::FakeAudioGraph graph;
        graph.cards = {{42, 3, "alsa_card.dsd", "Reference DAC", true, true}};

        // Use a fresh headless OutputController + PlayerCore (zero interactive frontends ever attached).
        auto *headlessBackend = new ContractFakeBackend();
        PlayerCore headlessPlayer(headlessBackend);
        headlessPlayer.setClock(m_clock.monotonicProvider());
        headlessPlayer.setPathResolver([](const Track &t) { return t.path; });
        OutputController headlessOutput(&headlessPlayer, headlessBackend, nullptr);
        headlessOutput.setClock(m_clock.monotonicProvider());
        headlessOutput.setPromptTimeoutMs(10000);
        headlessOutput.setTakeoverSettleDelayMs(0);

        PlaybackProfile prof;
        prof.mode = "shared";
        prof.deviceId = "alsa_card.dsd";
        prof.device = "hw:3";
        prof.allowResample = false;
        headlessOutput.initializeProfile(prof);

        headlessPlayer.setPlaybackStartPlanner([](const Track &t) {
            PlayerCore::PlaybackStartPlan plan;
            if (isDsdTrack(t)) {
                plan.action = PlayerCore::PlaybackStartPlan::Action::DeferForDsdTakeover;
                plan.device = "hw:3";
            }
            return plan;
        });

        Track dsd = makeDsdTrack("headless-dsd", "occ-h-dsd");
        Track pcm = makeLocalTrack("headless-pcm", "occ-h-pcm");
        headlessPlayer.resetQueue({dsd, pcm}, 0, -1, PlayerCore::QueueResetIntent::IntentionalReplace, {}, false);
        headlessPlayer.playAt(0);

        const std::uint64_t reqId = headlessOutput.takeoverRequestId();
        NT_VERIFY(reqId != 0);
        const auto activePrompt = headlessOutput.activePrompt();
        NT_VERIFY(activePrompt.has_value());
        NT_COMPARE(activePrompt->defaultAction, RuntimePrompt::Action::Decline);

        // Semantic agent tries to approve -> unauthorized-tier, prompt remains pending.
        const auto agentReply = headlessOutput.resolveDsdTakeover(reqId, true, ClientAccessTier::Semantic);
        NT_COMPARE(agentReply.status, PromptReplyStatus::Unauthorized);
        NT_COMPARE(agentReply.errorCode, "unauthorized-tier");
        NT_COMPARE(headlessOutput.takeoverRequestId(), reqId);

        // Advance ManualClock past deadline -> safe default (decline) applies deterministically.
        m_clock.advanceMs(10000);
        NT_VERIFY(headlessOutput.pollPromptDeadline());
        NT_COMPARE(headlessOutput.takeoverRequestId(), std::uint64_t{0});
        NT_COMPARE(headlessPlayer.currentOccurrenceId(), std::string("occ-h-pcm"));

        // When an interactive client attaches and later detaches (0 interactive clients), new prompt declines immediately.
        headlessOutput.setFrontendAvailable(true);
        headlessOutput.setFrontendAvailable(false);
        Track dsd2 = makeDsdTrack("headless-dsd-2", "occ-h-dsd-2");
        headlessPlayer.resetQueue({dsd2, pcm}, 0, -1, PlayerCore::QueueResetIntent::IntentionalReplace, {}, false);
        headlessPlayer.playAt(0);
        NT_COMPARE(headlessOutput.takeoverRequestId(), std::uint64_t{0});
        NT_COMPARE(headlessPlayer.currentOccurrenceId(), std::string("occ-h-pcm"));
    }

    // SnapshotPublisher caches immutable queue tracks across position ticks and skips
    // snapshot construction completely when no host or direct subscribers are connected.
    void snapshotPublisherCachesQueueAndSkipsWhenUnsubscribed()
    {
        // 1. Subscribed CoreClient with 200 tracks: 100 position ticks copy queue 0 extra times.
        std::vector<Track> bigQueue;
        bigQueue.reserve(200);
        for (int i = 0; i < 200; ++i) {
            bigQueue.push_back(makeLocalTrack(
                "track-" + std::to_string(i),
                "occ-cache-" + std::to_string(i)));
        }
        player().resetQueue(bigQueue, 0, -1, PlayerCore::QueueResetIntent::IntentionalReplace, {}, false);
        NT_VERIFY(drain(*m_client));
        NT_COMPARE(m_client->player()->queue().size(), std::size_t{200});

        const auto copiesAfterLoad = publisher().queueCopyCount();
        const auto buildsAfterLoad = publisher().snapshotBuildCount();
        const auto sharedPtrBefore = m_client->snapshot().queue.tracks;
        NT_VERIFY(sharedPtrBefore != nullptr);

        for (int tick = 1; tick <= 100; ++tick) {
            m_backend->seek(tick * 100);
        }
        flushEvents();
        NT_COMPARE(m_client->snapshot().positionMs, std::int64_t{10000});
        NT_COMPARE(publisher().queueCopyCount(), copiesAfterLoad);
        NT_VERIFY(publisher().snapshotBuildCount() >= buildsAfterLoad + 100);
        NT_COMPARE(m_client->snapshot().queue.tracks.get(), sharedPtrBefore.get());

        // Mutating a track's metadata invalidates the cache and refreshes exactly once.
        player().updateTrackRating(bigQueue[0].path, 80, true, false);
        NT_VERIFY(drain(*m_client));
        NT_COMPARE(publisher().queueCopyCount(), copiesAfterLoad + 1);
        NT_VERIFY(m_client->snapshot().queue.tracks.get() != sharedPtrBefore.get());
        NT_COMPARE(m_client->player()->queue().at(0).effectiveRating0To100, 80);
        NT_VERIFY(m_client->player()->queue().at(0).hasUserRating);

        // 2. Unsubscribed standalone RuntimeHost (no CoreClient): position ticks skip snapshot().
        ContractFakeBackend *headlessBackend = nullptr;
        RuntimeHost headlessHost(RuntimeHost::Mode::Inline, [&headlessBackend]() -> PlaybackBackend * {
            headlessBackend = new ContractFakeBackend();
            return headlessBackend;
        });
        nt::TempDir headlessDir;
        NT_VERIFY(headlessDir.isValid());
        nt::ScopedEnv headlessEnv("MUZAITEN_STATE_ROOT", headlessDir.pathString());
        headlessHost.start(StoreGeneration::select());
        NT_VERIFY(nt::waitFor([&] { return headlessHost.isReady(); }, 5000));
        NT_VERIFY(headlessHost.inlinePublisher() != nullptr);
        NT_VERIFY(headlessBackend != nullptr);

        const auto headlessBuildsBefore = headlessHost.inlinePublisher()->snapshotBuildCount();
        const auto headlessCopiesBefore = headlessHost.inlinePublisher()->queueCopyCount();
        const auto headlessRevBefore = headlessHost.inlinePublisher()->revision();
        for (int tick = 1; tick <= 50; ++tick) {
            headlessBackend->seek(tick * 100);
        }
        flushEvents();
        NT_VERIFY(headlessHost.inlinePublisher()->revision() >= headlessRevBefore + 50);
        NT_COMPARE(headlessHost.inlinePublisher()->snapshotBuildCount(), headlessBuildsBefore);
        NT_COMPARE(headlessHost.inlinePublisher()->queueCopyCount(), headlessCopiesBefore);

        headlessHost.shutdown();
        NT_VERIFY(nt::waitFor([&] { return headlessHost.isDrained(); }, 5000));
    }
};

NT_MAIN(P4PlaybackInstanceTest)

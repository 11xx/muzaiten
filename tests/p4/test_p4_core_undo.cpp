#include "native_test/NativeTest.h"
#include "native_test/NativeTestSupport.h"

#include "app/AppCore.h"
#include "core/MediaRef.h"
#include "core/QueuePlaylistDiff.h"
#include "core/RuntimeIdentity.h"
#include "db/PlaylistDatabase.h"
#include "harness/ContractFakeBackend.h"
#include "harness/ContractFakeMediaResolver.h"
#include "harness/FaultInjectingTransport.h"
#include "harness/ManualClock.h"
#include "player/PlayerCore.h"
#include "runtime/CoreClient.h"
#include "runtime/QueueSession.h"
#include "runtime/RuntimeHost.h"
#include "runtime/SnapshotPublisher.h"

#include <algorithm>
#include <cassert>
#include <cmath>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <unordered_set>
#include <vector>

using namespace muzaiten;
using namespace muzaiten::p4;

namespace {

Track makeTrack(const std::string &name, const std::string &occurrenceId = {})
{
    Track t;
    t.path = "/music/" + name + ".flac";
    t.title = name;
    t.artistName = "Artist";
    t.durationMs = 180000;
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

std::vector<std::string> occurrenceIdsOf(const std::vector<Track> &tracks)
{
    std::vector<std::string> out;
    out.reserve(tracks.size());
    for (const Track &t : tracks) out.push_back(t.queueOccurrenceId);
    return out;
}

std::vector<std::string> titlesOf(const std::vector<Track> &tracks)
{
    std::vector<std::string> out;
    out.reserve(tracks.size());
    for (const Track &t : tracks) out.push_back(t.title);
    return out;
}

bool containsStr(const std::vector<std::string> &vec, std::string_view value)
{
    return std::ranges::find(vec, value) != vec.end();
}

} // namespace

class P4CoreUndoTest final {
public:
    NT_SUITE(P4CoreUndoTest)
        NT_CASE(typedIdsCarryGenerationAndRefuseForeign)
        NT_CASE(snapshotPublishesOccurrenceIdsNotIndices)
        NT_CASE(derivedReplacementPreservesActiveOccurrenceId)
        NT_CASE(intentionalReplaceExcludesOldOccurrence)
        NT_CASE(duplicateRecordingsNeverMatchByPath)
        NT_CASE(playlistDiffPublishedOnlyOnStructuralOrPlaylistChange)
        NT_CASE(commandDedupIdempotentAndRejectsPayloadMismatch)
        NT_CASE(expiredCommandIdDistinguishedFromUnseenAndIncarnationReset)
        NT_CASE(remoteNotAfterFreshnessRejectsLateSetter)
        NT_CASE(classBAnchoredMoveSucceedsUnderRadioInjection)
        NT_CASE(classCDerivedResetRequiresMultiDomainTokens)
        NT_CASE(diffModalStaleApplyAndRevertRefused)
        NT_CASE(unrelatedTailEditsPreservePreparedNextAndRollOutcome)
        NT_CASE(duplicateCandidateKeepsPositivePullAndRepicks)
        NT_CASE(stochasticPullRateUnbiasedUnderTailAppends)
        NT_CASE(derivedReplacementRetainingActivePreservesHandoffAndLease)
        NT_CASE(perClientInstanceUndoSurvivesReconnectAndIsolatesAgents)
        NT_CASE(undoConflictRefusesAndPreservesStack)
        NT_CASE(queueReplacementUndoableByActorWithoutDisruptingAudioOrOthers)
        NT_CASE(runtimeInjectionsNeverEnterOrGetDroppedByUndo)
        NT_CASE(singleActorReplaceRemoveUndoUndoAndRedo)
        NT_CASE(crossActorMoveUndoUnblocksEarlierActorUndoAndRedo)
        NT_CASE(intentionalReplaceUndoDoesNotSpliceNeverPlayedRow)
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
        m_client = std::make_unique<CoreClient>(*m_host, "desktop-1");

        std::string startupErr;
        auto failConn = m_host->startupFailed.connectScoped([&startupErr](const StartupStorage::Report &r) {
            startupErr = r.summary();
        });

        m_host->setClock(m_clock.monotonicProvider());
        m_host->setStoreGeneration("gen-1");
        m_host->start(StoreGeneration::select());
        (void)nt::waitFor([&] { return m_client->isReady() || !startupErr.empty(); }, 10000);
        NT_VERIFY2(m_client->isReady(), startupErr);
        NT_VERIFY(drain(*m_client));
        player().setClock(m_clock.monotonicProvider());
        player().setPathResolver([](const Track &t) { return t.path; });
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
        m_host->setStoreGeneration("gen-1");
        m_host->setDedupPolicy(60000, 256);
        m_host->bumpIncarnation();
        m_client->setActorId("desktop-1");
        m_client->setAutoStampGeneration(true);

        player().setMediaResolver(nullptr);
        player().setRandomTrackProvider({});
        player().setRadioProvider({});
        player().setRadioActive(false);
        player().setRepeatMode(RepeatMode::Off);
        player().setShuffleMode(ShuffleMode::Off);
        player().setLibraryShufflePercent(20);
        player().setRadioShufflePercent(80);
        player().stop();
        player().resetQueue({}, -1, -1, PlayerCore::QueueResetIntent::IntentionalReplace, {}, false);
        player().clearQueueUndoHistory();
        core().queueSession()->setQueueIdentity({});
        m_backend->autoEmitFirstAudio = true;
        m_backend->allowServiceHandoff = false;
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

    SnapshotPublisher &publisher() const
    {
        SnapshotPublisher *p = m_host->inlinePublisher();
        assert(p != nullptr);
        return *p;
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

    // ---- I1: Typed IDs carry store_generation and refuse foreign / empty ----
    void typedIdsCarryGenerationAndRefuseForeign()
    {
        OccurrenceIdRef occ{"gen-1", "occ-1"};
        PlayInstanceIdRef playInst{"gen-1", "play-1"};
        RecordingIdRef rec{"gen-1", "rec-1"};
        CommandIdRef cmdId{"gen-1", "cmd-1"};
        NT_VERIFY(occ.isValid() && occ.matchesGeneration("gen-1"));
        NT_VERIFY(!occ.matchesGeneration("gen-2"));
        NT_VERIFY(playInst.isValid() && rec.isValid() && cmdId.isValid());

        player().resetQueue({makeTrack("A", "occ-a")}, -1, -1,
                            PlayerCore::QueueResetIntent::IntentionalReplace, {}, false);
        NT_VERIFY(drain(*m_client));
        const Async::Revision revBefore = player().queueRevision();

        // Empty store_generation refused with zero side effects when generation is configured.
        CoreClient rawClient(*m_host, "desktop-raw");
        rawClient.setAutoStampGeneration(false);
        CoreCommand emptyGenCmd{.kind = CoreCommand::Kind::AppendTracks, .tracks = {makeTrack("B")}};
        const CommandReply emptyReply = submitAndAwait(rawClient, emptyGenCmd);
        NT_COMPARE(emptyReply.status, Async::Status::Failed);
        NT_COMPARE(emptyReply.error.code, std::string("wrong-generation"));
        NT_COMPARE(player().queue().size(), std::size_t{1});
        NT_COMPARE(player().queueRevision(), revBefore);

        // Foreign store_generation refused with zero side effects.
        CoreCommand foreignCmd{.kind = CoreCommand::Kind::AppendTracks, .tracks = {makeTrack("B")}};
        foreignCmd.storeGeneration = "gen-foreign";
        foreignCmd.envelope.storeGeneration = "gen-foreign";
        const CommandReply foreignReply = submitAndAwait(rawClient, foreignCmd);
        NT_COMPARE(foreignReply.status, Async::Status::Failed);
        NT_COMPARE(foreignReply.error.code, std::string("wrong-generation"));
        NT_COMPARE(player().queue().size(), std::size_t{1});
        NT_COMPARE(player().queueRevision(), revBefore);

        // Foreign generation on a RowRef (even if command envelope carries gen-1) is also refused.
        CoreCommand badRowGenCmd{.kind = CoreCommand::Kind::PlayAt};
        badRowGenCmd.storeGeneration = "gen-1";
        badRowGenCmd.envelope.storeGeneration = "gen-1";
        badRowGenCmd.row = RowRef{0, 0, "/music/A.flac", "occ-a", "gen-foreign"};
        const CommandReply badRowReply = submitAndAwait(rawClient, badRowGenCmd);
        NT_COMPARE(badRowReply.status, Async::Status::Failed);
        NT_COMPARE(badRowReply.error.code, std::string("wrong-generation"));
        NT_COMPARE(m_backend->playCalls, 0);

        // Profile reset bumps store generation to gen-2; prior gen-1 command IDs are refused.
        m_host->setStoreGeneration("gen-2");
        CoreCommand staleGenCmd{.kind = CoreCommand::Kind::SetVolume, .real = 0.25};
        staleGenCmd.storeGeneration = "gen-1";
        staleGenCmd.envelope.storeGeneration = "gen-1";
        const CommandReply staleReply = submitAndAwait(rawClient, staleGenCmd);
        NT_COMPARE(staleReply.status, Async::Status::Failed);
        NT_COMPARE(staleReply.error.code, std::string("wrong-generation"));
        NT_VERIFY(std::abs(player().volume() - 0.25) > 0.01);
    }

    // ---- I2: QueueSnapshot publishes currentOccurrenceId & playNextBoundaryOccurrenceId ----
    void snapshotPublishesOccurrenceIdsNotIndices()
    {
        player().resetQueue({
            makeTrack("T1", "occ-1"),
            makeTrack("T1", "occ-2"),
            makeTrack("T2", "occ-3"),
        }, -1, -1, PlayerCore::QueueResetIntent::IntentionalReplace, {}, false);
        player().playAt(1); // playing occ-2
        player().playTracksNext({makeTrack("PN1", "occ-pn1"), makeTrack("PN2", "occ-pn2")});
        publisher().publish();
        NT_VERIFY(drain(*m_client));

        const QueueSnapshot &q = m_client->snapshot().queue;
        NT_COMPARE(q.currentOccurrenceId, std::string("occ-2"));
        NT_COMPARE(q.playNextBoundaryOccurrenceId, std::string("occ-pn2"));
        NT_COMPARE(m_client->player()->currentOccurrenceId(), std::string("occ-2"));
        NT_COMPARE(m_client->player()->playNextBoundaryOccurrenceId(), std::string("occ-pn2"));

        // Collapsing play-next clears playNextBoundaryOccurrenceId while keeping currentOccurrenceId.
        player().collapsePlayNext();
        publisher().publish();
        NT_VERIFY(drain(*m_client));
        NT_COMPARE(m_client->snapshot().queue.currentOccurrenceId, std::string("occ-2"));
        NT_COMPARE(m_client->snapshot().queue.playNextBoundaryOccurrenceId, std::string());
    }

    // ---- I2: Derived replacement retaining active occurrence preserves occurrenceId & playback ----
    void derivedReplacementPreservesActiveOccurrenceId()
    {
        const std::vector<Track> initial{
            makeTrack("T1", "occ-1"),
            makeTrack("T1", "occ-2"),
            makeTrack("T2", "occ-3"),
        };
        player().resetQueue(initial, -1, -1, PlayerCore::QueueResetIntent::IntentionalReplace, {}, false);
        player().playAt(1); // playing second copy (occ-2)
        NT_VERIFY(drain(*m_client));
        m_backend->resetCallCounters();

        // Derived edit drops T2 and inserts T0 before both T1 copies, retaining occ-2.
        const std::vector<Track> derived{
            makeTrack("T0", "occ-0"),
            makeTrack("T1", "occ-1"),
            makeTrack("T1", "occ-2"),
        };
        const Async::Revision qRev = player().queueRevision();
        CoreCommand cmd{.kind = CoreCommand::Kind::ReplaceQueueDerived, .tracks = derived};
        cmd.expectedQueueRevision = qRev;
        cmd.index = -1; // runtime must match active strictly by queueOccurrenceId
        const CommandReply reply = submitAndAwait(*m_client, std::move(cmd));
        NT_COMPARE(reply.status, Async::Status::Ok);

        // Cursor shifted to index 2 (occ-2), never path-matched to index 1 (occ-1).
        NT_COMPARE(player().queueIndex(), 2);
        NT_COMPARE(player().currentOccurrenceId(), std::string("occ-2"));
        NT_COMPARE(m_backend->stopCalls, 0);
        NT_COMPARE(m_backend->playCalls, 0);
        NT_COMPARE(m_backend->seekCalls, 0);
    }

    // ---- I2: Intentional replaceAndPlay excluding old occurrence mints fresh occurrences cleanly ----
    void intentionalReplaceExcludesOldOccurrence()
    {
        player().resetQueue({makeTrack("T1", "occ-old-1"), makeTrack("T2", "occ-old-2")}, -1, -1,
                            PlayerCore::QueueResetIntent::IntentionalReplace, {}, false);
        player().playAt(0);
        NT_VERIFY(drain(*m_client));

        // Intentional replacement with the same path but fresh occurrence (excluding occ-old-1).
        CoreCommand replace{.kind = CoreCommand::Kind::ReplaceAndPlay,
                            .tracks = {makeTrack("T1"), makeTrack("T3")},
                            .index = 0};
        const CommandReply reply = submitAndAwait(*m_client, std::move(replace));
        NT_COMPARE(reply.status, Async::Status::Ok);
        NT_COMPARE(player().queue().size(), std::size_t{2});
        NT_COMPARE(player().queueIndex(), 0);
        NT_VERIFY(!player().currentOccurrenceId().empty());
        NT_VERIFY(player().currentOccurrenceId() != "occ-old-1");
        NT_COMPARE(m_backend->playedUrls.back(), std::string("file:///music/T1.flac"));
    }

    // ---- I2: Duplicate recordings never match by path in resetQueue / QueueSession ----
    void duplicateRecordingsNeverMatchByPath()
    {
        const std::vector<Track> dupes{
            makeTrack("SameSong", "occ-copy-1"),
            makeTrack("Other", "occ-mid"),
            makeTrack("SameSong", "occ-copy-2"),
        };
        player().resetQueue(dupes, -1, -1, PlayerCore::QueueResetIntent::IntentionalReplace, {}, false);
        player().playAt(2); // actively playing second copy (occ-copy-2)
        NT_COMPARE(player().currentOccurrenceId(), std::string("occ-copy-2"));

        // Derived replacement that omits occ-copy-2 but still contains occ-copy-1 (same path!)
        // must NOT misattribute playback to occ-copy-1 by path.
        const std::vector<Track> withoutActive{
            makeTrack("SameSong", "occ-copy-1"),
            makeTrack("Other", "occ-mid"),
        };
        player().resetQueue(withoutActive, -1, -1, PlayerCore::QueueResetIntent::DerivedEdit);
        NT_COMPARE(player().queueIndex(), -1);
        NT_COMPARE(player().currentOccurrenceId(), std::string());

        // Conversely, when occ-copy-2 survives at index 1 alongside occ-copy-1 at index 0,
        // DerivedEdit locks strictly onto occ-copy-2 (index 1), never occ-copy-1 (index 0).
        player().resetQueue(dupes, -1, -1, PlayerCore::QueueResetIntent::IntentionalReplace, {}, false);
        player().playAt(2);
        const std::vector<Track> keptSecond{
            makeTrack("SameSong", "occ-copy-1"),
            makeTrack("SameSong", "occ-copy-2"),
        };
        player().resetQueue(keptSecond, -1, -1, PlayerCore::QueueResetIntent::DerivedEdit);
        NT_COMPARE(player().queueIndex(), 1);
        NT_COMPARE(player().currentOccurrenceId(), std::string("occ-copy-2"));
    }

    // ---- I7: currentPlaylistDiff never recomputes on positionChanged ticks ----
    void playlistDiffPublishedOnlyOnStructuralOrPlaylistChange()
    {
        const std::vector<Track> base{makeTrack("A", "o1"), makeTrack("B", "o2"), makeTrack("C", "o3")};
        player().resetQueue(base, 0, -1, PlayerCore::QueueResetIntent::IntentionalReplace, {}, false);
        core().queueSession()->setQueueIdentity("q-pl", "playlist", 1, "Mix");
        core().queueSession()->setBasePlaylistTracks(base);
        player().playAt(0);
        publisher().publish();
        NT_VERIFY(drain(*m_client));

        const std::uint64_t computesBefore = publisher().playlistDiffComputeCount();
        const Async::Revision diffRevBefore = publisher().playlistDiffRevision();
        NT_VERIFY(computesBefore >= 1);
        NT_VERIFY(diffRevBefore >= 1);

        // Drive 100 playback positionChanged ticks: MUST cause 0 diff recomputations and 0 diff revision bumps.
        for (int i = 0; i < 100; ++i) {
            m_backend->advancePosition(100);
        }
        NT_VERIFY(drain(*m_client));
        NT_COMPARE(publisher().playlistDiffComputeCount(), computesBefore);
        NT_COMPARE(publisher().playlistDiffRevision(), diffRevBefore);
        NT_COMPARE(m_client->player()->playlistDiffRevision(), diffRevBefore);

        // Mutating queue structure recomputes once and bumps diff revision once.
        player().appendTracks({makeTrack("D", "o4")});
        NT_VERIFY(drain(*m_client));
        NT_COMPARE(publisher().playlistDiffComputeCount(), computesBefore + 1);
        NT_COMPARE(publisher().playlistDiffRevision(), diffRevBefore + 1);
        NT_COMPARE(m_client->snapshot().queue.playlistDiffAdded, 1);

        // Mutating backing playlist recomputes once more and bumps diff revision once more.
        const std::uint64_t computesAfterQueue = publisher().playlistDiffComputeCount();
        const Async::Revision diffRevAfterQueue = publisher().playlistDiffRevision();
        core().queueSession()->setBasePlaylistTracks({makeTrack("A", "o1"), makeTrack("B", "o2"),
                                                      makeTrack("C", "o3"), makeTrack("D", "o4")});
        NT_VERIFY(drain(*m_client));
        NT_COMPARE(publisher().playlistDiffComputeCount(), computesAfterQueue + 1);
        NT_COMPARE(publisher().playlistDiffRevision(), diffRevAfterQueue + 1);
        NT_COMPARE(m_client->snapshot().queue.playlistDiffAdded, 0);
    }

    // ---- I8: Command dedup idempotency & payload-mismatch rejection ----
    void commandDedupIdempotentAndRejectsPayloadMismatch()
    {
        const std::uint64_t inc = m_host->incarnation();

        // Identical (actor, gen, commandId=42) append applies once and replays cached outcome.
        CoreCommand appendCmd = FaultInjectingTransport::withReplay(
            CoreCommand{.kind = CoreCommand::Kind::AppendTracks, .tracks = {makeTrack("X", "occ-x")}},
            "desktop-1", "gen-1", inc, 42);
        const CommandReply first = submitAndAwait(*m_client, appendCmd);
        NT_COMPARE(first.status, Async::Status::Ok);
        NT_VERIFY(!first.deduplicated);
        NT_COMPARE(player().queue().size(), std::size_t{1});

        const CommandReply dup = submitAndAwait(*m_client, appendCmd);
        NT_COMPARE(dup.status, Async::Status::Ok);
        NT_VERIFY(dup.deduplicated);
        NT_COMPARE(player().queue().size(), std::size_t{1});

        // Identical commandId=42 with mutated payload is refused with idempotency-conflict.
        CoreCommand mutated = appendCmd;
        mutated.tracks = {makeTrack("Y", "occ-y")};
        const CommandReply conflict = submitAndAwait(*m_client, mutated);
        NT_COMPARE(conflict.status, Async::Status::Failed);
        NT_COMPARE(conflict.error.code, std::string("idempotency-conflict"));
        NT_COMPARE(player().queue().size(), std::size_t{1});

        // Idempotent setVolume + seekRelative + next: replaying same ID never double-applies.
        CoreCommand volCmd = FaultInjectingTransport::withReplay(
            CoreCommand{.kind = CoreCommand::Kind::SetVolume, .real = 0.4},
            "desktop-1", "gen-1", inc, 43);
        NT_COMPARE(submitAndAwait(*m_client, volCmd).status, Async::Status::Ok);
        NT_COMPARE(player().volume(), 0.4);
        // Another command changes volume to 0.9; replaying cmd 43 returns cached reply without clobbering 0.9!
        CoreCommand volCmd2 = FaultInjectingTransport::withReplay(
            CoreCommand{.kind = CoreCommand::Kind::SetVolume, .real = 0.9},
            "desktop-1", "gen-1", inc, 44);
        NT_COMPARE(submitAndAwait(*m_client, volCmd2).status, Async::Status::Ok);
        NT_COMPARE(player().volume(), 0.9);
        const CommandReply volReplay = submitAndAwait(*m_client, volCmd);
        NT_COMPARE(volReplay.status, Async::Status::Ok);
        NT_VERIFY(volReplay.deduplicated);
        NT_COMPARE(player().volume(), 0.9);

        // Mutated payload on cmd 43 -> idempotency-conflict.
        const CoreCommand badVol = FaultInjectingTransport::withMutatedPayload(volCmd, 0.2);
        const CommandReply badVolReply = submitAndAwait(*m_client, badVol);
        NT_COMPARE(badVolReply.status, Async::Status::Failed);
        NT_COMPARE(badVolReply.error.code, std::string("idempotency-conflict"));
    }

    // ---- I8: Expired command ID distinguished from unseen & incarnation reset ----
    void expiredCommandIdDistinguishedFromUnseenAndIncarnationReset()
    {
        m_host->setDedupPolicy(/*windowMs=*/5000, /*maxEntriesPerActor=*/4);
        const std::uint64_t inc = m_host->incarnation();

        CoreCommand cmd10 = FaultInjectingTransport::withReplay(
            CoreCommand{.kind = CoreCommand::Kind::AppendTracks, .tracks = {makeTrack("First")}},
            "desktop-1", "gen-1", inc, 10);
        NT_COMPARE(submitAndAwait(*m_client, cmd10).status, Async::Status::Ok);
        NT_COMPARE(player().queue().size(), std::size_t{1});

        // Advance ManualClock past dedup window (5000 ms): cmd 10 is evicted and floor advances to 10.
        m_clock.advanceMs(6000);
        const CommandReply expiredRetry = submitAndAwait(*m_client, cmd10);
        NT_COMPARE(expiredRetry.status, Async::Status::Failed);
        NT_COMPARE(expiredRetry.error.code, std::string("expired"));
        NT_COMPARE(player().queue().size(), std::size_t{1}); // NEVER silently re-executed as unseen!

        // Higher unseen commandId=11 still succeeds cleanly.
        CoreCommand cmd11 = FaultInjectingTransport::withReplay(
            CoreCommand{.kind = CoreCommand::Kind::AppendTracks, .tracks = {makeTrack("Second")}},
            "desktop-1", "gen-1", inc, 11);
        NT_COMPARE(submitAndAwait(*m_client, cmd11).status, Async::Status::Ok);
        NT_COMPARE(player().queue().size(), std::size_t{2});

        // Runtime restart bumps incarnation -> retry carrying old incarnation fails with resync-required.
        m_host->bumpIncarnation();
        CoreCommand staleIncCmd = FaultInjectingTransport::withReplay(
            CoreCommand{.kind = CoreCommand::Kind::AppendTracks, .tracks = {makeTrack("Third")}},
            "desktop-1", "gen-1", inc, 12);
        const CommandReply resyncReply = submitAndAwait(*m_client, staleIncCmd);
        NT_COMPARE(resyncReply.status, Async::Status::Failed);
        NT_COMPARE(resyncReply.error.code, std::string("resync-required"));
        NT_COMPARE(player().queue().size(), std::size_t{2});
    }

    // ---- I8: Optional remote `not_after` rejects late setter without overwriting newer state ----
    void remoteNotAfterFreshnessRejectsLateSetter()
    {
        const std::uint64_t inc = m_host->incarnation();
        const std::int64_t t0 = m_clock.nowMs();

        // Desktop sets volume to 0.8.
        CoreCommand desktopSet = FaultInjectingTransport::withReplay(
            CoreCommand{.kind = CoreCommand::Kind::SetVolume, .real = 0.8},
            "desktop-1", "gen-1", inc, 1);
        NT_COMPARE(submitAndAwait(*m_client, desktopSet).status, Async::Status::Ok);
        NT_COMPARE(player().volume(), 0.8);

        // Remote setter with not_after = T0 arrives at T0 + 50 ms -> refused as command-expired.
        CoreCommand lateRemote = FaultInjectingTransport::withSkewedNotAfter(
            FaultInjectingTransport::withReplay(
                CoreCommand{.kind = CoreCommand::Kind::SetVolume, .real = 0.4},
                "remote-1", "gen-1", inc, 1),
            t0, 0);
        m_clock.advanceMs(50);
        const CommandReply lateReply = submitAndAwait(*m_client, lateRemote);
        NT_COMPARE(lateReply.status, Async::Status::Failed);
        NT_COMPARE(lateReply.error.code, std::string("command-expired"));
        NT_COMPARE(player().volume(), 0.8);
    }

    // ---- I9: Class B anchored move / remove / playAt succeed under concurrent radio injection ----
    void classBAnchoredMoveSucceedsUnderRadioInjection()
    {
        player().resetQueue({
            makeTrack("A", "occ-1"),
            makeTrack("B", "occ-2"),
            makeTrack("C", "occ-3"),
            makeTrack("D", "occ-4"),
        }, -1, -1, PlayerCore::QueueResetIntent::IntentionalReplace, {}, false);
        NT_VERIFY(drain(*m_client));
        const Async::Revision staleRev = player().queueRevision();

        // Concurrent radio injection bumps queueRevision before user's move lands.
        player().injectTracks({makeTrack("RadioY", "occ-radio")});
        NT_VERIFY(player().queueRevision() > staleRev);

        // Class B anchored move: move [occ-2] after anchor occ-4 succeeds despite revision bump!
        CoreCommand moveCmd{.kind = CoreCommand::Kind::MoveRows};
        moveCmd.rows = {RowRef{staleRev, 1, "/music/B.flac", "occ-2", {}}};
        moveCmd.moveTargetKind = CoreCommand::MoveTargetKind::AfterOccurrence;
        moveCmd.afterOccurrenceId = "occ-4";
        const CommandReply moveReply = submitAndAwait(*m_client, std::move(moveCmd));
        NT_COMPARE(moveReply.status, Async::Status::Ok);
        NT_COMPARE(occurrenceIdsOf(player().queue()),
                   (std::vector<std::string>{"occ-1", "occ-3", "occ-4", "occ-2", "occ-radio"}));

        // Moving after missing anchor -> anchor-missing.
        CoreCommand missingAnchor{.kind = CoreCommand::Kind::MoveRows};
        missingAnchor.rows = {RowRef{0, -1, {}, "occ-2", {}}};
        missingAnchor.moveTargetKind = CoreCommand::MoveTargetKind::AfterOccurrence;
        missingAnchor.afterOccurrenceId = "occ-does-not-exist";
        const CommandReply missingAnchorReply = submitAndAwait(*m_client, std::move(missingAnchor));
        NT_COMPARE(missingAnchorReply.status, Async::Status::Failed);
        NT_COMPARE(missingAnchorReply.error.code, std::string("anchor-missing"));

        // Moving after self (anchor in moved set) -> anchor-in-moved-set.
        CoreCommand selfAnchor{.kind = CoreCommand::Kind::MoveRows};
        selfAnchor.rows = {RowRef{0, -1, {}, "occ-2", {}}};
        selfAnchor.moveTargetKind = CoreCommand::MoveTargetKind::AfterOccurrence;
        selfAnchor.afterOccurrenceId = "occ-2";
        const CommandReply selfAnchorReply = submitAndAwait(*m_client, std::move(selfAnchor));
        NT_COMPARE(selfAnchorReply.status, Async::Status::Failed);
        NT_COMPARE(selfAnchorReply.error.code, std::string("anchor-in-moved-set"));

        // PlayAt / RemoveRows targeting missing occurrence -> not-found.
        CoreCommand missingPlay{.kind = CoreCommand::Kind::PlayAt};
        missingPlay.row.occurrenceId = "occ-gone";
        const CommandReply missingPlayReply = submitAndAwait(*m_client, std::move(missingPlay));
        NT_COMPARE(missingPlayReply.status, Async::Status::Failed);
        NT_COMPARE(missingPlayReply.error.code, std::string("not-found"));

        // PlayAt targeting surviving occurrence after another radio injection succeeds!
        player().injectTracks({makeTrack("RadioZ", "occ-radio-2")});
        CoreCommand validPlay{.kind = CoreCommand::Kind::PlayAt};
        validPlay.row = RowRef{staleRev, 1, "/music/B.flac", "occ-2", {}};
        const CommandReply validPlayReply = submitAndAwait(*m_client, std::move(validPlay));
        NT_COMPARE(validPlayReply.status, Async::Status::Ok);
        NT_COMPARE(player().currentOccurrenceId(), std::string("occ-2"));
    }

    // ---- I9: Class C derived ResetQueue requires multi-domain tokens vs Class A absolute replace ----
    void classCDerivedResetRequiresMultiDomainTokens()
    {
        const std::vector<Track> base{makeTrack("A", "o1"), makeTrack("B", "o2"), makeTrack("C", "o3")};
        player().resetQueue(base, 0, -1, PlayerCore::QueueResetIntent::IntentionalReplace, {}, false);
        core().queueSession()->setQueueIdentity("q-c", "playlist", 1, "List");
        core().queueSession()->setBasePlaylistTracks(base);
        NT_VERIFY(drain(*m_client));

        const Async::Revision qRev = player().queueRevision();
        const Async::Revision pRev = core().queueSession()->playlistRevision();

        // Missing expectedQueueRevision on ReplaceQueueDerived -> missing-precondition.
        CoreCommand missingTok{.kind = CoreCommand::Kind::ReplaceQueueDerived, .tracks = base};
        const CommandReply missingReply = submitAndAwait(*m_client, std::move(missingTok));
        NT_COMPARE(missingReply.status, Async::Status::Failed);
        NT_COMPARE(missingReply.error.code, std::string("missing-precondition"));

        // Concurrent radio injection bumps queueRevision -> derived replace with old qRev refuses.
        player().injectTracks({makeTrack("Radio", "o-rad")});
        CoreCommand staleQueueDerived{.kind = CoreCommand::Kind::ReplaceQueueDerived, .tracks = base};
        staleQueueDerived.expectedQueueRevision = qRev;
        staleQueueDerived.expectedPlaylistRevision = pRev;
        const CommandReply staleQReply = submitAndAwait(*m_client, std::move(staleQueueDerived));
        NT_COMPARE(staleQReply.status, Async::Status::Failed);
        NT_COMPARE(staleQReply.error.code, std::string("stale-precondition"));
        NT_COMPARE(player().queue().size(), std::size_t{4}); // Radio pick was NOT overwritten!

        // Refresh queue token, then bump playlistRevision -> derived replace with old pRev refuses.
        const Async::Revision qRev2 = player().queueRevision();
        core().queueSession()->bumpPlaylistRevision();
        CoreCommand stalePlDerived{.kind = CoreCommand::Kind::ReplaceQueueDerived, .tracks = base};
        stalePlDerived.expectedQueueRevision = qRev2;
        stalePlDerived.expectedPlaylistRevision = pRev;
        const CommandReply stalePReply = submitAndAwait(*m_client, std::move(stalePlDerived));
        NT_COMPARE(stalePReply.status, Async::Status::Failed);
        NT_COMPARE(stalePReply.error.code, std::string("stale-precondition"));

        // Fresh multi-domain tokens succeed!
        const Async::Revision pRev2 = core().queueSession()->playlistRevision();
        CoreCommand freshDerived{.kind = CoreCommand::Kind::ReplaceQueueDerived, .tracks = base};
        freshDerived.expectedQueueRevision = qRev2;
        freshDerived.expectedPlaylistRevision = pRev2;
        NT_COMPARE(submitAndAwait(*m_client, std::move(freshDerived)).status, Async::Status::Ok);
        NT_COMPARE(player().queue().size(), std::size_t{3});

        // Class A absolute replacement needs no revision tokens and succeeds unconditionally.
        CoreCommand absReplace{.kind = CoreCommand::Kind::ReplaceQueueAbsolute,
                               .tracks = {makeTrack("Album1"), makeTrack("Album2")}};
        NT_COMPARE(submitAndAwait(*m_client, std::move(absReplace)).status, Async::Status::Ok);
        NT_COMPARE(titlesOf(player().queue()), (std::vector<std::string>{"Album1", "Album2"}));
    }

    // ---- I9: QueuePlaylistDiffDialog Apply / Revert / Restore fenced against stale queue/playlist ----
    void diffModalStaleApplyAndRevertRefused()
    {
        auto *plDb = core().playlistDatabase();
        const std::int64_t playlistId = plDb->createPlaylist("DiffFenced");
        NT_VERIFY(playlistId > 0);
        const std::vector<Track> base{makeTrack("A", "o1"), makeTrack("B", "o2"), makeTrack("C", "o3")};
        for (const Track &t : base) {
            PlaylistItem item;
            item.trackPath = t.path;
            item.titleSnapshot = t.title;
            item.status = PlaylistItemStatus::Matched;
            NT_VERIFY(plDb->addItem(playlistId, item) > 0);
        }

        player().resetQueue(base, 0, -1, PlayerCore::QueueResetIntent::IntentionalReplace, {}, false);
        core().queueSession()->setQueueIdentity("q-diff", "playlist", playlistId, "DiffFenced");
        core().queueSession()->setBasePlaylistTracks(base);
        player().appendTracks({makeTrack("D", "o4")});
        NT_VERIFY(drain(*m_client));

        // Snapshot revisions at the moment the diff modal opens.
        const Async::Revision modalQRev = player().queueRevision();
        const Async::Revision modalPRev = core().queueSession()->playlistRevision();

        // Concurrent radio injection bumps queueRevision while modal is open.
        player().injectTracks({makeTrack("RadioPick", "o-rad")});

        // ApplySelected with stale modalQRev MUST refuse with stale-precondition!
        CoreCommand staleApply{.kind = CoreCommand::Kind::ApplyPlaylistDiff,
                               .tracks = {makeTrack("A", "o1"), makeTrack("B", "o2"),
                                          makeTrack("C", "o3"), makeTrack("D", "o4")}};
        staleApply.expectedQueueRevision = modalQRev;
        staleApply.expectedPlaylistRevision = modalPRev;
        const CommandReply applyReply = submitAndAwait(*m_client, std::move(staleApply));
        NT_COMPARE(applyReply.status, Async::Status::Failed);
        NT_COMPARE(applyReply.error.code, std::string("stale-precondition"));
        NT_COMPARE(plDb->items(playlistId).size(), std::size_t{3}); // Backing playlist untouched!

        // RevertSelected with stale modalQRev MUST refuse with stale-precondition!
        CoreCommand staleRevert{.kind = CoreCommand::Kind::ReplaceQueueDerived, .tracks = base};
        staleRevert.expectedQueueRevision = modalQRev;
        staleRevert.expectedPlaylistRevision = modalPRev;
        const CommandReply revertReply = submitAndAwait(*m_client, std::move(staleRevert));
        NT_COMPARE(revertReply.status, Async::Status::Failed);
        NT_COMPARE(revertReply.error.code, std::string("stale-precondition"));
        NT_COMPARE(player().queue().size(), std::size_t{5}); // Live queue untouched!

        // Apply cleanly with fresh revisions so a playlist revision is recorded.
        const Async::Revision freshQRev = player().queueRevision();
        CoreCommand freshApply{.kind = CoreCommand::Kind::ApplyPlaylistDiff,
                               .tracks = {makeTrack("A", "o1"), makeTrack("B", "o2"),
                                          makeTrack("C", "o3"), makeTrack("D", "o4")},
                               .text = "Before apply"};
        freshApply.expectedQueueRevision = freshQRev;
        freshApply.expectedPlaylistRevision = modalPRev;
        NT_COMPARE(submitAndAwait(*m_client, std::move(freshApply)).status, Async::Status::Ok);
        NT_COMPARE(plDb->items(playlistId).size(), std::size_t{4});

        // RestoreRevision with stale playlist revision MUST refuse!
        CoreCommand staleRestore{.kind = CoreCommand::Kind::RestorePlaylistRevision,
                                 .tracks = base,
                                 .text = "Restore"};
        staleRestore.expectedPlaylistRevision = modalPRev; // stale!
        const CommandReply restoreReply = submitAndAwait(*m_client, std::move(staleRestore));
        NT_COMPARE(restoreReply.status, Async::Status::Failed);
        NT_COMPARE(restoreReply.error.code, std::string("stale-precondition"));
        NT_COMPARE(plDb->items(playlistId).size(), std::size_t{4});
    }

    // ---- I11: Unrelated tail edits preserve prepared next, prepared lease, and roll outcome ----
    void unrelatedTailEditsPreservePreparedNextAndRollOutcome()
    {
        ContractFakeMediaResolver resolver;
        resolver.autoResolve = true;
        player().setMediaResolver(&resolver);
        const auto detach = nt::makeScopeGuard([this] { player().setMediaResolver(nullptr); });

        m_backend->allowServiceHandoff = true;
        const std::vector<Track> tracks{
            makeTrack("A", "occ-a"),
            makeServiceTrack("next-svc", "occ-next"),
            makeTrack("C", "occ-c"),
            makeTrack("D", "occ-d"),
        };
        player().resetQueue(tracks, -1, -1, PlayerCore::QueueResetIntent::IntentionalReplace, {}, false);
        player().playAt(0); // prepares occ-next via MediaResolver::resolve(PrepareNext)

        NT_COMPARE(player().preparedOccurrenceId(), std::string("occ-next"));
        const int resolvesBefore = resolver.resolveCountByPurpose(ResolvePurpose::PrepareNext);
        NT_COMPARE(resolvesBefore, 1);
        NT_COMPARE(resolver.releasedLeases.size(), std::size_t{0});
        const std::string preparedLeaseBefore = player().preparedSource().lease.leaseId;
        NT_VERIFY(!preparedLeaseBefore.empty());

        // Append unrelated tail tracks and reorder rows below occ-next.
        player().appendTracks({makeTrack("E", "occ-e")});
        player().injectTracks({makeTrack("RadioTail", "occ-rad")});
        player().moveRows({3}, 2); // move D before C (both below occ-next at index 1)

        // Zero extra PrepareNext resolve() calls, zero lease releases, prepared successor unchanged!
        NT_COMPARE(resolver.resolveCountByPurpose(ResolvePurpose::PrepareNext), resolvesBefore);
        NT_COMPARE(resolver.releasedLeases.size(), std::size_t{0});
        NT_COMPARE(player().preparedOccurrenceId(), std::string("occ-next"));
        NT_COMPARE(player().preparedSource().lease.leaseId, preparedLeaseBefore);
    }

    // ---- I11: Duplicate of prepared pull candidate keeps positive roll and repicks via ForcePull ----
    void duplicateCandidateKeepsPositivePullAndRepicks()
    {
        auto *standaloneBackend = new ContractFakeBackend();
        standaloneBackend->autoEmitFirstAudio = true;
        PlayerCore standalone(standaloneBackend);
        standalone.setClock(m_clock.monotonicProvider());
        standalone.setPathResolver([](const Track &t) { return t.path; });

        std::vector<Track> queue{makeTrack("Q0", "q0"), makeTrack("Q1", "q1"), makeTrack("Q2", "q2")};
        standalone.resetQueue(queue, -1, -1, PlayerCore::QueueResetIntent::IntentionalReplace, {}, false);

        int pickCounter = 0;
        standalone.setRandomTrackProvider([&pickCounter](int, const std::unordered_set<std::string> &exclude) -> std::vector<Track> {
            while (pickCounter < 10) {
                const Track candidate = makeTrack("Lib" + std::to_string(++pickCounter));
                if (!exclude.contains(candidate.path)) {
                    return {candidate};
                }
            }
            return {};
        });
        standalone.setRepeatMode(RepeatMode::All);
        standalone.setShuffleMode(ShuffleMode::Library);
        standalone.setLibraryShufflePercent(20);

        // Find a seed where initial roll at 20% produces a positive pull (Lib1).
        std::uint32_t positiveSeed = 0;
        for (std::uint32_t seed = 1; seed < 500; ++seed) {
            pickCounter = 0;
            standalone.seedRandom(seed);
            standalone.playAt(0);
            if (pickCounter == 1) {
                positiveSeed = seed;
                break;
            }
        }
        NT_VERIFY(positiveSeed > 0);
        NT_COMPARE(pickCounter, 1); // Lib1 was prepared on positive pull roll.

        // Append a duplicate of Lib1: ForcePull must keep the positive roll outcome and pick Lib2
        // even though at 20% a fresh roll would almost certainly fail.
        // Verify across 20 seeds that every positive pull whose candidate is duplicated repicks
        // a library track 100% of the time (probability of 20/20 by chance at 20% is 0.2^20 < 1e-13).
        int positiveTrials = 0;
        int forcedRepicks = 0;
        for (std::uint32_t seed = 1; seed < 400 && positiveTrials < 20; ++seed) {
            pickCounter = 0;
            standalone.resetQueue(queue, -1, -1, PlayerCore::QueueResetIntent::IntentionalReplace, {}, false);
            standalone.seedRandom(seed);
            standalone.playAt(0);
            if (pickCounter == 0) continue; // this seed rolled negative

            ++positiveTrials;
            // Duplicate the prepared library track (/music/Lib1.flac) into the queue.
            standalone.appendTracks({makeTrack("Lib1")});
            const std::size_t sizeBeforeAdvance = standalone.queue().size();
            standaloneBackend->triggerFinished();
            if (standalone.queue().size() > sizeBeforeAdvance
                && standalone.currentTrack().path == "/music/Lib2.flac") {
                ++forcedRepicks;
            }
        }
        NT_COMPARE(positiveTrials, 20);
        NT_COMPARE(forcedRepicks, 20);
    }

    // ---- I11: 2,000-trial seeded stochastic check under continuous tail appends ----
    void stochasticPullRateUnbiasedUnderTailAppends()
    {
        auto *standaloneBackend = new ContractFakeBackend();
        standaloneBackend->autoEmitFirstAudio = true;
        PlayerCore standalone(standaloneBackend);
        standalone.setClock(m_clock.monotonicProvider());
        standalone.setPathResolver([](const Track &t) { return t.path; });

        std::vector<Track> queue;
        for (int i = 0; i < 8; ++i) {
            queue.push_back(makeTrack("Base" + std::to_string(i)));
        }
        standalone.resetQueue(queue, -1, -1, PlayerCore::QueueResetIntent::IntentionalReplace, {}, false);

        int libCounter = 0;
        standalone.setRandomTrackProvider([&libCounter](int, const std::unordered_set<std::string> &exclude) -> std::vector<Track> {
            while (true) {
                const Track t = makeTrack("Pool" + std::to_string(++libCounter));
                if (!exclude.contains(t.path)) return {t};
            }
        });
        standalone.seedRandom(20261207);
        standalone.setRepeatMode(RepeatMode::All);
        standalone.setShuffleMode(ShuffleMode::Library);
        standalone.setLibraryShufflePercent(20);
        standalone.playAt(0);

        constexpr int kTrials = 2000;
        int pulls = 0;
        int tailSeq = 0;
        for (int step = 0; step < kTrials; ++step) {
            // Perform an unrelated tail append BEFORE every track boundary.
            // Under whole-queue queueRevision re-rolling, 2 rolls per step at 20%
            // would inflate pull rate to 1 - 0.8^2 = 36.0% (>15 sigma outside 20% +/- 2.5%).
            standalone.injectTracks({makeTrack("Tail" + std::to_string(++tailSeq))});
            const std::size_t sizeBeforeAdvance = standalone.queue().size();
            // Advance naturally (either gapless prepared track or finished for injected pull).
            if (!standalone.preparedOccurrenceId().empty()) {
                standaloneBackend->triggerPreparedTrackStarted();
            } else {
                standaloneBackend->triggerFinished();
            }
            if (standalone.queue().size() > sizeBeforeAdvance) {
                ++pulls;
            }
        }
        const double rate = static_cast<double>(pulls) / static_cast<double>(kTrials);
        NT_VERIFY2(rate >= 0.175 && rate <= 0.225,
                   "Observed pull rate " + std::to_string(rate) + " outside 20% +/- 2.5%");
    }

    // ---- I11: Derived replacement retaining active + successor preserves prepared lease & handoff ----
    void derivedReplacementRetainingActivePreservesHandoffAndLease()
    {
        ContractFakeMediaResolver resolver;
        resolver.autoResolve = true;
        player().setMediaResolver(&resolver);
        const auto detach = nt::makeScopeGuard([this] { player().setMediaResolver(nullptr); });

        const std::vector<Track> initial{
            makeTrack("A", "occ-a"),
            makeServiceTrack("svc-next", "occ-next"),
            makeTrack("Tail1", "occ-t1"),
            makeTrack("Tail2", "occ-t2"),
        };
        player().resetQueue(initial, -1, -1, PlayerCore::QueueResetIntent::IntentionalReplace, {}, false);
        player().playAt(0);
        NT_COMPARE(player().preparedOccurrenceId(), std::string("occ-next"));
        const int resolvesBefore = resolver.resolveCountByPurpose(ResolvePurpose::PrepareNext);
        const std::string leaseBefore = player().preparedSource().lease.leaseId;
        NT_VERIFY(!leaseBefore.empty());
        m_backend->resetCallCounters();

        // Derived revert drops Tail2 and appends Tail3 while keeping occ-a and occ-next untouched.
        const std::vector<Track> reverted{
            makeTrack("A", "occ-a"),
            makeServiceTrack("svc-next", "occ-next"),
            makeTrack("Tail1", "occ-t1"),
            makeTrack("Tail3", "occ-t3"),
        };
        player().resetQueue(reverted, -1, -1, PlayerCore::QueueResetIntent::DerivedEdit,
                            "desktop-1", true);

        NT_COMPARE(player().currentOccurrenceId(), std::string("occ-a"));
        NT_COMPARE(player().preparedOccurrenceId(), std::string("occ-next"));
        NT_COMPARE(player().preparedSource().lease.leaseId, leaseBefore);
        NT_COMPARE(resolver.resolveCountByPurpose(ResolvePurpose::PrepareNext), resolvesBefore);
        NT_COMPARE(resolver.releasedLeases.size(), std::size_t{0});
        NT_COMPARE(m_backend->stopCalls, 0);
        NT_COMPARE(m_backend->playCalls, 0);
        NT_COMPARE(m_backend->seekCalls, 0);
    }

    // ---- I12: Per-client-instance undo survives reconnect & isolates agents ----
    void perClientInstanceUndoSurvivesReconnectAndIsolatesAgents()
    {
        player().resetQueue({makeTrack("A", "o1"), makeTrack("B", "o2"), makeTrack("C", "o3")},
                            -1, -1, PlayerCore::QueueResetIntent::IntentionalReplace, {}, false);
        NT_VERIFY(drain(*m_client));

        // Client A (desktop-1) appends X.
        {
            CoreClient clientA(*m_host, "desktop-1");
            NT_VERIFY(drain(clientA));
            NT_COMPARE(submitAndAwait(clientA, CoreCommand{.kind = CoreCommand::Kind::AppendTracks,
                                                           .tracks = {makeTrack("X", "o-x")}}).status,
                       Async::Status::Ok);
        } // Client A disconnects (destroyed)!

        // Client B (desktop-2) joins freshly -> empty undo stack!
        CoreClient clientB(*m_host, "desktop-2");
        CoreClient agentC(*m_host, "agent:cli-1");
        NT_VERIFY(drain(clientB));
        NT_VERIFY(drain(agentC));
        NT_COMPARE(player().undoDepthForActor("desktop-2"), 0);
        NT_COMPARE(player().undoDepthForActor("agent:cli-1"), 0);
        NT_COMPARE(player().undoDepthForActor("desktop-1"), 1);

        // Agent C appends Z.
        NT_COMPARE(submitAndAwait(agentC, CoreCommand{.kind = CoreCommand::Kind::AppendTracks,
                                                      .tracks = {makeTrack("Z", "o-z")}}).status,
                   Async::Status::Ok);
        NT_COMPARE(player().undoDepthForActor("agent:cli-1"), 1);
        NT_COMPARE(player().undoDepthForActor("desktop-1"), 1);

        // Client B cannot undo desktop-1's or agent:cli-1's edits.
        NT_COMPARE(submitAndAwait(clientB, CoreCommand{.kind = CoreCommand::Kind::UndoQueueEdit}).status,
                   Async::Status::Ok);
        NT_COMPARE(titlesOf(player().queue()), (std::vector<std::string>{"A", "B", "C", "X", "Z"}));

        // Client A reconnects with same client_instance_id ("desktop-1") -> retains its stack and undoes ONLY X!
        CoreClient clientAReconnected(*m_host, "desktop-1");
        NT_VERIFY(drain(clientAReconnected));
        NT_COMPARE(submitAndAwait(clientAReconnected, CoreCommand{.kind = CoreCommand::Kind::UndoQueueEdit}).status,
                   Async::Status::Ok);
        NT_COMPARE(titlesOf(player().queue()), (std::vector<std::string>{"A", "B", "C", "Z"}));
        // Agent C's edit & stack remain completely intact!
        NT_COMPARE(player().undoDepthForActor("agent:cli-1"), 1);
        // Redo stays scoped to desktop-1.
        NT_COMPARE(submitAndAwait(clientAReconnected, CoreCommand{.kind = CoreCommand::Kind::RedoQueueEdit}).status,
                   Async::Status::Ok);
        NT_COMPARE(titlesOf(player().queue()), (std::vector<std::string>{"A", "B", "C", "X", "Z"}));

        // Shared readable operation history lists all actors with attribution.
        const auto history = player().queueOperationHistory();
        bool sawDesktop1 = false;
        bool sawAgentC = false;
        for (const auto &entry : history) {
            if (entry.actorId == "desktop-1") sawDesktop1 = true;
            if (entry.actorId == "agent:cli-1") sawAgentC = true;
        }
        NT_VERIFY(sawDesktop1);
        NT_VERIFY(sawAgentC);
    }

    // ---- I12: Undo conflict refuses, preserves stack top, leaves other edits & injections intact ----
    void undoConflictRefusesAndPreservesStack()
    {
        player().resetQueue({
            makeTrack("A", "o-a"),
            makeTrack("X", "o-x"),
            makeTrack("B", "o-b"),
            makeTrack("C", "o-c"),
        }, -1, -1, PlayerCore::QueueResetIntent::IntentionalReplace, {}, false);
        NT_VERIFY(drain(*m_client));

        CoreClient actorA(*m_host, "desktop-1");
        CoreClient actorB(*m_host, "desktop-2");
        NT_VERIFY(drain(actorA) && drain(actorB));

        // Actor A moves X after B -> [A, B, X, C].
        CoreCommand moveA{.kind = CoreCommand::Kind::MoveRows};
        moveA.rows = {RowRef{0, -1, {}, "o-x", {}}};
        moveA.moveTargetKind = CoreCommand::MoveTargetKind::AfterOccurrence;
        moveA.afterOccurrenceId = "o-b";
        NT_COMPARE(submitAndAwait(actorA, std::move(moveA)).status, Async::Status::Ok);
        NT_COMPARE(titlesOf(player().queue()), (std::vector<std::string>{"A", "B", "X", "C"}));

        // Actor B moves X after C -> [A, B, C, X].
        CoreCommand moveB{.kind = CoreCommand::Kind::MoveRows};
        moveB.rows = {RowRef{0, -1, {}, "o-x", {}}};
        moveB.moveTargetKind = CoreCommand::MoveTargetKind::AfterOccurrence;
        moveB.afterOccurrenceId = "o-c";
        NT_COMPARE(submitAndAwait(actorB, std::move(moveB)).status, Async::Status::Ok);
        NT_COMPARE(titlesOf(player().queue()), (std::vector<std::string>{"A", "B", "C", "X"}));

        // Radio injects Y -> [A, B, C, X, Y].
        player().injectTracks({makeTrack("Y", "o-y")});
        NT_COMPARE(titlesOf(player().queue()), (std::vector<std::string>{"A", "B", "C", "X", "Y"}));

        const int depthABefore = player().undoDepthForActor("desktop-1");
        const int depthBBefore = player().undoDepthForActor("desktop-2");

        // Actor A undoes -> MUST refuse with undo-conflict, keep A's stack top intact,
        // and leave Y and Actor B's edit + stack untouched!
        const CommandReply conflictReply = submitAndAwait(actorA, CoreCommand{.kind = CoreCommand::Kind::UndoQueueEdit});
        NT_COMPARE(conflictReply.status, Async::Status::Failed);
        NT_COMPARE(conflictReply.error.code, std::string("undo-conflict"));
        NT_COMPARE(player().undoDepthForActor("desktop-1"), depthABefore);
        NT_COMPARE(player().undoDepthForActor("desktop-2"), depthBBefore);
        NT_COMPARE(titlesOf(player().queue()), (std::vector<std::string>{"A", "B", "C", "X", "Y"}));
    }

    // ---- I12: Queue replacement undoable without disrupting audio or other actors ----
    void queueReplacementUndoableByActorWithoutDisruptingAudioOrOthers()
    {
        player().resetQueue({makeTrack("A", "o-a"), makeTrack("B", "o-b"), makeTrack("C", "o-c")},
                            -1, -1, PlayerCore::QueueResetIntent::IntentionalReplace, {}, false);
        NT_VERIFY(drain(*m_client));

        CoreClient actorA(*m_host, "desktop-1");
        CoreClient actorB(*m_host, "desktop-2");
        CoreClient agentC(*m_host, "agent:cli-1");
        NT_VERIFY(drain(actorA) && drain(actorB) && drain(agentC));

        // Actor B and Agent C each build an undo stack entry first.
        NT_COMPARE(submitAndAwait(actorB, CoreCommand{.kind = CoreCommand::Kind::AppendTracks,
                                                      .tracks = {makeTrack("FromB", "o-from-b")}}).status,
                   Async::Status::Ok);
        NT_COMPARE(submitAndAwait(agentC, CoreCommand{.kind = CoreCommand::Kind::AppendTracks,
                                                      .tracks = {makeTrack("FromAgent", "o-from-c")}}).status,
                   Async::Status::Ok);
        NT_COMPARE(player().undoDepthForActor("desktop-2"), 1);
        NT_COMPARE(player().undoDepthForActor("agent:cli-1"), 1);

        // Actor A replaces queue and plays AlbumTrack1 (ReplaceAndPlay).
        CoreCommand playAlbum{.kind = CoreCommand::Kind::ReplaceAndPlay,
                              .tracks = {makeTrack("Album1", "o-alb-1"), makeTrack("Album2", "o-alb-2")},
                              .index = 0};
        NT_COMPARE(submitAndAwait(actorA, std::move(playAlbum)).status, Async::Status::Ok);
        NT_COMPARE(player().currentOccurrenceId(), std::string("o-alb-1"));
        NT_COMPARE(m_backend->state(), PlaybackBackend::State::Playing);
        // Other actors' undo stacks were NOT wiped by Actor A's replacement!
        NT_COMPARE(player().undoDepthForActor("desktop-2"), 1);
        NT_COMPARE(player().undoDepthForActor("agent:cli-1"), 1);

        // Record session events and reset backend call counters right before Actor A's undo.
        std::vector<PlaybackSessionEvent> sessionEvents;
        auto evConn = player().playbackSessionEvent.connectScoped(
            [&sessionEvents](const PlaybackSessionEvent &ev) { sessionEvents.push_back(ev); });
        m_backend->resetCallCounters();

        // Actor A undoes queue replacement -> restores prior queue intent around active playback
        // with ZERO stop(), ZERO seek(), ZERO play(), ZERO new listen events, and B/C stacks intact!
        const CommandReply undoReply = submitAndAwait(actorA, CoreCommand{.kind = CoreCommand::Kind::UndoQueueEdit});
        evConn.disconnect();
        NT_COMPARE(undoReply.status, Async::Status::Ok);
        NT_COMPARE(m_backend->stopCalls, 0);
        NT_COMPARE(m_backend->seekCalls, 0);
        NT_COMPARE(m_backend->playCalls, 0);
        NT_COMPARE(sessionEvents.size(), std::size_t{0});
        NT_COMPARE(player().currentOccurrenceId(), std::string("o-alb-1"));
        NT_COMPARE(m_backend->state(), PlaybackBackend::State::Playing);
        // Prior tracks A, B, C, FromB, FromAgent restored around active Album1!
        const std::vector<std::string> restoredTitles = titlesOf(player().queue());
        NT_VERIFY(containsStr(restoredTitles, "Album1"));
        NT_VERIFY(containsStr(restoredTitles, "A"));
        NT_VERIFY(containsStr(restoredTitles, "B"));
        NT_VERIFY(containsStr(restoredTitles, "C"));
        NT_COMPARE(player().undoDepthForActor("desktop-2"), 1);
        NT_COMPARE(player().undoDepthForActor("agent:cli-1"), 1);

        // Strict policy refusing removal of active playing occurrence returns undo-conflict & preserves stack!
        NT_COMPARE(submitAndAwait(actorA, CoreCommand{.kind = CoreCommand::Kind::ReplaceAndPlay,
                                                      .tracks = {makeTrack("New1", "o-new-1"), makeTrack("New2", "o-new-2")},
                                                      .index = 0}).status,
                   Async::Status::Ok);
        const int depthBeforeStrict = player().undoDepthForActor("desktop-1");
        CoreCommand strictUndo{.kind = CoreCommand::Kind::UndoQueueEdit};
        strictUndo.undoPolicy = PlayerCore::UndoPolicy::RefuseIfWouldRemoveActive;
        const CommandReply strictReply = submitAndAwait(actorA, std::move(strictUndo));
        NT_COMPARE(strictReply.status, Async::Status::Failed);
        NT_COMPARE(strictReply.error.code, std::string("undo-conflict"));
        NT_COMPARE(player().undoDepthForActor("desktop-1"), depthBeforeStrict);
    }

    // ---- I12: Runtime-internal injections never enter or get dropped by user undo ----
    void runtimeInjectionsNeverEnterOrGetDroppedByUndo()
    {
        player().resetQueue({makeTrack("A", "o-a"), makeTrack("B", "o-b")},
                            -1, -1, PlayerCore::QueueResetIntent::IntentionalReplace, {}, false);
        NT_VERIFY(drain(*m_client));

        // Actor A appends UserTrack.
        NT_COMPARE(submitAndAwait(*m_client, CoreCommand{.kind = CoreCommand::Kind::AppendTracks,
                                                         .tracks = {makeTrack("UserTrack", "o-u")}}).status,
                   Async::Status::Ok);
        const int depthBeforeInject = player().undoDepthForActor("desktop-1");

        // Runtime injects Radio1 and Radio2 -> never pushes onto any actor's undo stack.
        player().injectTracks({makeTrack("Radio1", "o-r1"), makeTrack("Radio2", "o-r2")});
        NT_COMPARE(player().undoDepthForActor("desktop-1"), depthBeforeInject);
        NT_COMPARE(player().undoDepthForActor(PlayerCore::defaultActorId()), 0);

        // Actor A undoes its append -> removes ONLY UserTrack; Radio1 and Radio2 survive!
        NT_COMPARE(submitAndAwait(*m_client, CoreCommand{.kind = CoreCommand::Kind::UndoQueueEdit}).status,
                   Async::Status::Ok);
        NT_COMPARE(titlesOf(player().queue()), (std::vector<std::string>{"A", "B", "Radio1", "Radio2"}));

        // Even across a Replace + radio injection + Replace undo, radio injections survive!
        NT_COMPARE(submitAndAwait(*m_client, CoreCommand{.kind = CoreCommand::Kind::ReplaceQueueAbsolute,
                                                         .tracks = {makeTrack("Rep1", "o-rep1")}}).status,
                   Async::Status::Ok);
        player().injectTracks({makeTrack("Radio3", "o-r3")});
        NT_COMPARE(submitAndAwait(*m_client, CoreCommand{.kind = CoreCommand::Kind::UndoQueueEdit}).status,
                   Async::Status::Ok);
        NT_VERIFY(containsStr(titlesOf(player().queue()), "Radio3"));
        NT_VERIFY(containsStr(titlesOf(player().queue()), "Radio1"));
    }

    // ---- I12: Single-actor replace -> remove -> undo -> undo unwinds touch stack and redoes cleanly ----
    void singleActorReplaceRemoveUndoUndoAndRedo()
    {
        CoreClient clientB(*m_host, "client-b");
        NT_VERIFY(drain(clientB));

        // Step 1: Derived replacement from empty queue installs [T3, T4, T0].
        CoreCommand rep{.kind = CoreCommand::Kind::ReplaceQueueDerived,
                        .tracks = {makeTrack("T3", "o-t3"), makeTrack("T4", "o-t4"), makeTrack("T0", "o-t0")}};
        rep.expectedQueueRevision = player().queueRevision();
        rep.recordUndo = true;
        NT_COMPARE(submitAndAwait(clientB, std::move(rep)).status, Async::Status::Ok);
        NT_COMPARE(occurrenceIdsOf(player().queue()), (std::vector<std::string>{"o-t3", "o-t4", "o-t0"}));
        NT_COMPARE(player().undoDepthForActor("client-b"), 1);

        // Step 2: Same actor removes [o-t0, o-t3], leaving [o-t4].
        CoreCommand rem{.kind = CoreCommand::Kind::RemoveRows};
        rem.rows = {RowRef{0, -1, {}, "o-t0", {}},
                    RowRef{0, -1, {}, "o-t3", {}}};
        NT_COMPARE(submitAndAwait(clientB, std::move(rem)).status, Async::Status::Ok);
        NT_COMPARE(occurrenceIdsOf(player().queue()), (std::vector<std::string>{"o-t4"}));
        NT_COMPARE(player().undoDepthForActor("client-b"), 2);

        // Step 3: First undo restores [o-t3, o-t4, o-t0] and unwinds the remove's touch.
        NT_COMPARE(submitAndAwait(clientB, CoreCommand{.kind = CoreCommand::Kind::UndoQueueEdit}).status,
                   Async::Status::Ok);
        NT_COMPARE(occurrenceIdsOf(player().queue()), (std::vector<std::string>{"o-t3", "o-t4", "o-t0"}));
        NT_COMPARE(player().undoDepthForActor("client-b"), 1);
        NT_COMPARE(player().redoDepthForActor("client-b"), 1);

        // Step 4: Second undo must succeed rather than failing with a stale touch conflict.
        NT_COMPARE(submitAndAwait(clientB, CoreCommand{.kind = CoreCommand::Kind::UndoQueueEdit}).status,
                   Async::Status::Ok);
        NT_VERIFY(player().queue().empty());
        NT_COMPARE(player().undoDepthForActor("client-b"), 0);
        NT_COMPARE(player().redoDepthForActor("client-b"), 2);

        // An intervening edit from another actor blocks redo until that edit itself is undone.
        CoreClient clientA(*m_host, "client-a");
        NT_VERIFY(drain(clientA));
        NT_COMPARE(submitAndAwait(clientA, CoreCommand{.kind = CoreCommand::Kind::AppendTracks,
                                                       .tracks = {makeTrack("Other", "o-other")}}).status,
                   Async::Status::Ok);
        const CommandReply blockedRedo = submitAndAwait(clientB, CoreCommand{.kind = CoreCommand::Kind::RedoQueueEdit});
        NT_COMPARE(blockedRedo.status, Async::Status::Failed);
        NT_COMPARE(blockedRedo.error.code, std::string("undo-conflict"));
        NT_COMPARE(player().redoDepthForActor("client-b"), 2);

        // Undoing client-a's intervening append unblocks client-b's full two-step redo.
        NT_COMPARE(submitAndAwait(clientA, CoreCommand{.kind = CoreCommand::Kind::UndoQueueEdit}).status,
                   Async::Status::Ok);
        NT_COMPARE(submitAndAwait(clientB, CoreCommand{.kind = CoreCommand::Kind::RedoQueueEdit}).status,
                   Async::Status::Ok);
        NT_COMPARE(occurrenceIdsOf(player().queue()), (std::vector<std::string>{"o-t3", "o-t4", "o-t0"}));
        NT_COMPARE(player().undoDepthForActor("client-b"), 1);
        NT_COMPARE(player().redoDepthForActor("client-b"), 1);

        NT_COMPARE(submitAndAwait(clientB, CoreCommand{.kind = CoreCommand::Kind::RedoQueueEdit}).status,
                   Async::Status::Ok);
        NT_COMPARE(occurrenceIdsOf(player().queue()), (std::vector<std::string>{"o-t4"}));
        NT_COMPARE(player().undoDepthForActor("client-b"), 2);
        NT_COMPARE(player().redoDepthForActor("client-b"), 0);
    }

    // ---- I12: Cross-actor move undo restores causal eligibility for earlier actor's undo and redo ----
    void crossActorMoveUndoUnblocksEarlierActorUndoAndRedo()
    {
        CoreClient clientA(*m_host, "client-a");
        CoreClient clientB(*m_host, "client-b");
        CoreClient agentC(*m_host, "agent-c");
        NT_VERIFY(drain(clientA) && drain(clientB) && drain(agentC));

        // Step 1: client-a appends T4.
        NT_COMPARE(submitAndAwait(clientA, CoreCommand{.kind = CoreCommand::Kind::AppendTracks,
                                                       .tracks = {makeTrack("T4", "o-t4")}}).status,
                   Async::Status::Ok);
        // Step 2: client-b appends T3.
        NT_COMPARE(submitAndAwait(clientB, CoreCommand{.kind = CoreCommand::Kind::AppendTracks,
                                                       .tracks = {makeTrack("T3", "o-t3")}}).status,
                   Async::Status::Ok);
        // Step 3: agent-c moves o-t4 after o-t3 -> [o-t3, o-t4].
        CoreCommand moveCmd{.kind = CoreCommand::Kind::MoveRows};
        moveCmd.rows = {RowRef{0, -1, {}, "o-t4", {}}};
        moveCmd.moveTargetKind = CoreCommand::MoveTargetKind::AfterOccurrence;
        moveCmd.afterOccurrenceId = "o-t3";
        NT_COMPARE(submitAndAwait(agentC, std::move(moveCmd)).status, Async::Status::Ok);
        NT_COMPARE(occurrenceIdsOf(player().queue()), (std::vector<std::string>{"o-t3", "o-t4"}));

        // While agent-c's move is still active, client-a's undo must refuse with undo-conflict.
        const CommandReply activeConflict = submitAndAwait(clientA, CoreCommand{.kind = CoreCommand::Kind::UndoQueueEdit});
        NT_COMPARE(activeConflict.status, Async::Status::Failed);
        NT_COMPARE(activeConflict.error.code, std::string("undo-conflict"));
        NT_COMPARE(player().undoDepthForActor("client-a"), 1);

        // Step 4: Empty redo on agent-c is a harmless no-op.
        NT_COMPARE(submitAndAwait(agentC, CoreCommand{.kind = CoreCommand::Kind::RedoQueueEdit}).status,
                   Async::Status::Ok);
        NT_COMPARE(occurrenceIdsOf(player().queue()), (std::vector<std::string>{"o-t3", "o-t4"}));

        // Step 5: agent-c undoes its move -> [o-t4, o-t3], unwinding o-t4's move touch.
        NT_COMPARE(submitAndAwait(agentC, CoreCommand{.kind = CoreCommand::Kind::UndoQueueEdit}).status,
                   Async::Status::Ok);
        NT_COMPARE(occurrenceIdsOf(player().queue()), (std::vector<std::string>{"o-t4", "o-t3"}));
        NT_COMPARE(player().undoDepthForActor("agent-c"), 0);
        NT_COMPARE(player().redoDepthForActor("agent-c"), 1);

        // Step 6: client-a undoes its original append -> must now succeed and leave [o-t3].
        CoreCommand undoA{.kind = CoreCommand::Kind::UndoQueueEdit};
        undoA.undoPolicy = PlayerCore::UndoPolicy::RefuseIfWouldRemoveActive;
        NT_COMPARE(submitAndAwait(clientA, std::move(undoA)).status, Async::Status::Ok);
        NT_COMPARE(occurrenceIdsOf(player().queue()), (std::vector<std::string>{"o-t3"}));
        NT_COMPARE(player().undoDepthForActor("client-a"), 0);
        NT_COMPARE(player().redoDepthForActor("client-a"), 1);

        // agent-c cannot redo its move while o-t4 is removed.
        const CommandReply blockedMoveRedo = submitAndAwait(agentC, CoreCommand{.kind = CoreCommand::Kind::RedoQueueEdit});
        NT_COMPARE(blockedMoveRedo.status, Async::Status::Failed);
        NT_COMPARE(blockedMoveRedo.error.code, std::string("undo-conflict"));
        NT_COMPARE(player().redoDepthForActor("agent-c"), 1);

        // client-a redoes its append, restoring [o-t4, o-t3]; agent-c can then redo its move cleanly.
        NT_COMPARE(submitAndAwait(clientA, CoreCommand{.kind = CoreCommand::Kind::RedoQueueEdit}).status,
                   Async::Status::Ok);
        NT_COMPARE(occurrenceIdsOf(player().queue()), (std::vector<std::string>{"o-t4", "o-t3"}));
        NT_COMPARE(submitAndAwait(agentC, CoreCommand{.kind = CoreCommand::Kind::RedoQueueEdit}).status,
                   Async::Status::Ok);
        NT_COMPARE(occurrenceIdsOf(player().queue()), (std::vector<std::string>{"o-t3", "o-t4"}));

        // Undoing clearAll also unwinds its touch on restored rows so earlier actors can undo.
        NT_COMPARE(submitAndAwait(clientB, CoreCommand{.kind = CoreCommand::Kind::ClearAll}).status,
                   Async::Status::Ok);
        NT_VERIFY(player().queue().empty());
        NT_COMPARE(submitAndAwait(clientB, CoreCommand{.kind = CoreCommand::Kind::UndoQueueEdit}).status,
                   Async::Status::Ok);
        NT_COMPARE(occurrenceIdsOf(player().queue()), (std::vector<std::string>{"o-t3", "o-t4"}));
        NT_COMPARE(submitAndAwait(agentC, CoreCommand{.kind = CoreCommand::Kind::UndoQueueEdit}).status,
                   Async::Status::Ok);
        NT_COMPARE(occurrenceIdsOf(player().queue()), (std::vector<std::string>{"o-t4", "o-t3"}));
    }

    // ---- I2 / I12: IntentionalReplace never misattributes prior playback to a never-played row ----
    void intentionalReplaceUndoDoesNotSpliceNeverPlayedRow()
    {
        CoreClient clientA(*m_host, "client-a");
        CoreClient clientB(*m_host, "client-b");
        CoreClient agentC(*m_host, "agent-c");
        NT_VERIFY(drain(clientA) && drain(clientB) && drain(agentC));

        // Mirror pending-play backend state (source loaded before first audio rendered).
        m_backend->autoEmitFirstAudio = false;

        // Step 1: client-a inserts T5 at index 0.
        CoreCommand ins{.kind = CoreCommand::Kind::InsertTracksAt,
                        .tracks = {makeTrack("T5", "o-t5")},
                        .index = 0};
        NT_COMPARE(submitAndAwait(clientA, std::move(ins)).status, Async::Status::Ok);

        // Step 2: agent-c appends T1.
        NT_COMPARE(submitAndAwait(agentC, CoreCommand{.kind = CoreCommand::Kind::AppendTracks,
                                                      .tracks = {makeTrack("T1", "o-t1")}}).status,
                   Async::Status::Ok);

        // Step 3: agent-c jumps to o-t5 -> active (Pending) playback belongs to o-t5.
        CoreCommand jump{.kind = CoreCommand::Kind::PlayAt};
        jump.row = RowRef{0, -1, {}, "o-t5", {}};
        NT_COMPARE(submitAndAwait(agentC, std::move(jump)).status, Async::Status::Ok);
        NT_COMPARE(player().currentOccurrenceId(), std::string("o-t5"));
        NT_COMPARE(player().playInstanceOccurrenceId(), std::string("o-t5"));
        NT_COMPARE(player().playInstanceState(), PlayInstanceState::Pending);
        NT_VERIFY(m_backend->hasSource());

        // Step 4: client-b performs IntentionalReplace at index 0 with fresh tracks (no playAt).
        CoreCommand absRep{.kind = CoreCommand::Kind::ReplaceQueueAbsolute,
                           .tracks = {makeTrack("T1", "o-new-1"), makeTrack("T2", "o-new-2")},
                           .index = 0};
        absRep.recordUndo = true;
        NT_COMPARE(submitAndAwait(clientB, std::move(absRep)).status, Async::Status::Ok);
        NT_COMPARE(occurrenceIdsOf(player().queue()), (std::vector<std::string>{"o-new-1", "o-new-2"}));
        NT_COMPARE(player().queueIndex(), 0);

        // Step 5: client-b undoes IntentionalReplace with PreserveActiveAround.
        // Never-played row 0 (o-new-1) must NOT be spliced into the restored queue.
        CoreCommand undoRep{.kind = CoreCommand::Kind::UndoQueueEdit};
        undoRep.undoPolicy = PlayerCore::UndoPolicy::PreserveActiveAround;
        NT_COMPARE(submitAndAwait(clientB, std::move(undoRep)).status, Async::Status::Ok);
        NT_COMPARE(occurrenceIdsOf(player().queue()), (std::vector<std::string>{"o-t5", "o-t1"}));
        NT_COMPARE(player().queueIndex(), 0);
        NT_COMPARE(player().currentOccurrenceId(), std::string("o-t5"));

        // Follow-up redo and earlier-actor undo must also observe detached playback (no stale resurrection).
        CoreCommand redoRep{.kind = CoreCommand::Kind::RedoQueueEdit};
        redoRep.undoPolicy = PlayerCore::UndoPolicy::PreserveActiveAround;
        NT_COMPARE(submitAndAwait(clientB, std::move(redoRep)).status, Async::Status::Ok);
        NT_COMPARE(occurrenceIdsOf(player().queue()), (std::vector<std::string>{"o-new-1", "o-new-2"}));
        NT_COMPARE(player().queueIndex(), 0);

        NT_COMPARE(submitAndAwait(clientB, CoreCommand{.kind = CoreCommand::Kind::UndoQueueEdit}).status,
                   Async::Status::Ok);
        NT_COMPARE(occurrenceIdsOf(player().queue()), (std::vector<std::string>{"o-t5", "o-t1"}));

        NT_COMPARE(submitAndAwait(clientA, CoreCommand{.kind = CoreCommand::Kind::UndoQueueEdit}).status,
                   Async::Status::Ok);
        NT_COMPARE(occurrenceIdsOf(player().queue()), (std::vector<std::string>{"o-t1"}));
        NT_COMPARE(player().queueIndex(), -1);
    }
};

NT_MAIN(P4CoreUndoTest)

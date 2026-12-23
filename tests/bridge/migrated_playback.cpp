#include "native_test/NativeRuntimeFixture.h"
#include "native_test/NativeSockets.h"
#include "native_test/NativeTest.h"
#include "native_test/NativeTestSupport.h"

#include "app/LegacyConversion.h"
#include "db/Database.h"
#include "domain/CoreStore.h"
#include "domain/DomainCoordinator.h"
#include "domain/HistoryStore.h"
#include "ipc/IpcSocket.h"
#include "musicdata/ReaderRules.h"
#include "musicdata/TransformRecords.h"
#include "musicdata/TypeId.h"
#include "native/EventLoop.h"
#include "native/Fs.h"
#include "native/Json.h"
#include "reco/SelectedRadioLibrary.h"
#include "runtime/LibraryReader.h"
#include "runtime/LibraryWriter.h"
#include "runtime/LocalCatalogue.h"
#include "runtime/QueueSession.h"
#include "search/SearchSource.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cassert>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <thread>
#include <utility>
#include <vector>

using namespace muzaiten::domain;
using namespace muzaiten::musicdata;
using muzaiten::native::Json;

namespace {

std::string envValue(const char *name)
{
    const char *v = std::getenv(name);
    return v != nullptr ? std::string(v) : std::string{};
}

std::int64_t currentEpochMs()
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
}

class CapturePlayback final : public PlaybackBackend {
public:
    std::vector<std::string> starts;
    void setProfile(const PlaybackProfile &) override {}
    void play(const std::string &url) override { starts.push_back(url); change(State::Playing); }
    void prepareNext(const std::string &) override {}
    void pause() override { change(State::Paused); }
    void resume() override { change(State::Playing); }
    void stop() override { change(State::Stopped); }
    void seek(std::int64_t) override {}
    void setVolume(double) override {}
    State state() const override { return current; }
    bool hasSource() const override { return current != State::Stopped; }
    std::int64_t position() const override { return 0; }
    std::int64_t duration() const override { return 180000; }

private:
    void change(State state) { current = state; stateChanged(state); }
    State current = State::Stopped;
};

Json request(const AppPaths::Profile &profile, std::string_view command, Json args = Json::object())
{
    nt::TestSocket socket;
    socket.connectToServer(IpcSocket::serverPath(AppPaths::stateDir(profile, false)));
    if (!socket.waitForConnected(1000)) return Json::object();
    const Json payload = Json::object({{"command", command}, {"args", std::move(args)}});
    socket.write(payload.dump() + "\n");
    if (!nt::waitFor([&] { return socket.canReadLine(); }, 5000)) return Json::object();
    auto parsed = muzaiten::native::parseJsonObject(socket.readLine());
    return parsed.has_value() ? std::move(*parsed) : Json::object();
}

} // namespace

class MigratedPlaybackTest final {
public:
    NT_SUITE(MigratedPlaybackTest)
        NT_CASE(exercise)
    NT_END_SUITE()

private:
    void exercise()
    {
        const std::string fixture = envValue("MUZAITEN_BRIDGE_PLAYBACK_FIXTURE");
        NT_VERIFY(!fixture.empty() && fixture == envValue("MUZAITEN_STATE_ROOT"));
        NT_COMPARE(envValue("MUZAITEN_STORE_GENERATION"), "selected");
        const std::string phase = envValue("MUZAITEN_BRIDGE_PLAYBACK_PHASE");
        NT_VERIFY(phase == "scan" || phase == "play" || phase == "blocked" || phase == "saved"
            || phase == "verify-unified" || phase == "verify-split"
            || phase == "reconcile-fences" || phase == "reconcile-reject-replacement");
        const bool expectUnified = envValue("MUZAITEN_BRIDGE_EXPECT_UNIFIED") != "0";
        const std::filesystem::path fixturePath(fixture);
        const std::string path = (fixturePath / "data/media/02.mp3").string();
        const std::string flacPath = (fixturePath / "data/media/01.flac").string();
        const std::string root = std::filesystem::absolute(path).parent_path().string();
        const auto stores = StoreGeneration::select();
        const auto selected = stores.selectedCore();
        NT_VERIFY(selected && stores.legacyBridge());

        const auto submitOffline = [&](muzaiten::domain::CoreCommand command) -> CoreResult<CoreCommandOutcome> {
            CoreResult<CoreCommandOutcome> outcome = std::unexpected(
                CoreError{CoreErrorCode::Unopened, "Offline writer unopened"});
            bool done = false;
            DomainCoordinator owner(*stores.selectedHistory(), DomainOpen::ExistingPair,
                [&owner, &done, &outcome, cmd = std::move(command)](CoreResult<void> opened) mutable {
                    const auto finish = [&owner, &done, &outcome](CoreResult<CoreCommandOutcome> result) {
                        outcome = std::move(result);
                        owner.close([&done] { done = true; });
                    };
                    if (!opened) return finish(std::unexpected(opened.error()));
                    const auto sent = owner.submit(owner.aliveToken(), std::move(cmd), finish);
                    if (!sent) finish(std::unexpected(sent.error()));
                });
            auto &loop = muzaiten::native::EventLoop::requireCurrent();
            while (!done) {
                loop.runOnce(50);
            }
            return outcome;
        };

        if (phase == "reconcile-fences") {
            const std::vector<std::string> roots{root};
            auto initialPlan = LegacySource::planLegacyIdentityReconciliation(*selected, roots, {});
            NT_VERIFY2(initialPlan.has_value(), initialPlan.error().detail);
            NT_COMPARE(initialPlan->links.size(), std::size_t{2});
            const auto flacIt = std::ranges::find(initialPlan->links, flacPath, &LegacyIdentityLinkProof::path);
            const auto mp3It = std::ranges::find(initialPlan->links, path, &LegacyIdentityLinkProof::path);
            NT_VERIFY(flacIt != initialPlan->links.end() && mp3It != initialPlan->links.end());
            const auto flacProof = *flacIt;
            const auto mp3Proof = *mp3It;
            const auto initialFrontier = initialPlan->frontier;

            std::string writerOrigin;
            {
                auto core = CoreStore::open(*selected);
                NT_VERIFY(core);
                const auto inst = core->installation();
                NT_VERIFY(inst);
                writerOrigin = inst->writerOrigin;
            }

            // 1. Stale expectedFrontier must reject reconciliation without admitting links.
            {
                auto dummyFile = object();
                setMember(dummyFile, "id", stringValue(TypeId::mint("file").format()));
                setMember(dummyFile, "locator", stringValue("file:///synthetic/frontier-bump.flac"));
                const auto bumped = submitOffline(muzaiten::domain::CoreCommand{
                    nt::randomUuid(),
                    AdmitCatalogue{Carrier::Mlb, writerOrigin, {}, {}, ValueProfile::Muzaiten,
                        {{RecordKind::File, encodeRecord(dummyFile)}}},
                    {}});
                NT_VERIFY2(bumped.has_value(), bumped.error().detail);
                const auto staleFrontier = submitOffline(muzaiten::domain::CoreCommand{
                    nt::randomUuid(),
                    ReconcileLegacyIdentities{initialPlan->enabledRoots, {flacProof}, initialPlan->at},
                    initialFrontier});
                NT_VERIFY(!staleFrontier && staleFrontier.error().code == CoreErrorCode::StaleRevision);
                auto core = CoreStore::open(*selected);
                NT_VERIFY(core);
                const auto aliases = core->canonical(AliasRelation::SameAs, flacProof.legacyRecording);
                NT_VERIFY(aliases && !std::ranges::binary_search(aliases->members, flacProof.scannerRecording));
            }

            // 2. Standing candidate head must block both writer admission and planning without creating Conflicted heads.
            {
                const auto [first, second] = std::minmax(flacProof.legacyRecording, flacProof.scannerRecording);
                auto cand = object();
                const auto candId = TypeId::mint("link").format();
                for (const auto &[field, value] : {std::pair<std::string_view, std::string_view>{"id", candId},
                         {"origin", writerOrigin},
                         {"from", first},
                         {"to", second},
                         {"relation", "same-as"},
                         {"rule", "org.muzaiten.test-candidate/1"},
                         {"state", "candidate"}}) {
                    setMember(cand, field, stringValue(value));
                }
                setMember(cand, "at", Value{std::uint64_t{1}});
                setMember(cand, "supersedes", Value{Value::Array{}});
                const auto admittedCand = submitOffline(muzaiten::domain::CoreCommand{
                    nt::randomUuid(),
                    AdmitCatalogue{Carrier::Mlb, writerOrigin, {}, {}, ValueProfile::Muzaiten,
                        {{RecordKind::Link, encodeRecord(cand)}}},
                    {}});
                NT_VERIFY2(admittedCand.has_value(), admittedCand.error().detail);

                const auto blockedWrite = submitOffline(muzaiten::domain::CoreCommand{
                    nt::randomUuid(),
                    ReconcileLegacyIdentities{initialPlan->enabledRoots, {flacProof}, initialPlan->at},
                    admittedCand->acceptedFrontier});
                NT_VERIFY(!blockedWrite && blockedWrite.error().code == CoreErrorCode::StaleRevision);

                auto core = CoreStore::open(*selected);
                NT_VERIFY(core);
                const auto heads = core->linkHeads({first, "same-as", EntityTarget{second}});
                NT_VERIFY(heads && heads->state == LinkState::Candidate && !heads->negative && heads->heads.ids.size() == 1);
                const auto aliases = core->canonical(AliasRelation::SameAs, first);
                NT_VERIFY(aliases && !std::ranges::binary_search(aliases->members, second));
            }

            // 3. Disabling the library root in library.sqlite after planning and before
            //    writer admission must reject reconciliation even with matching frontier and witness.
            {
                auto freshPlan = LegacySource::planLegacyIdentityReconciliation(*selected, roots, {});
                NT_VERIFY(freshPlan);
                NT_COMPARE(freshPlan->counts.checked, 2);
                NT_COMPARE(freshPlan->counts.skipped, 1);
                NT_COMPARE(freshPlan->links.size(), std::size_t{1});
                NT_COMPARE(freshPlan->links.front().path, mp3Proof.path);

                const auto libFile = stores.library(false);
                {
                    Database db("reconcile-fences-disable");
                    NT_VERIFY(db.open(libFile.path()));
                    auto scanRoots = db.scanRoots();
                    NT_VERIFY(!scanRoots.empty());
                    for (auto &sr : scanRoots) {
                        sr.libraryEnabled = false;
                        NT_VERIFY(db.saveScanRoot(sr));
                    }
                }

                const auto disabledRoot = submitOffline(muzaiten::domain::CoreCommand{
                    nt::randomUuid(),
                    ReconcileLegacyIdentities{freshPlan->enabledRoots, freshPlan->links, freshPlan->at},
                    freshPlan->frontier});
                NT_VERIFY(!disabledRoot && disabledRoot.error().code == CoreErrorCode::StaleRevision);

                {
                    auto core = CoreStore::open(*selected);
                    NT_VERIFY(core);
                    const auto aliases = core->canonical(AliasRelation::SameAs, mp3Proof.legacyRecording);
                    NT_VERIFY(aliases && !std::ranges::binary_search(aliases->members, mp3Proof.scannerRecording));
                }

                {
                    Database db("reconcile-fences-reenable");
                    NT_VERIFY(db.open(libFile.path()));
                    auto scanRoots = db.scanRoots();
                    for (auto &sr : scanRoots) {
                        sr.libraryEnabled = true;
                        NT_VERIFY(db.saveScanRoot(sr));
                    }
                }

                // 4. Disabling the library root while the writer is waiting to acquire the
                //    shared roots lock must reject with StaleRevision before commit.
                {
                    std::atomic_bool hookFired{false};
                    const auto clearHook = nt::makeScopeGuard([] { setLegacyIdentityCommitHookForTesting({}); });
                    setLegacyIdentityCommitHookForTesting([&](LegacyIdentityCommitStage stage) {
                        if (stage != LegacyIdentityCommitStage::BeforeRootsLock || hookFired.exchange(true)) return;
                        std::thread disabler([pathStr = libFile.path()] {
                            muzaiten::native::EventLoop threadLoop;
                            muzaiten::native::EventLoopScope threadLoopScope(&threadLoop);
                            Database db("reconcile-fences-before-lock-disable");
                            if (!db.open(pathStr)) return;
                            auto scanRoots = db.scanRoots();
                            for (auto &sr : scanRoots) {
                                sr.libraryEnabled = false;
                                db.saveScanRoot(sr);
                            }
                        });
                        disabler.join();
                    });
                    const auto midFlightDisable = submitOffline(muzaiten::domain::CoreCommand{
                        nt::randomUuid(),
                        ReconcileLegacyIdentities{freshPlan->enabledRoots, freshPlan->links, freshPlan->at},
                        freshPlan->frontier});
                    NT_VERIFY(hookFired.load());
                    NT_VERIFY(!midFlightDisable && midFlightDisable.error().code == CoreErrorCode::StaleRevision);
                    auto core = CoreStore::open(*selected);
                    NT_VERIFY(core);
                    const auto aliases = core->canonical(AliasRelation::SameAs, mp3Proof.legacyRecording);
                    NT_VERIFY(aliases && !std::ranges::binary_search(aliases->members, mp3Proof.scannerRecording));
                }
                {
                    Database db("reconcile-fences-reenable-after-lock");
                    NT_VERIFY(db.open(libFile.path()));
                    auto scanRoots = db.scanRoots();
                    for (auto &sr : scanRoots) {
                        sr.libraryEnabled = true;
                        NT_VERIFY(db.saveScanRoot(sr));
                    }
                }

                // 5. After pre-commit disk and live-root verification while a live AppCore
                //    reconciliation batch is still in flight before tx.commit(), the shared roots
                //    guard must block concurrent root writes AND beginLibraryRootsUpdate must
                //    cancel the queued DomainRequest and flush Core before committing the disable.
                {
                    std::mutex gateMutex;
                    std::condition_variable gateCv;
                    bool hookEntered = false;
                    bool releaseHook = false;
                    std::atomic_bool hookFired{false};
                    const auto clearHook = nt::makeScopeGuard([&] {
                        {
                            std::lock_guard<std::mutex> lock(gateMutex);
                            releaseHook = true;
                        }
                        gateCv.notify_all();
                        setLegacyIdentityCommitHookForTesting({});
                    });
                    setLegacyIdentityCommitHookForTesting([&](LegacyIdentityCommitStage stage) {
                        if (stage != LegacyIdentityCommitStage::AfterVerification || hookFired.exchange(true)) return;
                        std::unique_lock<std::mutex> lock(gateMutex);
                        hookEntered = true;
                        gateCv.notify_all();
                        gateCv.wait(lock, [&] { return releaseHook; });
                    });

                    CapturePlayback *liveBackend = nullptr;
                    nt::RuntimeFixture liveRuntime([&] { liveBackend = new CapturePlayback; return liveBackend; });
                    NT_VERIFY2(liveRuntime.start([](AppCore &core) { core.setScrobbleOffline(true); }),
                        liveRuntime.startupError());
                    liveRuntime.client().post([](AppCore &core) { core.scheduleLegacyIdentityReconciliation(); });
                    NT_VERIFY(liveRuntime.drain());
                    NT_TRY_VERIFY_WITH_TIMEOUT(([&] {
                        std::lock_guard<std::mutex> lock(gateMutex);
                        return hookEntered;
                    }()), 15000);

                    // A concurrent saveScanRoot must block on the shared LibraryRootsLock while
                    // Core sits between final verification and tx.commit().
                    std::atomic_bool disableStarted{false};
                    std::atomic_bool disableFinished{false};
                    std::vector<ScanRoot> disabledRoots;
                    std::thread rootWriter([pathStr = libFile.path(), &disableStarted, &disableFinished, &disabledRoots] {
                        muzaiten::native::EventLoop threadLoop;
                        muzaiten::native::EventLoopScope threadLoopScope(&threadLoop);
                        Database db("reconcile-fences-inflight-disable");
                        if (!db.open(pathStr)) return;
                        auto scanRoots = db.scanRoots();
                        for (auto &sr : scanRoots) sr.libraryEnabled = false;
                        disabledRoots = scanRoots;
                        disableStarted.store(true, std::memory_order_release);
                        for (const auto &sr : scanRoots) db.saveScanRoot(sr);
                        disableFinished.store(true, std::memory_order_release);
                    });
                    NT_TRY_VERIFY_WITH_TIMEOUT(disableStarted.load(std::memory_order_acquire), 5000);
                    NT_WAIT(50);
                    NT_VERIFY(!disableFinished.load(std::memory_order_acquire));

                    // Trigger the AppCore root-update fence: it cancels the in-flight DomainRequest
                    // and waits for Core flush before allowing the root update to proceed.
                    std::atomic_bool fenceReady{false};
                    muzaiten::native::AliveGuard fenceContext;
                    liveRuntime.client().beginLibraryRootsUpdate(fenceContext.token(), [&](bool ok) {
                        if (ok) fenceReady.store(true, std::memory_order_release);
                    });
                    NT_WAIT(50);
                    NT_VERIFY(!fenceReady.load(std::memory_order_acquire));
                    NT_VERIFY(!disableFinished.load(std::memory_order_acquire));

                    {
                        std::lock_guard<std::mutex> lock(gateMutex);
                        releaseHook = true;
                    }
                    gateCv.notify_all();

                    NT_TRY_VERIFY_WITH_TIMEOUT(disableFinished.load(std::memory_order_acquire), 10000);
                    NT_TRY_VERIFY_WITH_TIMEOUT(fenceReady.load(std::memory_order_acquire), 10000);
                    rootWriter.join();

                    liveRuntime.client().endLibraryRootsUpdate(disabledRoots);
                    NT_TRY_VERIFY_WITH_TIMEOUT(liveRuntime.core().legacyIdentityReconciliationIdle(), 15000);
                    NT_VERIFY(liveRuntime.shutdown());

                    auto core = CoreStore::open(*selected);
                    NT_VERIFY(core);
                    const auto aliases = core->canonical(AliasRelation::SameAs, mp3Proof.legacyRecording);
                    NT_VERIFY(aliases && !std::ranges::binary_search(aliases->members, mp3Proof.scannerRecording));
                }
                {
                    Database db("reconcile-fences-reenable-after-inflight");
                    NT_VERIFY(db.open(libFile.path()));
                    auto scanRoots = db.scanRoots();
                    for (auto &sr : scanRoots) {
                        sr.libraryEnabled = true;
                        NT_VERIFY(db.saveScanRoot(sr));
                    }
                }

                // 5b. Closing the UI window while an accepted LibraryWriter root-disable write
                //     is queued must keep the root-update fence held until the writer commits,
                //     apply the committed scope to QueueSession, and prevent reconciliation
                //     from restarting with the old enabled roots.
                {
                    std::vector<ScanRoot> existingRoots;
                    {
                        Database db("reconcile-fences-window-close-read");
                        NT_VERIFY(db.open(libFile.path()));
                        existingRoots = db.scanRoots();
                        NT_VERIFY(!existingRoots.empty());
                    }
                    std::vector<ScanRoot> disabledRoots = existingRoots;
                    for (auto &sr : disabledRoots) sr.libraryEnabled = false;

                    std::mutex coreGateMutex;
                    std::condition_variable coreGateCv;
                    bool coreHookEntered = false;
                    bool releaseCoreHook = false;
                    std::atomic_bool coreHookFired{false};
                    const auto clearHook = nt::makeScopeGuard([&] {
                        {
                            std::lock_guard<std::mutex> lock(coreGateMutex);
                            releaseCoreHook = true;
                        }
                        coreGateCv.notify_all();
                        setLegacyIdentityCommitHookForTesting({});
                    });
                    setLegacyIdentityCommitHookForTesting([&](LegacyIdentityCommitStage stage) {
                        if (stage != LegacyIdentityCommitStage::BeforeRootsLock || coreHookFired.exchange(true)) return;
                        std::unique_lock<std::mutex> lock(coreGateMutex);
                        coreHookEntered = true;
                        coreGateCv.notify_all();
                        coreGateCv.wait(lock, [&] { return releaseCoreHook; });
                    });

                    CapturePlayback *windowCloseBackend = nullptr;
                    nt::RuntimeFixture windowCloseRuntime([&] {
                        windowCloseBackend = new CapturePlayback;
                        return windowCloseBackend;
                    });
                    NT_VERIFY2(windowCloseRuntime.start([](AppCore &core) { core.setScrobbleOffline(true); }),
                        windowCloseRuntime.startupError());
                    windowCloseRuntime.client().post([](AppCore &core) { core.scheduleLegacyIdentityReconciliation(); });
                    NT_VERIFY(windowCloseRuntime.drain());
                    NT_TRY_VERIFY_WITH_TIMEOUT(([&] {
                        std::lock_guard<std::mutex> lock(coreGateMutex);
                        return coreHookEntered;
                    }()), 15000);

                    const auto env = windowCloseRuntime.client().environment();
                    LibraryWriter writer({env.libraryPath, env.playlistPath, env.historyPath, env.featuresPath,
                        stores.selectedHistory(), {}});

                    std::mutex writerGateMutex;
                    std::condition_variable writerGateCv;
                    bool writerBlocked = false;
                    bool releaseWriter = false;
                    const auto stopWriter = nt::makeScopeGuard([&] {
                        {
                            std::lock_guard<std::mutex> lock(writerGateMutex);
                            releaseWriter = true;
                        }
                        writerGateCv.notify_all();
                        nt::SignalSpy writerStopped(writer.stopped);
                        writer.stop();
                        NT_TRY_COMPARE_WITH_TIMEOUT(writerStopped.size(), std::size_t{1}, 10000);
                    });

                    writer.write({}, 1, LibraryWriter::Store::Library,
                        [&](LibraryWriter::Stores &, std::string &) {
                            std::unique_lock<std::mutex> lock(writerGateMutex);
                            writerBlocked = true;
                            writerGateCv.notify_all();
                            writerGateCv.wait(lock, [&] { return releaseWriter; });
                            return true;
                        });
                    {
                        std::unique_lock<std::mutex> lock(writerGateMutex);
                        NT_VERIFY(writerGateCv.wait_for(lock, std::chrono::seconds(10), [&] { return writerBlocked; }));
                    }

                    auto simulatedWindow = std::make_unique<muzaiten::native::AliveGuard>();
                    std::atomic_bool uiCallbackRan{false};
                    windowCloseRuntime.client().updateLibraryRoots(writer,
                        existingRoots,
                        disabledRoots,
                        /*fenceCore=*/true, simulatedWindow->token(),
                        [&](Async::Result<bool>) { uiCallbackRan.store(true, std::memory_order_release); });
                    NT_TRY_VERIFY_WITH_TIMEOUT(windowCloseRuntime.core().libraryRootsUpdateActive(), 5000);

                    // Release the paused reconciliation so it cancels immediately and Core flush
                    // completes, queuing the accepted scan_roots disable behind the writer blocker.
                    {
                        std::lock_guard<std::mutex> lock(coreGateMutex);
                        releaseCoreHook = true;
                    }
                    coreGateCv.notify_all();
                    NT_TRY_VERIFY_WITH_TIMEOUT(windowCloseRuntime.core().legacyIdentityReconciliationIdle(), 10000);

                    // Close the simulated window while the accepted root write is still queued.
                    simulatedWindow.reset();
                    NT_WAIT(50);
                    NT_VERIFY(windowCloseRuntime.core().libraryRootsUpdateActive());
                    windowCloseRuntime.client().post([](AppCore &core) {
                        core.scheduleLegacyIdentityReconciliation();
                    });
                    NT_WAIT(50);
                    NT_VERIFY(windowCloseRuntime.core().libraryRootsUpdateActive());

                    // Unblock LibraryWriter so the queued root disable commits and settles the fence.
                    {
                        std::lock_guard<std::mutex> lock(writerGateMutex);
                        releaseWriter = true;
                    }
                    writerGateCv.notify_all();

                    NT_TRY_VERIFY_WITH_TIMEOUT(!windowCloseRuntime.core().libraryRootsUpdateActive(), 10000);
                    NT_TRY_VERIFY_WITH_TIMEOUT(windowCloseRuntime.core().legacyIdentityReconciliationIdle(), 10000);
                    NT_VERIFY(!uiCallbackRan.load(std::memory_order_acquire));

                    // Verify QueueSession received the committed disabled-root scope even after
                    // the window closed, and that no alias was admitted from the old roots.
                    std::string resolvedAfterClose = "pending";
                    std::atomic_bool checkedScope{false};
                    windowCloseRuntime.client().post([&](AppCore &core) {
                        const auto &q = core.player()->queue();
                        assert(!q.empty());
                        resolvedAfterClose = core.queueSession()->corePlaybackPath(q.front());
                        checkedScope.store(true, std::memory_order_release);
                    });
                    NT_TRY_VERIFY_WITH_TIMEOUT(checkedScope.load(std::memory_order_acquire), 5000);
                    NT_COMPARE(resolvedAfterClose, std::string{});

                    NT_VERIFY(windowCloseRuntime.shutdown());

                    {
                        Database db("reconcile-fences-window-close-verify");
                        NT_VERIFY(db.open(libFile.path()));
                        NT_VERIFY(db.enabledLibraryRoots().empty());
                    }
                    {
                        auto core = CoreStore::open(*selected);
                        NT_VERIFY(core);
                        const auto aliases = core->canonical(AliasRelation::SameAs, mp3Proof.legacyRecording);
                        NT_VERIFY(aliases && !std::ranges::binary_search(aliases->members, mp3Proof.scannerRecording));
                    }
                }
                {
                    Database db("reconcile-fences-reenable-after-window-close");
                    NT_VERIFY(db.open(libFile.path()));
                    auto scanRoots = db.scanRoots();
                    for (auto &sr : scanRoots) {
                        sr.libraryEnabled = true;
                        NT_VERIFY(db.saveScanRoot(sr));
                    }
                }

                // 6. Media metadata change arriving while the writer waits for the shared roots
                //    lock must be caught after acquiring the lock and rejected with StaleRevision.
                {
                    std::atomic_bool hookFired{false};
                    const auto clearHook = nt::makeScopeGuard([] { setLegacyIdentityCommitHookForTesting({}); });
                    setLegacyIdentityCommitHookForTesting([&](LegacyIdentityCommitStage stage) {
                        if (stage != LegacyIdentityCommitStage::BeforeRootsLock || hookFired.exchange(true)) return;
                        struct stat st{};
                        if (lstat(path.c_str(), &st) != 0) return;
                        (void)chmod(path.c_str(), 0400);
                        (void)chmod(path.c_str(), st.st_mode & 0777);
                    });
                    const auto staleWhileWaiting = submitOffline(muzaiten::domain::CoreCommand{
                        nt::randomUuid(),
                        ReconcileLegacyIdentities{freshPlan->enabledRoots, freshPlan->links, freshPlan->at},
                        freshPlan->frontier});
                    NT_VERIFY(hookFired.load());
                    NT_VERIFY(!staleWhileWaiting && staleWhileWaiting.error().code == CoreErrorCode::StaleRevision);

                    auto core = CoreStore::open(*selected);
                    NT_VERIFY(core);
                    const auto aliases = core->canonical(AliasRelation::SameAs, mp3Proof.legacyRecording);
                    NT_VERIFY(aliases && !std::ranges::binary_search(aliases->members, mp3Proof.scannerRecording));
                }

                // 7. Re-submitting with the already-changed disk witness must also fail at admission.
                const auto staleDisk = submitOffline(muzaiten::domain::CoreCommand{
                    nt::randomUuid(),
                    ReconcileLegacyIdentities{freshPlan->enabledRoots, freshPlan->links, freshPlan->at},
                    freshPlan->frontier});
                NT_VERIFY(!staleDisk && staleDisk.error().code == CoreErrorCode::StaleRevision);

                auto core = CoreStore::open(*selected);
                NT_VERIFY(core);
                const auto aliases = core->canonical(AliasRelation::SameAs, mp3Proof.legacyRecording);
                NT_VERIFY(aliases && !std::ranges::binary_search(aliases->members, mp3Proof.scannerRecording));
            }
            return;
        }

        if (phase == "reconcile-reject-replacement") {
            std::string legacyFile, legacyRecording, scannerFile, scannerRecording, captureEvidence;
            ScanReadWitness freshWitness{};
            std::int64_t freshDurationMs = 0;
            std::uint64_t frontier = 0;
            const std::vector<std::string> enabledRoots{root};
            {
                auto core = CoreStore::open(*selected);
                NT_VERIFY(core);
                const auto inst = core->installation();
                NT_VERIFY(inst);
                frontier = inst->frontier;
                const auto queue = core->currentQueue();
                NT_VERIFY(queue && *queue && !(**queue).occurrences.empty());
                const auto &body = (**queue).occurrences.front().body;
                legacyRecording = std::string(textMember(body, "recording"));
                legacyFile = std::string(textMember(body, "bound_to"));
                const auto token = core->fileRoot(enabledRoots.front());
                NT_VERIFY(token && *token);
                const auto placed = core->filePlacement((**token).root, "02.mp3");
                NT_VERIFY(placed && *placed && (**placed).present && !(**placed).pending);
                scannerFile = (**placed).handle.file;
                const auto capture = core->currentFileCapture(scannerFile);
                NT_VERIFY(capture && *capture && (**capture).witness && !(**capture).evidence.empty());
                scannerRecording = (**capture).recording;
                captureEvidence = (**capture).evidence;
                freshWitness = *(**capture).witness;
                NT_VERIFY(core->visitCapturedLocalFile(path, freshWitness, [&](const LocalDirectoryFile &local) {
                    freshDurationMs = local.durationMs;
                }).has_value());
            }

            // Submitting a freshly scanned replacement capture against the legacy file/recording
            // must be rejected because it disagrees with (or is absent from) the original adoption
            // witness table, even when disk and scanner capture both match the submitted proof.
            for (const std::int64_t submittedDuration : {freshDurationMs, std::int64_t{0}}) {
                LegacyIdentityLinkProof replacementProof{
                    legacyFile,
                    legacyRecording,
                    scannerFile,
                    scannerRecording,
                    captureEvidence,
                    path,
                    freshWitness,
                    submittedDuration,
                };
                const auto rejected = submitOffline(muzaiten::domain::CoreCommand{
                    nt::randomUuid(),
                    ReconcileLegacyIdentities{enabledRoots, {replacementProof}, currentEpochMs()},
                    frontier});
                NT_VERIFY2(!rejected, "Replacement capture was unexpectedly admitted");
                NT_COMPARE(rejected.error().code, CoreErrorCode::Rejected);
            }

            auto core = CoreStore::open(*selected);
            NT_VERIFY(core);
            const auto aliases = core->canonical(AliasRelation::SameAs, legacyRecording);
            NT_VERIFY(aliases && !std::ranges::binary_search(aliases->members, scannerRecording));
            const auto [first, second] = std::minmax(legacyRecording, scannerRecording);
            const auto heads = core->linkHeads({first, "same-as", EntityTarget{second}});
            NT_VERIFY(heads && heads->heads.ids.empty() && heads->state == LinkState::Inactive && !heads->negative);
            return;
        }

        const auto verifyIdentityLink = [&](const CoreStore &store, const std::string &left, const std::string &right,
            const std::string &expectedEvidence, std::string *linkIdOut = nullptr) {
            const auto [first, second] = std::minmax(left, right);
            const auto heads = store.linkHeads({first, "same-as", EntityTarget{second}});
            NT_VERIFY(heads && heads->state == LinkState::Accepted && !heads->negative && heads->heads.ids.size() == 1);
            const auto held = store.find(heads->heads.ids.front());
            NT_VERIFY(held && *held && (**held).kind == "link");
            const auto decoded = decodeRecord((**held).body);
            NT_COMPARE(std::string(textMember(decoded, "rule")), std::string(LegacySource::legacyAdoptionIdentityRule));
            NT_COMPARE(std::string(textMember(decoded, "state")), std::string("accepted"));
            const auto &cites = items(member(decoded, "cites"));
            NT_VERIFY(cites.size() == 1 && asText(cites.front()) == expectedEvidence);
            if (linkIdOut) *linkIdOut = heads->heads.ids.front();
        };

        CapturePlayback *backend = nullptr;
        nt::RuntimeFixture runtime([&] { backend = new CapturePlayback; return backend; });
        NT_VERIFY2(runtime.start([](AppCore &core) { core.setScrobbleOffline(true); }), runtime.startupError());
        runtime.client().post([](AppCore &core) { core.scheduleLegacyIdentityReconciliation(); });
        NT_VERIFY(runtime.drain());
        NT_TRY_VERIFY_WITH_TIMEOUT(runtime.core().legacyIdentityReconciliationIdle(), 15000);
        if (phase == "scan") {
            nt::SignalSpy finished(runtime.client().scanFinished);
            runtime.client().post([scanRoot = root](AppCore &core) { core.scanService()->startScan(scanRoot); });
            NT_TRY_VERIFY_WITH_TIMEOUT(!finished.empty() && runtime.core().scanService()->idle(), 15000);
            const auto &outcome = finished.arg<0>(finished.count() - 1);
            NT_VERIFY2(outcome.error.empty() && !outcome.canceled && !outcome.enumerationIncomplete, outcome.error);
            NT_TRY_VERIFY_WITH_TIMEOUT(runtime.core().legacyIdentityReconciliationIdle(), 15000);
        }

        auto core = CoreStore::open(*selected);
        NT_VERIFY(core);
        const auto queue = core->currentQueue();
        NT_VERIFY(queue && *queue && !(**queue).occurrences.empty());
        const auto &body = (**queue).occurrences.front().body;
        const std::string occurrence(textMember(body, "id"));
        const std::string recording(textMember(body, "recording"));
        const std::string bound(textMember(body, "bound_to"));
        NT_VERIFY(occurrence.starts_with("occurrence_") && !recording.empty() && !bound.empty());
        const auto token = core->fileRoot(root);
        NT_VERIFY(token && *token);
        const auto file = core->filePlacement((**token).root, "02.mp3");
        NT_VERIFY(file && *file && (**file).present && !(**file).pending);
        const auto capture = core->currentFileCapture((**file).handle.file);
        NT_VERIFY(capture && *capture && (**capture).witness && !(**capture).archive.empty());
        NT_VERIFY((**file).handle.file != bound && (**capture).recording != recording);
        const auto aliases = core->canonical(AliasRelation::SameAs, recording);
        NT_VERIFY(aliases);
        if (phase == "scan") {
            NT_VERIFY(runtime.shutdown());
            return;
        }
        if (phase == "blocked" || !expectUnified) {
            NT_VERIFY(!std::ranges::binary_search(aliases->members, (**capture).recording));
        } else {
            NT_VERIFY(std::ranges::binary_search(aliases->members, (**capture).recording));
            verifyIdentityLink(*core, recording, (**capture).recording, (**capture).evidence);
        }

        if (phase == "verify-unified" || phase == "verify-split") {
            const auto flacFile = core->filePlacement((**token).root, "01.flac");
            NT_VERIFY(flacFile && *flacFile && (**flacFile).present && !(**flacFile).pending);
            const auto flacCapture = core->currentFileCapture((**flacFile).handle.file);
            NT_VERIFY(flacCapture && *flacCapture && (**flacCapture).witness);
            std::string flacFileL, flacRecordingL;
            NT_VERIFY(core->visitBridgedLocalFileByPath(flacPath,
                [&](std::string_view bridgedFile, std::string_view bridgedRec, const Value &) {
                    flacFileL = std::string(bridgedFile);
                    flacRecordingL = std::string(bridgedRec);
                }).has_value());
            NT_VERIFY(!flacFileL.empty() && !flacRecordingL.empty() && flacRecordingL != (**flacCapture).recording);
            const auto flacAliases = core->canonical(AliasRelation::SameAs, flacRecordingL);
            NT_VERIFY(flacAliases);

            if (phase == "verify-split") {
                NT_VERIFY(!std::ranges::binary_search(flacAliases->members, (**flacCapture).recording));
                const Json reply = request(stores.profile(), "queue");
                const Json *rows = muzaiten::native::getArray(reply, "tracks");
                NT_VERIFY(rows != nullptr && !rows->empty());
                const Json &first = rows->front();
                NT_COMPARE(muzaiten::native::getString(first, "path"), path);
                NT_COMPARE(muzaiten::native::getInt(first, "rating", -1), 62);
                NT_VERIFY(runtime.shutdown());
                return;
            }

            NT_VERIFY(std::ranges::binary_search(flacAliases->members, (**flacCapture).recording));
            std::string flacSameAsId;
            verifyIdentityLink(*core, flacRecordingL, (**flacCapture).recording, (**flacCapture).evidence, &flacSameAsId);

            std::optional<RatingSelection> flacSel, mp3Sel;
            {
                // Library Explorer: zero duplicates and adopted Core rating/1 (70) immediately visible on 01.flac.
                const auto revision = core->localCatalogueRevision();
                NT_VERIFY(revision);
                auto browseCore = CoreStore::open(*selected);
                NT_VERIFY(browseCore);
                const auto configuredRoots = LocalCatalogue::configuredLocalRoots(*runtime.core().database(), {});
                const auto browse = LocalCatalogue::makeBrowseIndex(*browseCore, *revision, configuredRoots, true, [] { return false; });
                int flacExplorerCount = 0, mp3ExplorerCount = 0;
                Track flacExplorerTrack;
                for (const auto &[albKey, album] : browse.albums) {
                    (void)albKey;
                    for (const auto &source : album.sources) {
                        if (source.path == flacPath) {
                            ++flacExplorerCount;
                            NT_VERIFY(browseCore->visitLocalFile(flacPath,
                                {source.file, source.version}, [&](const LocalDirectoryFile &local) {
                                    flacExplorerTrack = LocalCatalogue::projectBrowseFile(local, source, album);
                                    LocalCatalogue::applyLocalRating(*browseCore, flacExplorerTrack,
                                        flacExplorerTrack.localCatalogue->recording, [] { return false; });
                                }, true).has_value());
                        } else if (source.path == path) {
                            ++mp3ExplorerCount;
                        }
                    }
                }
                NT_COMPARE(flacExplorerCount, 1);
                NT_COMPARE(mp3ExplorerCount, 1);
                NT_VERIFY(flacExplorerTrack.hasUserRating);
                NT_COMPARE(flacExplorerTrack.effectiveRating0To100, 70);

                // Search: zero duplicates.
                Search::SelectedSearchSource searchSource(*runtime.core().database(), *selected);
                const auto searchRecords = searchSource.read([] { return false; });
                int flacSearchCount = 0, mp3SearchCount = 0;
                for (const auto &rec : searchRecords) {
                    if (rec.path == flacPath) ++flacSearchCount;
                    if (rec.path == path) ++mp3SearchCount;
                }
                NT_COMPARE(flacSearchCount, 1);
                NT_COMPARE(mp3SearchCount, 1);

                // Radio: zero duplicates and unified adopted rating on 01.flac.
                const auto radioFiles = SelectedRadioLibrary::read(*core, *runtime.core().database());
                NT_VERIFY(radioFiles);
                NT_VERIFY(radioFiles->contains(flacPath));
                NT_VERIFY(radioFiles->contains(path));
                NT_COMPARE(radioFiles->count(flacPath), std::size_t{1});
                NT_COMPARE(radioFiles->count(path), std::size_t{1});
                NT_VERIFY(radioFiles->at(flacPath).track.hasUserRating);
                NT_COMPARE(radioFiles->at(flacPath).track.effectiveRating0To100, 70);

                const auto sel1 = core->ratingSelection(flacPath);
                NT_VERIFY(sel1 && *sel1);
                flacSel = *sel1;
                const auto sel2 = core->ratingSelection(path);
                NT_VERIFY(sel2 && *sel2);
                mp3Sel = *sel2;
            }

            const auto env = runtime.client().environment();
            // Release all CoreStore read snapshots before opening the offline DomainCoordinator writer.
            core = std::unexpected(CoreError{CoreErrorCode::Unopened, "Released for offline write"});
            NT_VERIFY(runtime.shutdown());

            // Submit local rating edits on recording_S / file_S and verify:
            // 1. Only managed file_S receives a rating intent (no unmanaged file_L CaptureRequired intent).
            // 2. Rating updates are visible on both recording_L and recording_S, plus Playlist and Queue.
            // 3. SplitRatingBinding retracts 01.flac's same-as link cleanly.

            const auto flacEdit = submitOffline(muzaiten::domain::CoreCommand{
                TypeId::mint("edit").format(),
                EditLocalRating{*flacSel, currentEpochMs(), RatingEdit{88U}}, {}});
            NT_VERIFY2(flacEdit.has_value(), flacEdit.error().detail);
            NT_COMPARE(flacEdit->ratingTargets.size(), std::size_t{1});
            NT_COMPARE(flacEdit->ratingTargets.front().file, (**flacFile).handle.file);

            const auto mp3Edit = submitOffline(muzaiten::domain::CoreCommand{
                TypeId::mint("edit").format(),
                EditLocalRating{*mp3Sel, currentEpochMs(), RatingEdit{62U}}, {}});
            NT_VERIFY2(mp3Edit.has_value(), mp3Edit.error().detail);
            NT_COMPARE(mp3Edit->ratingTargets.size(), std::size_t{1});
            NT_COMPARE(mp3Edit->ratingTargets.front().file, (**file).handle.file);

            {
                const auto afterCore = CoreStore::open(*selected);
                NT_VERIFY(afterCore);
                const auto install = afterCore->installation();
                NT_VERIFY(install);
                const std::array checkSubjects{flacRecordingL, (**flacCapture).recording, recording, (**capture).recording};
                const auto views = afterCore->personalViews(install->listener, checkSubjects);
                NT_VERIFY(views && views->size() == 4);
                NT_COMPARE((*views)[0].active.score, std::optional<unsigned>{88U});
                NT_COMPARE((*views)[1].active.score, std::optional<unsigned>{88U});
                NT_COMPARE((*views)[2].active.score, std::optional<unsigned>{62U});
                NT_COMPARE((*views)[3].active.score, std::optional<unsigned>{62U});

                const auto review = afterCore->ratingReview(std::nullopt);
                NT_VERIFY(review);
                for (const auto &row : *review) {
                    NT_VERIFY(row.target.file != flacFileL);
                    NT_VERIFY(row.target.file != bound);
                }

                LibraryReader reader({env.libraryPath, env.playlistPath, env.historyPath, env.featuresPath}, selected);
                std::optional<Async::Result<LibraryReader::PlaylistSnapshot>> plSnap;
                reader.corePlaylists(reader.aliveToken(), 1, std::nullopt, true, [&](auto reply) { plSnap = std::move(reply); });
                NT_TRY_VERIFY(plSnap.has_value());
                nt::SignalSpy readerStopped(reader.stopped);
                reader.stop();
                NT_TRY_COMPARE_WITH_TIMEOUT(readerStopped.size(), std::size_t{1}, 10000);
                NT_VERIFY(plSnap->ok());
                const auto plItemsIt = plSnap->value->items.find(plSnap->value->playlists.front().id);
                const auto plItems = plItemsIt != plSnap->value->items.end() ? plItemsIt->second : std::vector<PlaylistItem>{};
                const auto plMigrated = std::ranges::find(plItems, bound, &PlaylistItem::boundSourceId);
                NT_VERIFY(plMigrated != plItems.end());
                const auto plTrackIt = plSnap->value->tracks.find(plMigrated->occurrenceId);
                const auto plTrack = plTrackIt != plSnap->value->tracks.end() ? plTrackIt->second : Track{};
                NT_VERIFY(plTrack.hasUserRating);
                NT_COMPARE(plTrack.effectiveRating0To100, 62);
            }

            const auto splitOutcome = submitOffline(muzaiten::domain::CoreCommand{
                TypeId::mint("link").format(),
                SplitRatingBinding{flacSameAsId}, {}});
            NT_VERIFY2(splitOutcome.has_value(), splitOutcome.error().detail);
            const auto splitCore = CoreStore::open(*selected);
            NT_VERIFY(splitCore);
            const auto splitAliases = splitCore->canonical(AliasRelation::SameAs, flacRecordingL);
            NT_VERIFY(splitAliases && !std::ranges::binary_search(splitAliases->members, (**flacCapture).recording));
            return;
        }

        const auto installation = core->installation();
        NT_VERIFY(installation);
        const std::array subjects{recording};
        const auto ratings = core->personalViews(installation->listener, subjects);
        NT_VERIFY(ratings && ratings->size() == 1 && ratings->front().active.state == PersonalState::Cleared);
        const auto history = HistoryStore::open(*stores.selectedHistory());
        NT_VERIFY(history);
        const auto listens = history->recentListens(10);
        NT_VERIFY(listens && std::ranges::any_of(*listens, [&](const auto &listen) {
            return textMember(decodeRecord(listen.entry.listen.body), "recording") == recording;
        }));

        const Json queueReply = request(stores.profile(), "queue");
        const Json *rows = muzaiten::native::getArray(queueReply, "tracks");
        NT_VERIFY(rows != nullptr && !rows->empty());
        const Json &first = rows->front();
        const Json keys = muzaiten::native::getObjectOrEmpty(first, "portable");
        NT_COMPARE(muzaiten::native::getString(keys, "occurrence_id"), occurrence);
        NT_COMPARE(muzaiten::native::getString(keys, "recording_id"), recording);
        const bool available = phase != "blocked";
        NT_COMPARE(muzaiten::native::getString(first, "path"), available ? path : std::string{});
        NT_COMPARE(muzaiten::native::getString(keys, "file_id"), available ? (**file).handle.file : std::string{});

        const auto &env = runtime.client().environment();
        LibraryReader reader({env.libraryPath, env.playlistPath, env.historyPath, env.featuresPath}, selected);
        std::optional<Async::Result<LibraryReader::PlaylistSnapshot>> snapshot;
        reader.corePlaylists(reader.aliveToken(), 1, std::nullopt, true, [&](auto reply) { snapshot = std::move(reply); });
        NT_TRY_VERIFY(snapshot.has_value());
        nt::SignalSpy readerStopped(reader.stopped);
        reader.stop();
        NT_TRY_COMPARE_WITH_TIMEOUT(readerStopped.size(), std::size_t{1}, 10000);
        NT_VERIFY(snapshot->ok());
        NT_COMPARE(snapshot->value->playlists.size(), std::size_t{1});
        const auto itemsIt = snapshot->value->items.find(snapshot->value->playlists.front().id);
        const auto items = itemsIt != snapshot->value->items.end() ? itemsIt->second : std::vector<PlaylistItem>{};
        const auto migrated = std::ranges::find(items, bound, &PlaylistItem::boundSourceId);
        NT_VERIFY(migrated != items.end());
        NT_COMPARE(migrated->trackPath, available ? path : std::string{});
        NT_COMPARE(migrated->status, available ? PlaylistItemStatus::Matched : PlaylistItemStatus::Missing);
        if (available) {
            const auto trackIt = snapshot->value->tracks.find(migrated->occurrenceId);
            const auto track = trackIt != snapshot->value->tracks.end() ? trackIt->second : Track{};
            NT_VERIFY(track.localCatalogue && track.localFile && track.hasUserRating);
            NT_COMPARE(track.localCatalogue->recording, recording);
            NT_COMPARE(track.effectiveRating0To100, -1);
        }

        const auto priorStarts = backend->starts.size();
        if (phase == "saved") {
            const auto named = core->savedQueues();
            NT_VERIFY(named && named->size() == 1 && named->front().occurrences.size() == 2);
            const auto &saved = named->front();
            NT_VERIFY(textMember(saved.occurrences.at(1).body, "recording") == recording);
            NT_VERIFY(textMember(saved.occurrences.at(1).body, "bound_to") == bound);
            auto *session = runtime.core().queueSession();
            const auto key = saved.id;
            const auto savedSnap = session->queueSnapshotByKey(key);
            NT_VERIFY(!savedSnap.empty());
            session->restoreSnapshot(savedSnap, key, 1);
        } else {
            const Json reply = request(stores.profile(), "queue-jump", Json::object({{"occurrence", occurrence}}));
            NT_VERIFY(!reply.empty() && !reply.contains("error"));
        }
        if (available) {
            const std::vector<std::string> expectedStarts{muzaiten::native::fileUrlFromLocalPath(path)};
            NT_TRY_COMPARE(
                (std::vector<std::string>(backend->starts.begin() + static_cast<std::ptrdiff_t>(priorStarts),
                                          backend->starts.end())),
                expectedStarts);
            const auto &playing = runtime.core().player()->currentTrack();
            if (phase == "play") NT_COMPARE(playing.queueOccurrenceId, occurrence);
            NT_VERIFY(playing.localCatalogue && playing.hasUserRating);
            NT_COMPARE(playing.localCatalogue->recording, recording);
        } else {
            NT_VERIFY(runtime.drain());
            NT_VERIFY(backend->starts.empty());
        }
        NT_VERIFY(runtime.shutdown());
    }
};

NT_MAIN(MigratedPlaybackTest)

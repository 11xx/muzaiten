#include "NativeSignalSpy.h"
#include "RuntimeFixture.h"
#include "app/LegacyConversion.h"
#include "db/Database.h"
#include "domain/CoreStore.h"
#include "domain/DomainCoordinator.h"
#include "domain/HistoryStore.h"
#include "ipc/IpcSocket.h"
#include "musicdata/ReaderRules.h"
#include "musicdata/TransformRecords.h"
#include "musicdata/TypeId.h"
#include "reco/SelectedRadioLibrary.h"
#include "runtime/LibraryReader.h"
#include "runtime/LibraryWriter.h"
#include "runtime/LocalCatalogue.h"
#include "runtime/QueueSession.h"
#include "search/SearchSource.h"

#include <QDateTime>
#include <QDir>
#include <QEventLoop>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include "../NativeTestSockets.h"
#include <QScopeGuard>
#include <QUuid>
#include <algorithm>
#include <array>
#include <atomic>
#include <condition_variable>
#include <mutex>
#include <sys/stat.h>
#include <thread>
#include <utility>

using namespace Qt::StringLiterals;
using namespace muzaiten::domain;
using namespace muzaiten::musicdata;

namespace {
class CapturePlayback final : public PlaybackBackend {
public:
    QList<QString> starts;
    void setProfile(const PlaybackProfile &) override {}
    void play(const std::string &url) override { starts.append(QString::fromStdString(url)); change(State::Playing); }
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
    void change(State state) { current = state; emit stateChanged(state); }
    State current = State::Stopped;
};

QJsonObject request(const AppPaths::Profile &profile, const QString &command, const QJsonObject &args = {})
{
    muzaiten::test::NativeTestSocket socket;
    socket.connectToServer(QString::fromStdString(IpcSocket::serverPath(AppPaths::stateDir(profile, false))));
    if (!socket.waitForConnected(1000)) return {};
    socket.write(QJsonDocument(QJsonObject{{u"command"_s, command}, {u"args"_s, args}}).toJson(QJsonDocument::Compact) + '\n');
    if (!QTest::qWaitFor([&] { return socket.canReadLine(); }, 5000)) return {};
    return QJsonDocument::fromJson(socket.readLine()).object();
}
}

class MigratedPlaybackTest final : public QObject {
    Q_OBJECT
private slots:
    void exercise()
    {
        const auto fixture = qEnvironmentVariable("MUZAITEN_BRIDGE_PLAYBACK_FIXTURE");
        QVERIFY(!fixture.isEmpty() && fixture == qEnvironmentVariable("MUZAITEN_STATE_ROOT"));
        QCOMPARE(qEnvironmentVariable("MUZAITEN_STORE_GENERATION"), u"selected"_s);
        const auto phase = qEnvironmentVariable("MUZAITEN_BRIDGE_PLAYBACK_PHASE");
        QVERIFY(phase == u"scan"_s || phase == u"play"_s || phase == u"blocked"_s || phase == u"saved"_s
            || phase == u"verify-unified"_s || phase == u"verify-split"_s
            || phase == u"reconcile-fences"_s || phase == u"reconcile-reject-replacement"_s);
        const bool expectUnified = qEnvironmentVariable("MUZAITEN_BRIDGE_EXPECT_UNIFIED") != u"0"_s;
        const auto path = QDir(fixture).filePath(u"data/media/02.mp3"_s);
        const auto flacPath = QDir(fixture).filePath(u"data/media/01.flac"_s);
        const auto root = QFileInfo(path).absolutePath();
        const auto stores = StoreGeneration::select();
        const auto selected = stores.selectedCore();
        QVERIFY(selected && stores.legacyBridge());

        const auto submitOffline = [&](muzaiten::domain::CoreCommand command) -> CoreResult<CoreCommandOutcome> {
            QEventLoop loop;
            CoreResult<CoreCommandOutcome> outcome = std::unexpected(
                CoreError{CoreErrorCode::Unopened, "Offline writer unopened"});
            DomainCoordinator owner(*stores.selectedHistory(), DomainOpen::ExistingPair,
                [&owner, &loop, &outcome, cmd = std::move(command)](CoreResult<void> opened) mutable {
                    const auto finish = [&owner, &loop, &outcome](CoreResult<CoreCommandOutcome> result) {
                        outcome = std::move(result);
                        owner.close([&loop] { loop.quit(); });
                    };
                    if (!opened) return finish(std::unexpected(opened.error()));
                    const auto sent = owner.submit(owner.aliveToken(), std::move(cmd), finish);
                    if (!sent) finish(std::unexpected(sent.error()));
                });
            loop.exec();
            return outcome;
        };

        if (phase == u"reconcile-fences"_s) {
            const std::vector<std::string> roots{QFile::encodeName(root).toStdString()};
            auto initialPlan = LegacySource::planLegacyIdentityReconciliation(*selected, roots, {});
            QVERIFY2(initialPlan.has_value(), initialPlan.error().detail.c_str());
            QCOMPARE(initialPlan->links.size(), std::size_t{2});
            const auto flacIt = std::ranges::find(initialPlan->links,
                QFile::encodeName(flacPath).toStdString(), &LegacyIdentityLinkProof::path);
            const auto mp3It = std::ranges::find(initialPlan->links,
                QFile::encodeName(path).toStdString(), &LegacyIdentityLinkProof::path);
            QVERIFY(flacIt != initialPlan->links.end() && mp3It != initialPlan->links.end());
            const auto flacProof = *flacIt;
            const auto mp3Proof = *mp3It;
            const auto initialFrontier = initialPlan->frontier;

            std::string writerOrigin;
            {
                auto core = CoreStore::open(*selected);
                QVERIFY(core);
                const auto inst = core->installation();
                QVERIFY(inst);
                writerOrigin = inst->writerOrigin;
            }

            // 1. Stale expectedFrontier must reject reconciliation without admitting links.
            {
                auto dummyFile = object();
                setMember(dummyFile, "id", stringValue(TypeId::mint("file").format()));
                setMember(dummyFile, "locator", stringValue("file:///synthetic/frontier-bump.flac"));
                const auto bumped = submitOffline(muzaiten::domain::CoreCommand{
                    QUuid::createUuid().toString(QUuid::WithoutBraces).toStdString(),
                    AdmitCatalogue{Carrier::Mlb, writerOrigin, {}, {}, ValueProfile::Muzaiten,
                        {{RecordKind::File, encodeRecord(dummyFile)}}},
                    {}});
                QVERIFY2(bumped.has_value(), bumped.error().detail.c_str());
                const auto staleFrontier = submitOffline(muzaiten::domain::CoreCommand{
                    QUuid::createUuid().toString(QUuid::WithoutBraces).toStdString(),
                    ReconcileLegacyIdentities{initialPlan->enabledRoots, {flacProof}, initialPlan->at},
                    initialFrontier});
                QVERIFY(!staleFrontier && staleFrontier.error().code == CoreErrorCode::StaleRevision);
                auto core = CoreStore::open(*selected);
                QVERIFY(core);
                const auto aliases = core->canonical(AliasRelation::SameAs, flacProof.legacyRecording);
                QVERIFY(aliases && !std::ranges::binary_search(aliases->members, flacProof.scannerRecording));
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
                    QUuid::createUuid().toString(QUuid::WithoutBraces).toStdString(),
                    AdmitCatalogue{Carrier::Mlb, writerOrigin, {}, {}, ValueProfile::Muzaiten,
                        {{RecordKind::Link, encodeRecord(cand)}}},
                    {}});
                QVERIFY2(admittedCand.has_value(), admittedCand.error().detail.c_str());

                const auto blockedWrite = submitOffline(muzaiten::domain::CoreCommand{
                    QUuid::createUuid().toString(QUuid::WithoutBraces).toStdString(),
                    ReconcileLegacyIdentities{initialPlan->enabledRoots, {flacProof}, initialPlan->at},
                    admittedCand->acceptedFrontier});
                QVERIFY(!blockedWrite && blockedWrite.error().code == CoreErrorCode::StaleRevision);

                auto core = CoreStore::open(*selected);
                QVERIFY(core);
                const auto heads = core->linkHeads({first, "same-as", EntityTarget{second}});
                QVERIFY(heads && heads->state == LinkState::Candidate && !heads->negative && heads->heads.ids.size() == 1);
                const auto aliases = core->canonical(AliasRelation::SameAs, first);
                QVERIFY(aliases && !std::ranges::binary_search(aliases->members, second));
            }

            // 3. Disabling the library root in library.sqlite after planning and before
            //    writer admission must reject reconciliation even with matching frontier and witness.
            {
                auto freshPlan = LegacySource::planLegacyIdentityReconciliation(*selected, roots, {});
                QVERIFY(freshPlan);
                QCOMPARE(freshPlan->counts.checked, 2);
                QCOMPARE(freshPlan->counts.skipped, 1);
                QCOMPARE(freshPlan->links.size(), std::size_t{1});
                QCOMPARE(freshPlan->links.front().path, mp3Proof.path);

                const auto libFile = stores.library(false);
                {
                    Database db("reconcile-fences-disable");
                    QVERIFY(db.open(libFile.path()));
                    auto scanRoots = db.scanRoots();
                    QVERIFY(!scanRoots.empty());
                    for (auto &sr : scanRoots) {
                        sr.libraryEnabled = false;
                        QVERIFY(db.saveScanRoot(sr));
                    }
                }

                const auto disabledRoot = submitOffline(muzaiten::domain::CoreCommand{
                    QUuid::createUuid().toString(QUuid::WithoutBraces).toStdString(),
                    ReconcileLegacyIdentities{freshPlan->enabledRoots, freshPlan->links, freshPlan->at},
                    freshPlan->frontier});
                QVERIFY(!disabledRoot && disabledRoot.error().code == CoreErrorCode::StaleRevision);

                {
                    auto core = CoreStore::open(*selected);
                    QVERIFY(core);
                    const auto aliases = core->canonical(AliasRelation::SameAs, mp3Proof.legacyRecording);
                    QVERIFY(aliases && !std::ranges::binary_search(aliases->members, mp3Proof.scannerRecording));
                }

                {
                    Database db("reconcile-fences-reenable");
                    QVERIFY(db.open(libFile.path()));
                    auto scanRoots = db.scanRoots();
                    for (auto &sr : scanRoots) {
                        sr.libraryEnabled = true;
                        QVERIFY(db.saveScanRoot(sr));
                    }
                }

                // 4. Disabling the library root while the writer is waiting to acquire the
                //    shared roots lock must reject with StaleRevision before commit.
                {
                    std::atomic_bool hookFired{false};
                    const auto clearHook = qScopeGuard([] { setLegacyIdentityCommitHookForTesting({}); });
                    setLegacyIdentityCommitHookForTesting([&](LegacyIdentityCommitStage stage) {
                        if (stage != LegacyIdentityCommitStage::BeforeRootsLock || hookFired.exchange(true)) return;
                        std::thread disabler([pathStr = libFile.path()] {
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
                        QUuid::createUuid().toString(QUuid::WithoutBraces).toStdString(),
                        ReconcileLegacyIdentities{freshPlan->enabledRoots, freshPlan->links, freshPlan->at},
                        freshPlan->frontier});
                    QVERIFY(hookFired.load());
                    QVERIFY(!midFlightDisable && midFlightDisable.error().code == CoreErrorCode::StaleRevision);
                    auto core = CoreStore::open(*selected);
                    QVERIFY(core);
                    const auto aliases = core->canonical(AliasRelation::SameAs, mp3Proof.legacyRecording);
                    QVERIFY(aliases && !std::ranges::binary_search(aliases->members, mp3Proof.scannerRecording));
                }
                {
                    Database db("reconcile-fences-reenable-after-lock");
                    QVERIFY(db.open(libFile.path()));
                    auto scanRoots = db.scanRoots();
                    for (auto &sr : scanRoots) {
                        sr.libraryEnabled = true;
                        QVERIFY(db.saveScanRoot(sr));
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
                    const auto clearHook = qScopeGuard([&] {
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
                    RuntimeFixture liveRuntime([&] { liveBackend = new CapturePlayback; return liveBackend; });
                    QVERIFY2(liveRuntime.start([](AppCore &core) { core.setScrobbleOffline(true); }),
                        qPrintable(liveRuntime.startupError()));
                    liveRuntime.client().post([](AppCore &core) { core.scheduleLegacyIdentityReconciliation(); });
                    QVERIFY(liveRuntime.drain());
                    QTRY_VERIFY_WITH_TIMEOUT(([&] {
                        std::lock_guard<std::mutex> lock(gateMutex);
                        return hookEntered;
                    }()), 15000);

                    // A concurrent saveScanRoot must block on the shared LibraryRootsLock while
                    // Core sits between final verification and tx.commit().
                    std::atomic_bool disableStarted{false};
                    std::atomic_bool disableFinished{false};
                    QVector<ScanRoot> disabledRoots;
                    std::thread rootWriter([pathStr = libFile.path(), &disableStarted, &disableFinished, &disabledRoots] {
                        Database db("reconcile-fences-inflight-disable");
                        if (!db.open(pathStr)) return;
                        auto scanRoots = db.scanRoots();
                        for (auto &sr : scanRoots) sr.libraryEnabled = false;
                        disabledRoots = QVector<ScanRoot>(scanRoots.begin(), scanRoots.end());
                        disableStarted.store(true, std::memory_order_release);
                        for (const auto &sr : scanRoots) db.saveScanRoot(sr);
                        disableFinished.store(true, std::memory_order_release);
                    });
                    QTRY_VERIFY_WITH_TIMEOUT(disableStarted.load(std::memory_order_acquire), 5000);
                    QTest::qWait(50);
                    QVERIFY(!disableFinished.load(std::memory_order_acquire));

                    // Trigger the AppCore root-update fence: it cancels the in-flight DomainRequest
                    // and waits for Core flush before allowing the root update to proceed.
                    std::atomic_bool fenceReady{false};
                    muzaiten::native::AliveGuard fenceContext;
                    liveRuntime.client().beginLibraryRootsUpdate(fenceContext.token(), [&](bool ok) {
                        if (ok) fenceReady.store(true, std::memory_order_release);
                    });
                    QTest::qWait(50);
                    QVERIFY(!fenceReady.load(std::memory_order_acquire));
                    QVERIFY(!disableFinished.load(std::memory_order_acquire));

                    {
                        std::lock_guard<std::mutex> lock(gateMutex);
                        releaseHook = true;
                    }
                    gateCv.notify_all();

                    QTRY_VERIFY_WITH_TIMEOUT(disableFinished.load(std::memory_order_acquire), 10000);
                    QTRY_VERIFY_WITH_TIMEOUT(fenceReady.load(std::memory_order_acquire), 10000);
                    rootWriter.join();

                    liveRuntime.client().endLibraryRootsUpdate(
                        std::vector<ScanRoot>(disabledRoots.begin(), disabledRoots.end()));
                    QTRY_VERIFY_WITH_TIMEOUT(liveRuntime.core().legacyIdentityReconciliationIdle(), 15000);
                    QVERIFY(liveRuntime.shutdown());

                    auto core = CoreStore::open(*selected);
                    QVERIFY(core);
                    const auto aliases = core->canonical(AliasRelation::SameAs, mp3Proof.legacyRecording);
                    QVERIFY(aliases && !std::ranges::binary_search(aliases->members, mp3Proof.scannerRecording));
                }
                {
                    Database db("reconcile-fences-reenable-after-inflight");
                    QVERIFY(db.open(libFile.path()));
                    auto scanRoots = db.scanRoots();
                    for (auto &sr : scanRoots) {
                        sr.libraryEnabled = true;
                        QVERIFY(db.saveScanRoot(sr));
                    }
                }

                // 5b. Closing the UI window while an accepted LibraryWriter root-disable write
                //     is queued must keep the root-update fence held until the writer commits,
                //     apply the committed scope to QueueSession, and prevent reconciliation
                //     from restarting with the old enabled roots.
                {
                    QVector<ScanRoot> existingRoots;
                    {
                        Database db("reconcile-fences-window-close-read");
                        QVERIFY(db.open(libFile.path()));
                        auto loaded = db.scanRoots();
                        existingRoots = QVector<ScanRoot>(loaded.begin(), loaded.end());
                        QVERIFY(!existingRoots.isEmpty());
                    }
                    QVector<ScanRoot> disabledRoots = existingRoots;
                    for (auto &sr : disabledRoots) sr.libraryEnabled = false;

                    std::mutex coreGateMutex;
                    std::condition_variable coreGateCv;
                    bool coreHookEntered = false;
                    bool releaseCoreHook = false;
                    std::atomic_bool coreHookFired{false};
                    const auto clearHook = qScopeGuard([&] {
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
                    RuntimeFixture windowCloseRuntime([&] {
                        windowCloseBackend = new CapturePlayback;
                        return windowCloseBackend;
                    });
                    QVERIFY2(windowCloseRuntime.start([](AppCore &core) { core.setScrobbleOffline(true); }),
                        qPrintable(windowCloseRuntime.startupError()));
                    windowCloseRuntime.client().post([](AppCore &core) { core.scheduleLegacyIdentityReconciliation(); });
                    QVERIFY(windowCloseRuntime.drain());
                    QTRY_VERIFY_WITH_TIMEOUT(([&] {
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
                    const auto stopWriter = qScopeGuard([&] {
                        {
                            std::lock_guard<std::mutex> lock(writerGateMutex);
                            releaseWriter = true;
                        }
                        writerGateCv.notify_all();
                        muzaiten::test::NativeSignalSpy writerStopped(writer.stopped);
                        writer.stop();
                        QTRY_COMPARE_WITH_TIMEOUT(writerStopped.size(), 1, 10000);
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
                        QVERIFY(writerGateCv.wait_for(lock, std::chrono::seconds(10), [&] { return writerBlocked; }));
                    }

                    auto simulatedWindow = std::make_unique<muzaiten::native::AliveGuard>();
                    std::atomic_bool uiCallbackRan{false};
                    windowCloseRuntime.client().updateLibraryRoots(writer,
                        std::vector<ScanRoot>(existingRoots.begin(), existingRoots.end()),
                        std::vector<ScanRoot>(disabledRoots.begin(), disabledRoots.end()),
                        /*fenceCore=*/true, simulatedWindow->token(),
                        [&](Async::Result<bool>) { uiCallbackRan.store(true, std::memory_order_release); });
                    QTRY_VERIFY_WITH_TIMEOUT(windowCloseRuntime.core().libraryRootsUpdateActive(), 5000);

                    // Release the paused reconciliation so it cancels immediately and Core flush
                    // completes, queuing the accepted scan_roots disable behind the writer blocker.
                    {
                        std::lock_guard<std::mutex> lock(coreGateMutex);
                        releaseCoreHook = true;
                    }
                    coreGateCv.notify_all();
                    QTRY_VERIFY_WITH_TIMEOUT(windowCloseRuntime.core().legacyIdentityReconciliationIdle(), 10000);

                    // Close the simulated window while the accepted root write is still queued.
                    simulatedWindow.reset();
                    QTest::qWait(50);
                    QVERIFY(windowCloseRuntime.core().libraryRootsUpdateActive());
                    windowCloseRuntime.client().post([](AppCore &core) {
                        core.scheduleLegacyIdentityReconciliation();
                    });
                    QTest::qWait(50);
                    QVERIFY(windowCloseRuntime.core().libraryRootsUpdateActive());

                    // Unblock LibraryWriter so the queued root disable commits and settles the fence.
                    {
                        std::lock_guard<std::mutex> lock(writerGateMutex);
                        releaseWriter = true;
                    }
                    writerGateCv.notify_all();

                    QTRY_VERIFY_WITH_TIMEOUT(!windowCloseRuntime.core().libraryRootsUpdateActive(), 10000);
                    QTRY_VERIFY_WITH_TIMEOUT(windowCloseRuntime.core().legacyIdentityReconciliationIdle(), 10000);
                    QVERIFY(!uiCallbackRan.load(std::memory_order_acquire));

                    // Verify QueueSession received the committed disabled-root scope even after
                    // the window closed, and that no alias was admitted from the old roots.
                    QString resolvedAfterClose = u"pending"_s;
                    std::atomic_bool checkedScope{false};
                    windowCloseRuntime.client().post([&](AppCore &core) {
                        const auto &q = core.player()->queue();
                        Q_ASSERT(!q.empty());
                        resolvedAfterClose = QString::fromStdString(core.queueSession()->corePlaybackPath(q.front()));
                        checkedScope.store(true, std::memory_order_release);
                    });
                    QTRY_VERIFY_WITH_TIMEOUT(checkedScope.load(std::memory_order_acquire), 5000);
                    QCOMPARE(resolvedAfterClose, QString{});

                    QVERIFY(windowCloseRuntime.shutdown());

                    {
                        Database db("reconcile-fences-window-close-verify");
                        QVERIFY(db.open(libFile.path()));
                        QVERIFY(db.enabledLibraryRoots().empty());
                    }
                    {
                        auto core = CoreStore::open(*selected);
                        QVERIFY(core);
                        const auto aliases = core->canonical(AliasRelation::SameAs, mp3Proof.legacyRecording);
                        QVERIFY(aliases && !std::ranges::binary_search(aliases->members, mp3Proof.scannerRecording));
                    }
                }
                {
                    Database db("reconcile-fences-reenable-after-window-close");
                    QVERIFY(db.open(libFile.path()));
                    auto scanRoots = db.scanRoots();
                    for (auto &sr : scanRoots) {
                        sr.libraryEnabled = true;
                        QVERIFY(db.saveScanRoot(sr));
                    }
                }

                // 6. Media metadata change arriving while the writer waits for the shared roots
                //    lock must be caught after acquiring the lock and rejected with StaleRevision.
                {
                    const auto nativeMp3 = QFile::encodeName(path);
                    std::atomic_bool hookFired{false};
                    const auto clearHook = qScopeGuard([] { setLegacyIdentityCommitHookForTesting({}); });
                    setLegacyIdentityCommitHookForTesting([&](LegacyIdentityCommitStage stage) {
                        if (stage != LegacyIdentityCommitStage::BeforeRootsLock || hookFired.exchange(true)) return;
                        struct stat st{};
                        if (lstat(nativeMp3.constData(), &st) != 0) return;
                        (void)chmod(nativeMp3.constData(), 0400);
                        (void)chmod(nativeMp3.constData(), st.st_mode & 0777);
                    });
                    const auto staleWhileWaiting = submitOffline(muzaiten::domain::CoreCommand{
                        QUuid::createUuid().toString(QUuid::WithoutBraces).toStdString(),
                        ReconcileLegacyIdentities{freshPlan->enabledRoots, freshPlan->links, freshPlan->at},
                        freshPlan->frontier});
                    QVERIFY(hookFired.load());
                    QVERIFY(!staleWhileWaiting && staleWhileWaiting.error().code == CoreErrorCode::StaleRevision);

                    auto core = CoreStore::open(*selected);
                    QVERIFY(core);
                    const auto aliases = core->canonical(AliasRelation::SameAs, mp3Proof.legacyRecording);
                    QVERIFY(aliases && !std::ranges::binary_search(aliases->members, mp3Proof.scannerRecording));
                }

                // 7. Re-submitting with the already-changed disk witness must also fail at admission.
                const auto staleDisk = submitOffline(muzaiten::domain::CoreCommand{
                    QUuid::createUuid().toString(QUuid::WithoutBraces).toStdString(),
                    ReconcileLegacyIdentities{freshPlan->enabledRoots, freshPlan->links, freshPlan->at},
                    freshPlan->frontier});
                QVERIFY(!staleDisk && staleDisk.error().code == CoreErrorCode::StaleRevision);

                auto core = CoreStore::open(*selected);
                QVERIFY(core);
                const auto aliases = core->canonical(AliasRelation::SameAs, mp3Proof.legacyRecording);
                QVERIFY(aliases && !std::ranges::binary_search(aliases->members, mp3Proof.scannerRecording));
            }
            return;
        }

        if (phase == u"reconcile-reject-replacement"_s) {
            std::string legacyFile, legacyRecording, scannerFile, scannerRecording, captureEvidence;
            ScanReadWitness freshWitness{};
            std::int64_t freshDurationMs = 0;
            std::uint64_t frontier = 0;
            const auto mp3Native = QFile::encodeName(path).toStdString();
            const std::vector<std::string> enabledRoots{QFile::encodeName(root).toStdString()};
            {
                auto core = CoreStore::open(*selected);
                QVERIFY(core);
                const auto inst = core->installation();
                QVERIFY(inst);
                frontier = inst->frontier;
                const auto queue = core->currentQueue();
                QVERIFY(queue && *queue && !(**queue).occurrences.empty());
                const auto &body = (**queue).occurrences.front().body;
                legacyRecording = std::string(textMember(body, "recording"));
                legacyFile = std::string(textMember(body, "bound_to"));
                const auto token = core->fileRoot(enabledRoots.front());
                QVERIFY(token && *token);
                const auto placed = core->filePlacement((**token).root, "02.mp3");
                QVERIFY(placed && *placed && (**placed).present && !(**placed).pending);
                scannerFile = (**placed).handle.file;
                const auto capture = core->currentFileCapture(scannerFile);
                QVERIFY(capture && *capture && (**capture).witness && !(**capture).evidence.empty());
                scannerRecording = (**capture).recording;
                captureEvidence = (**capture).evidence;
                freshWitness = *(**capture).witness;
                QVERIFY(core->visitCapturedLocalFile(mp3Native, freshWitness, [&](const LocalDirectoryFile &local) {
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
                    mp3Native,
                    freshWitness,
                    submittedDuration,
                };
                const auto rejected = submitOffline(muzaiten::domain::CoreCommand{
                    QUuid::createUuid().toString(QUuid::WithoutBraces).toStdString(),
                    ReconcileLegacyIdentities{enabledRoots, {replacementProof}, QDateTime::currentMSecsSinceEpoch()},
                    frontier});
                QVERIFY2(!rejected, "Replacement capture was unexpectedly admitted");
                QCOMPARE(rejected.error().code, CoreErrorCode::Rejected);
            }

            auto core = CoreStore::open(*selected);
            QVERIFY(core);
            const auto aliases = core->canonical(AliasRelation::SameAs, legacyRecording);
            QVERIFY(aliases && !std::ranges::binary_search(aliases->members, scannerRecording));
            const auto [first, second] = std::minmax(legacyRecording, scannerRecording);
            const auto heads = core->linkHeads({first, "same-as", EntityTarget{second}});
            QVERIFY(heads && heads->heads.ids.empty() && heads->state == LinkState::Inactive && !heads->negative);
            return;
        }

        const auto verifyIdentityLink = [&](const CoreStore &store, const std::string &left, const std::string &right,
            const std::string &expectedEvidence, std::string *linkIdOut = nullptr) {
            const auto [first, second] = std::minmax(left, right);
            const auto heads = store.linkHeads({first, "same-as", EntityTarget{second}});
            QVERIFY(heads && heads->state == LinkState::Accepted && !heads->negative && heads->heads.ids.size() == 1);
            const auto held = store.find(heads->heads.ids.front());
            QVERIFY(held && *held && (**held).kind == "link");
            const auto decoded = decodeRecord((**held).body);
            QCOMPARE(std::string(textMember(decoded, "rule")), std::string(LegacySource::legacyAdoptionIdentityRule));
            QCOMPARE(std::string(textMember(decoded, "state")), std::string("accepted"));
            const auto &cites = items(member(decoded, "cites"));
            QVERIFY(cites.size() == 1 && asText(cites.front()) == expectedEvidence);
            if (linkIdOut) *linkIdOut = heads->heads.ids.front();
        };

        CapturePlayback *backend = nullptr;
        RuntimeFixture runtime([&] { backend = new CapturePlayback; return backend; });
        QVERIFY2(runtime.start([](AppCore &core) { core.setScrobbleOffline(true); }), qPrintable(runtime.startupError()));
        runtime.client().post([](AppCore &core) { core.scheduleLegacyIdentityReconciliation(); });
        QVERIFY(runtime.drain());
        QTRY_VERIFY_WITH_TIMEOUT(runtime.core().legacyIdentityReconciliationIdle(), 15000);
        if (phase == u"scan"_s) {
            muzaiten::test::NativeSignalSpy finished(runtime.client().scanFinished);
            runtime.client().post([root = root.toStdString()](AppCore &core) { core.scanService()->startScan(root); });
            QTRY_VERIFY_WITH_TIMEOUT(!finished.isEmpty() && runtime.core().scanService()->idle(), 15000);
            const auto outcome = finished.last().first().value<ScanOutcome>();
            QVERIFY2(outcome.error.empty() && !outcome.canceled && !outcome.enumerationIncomplete, outcome.error.c_str());
            QTRY_VERIFY_WITH_TIMEOUT(runtime.core().legacyIdentityReconciliationIdle(), 15000);
        }

        auto core = CoreStore::open(*selected);
        QVERIFY(core);
        const auto queue = core->currentQueue();
        QVERIFY(queue && *queue && !(**queue).occurrences.empty());
        const auto &body = (**queue).occurrences.front().body;
        const auto occurrence = QString::fromStdString(std::string(textMember(body, "id")));
        const auto recording = std::string(textMember(body, "recording"));
        const auto bound = std::string(textMember(body, "bound_to"));
        QVERIFY(occurrence.startsWith(u"occurrence_"_s) && !recording.empty() && !bound.empty());
        const auto token = core->fileRoot(QFile::encodeName(root).toStdString());
        QVERIFY(token && *token);
        const auto file = core->filePlacement((**token).root, "02.mp3");
        QVERIFY(file && *file && (**file).present && !(**file).pending);
        const auto capture = core->currentFileCapture((**file).handle.file);
        QVERIFY(capture && *capture && (**capture).witness && !(**capture).archive.empty());
        QVERIFY((**file).handle.file != bound && (**capture).recording != recording);
        const auto aliases = core->canonical(AliasRelation::SameAs, recording);
        QVERIFY(aliases);
        if (phase == u"scan"_s) {
            QVERIFY(runtime.shutdown());
            return;
        }
        if (phase == u"blocked"_s || !expectUnified) {
            QVERIFY(!std::ranges::binary_search(aliases->members, (**capture).recording));
        } else {
            QVERIFY(std::ranges::binary_search(aliases->members, (**capture).recording));
            verifyIdentityLink(*core, recording, (**capture).recording, (**capture).evidence);
        }

        if (phase == u"verify-unified"_s || phase == u"verify-split"_s) {
            const auto flacNative = QFile::encodeName(flacPath).toStdString();
            const auto mp3Native = QFile::encodeName(path).toStdString();
            const auto flacFile = core->filePlacement((**token).root, "01.flac");
            QVERIFY(flacFile && *flacFile && (**flacFile).present && !(**flacFile).pending);
            const auto flacCapture = core->currentFileCapture((**flacFile).handle.file);
            QVERIFY(flacCapture && *flacCapture && (**flacCapture).witness);
            std::string flacFileL, flacRecordingL;
            QVERIFY(core->visitBridgedLocalFileByPath(flacNative,
                [&](std::string_view bridgedFile, std::string_view bridgedRec, const Value &) {
                    flacFileL = std::string(bridgedFile);
                    flacRecordingL = std::string(bridgedRec);
                }).has_value());
            QVERIFY(!flacFileL.empty() && !flacRecordingL.empty() && flacRecordingL != (**flacCapture).recording);
            const auto flacAliases = core->canonical(AliasRelation::SameAs, flacRecordingL);
            QVERIFY(flacAliases);

            if (phase == u"verify-split"_s) {
                QVERIFY(!std::ranges::binary_search(flacAliases->members, (**flacCapture).recording));
                const auto rows = request(stores.profile(), u"queue"_s)[u"tracks"_s].toArray();
                QVERIFY(!rows.isEmpty());
                const auto first = rows.first().toObject();
                QCOMPARE(first[u"path"_s].toString(), path);
                QCOMPARE(first[u"rating"_s].toInt(-1), 62);
                QVERIFY(runtime.shutdown());
                return;
            }

            QVERIFY(std::ranges::binary_search(flacAliases->members, (**flacCapture).recording));
            std::string flacSameAsId;
            verifyIdentityLink(*core, flacRecordingL, (**flacCapture).recording, (**flacCapture).evidence, &flacSameAsId);

            std::optional<RatingSelection> flacSel, mp3Sel;
            {
                // Library Explorer: zero duplicates and adopted Core rating/1 (70) immediately visible on 01.flac.
                const auto revision = core->localCatalogueRevision();
                QVERIFY(revision);
                auto browseCore = CoreStore::open(*selected);
                QVERIFY(browseCore);
                const auto roots = LocalCatalogue::configuredLocalRoots(*runtime.core().database(), {});
                const auto browse = LocalCatalogue::makeBrowseIndex(*browseCore, *revision, roots, true, [] { return false; });
                const std::string flacPathStd = flacPath.toStdString();
                const std::string pathStd = path.toStdString();
                int flacExplorerCount = 0, mp3ExplorerCount = 0;
                Track flacExplorerTrack;
                for (const auto &[albKey, album] : browse.albums) {
                    for (const auto &source : album.sources) {
                        if (source.path == flacPathStd) {
                            ++flacExplorerCount;
                            QVERIFY(browseCore->visitLocalFile(flacNative,
                                {source.file, source.version}, [&](const LocalDirectoryFile &local) {
                                    flacExplorerTrack = LocalCatalogue::projectBrowseFile(local, source, album);
                                    LocalCatalogue::applyLocalRating(*browseCore, flacExplorerTrack,
                                        flacExplorerTrack.localCatalogue->recording, [] { return false; });
                                }, true).has_value());
                        } else if (source.path == pathStd) {
                            ++mp3ExplorerCount;
                        }
                    }
                }
                QCOMPARE(flacExplorerCount, 1);
                QCOMPARE(mp3ExplorerCount, 1);
                QVERIFY(flacExplorerTrack.hasUserRating);
                QCOMPARE(flacExplorerTrack.effectiveRating0To100, 70);

                // Search: zero duplicates.
                Search::SelectedSearchSource searchSource(*runtime.core().database(), *selected);
                const auto searchRecords = searchSource.read([] { return false; });
                int flacSearchCount = 0, mp3SearchCount = 0;
                for (const auto &rec : searchRecords) {
                    if (rec.path == flacPathStd) ++flacSearchCount;
                    if (rec.path == pathStd) ++mp3SearchCount;
                }
                QCOMPARE(flacSearchCount, 1);
                QCOMPARE(mp3SearchCount, 1);

                // Radio: zero duplicates and unified adopted rating on 01.flac.
                const auto radioFiles = SelectedRadioLibrary::read(*core, *runtime.core().database());
                QVERIFY(radioFiles);
                QVERIFY(radioFiles->contains(flacPathStd));
                QVERIFY(radioFiles->contains(pathStd));
                QCOMPARE(radioFiles->count(flacPathStd), std::size_t{1});
                QCOMPARE(radioFiles->count(pathStd), std::size_t{1});
                QVERIFY(radioFiles->at(flacPathStd).track.hasUserRating);
                QCOMPARE(radioFiles->at(flacPathStd).track.effectiveRating0To100, 70);

                const auto sel1 = core->ratingSelection(flacNative);
                QVERIFY(sel1 && *sel1);
                flacSel = *sel1;
                const auto sel2 = core->ratingSelection(mp3Native);
                QVERIFY(sel2 && *sel2);
                mp3Sel = *sel2;
            }

            const auto env = runtime.client().environment();
            // Release all CoreStore read snapshots before opening the offline DomainCoordinator writer.
            core = std::unexpected(CoreError{CoreErrorCode::Unopened, "Released for offline write"});
            QVERIFY(runtime.shutdown());

            // Submit local rating edits on recording_S / file_S and verify:
            // 1. Only managed file_S receives a rating intent (no unmanaged file_L CaptureRequired intent).
            // 2. Rating updates are visible on both recording_L and recording_S, plus Playlist and Queue.
            // 3. SplitRatingBinding retracts 01.flac's same-as link cleanly.

            const auto flacEdit = submitOffline(muzaiten::domain::CoreCommand{
                TypeId::mint("edit").format(),
                EditLocalRating{*flacSel, QDateTime::currentMSecsSinceEpoch(), RatingEdit{88U}}, {}});
            QVERIFY2(flacEdit.has_value(), flacEdit.error().detail.c_str());
            QCOMPARE(flacEdit->ratingTargets.size(), std::size_t{1});
            QCOMPARE(flacEdit->ratingTargets.front().file, (**flacFile).handle.file);

            const auto mp3Edit = submitOffline(muzaiten::domain::CoreCommand{
                TypeId::mint("edit").format(),
                EditLocalRating{*mp3Sel, QDateTime::currentMSecsSinceEpoch(), RatingEdit{62U}}, {}});
            QVERIFY2(mp3Edit.has_value(), mp3Edit.error().detail.c_str());
            QCOMPARE(mp3Edit->ratingTargets.size(), std::size_t{1});
            QCOMPARE(mp3Edit->ratingTargets.front().file, (**file).handle.file);

            {
                const auto afterCore = CoreStore::open(*selected);
                QVERIFY(afterCore);
                const auto install = afterCore->installation();
                QVERIFY(install);
                const std::array checkSubjects{flacRecordingL, (**flacCapture).recording, recording, (**capture).recording};
                const auto views = afterCore->personalViews(install->listener, checkSubjects);
                QVERIFY(views && views->size() == 4);
                QCOMPARE((*views)[0].active.score, std::optional<unsigned>{88U});
                QCOMPARE((*views)[1].active.score, std::optional<unsigned>{88U});
                QCOMPARE((*views)[2].active.score, std::optional<unsigned>{62U});
                QCOMPARE((*views)[3].active.score, std::optional<unsigned>{62U});

                const auto review = afterCore->ratingReview(std::nullopt);
                QVERIFY(review);
                for (const auto &row : *review) {
                    QVERIFY(row.target.file != flacFileL);
                    QVERIFY(row.target.file != bound);
                }

                LibraryReader reader({env.libraryPath, env.playlistPath, env.historyPath, env.featuresPath}, selected);
                std::optional<Async::Result<LibraryReader::PlaylistSnapshot>> plSnap;
                reader.corePlaylists(reader.aliveToken(), 1, std::nullopt, true, [&](auto reply) { plSnap = std::move(reply); });
                QTRY_VERIFY(plSnap.has_value());
                muzaiten::test::NativeSignalSpy readerStopped(reader.stopped);
                reader.stop();
                QTRY_COMPARE_WITH_TIMEOUT(readerStopped.size(), 1, 10000);
                QVERIFY(plSnap->ok());
                const auto plItemsIt = plSnap->value->items.find(plSnap->value->playlists.front().id);
                const auto plItems = plItemsIt != plSnap->value->items.end() ? plItemsIt->second : std::vector<PlaylistItem>{};
                const auto plMigrated = std::ranges::find(plItems, bound, &PlaylistItem::boundSourceId);
                QVERIFY(plMigrated != plItems.end());
                const auto plTrackIt = plSnap->value->tracks.find(plMigrated->occurrenceId);
                const auto plTrack = plTrackIt != plSnap->value->tracks.end() ? plTrackIt->second : Track{};
                QVERIFY(plTrack.hasUserRating);
                QCOMPARE(plTrack.effectiveRating0To100, 62);
            }

            const auto splitOutcome = submitOffline(muzaiten::domain::CoreCommand{
                TypeId::mint("link").format(),
                SplitRatingBinding{flacSameAsId}, {}});
            QVERIFY2(splitOutcome.has_value(), splitOutcome.error().detail.c_str());
            const auto splitCore = CoreStore::open(*selected);
            QVERIFY(splitCore);
            const auto splitAliases = splitCore->canonical(AliasRelation::SameAs, flacRecordingL);
            QVERIFY(splitAliases && !std::ranges::binary_search(splitAliases->members, (**flacCapture).recording));
            return;
        }

        const auto installation = core->installation();
        QVERIFY(installation);
        const std::array subjects{recording};
        const auto ratings = core->personalViews(installation->listener, subjects);
        QVERIFY(ratings && ratings->size() == 1 && ratings->front().active.state == PersonalState::Cleared);
        const auto history = HistoryStore::open(*stores.selectedHistory());
        QVERIFY(history);
        const auto listens = history->recentListens(10);
        QVERIFY(listens && std::ranges::any_of(*listens, [&](const auto &listen) {
            return textMember(decodeRecord(listen.entry.listen.body), "recording") == recording;
        }));

        const auto rows = request(stores.profile(), u"queue"_s)[u"tracks"_s].toArray();
        QVERIFY(!rows.isEmpty());
        const auto first = rows.first().toObject();
        const auto keys = first[u"portable"_s].toObject();
        QCOMPARE(keys[u"occurrence_id"_s].toString(), occurrence);
        QCOMPARE(keys[u"recording_id"_s].toString(), QString::fromStdString(recording));
        const bool available = phase != u"blocked"_s;
        QCOMPARE(first[u"path"_s].toString(), available ? path : QString{});
        QCOMPARE(keys[u"file_id"_s].toString(), available ? QString::fromStdString((**file).handle.file) : QString{});

        const auto &env = runtime.client().environment();
        LibraryReader reader({env.libraryPath, env.playlistPath, env.historyPath, env.featuresPath}, selected);
        std::optional<Async::Result<LibraryReader::PlaylistSnapshot>> snapshot;
        reader.corePlaylists(reader.aliveToken(), 1, std::nullopt, true, [&](auto reply) { snapshot = std::move(reply); });
        QTRY_VERIFY(snapshot.has_value());
        muzaiten::test::NativeSignalSpy readerStopped(reader.stopped);
        reader.stop();
        QTRY_COMPARE_WITH_TIMEOUT(readerStopped.size(), 1, 10000);
        QVERIFY(snapshot->ok());
        QCOMPARE(snapshot->value->playlists.size(), std::size_t{1});
        const auto itemsIt = snapshot->value->items.find(snapshot->value->playlists.front().id);
        const auto items = itemsIt != snapshot->value->items.end() ? itemsIt->second : std::vector<PlaylistItem>{};
        const auto migrated = std::ranges::find(items, bound, &PlaylistItem::boundSourceId);
        QVERIFY(migrated != items.end());
        QCOMPARE(migrated->trackPath, available ? path.toStdString() : std::string{});
        QCOMPARE(migrated->status, available ? PlaylistItemStatus::Matched : PlaylistItemStatus::Missing);
        if (available) {
            const auto trackIt = snapshot->value->tracks.find(migrated->occurrenceId);
            const auto track = trackIt != snapshot->value->tracks.end() ? trackIt->second : Track{};
            QVERIFY(track.localCatalogue && track.localFile && track.hasUserRating);
            QCOMPARE(track.localCatalogue->recording, recording);
            QCOMPARE(track.effectiveRating0To100, -1);
        }

        const auto priorStarts = backend->starts.size();
        if (phase == u"saved"_s) {
            const auto named = core->savedQueues();
            QVERIFY(named && named->size() == 1 && named->front().occurrences.size() == 2);
            const auto &saved = named->front();
            QVERIFY(textMember(saved.occurrences.at(1).body, "recording") == recording);
            QVERIFY(textMember(saved.occurrences.at(1).body, "bound_to") == bound);
            auto *session = runtime.core().queueSession();
            const auto key = saved.id;
            const auto snapshot = session->queueSnapshotByKey(key);
            QVERIFY(!snapshot.empty());
            session->restoreSnapshot(snapshot, key, 1);
        } else {
            const auto reply = request(stores.profile(), u"queue-jump"_s, {{u"occurrence"_s, occurrence}});
            QVERIFY(!reply.isEmpty() && !reply.contains(u"error"_s));
        }
        if (available) {
            QTRY_COMPARE(backend->starts.sliced(priorStarts),
                         QList<QString>{QString::fromUtf8(QUrl::fromLocalFile(path).toEncoded())});
            const auto &playing = runtime.core().player()->currentTrack();
            if (phase == u"play"_s) QCOMPARE(playing.queueOccurrenceId, occurrence);
            QVERIFY(playing.localCatalogue && playing.hasUserRating);
            QCOMPARE(playing.localCatalogue->recording, QString::fromStdString(recording));
        } else {
            QVERIFY(runtime.drain());
            QVERIFY(backend->starts.isEmpty());
        }
        QVERIFY(runtime.shutdown());
    }
};

QTEST_GUILESS_MAIN(MigratedPlaybackTest)
#include "migrated_playback.moc"

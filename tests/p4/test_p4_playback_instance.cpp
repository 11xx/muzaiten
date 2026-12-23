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
#include "../AudioDeviceFixtures.h"

#include <QCoreApplication>
#include <QEventLoop>
#include <QScopeGuard>
#include "../NativeSignalSpy.h"
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QTimer>
#include <QtTest>

#include <memory>

using namespace muzaiten;
using namespace muzaiten::p4;

namespace {

Track makeLocalTrack(const QString &name, const QString &occurrenceId = {})
{
    Track t;
    t.path = QStringLiteral("/music/%1.flac").arg(name).toStdString();
    t.title = name.toStdString();
    t.artistName = "Artist";
    t.durationMs = 180000;
    t.queueOccurrenceId = occurrenceId.toStdString();
    return t;
}

Track makeDsdTrack(const QString &name, const QString &occurrenceId = {})
{
    Track t;
    t.path = QStringLiteral("/music/%1.dsf").arg(name).toStdString();
    t.title = name.toStdString();
    t.artistName = "DSD Artist";
    t.codec = "dsf";
    t.durationMs = 240000;
    t.queueOccurrenceId = occurrenceId.toStdString();
    return t;
}

Track makeServiceTrack(const QString &item, const QString &occurrenceId = {})
{
    Track t;
    t.path = MediaRef{"example.provider", item.toStdString()}.toUri();
    t.title = item.toStdString();
    t.artistName = "Service Artist";
    t.durationMs = 200000;
    t.extensionConnectionId = "conn-1";
    t.queueOccurrenceId = occurrenceId.toStdString();
    return t;
}

} // namespace

class P4PlaybackInstanceTest final : public QObject {
    Q_OBJECT

private:
    std::unique_ptr<QTemporaryDir> m_stateRoot;
    std::unique_ptr<RuntimeHost> m_host;
    std::unique_ptr<CoreClient> m_client;
    ContractFakeBackend *m_backend = nullptr;
    ManualClock m_clock{10000, 1700000000000LL};

    AppCore &core() const
    {
        AppCore *c = m_host->inlineRuntime();
        Q_ASSERT(c != nullptr);
        return *c;
    }

    PlayerCore &player() const { return *core().player(); }
    OutputController &output() const { return *core().outputController(); }

    SnapshotPublisher &publisher() const
    {
        SnapshotPublisher *p = m_host->inlinePublisher();
        Q_ASSERT(p != nullptr);
        return *p;
    }

    void flushEvents()
    {
        QCoreApplication::processEvents();
        QCoreApplication::processEvents();
    }

    bool drain(CoreClient &client)
    {
        bool done = false;
        QEventLoop loop;
        client.barrier(client.aliveToken(), [&done, &loop] {
            done = true;
            loop.quit();
        });
        if (!done) {
            QTimer::singleShot(5000, &loop, &QEventLoop::quit);
            loop.exec();
        }
        return done;
    }

    CommandReply submitAndAwait(CoreClient &client, CoreCommand cmd)
    {
        std::optional<CommandReply> received;
        QEventLoop loop;
        const Async::RequestId reqId = client.post(std::move(cmd));
        auto conn = client.commandFinished.connectScoped(
            [reqId, &received, &loop](const CommandReply &reply) {
                if (reply.request == reqId) {
                    received = reply;
                    loop.quit();
                }
            });
        if (!received.has_value()) {
            QTimer::singleShot(5000, &loop, &QEventLoop::quit);
            loop.exec();
        }
        conn.disconnect();
        Q_ASSERT(received.has_value());
        drain(client);
        return *received;
    }

private slots:
    void initTestCase()
    {
        m_stateRoot = std::make_unique<QTemporaryDir>();
        QVERIFY(m_stateRoot->isValid());
        qputenv("MUZAITEN_STATE_ROOT", m_stateRoot->path().toUtf8());

        m_host = std::make_unique<RuntimeHost>(RuntimeHost::Mode::Inline, [this]() -> PlaybackBackend * {
            m_backend = new ContractFakeBackend();
            return m_backend;
        });
        m_client = std::make_unique<CoreClient>(*m_host, std::string("desktop-1"));

        QString startupErr;
        QEventLoop startLoop;
        auto failConn = m_host->startupFailed.connectScoped(
                [&startupErr, &startLoop](const StartupStorage::Report &r) {
                    startupErr = QString::fromStdString(r.summary());
                    startLoop.quit();
                });
        auto readyConn = m_client->ready.connectScoped([&startLoop] {
            startLoop.quit();
        });

        m_host->setClock(m_clock.monotonicProvider());
        m_host->setStoreGeneration("gen-1");
        m_host->start(StoreGeneration::select());
        if (!m_client->isReady() && startupErr.isEmpty()) {
            QTimer::singleShot(10000, &startLoop, &QEventLoop::quit);
            startLoop.exec();
        }
        QVERIFY2(m_client->isReady(), qPrintable(startupErr));
        QVERIFY(drain(*m_client));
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
            QEventLoop stopLoop;
            auto stopConn = m_host->stopped.connectScoped([&stopped, &stopLoop](bool) {
                stopped = true;
                stopLoop.quit();
            });
            m_host->shutdown(std::chrono::milliseconds(5000));
            if (!stopped) {
                QTimer::singleShot(6000, &stopLoop, &QEventLoop::quit);
                stopLoop.exec();
            }
            QVERIFY(stopped);
        }
        m_client.reset();
        m_host.reset();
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
        QVERIFY(drain(*m_client));
    }

    // Injectable monotonic/wall clock seam on PlaybackSessionTracker (zero real sleeps).
    void sessionTrackerInjectableClockControlsAudibleAndGaplessTiming()
    {
        ManualClock clock{5000, 1750000000000LL};
        PlaybackSessionTracker tracker;
        tracker.setClock(clock.monotonicProvider(), clock.wallProvider());

        QVector<PlaybackSessionEvent> events;
        auto trackerConn = tracker.eventReady.connectScoped(
            [&events](const PlaybackSessionEvent &ev) { events.push_back(ev); });

        Track a = makeServiceTrack(QStringLiteral("clock-a"), QStringLiteral("occ-clock-a"));
        Track b = makeServiceTrack(QStringLiteral("clock-b"), QStringLiteral("occ-clock-b"));
        PlayableSource srcA;
        srcA.mediaPath = a.path;
        srcA.connectionId = "conn-1";
        PlayableSource srcB;
        srcB.mediaPath = b.path;
        srcB.connectionId = "conn-1";

        tracker.stage(a, srcA, true, 1);
        const auto durableA = tracker.prepareDurableStart();
        QCOMPARE(durableA.atMs, 1750000000000LL);
        QVERIFY(tracker.currentSessionId().empty()); // m_admitting keeps reporting session hidden
        tracker.publishDurableStart(durableA);
        QCOMPARE(tracker.currentSessionId(), durableA.sessionId);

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
                QVERIFY(ev.audibleMs >= 15000);
                QCOMPARE(ev.atMs, 1750000015000LL);
            }
        }
        QVERIFY(sawProgress);

        // Prospective gapless start inherits the injected wall clock.
        clock.advanceMs(500);
        const auto prospectiveB = tracker.prepareGaplessStart(b, srcB, 2);
        QCOMPARE(prospectiveB.atMs, clock.wallMs());
        QCOMPARE(prospectiveB.gaplessFrom, durableA.sessionId);

        // Gapless handoff baseline window honors ManualClock: trailing outgoing poll within 1500ms is ignored.
        tracker.gapless(b, srcB, 2, &prospectiveB);
        clock.advanceMs(400);
        tracker.sample(15900); // trailing outgoing position inside 1500ms window
        clock.advanceMs(200);
        tracker.sample(200); // successor baseline
        const int seeksAfterGapless = static_cast<int>(std::ranges::count_if(events, [](const auto &ev) {
            return ev.kind == PlaybackSessionEvent::Kind::Seeked;
        }));
        QCOMPARE(seeksAfterGapless, 0);
    }

    // I3 + I9: Cold-start synchronous minting BEFORE MediaResolver::resolve() and m_admitting.
    void mintsPlayInstanceAtAcceptedStartBeforeResolve()
    {
        ContractFakeMediaResolver resolver;
        resolver.autoResolve = false;
        resolver.requireAdmission = true;
        resolver.holdAdmissions = true;
        player().setMediaResolver(&resolver);
        const auto clearResolver = qScopeGuard([this] { player().setMediaResolver(nullptr); });
        m_backend->autoEmitFirstAudio = false;

        Track a = makeLocalTrack(QStringLiteral("track-a"), QStringLiteral("occ-a"));
        Track b = makeServiceTrack(QStringLiteral("cold-b"), QStringLiteral("occ-b"));
        Track c = makeLocalTrack(QStringLiteral("track-c"), QStringLiteral("occ-c"));
        player().resetQueue({a, b, c}, 0, -1, PlayerCore::QueueResetIntent::IntentionalReplace, {}, false);

        // Track A becomes audible (P1).
        player().playAt(0);
        const PlayInstanceId p1 = player().playInstanceId();
        QVERIFY(QString::fromStdString(p1).startsWith(QStringLiteral("play_instance_")));
        QCOMPARE(player().playInstanceState(), PlayInstanceState::Pending);
        QCOMPARE(player().timebaseSnapshot().rate, 0.0);
        m_backend->emitFirstAudio();
        m_backend->setPosition(45000);
        QCOMPARE(player().playInstanceId(), p1);
        QCOMPARE(player().playInstanceState(), PlayInstanceState::Audible);
        QCOMPARE(player().timebaseSnapshot().positionMs, qint64{45000});
        QCOMPARE(player().timebaseSnapshot().rate, 1.0);
        QVERIFY(drain(*m_client));
        QCOMPARE(m_client->player()->playInstanceId(), p1);
        QCOMPARE(m_client->player()->playInstanceState(), PlayInstanceState::Audible);

        // Issue cold extension playOccurrence(B) synchronously via RuntimeHost::admitCommand.
        CoreCommand playB;
        playB.kind = CoreCommand::Kind::PlayAt;
        playB.row.occurrenceId = "occ-b";
        const CommandAdmission adm = m_client->submit(std::move(playB));
        QVERIFY(adm.admitted());

        // Immediately after admission — BEFORE resolve() replies and BEFORE m_admitting starts:
        QCOMPARE(resolver.resolveCountByPurpose(ResolvePurpose::Play), 1);
        QCOMPARE(resolver.resolveRequests.last().purpose, ResolvePurpose::Play);
        QVERIFY(!resolver.resolveRequests.last().completed);
        QVERIFY(resolver.admissionRequests.isEmpty());
        QVERIFY(!player().sessionTracker()->isAdmitting());

        const PlayInstanceId p2 = player().playInstanceId();
        QVERIFY(!p2.empty());
        QVERIFY(p2 != p1);
        QCOMPARE(adm.playInstanceId, p2);
        QCOMPARE(player().playInstanceState(), PlayInstanceState::Pending);
        QCOMPARE(player().playInstanceOccurrenceId(), std::string("occ-b"));
        QVERIFY(player().currentPlaybackSessionId().empty());

        // Timebase for Pending B never leaks A's 45s position or invents audible time.
        const auto tbPending1 = player().timebaseSnapshot();
        QCOMPARE(tbPending1.playInstanceId, p2);
        QCOMPARE(tbPending1.occurrenceId, std::string("occ-b"));
        QCOMPARE(tbPending1.state, PlayInstanceState::Pending);
        QCOMPARE(tbPending1.positionMs, qint64{0});
        QCOMPARE(tbPending1.rate, 0.0);

        m_clock.advanceMs(5000);
        const auto tbPending2 = player().timebaseSnapshot();
        QCOMPARE(tbPending2.positionMs, qint64{0});
        QCOMPARE(tbPending2.rate, 0.0);

        QVERIFY(drain(*m_client));
        QCOMPARE(m_client->snapshot().playInstanceId, p2);
        QCOMPARE(m_client->snapshot().playInstanceState, PlayInstanceState::Pending);
        QCOMPARE(m_client->snapshot().timebase.positionMs, qint64{0});
        QCOMPARE(m_client->snapshot().timebase.rate, 0.0);

        // Delayed track-targeted commands naming P1 are refused while B is Pending.
        CoreCommand stalePause;
        stalePause.kind = CoreCommand::Kind::Pause;
        stalePause.expectedPlayInstanceId = p1;
        const auto stalePauseReply = submitAndAwait(*m_client, stalePause);
        QCOMPARE(stalePauseReply.status, Async::Status::Failed);
        QCOMPARE(stalePauseReply.error.code, QStringLiteral("stale-play-instance"));

        CoreCommand staleNext;
        staleNext.kind = CoreCommand::Kind::Next;
        staleNext.expectedPlayInstanceId = p1;
        const auto staleNextReply = submitAndAwait(*m_client, staleNext);
        QCOMPARE(staleNextReply.status, Async::Status::Failed);
        QCOMPARE(staleNextReply.error.code, QStringLiteral("stale-play-instance"));
        QCOMPARE(player().playInstanceId(), p2);

        // Track-targeted pause naming P2 targets Pending B cleanly.
        CoreCommand pauseP2;
        pauseP2.kind = CoreCommand::Kind::Pause;
        pauseP2.expectedPlayInstanceId = p2;
        QCOMPARE(submitAndAwait(*m_client, pauseP2).status, Async::Status::Ok);
        // Clear pending pause back to play via global transport so B finishes audible.
        CoreCommand globalPlay;
        globalPlay.kind = CoreCommand::Kind::Play;
        globalPlay.globalTransport = true;
        QCOMPARE(submitAndAwait(*m_client, globalPlay).status, Async::Status::Ok);
        QCOMPARE(player().playInstanceId(), p2);

        // Complete resolve(), hold admitPlayback (m_admitting == true).
        QVERIFY(resolver.completeResolve(resolver.resolveRequests.last().id));
        QCOMPARE(resolver.admissionRequests.size(), 1);
        QVERIFY(player().sessionTracker()->isAdmitting());
        QVERIFY(player().currentPlaybackSessionId().empty()); // reporting ID stays empty during m_admitting
        QCOMPARE(player().playInstanceId(), p2);
        QCOMPARE(player().playInstanceState(), PlayInstanceState::Pending);
        QCOMPARE(player().timebaseSnapshot().positionMs, qint64{0});
        QCOMPARE(player().timebaseSnapshot().rate, 0.0);

        // Complete admitPlayback -> durable reporting session ID is separate from P2; still Pending until firstAudio.
        QVERIFY(resolver.completeAdmission(0, true));
        QVERIFY(!player().currentPlaybackSessionId().empty());
        QVERIFY(player().currentPlaybackSessionId() != p2);
        QCOMPARE(player().playInstanceId(), p2);
        QCOMPARE(player().playInstanceState(), PlayInstanceState::Pending);

        // firstAudioRendered transitions P2 Pending -> Audible without changing ID.
        m_backend->emitFirstAudio();
        QCOMPARE(player().playInstanceId(), p2);
        QCOMPARE(player().playInstanceState(), PlayInstanceState::Audible);
        QCOMPARE(player().timebaseSnapshot().rate, 1.0);
        QVERIFY(drain(*m_client));
        QCOMPARE(m_client->snapshot().playInstanceId, p2);
        QCOMPARE(m_client->snapshot().playInstanceState, PlayInstanceState::Audible);
    }

    // I3: play_instance preserved identically while m_startGeneration increments across all recovery paths.
    void preservesPlayInstanceAcrossRevalidationAndWithdrawal()
    {
        ContractFakeMediaResolver resolver;
        resolver.autoResolve = false;
        resolver.requireAdmission = false;
        resolver.holdLeaseChecks = true;
        player().setMediaResolver(&resolver);
        const auto clearResolver = qScopeGuard([this] { player().setMediaResolver(nullptr); });
        m_backend->autoEmitFirstAudio = true;

        Track svc = makeServiceTrack(QStringLiteral("recover-1"), QStringLiteral("occ-rec"));
        player().resetQueue({svc}, 0, -1, PlayerCore::QueueResetIntent::IntentionalReplace, {}, false);
        player().playAt(0);
        QCOMPARE(resolver.resolveRequests.size(), 1);
        QVERIFY(resolver.completeResolve(resolver.resolveRequests.last().id, std::nullopt, m_clock.nowMs() + 300000));

        const PlayInstanceId p1 = player().playInstanceId();
        QVERIFY(!p1.empty());
        QCOMPARE(player().playInstanceState(), PlayInstanceState::Audible);
        m_backend->setPosition(30000);
        const std::string initialLease = player().activeSource().lease.leaseId;
        QVERIFY(!initialLease.empty());

        // (1) Lease invalidation + revalidateAndResumeActive().
        const quint64 genBeforeLease = player().startGeneration();
        resolver.fireLeaseInvalidated(QStringLiteral("example.provider"), QStringLiteral("conn-1"),
                                      QString::fromStdString(initialLease), QStringLiteral("revoked"));
        QVERIFY(player().startGeneration() > genBeforeLease);
        QCOMPARE(player().playInstanceId(), p1);
        QCOMPARE(player().timebaseSnapshot().rate, 0.0);
        QCOMPARE(resolver.resolveRequests.last().purpose, ResolvePurpose::Revalidate);
        QVERIFY(resolver.completeResolve(resolver.resolveRequests.last().id, std::nullopt, m_clock.nowMs() + 300000));
        QCOMPARE(player().playInstanceId(), p1);
        QCOMPARE(player().playInstanceState(), PlayInstanceState::Audible);
        QCOMPARE(player().timebaseSnapshot().rate, 1.0);
        QCOMPARE(player().timebaseSnapshot().positionMs, qint64{30000});

        // (2) withdrawPendingServiceSource() + recoverServiceSource() via play().
        const quint64 genBeforeWithdraw = player().startGeneration();
        m_backend->setSourceStartPending(true);
        resolver.fireLeaseInvalidated(QStringLiteral("example.provider"), QStringLiteral("conn-1"),
                                      QString::fromStdString(player().activeSource().lease.leaseId), QStringLiteral("revoked"));
        // Buffering/pending source gets withdrawn rather than starting a new play_instance.
        QCOMPARE(player().playInstanceId(), p1);
        QCOMPARE(player().timebaseSnapshot().rate, 0.0);
        m_backend->clearSourceStartPendingOverride();
        // Recover via play() (calls revalidateAndResumeActive on withdrawn position).
        player().play();
        QVERIFY(player().startGeneration() > genBeforeWithdraw);
        QVERIFY(resolver.completeResolve(resolver.resolveRequests.last().id, std::nullopt, m_clock.nowMs() + 300000));
        QCOMPARE(player().playInstanceId(), p1);
        QCOMPARE(player().playInstanceState(), PlayInstanceState::Audible);
        QCOMPARE(player().timebaseSnapshot().rate, 1.0);

        // (3) setQualityPolicy() in-place re-resolve while playing.
        const quint64 genBeforeQuality = player().startGeneration();
        QualityPolicy highQuality;
        highQuality.requested.codec = "flac";
        highQuality.requested.sampleRateHz = 96000;
        highQuality.requested.bitDepth = 24;
        player().setQualityPolicy(highQuality);
        QVERIFY(player().startGeneration() > genBeforeQuality);
        QCOMPARE(player().playInstanceId(), p1);
        QVERIFY(resolver.completeResolve(resolver.resolveRequests.last().id, std::nullopt, m_clock.nowMs() + 300000));
        QCOMPARE(player().playInstanceId(), p1);
        QCOMPARE(player().playInstanceState(), PlayInstanceState::Audible);

        // (4) Output switch (beginOutputSwitch / finishOutputSwitch via resumeCurrentAfterOutputSwitch).
        m_backend->setPosition(35000);
        player().resumeCurrentAfterOutputSwitch(0, 35000, /*playing=*/true);
        QCOMPARE(player().playInstanceId(), p1);
        QCOMPARE(player().playInstanceState(), PlayInstanceState::Audible);
        QCOMPARE(player().timebaseSnapshot().positionMs, qint64{35000});
        QCOMPARE(player().timebaseSnapshot().rate, 1.0);

        // (5) Ordinary pause/resume + long-pause lease revalidation via ManualClock.
        player().pause();
        QCOMPARE(player().playInstanceId(), p1);
        QCOMPARE(player().playInstanceState(), PlayInstanceState::Paused);
        QCOMPARE(player().timebaseSnapshot().rate, 0.0);

        // Advance ManualClock past long-pause threshold (60s) -> play() triggers checkLease -> fail -> revalidate.
        m_clock.advanceMs(75000);
        const quint64 genBeforeLongPause = player().startGeneration();
        player().play();
        QCOMPARE(resolver.leaseCheckRequests.size(), 1);
        QCOMPARE(player().playInstanceId(), p1);
        QVERIFY(resolver.completeLeaseCheck(resolver.leaseCheckRequests.last().id, /*ok=*/false));
        QVERIFY(player().startGeneration() > genBeforeLongPause);
        QVERIFY(resolver.completeResolve(resolver.resolveRequests.last().id, std::nullopt, m_clock.nowMs() + 300000));
        QCOMPARE(player().playInstanceId(), p1);
        QCOMPARE(player().playInstanceState(), PlayInstanceState::Audible);
        QCOMPARE(player().timebaseSnapshot().rate, 1.0);
    }

    // I3 + I9: Replay & RepeatMode::One mint a NEW play_instance while keeping occurrence_id identical.
    void mintsNewPlayInstanceOnReplayAndRepeatOne()
    {
        Track a = makeLocalTrack(QStringLiteral("replay-a"), QStringLiteral("occ-replay-a"));
        player().resetQueue({a}, 0, -1, PlayerCore::QueueResetIntent::IntentionalReplace, {}, false);

        player().playAt(0);
        const PlayInstanceId p1 = player().playInstanceId();
        QVERIFY(!p1.empty());
        QCOMPARE(player().playInstanceOccurrenceId(), std::string("occ-replay-a"));
        QCOMPARE(player().playInstanceState(), PlayInstanceState::Audible);

        // Explicit replay of same occurrence mints P2 != P1 with identical occurrence_id.
        player().playAt(0);
        const PlayInstanceId p2 = player().playInstanceId();
        QVERIFY(!p2.empty());
        QVERIFY(p2 != p1);
        QCOMPARE(player().playInstanceOccurrenceId(), std::string("occ-replay-a"));

        // Stale command referencing P1 is refused cleanly.
        CoreCommand staleP1;
        staleP1.kind = CoreCommand::Kind::Pause;
        staleP1.expectedPlayInstanceId = p1;
        const auto r1 = submitAndAwait(*m_client, staleP1);
        QCOMPARE(r1.status, Async::Status::Failed);
        QCOMPARE(r1.error.code, QStringLiteral("stale-play-instance"));

        // RepeatMode::One wrap mints P3 != P2 with identical occurrence_id.
        player().setRepeatMode(RepeatMode::One);
        m_backend->triggerFinished();
        const PlayInstanceId p3 = player().playInstanceId();
        QVERIFY(!p3.empty());
        QVERIFY(p3 != p2);
        QVERIFY(p3 != p1);
        QCOMPARE(player().playInstanceOccurrenceId(), std::string("occ-replay-a"));
        QCOMPARE(player().playInstanceState(), PlayInstanceState::Audible);

        // Stale command referencing P2 is refused; command referencing P3 succeeds.
        CoreCommand staleP2;
        staleP2.kind = CoreCommand::Kind::Seek;
        staleP2.number = 5000;
        staleP2.expectedPlayInstanceId = p2;
        const auto r2 = submitAndAwait(*m_client, staleP2);
        QCOMPARE(r2.status, Async::Status::Failed);
        QCOMPARE(r2.error.code, QStringLiteral("stale-play-instance"));

        CoreCommand validP3;
        validP3.kind = CoreCommand::Kind::Seek;
        validP3.number = 5000;
        validP3.expectedPlayInstanceId = p3;
        const auto r3 = submitAndAwait(*m_client, validP3);
        QCOMPARE(r3.status, Async::Status::Ok);
        QCOMPARE(m_backend->position(), qint64{5000});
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
        const auto clearResolver = qScopeGuard([this] { player().setMediaResolver(nullptr); });
        m_backend->autoEmitFirstAudio = true;
        m_backend->allowServiceHandoff = true;
        m_backend->setDuration(200000);

        QVector<PlaybackSessionEvent> sessionEvents;
        auto sessionConn = player().playbackSessionEvent.connectScoped(
            [&sessionEvents](const PlaybackSessionEvent &ev) { sessionEvents.push_back(ev); });

        Track a = makeServiceTrack(QStringLiteral("gap-a"), QStringLiteral("occ-gap-a"));
        Track b = makeServiceTrack(QStringLiteral("gap-b"), QStringLiteral("occ-gap-b"));
        Track c = makeServiceTrack(QStringLiteral("gap-c"), QStringLiteral("occ-gap-c"));
        player().resetQueue({a, b, c}, 0, -1, PlayerCore::QueueResetIntent::IntentionalReplace, {}, false);

        // Start A -> P1 (Audible), triggers PrepareNext resolve for B.
        player().playAt(0);
        QCOMPARE(resolver.resolveRequests.size(), 1);
        QVERIFY(resolver.completeResolve(resolver.resolveRequests.last().id, std::nullopt, m_clock.nowMs() + 300000));
        const PlayInstanceId p1 = player().playInstanceId();
        const std::string sessionA = player().currentPlaybackSessionId();
        QVERIFY(!p1.empty());
        QVERIFY(!sessionA.empty());
        QVERIFY(p1 != sessionA);
        const quint64 mintCountAfterA = player().playInstanceMintCount();

        // Complete PrepareNext resolve for B.
        QCOMPARE(resolver.resolveRequests.size(), 2);
        QCOMPARE(resolver.resolveRequests.last().purpose, ResolvePurpose::PrepareNext);
        QVERIFY(resolver.completeResolve(resolver.resolveRequests.last().id, std::nullopt, m_clock.nowMs() + 300000));
        const std::string leaseB = player().preparedSource().lease.leaseId;
        QVERIFY(!leaseB.empty());
        QCOMPARE(player().playInstanceMintCount(), mintCountAfterA);
        QCOMPARE(player().playInstanceId(), p1);

        // Advance A near end (remaining <= 8000ms) -> arms service handoff & submits prospective durable start for B.
        m_backend->setPosition(195000);
        QVERIFY(player().hasArmedServiceHandoff());
        QVERIFY(m_backend->handoffArmed);
        QCOMPARE(player().playInstanceMintCount(), mintCountAfterA); // ZERO play_instance minted at arming!
        QCOMPARE(player().playInstanceId(), p1);
        QCOMPARE(resolver.admissionRequests.size(), 2); // A + prospective B
        const std::string prospectiveSessionB = resolver.admissionRequests.last().event.sessionId;
        QVERIFY(!prospectiveSessionB.empty());
        QCOMPARE(resolver.admissionRequests.last().event.gaplessFrom, sessionA);

        // Unrelated tail append preserves armed handoff, prepared lease, and opening key (I11).
        const int prepareResolvesBeforeAppend = resolver.resolveCountByPurpose(ResolvePurpose::PrepareNext);
        player().appendTracks({makeServiceTrack(QStringLiteral("gap-tail"), QStringLiteral("occ-gap-tail"))});
        QVERIFY(player().hasArmedServiceHandoff());
        QCOMPARE(player().preparedSource().lease.leaseId, leaseB);
        QCOMPARE(resolver.resolveCountByPurpose(ResolvePurpose::PrepareNext), prepareResolvesBeforeAppend);
        QCOMPARE(player().playInstanceMintCount(), mintCountAfterA);

        // Disarming handoff by removing B leaves ZERO orphan play_instance and cleanly settles prospective report!
        player().removeRows({1});
        QVERIFY(!player().hasArmedServiceHandoff());
        QCOMPARE(player().playInstanceMintCount(), mintCountAfterA);
        QCOMPARE(player().playInstanceId(), p1);
        const bool settledProspectiveB = std::ranges::any_of(sessionEvents, [&](const PlaybackSessionEvent &ev) {
            return ev.sessionId == prospectiveSessionB
                && ev.kind == PlaybackSessionEvent::Kind::Ended
                && ev.endReason == PlaybackSessionEvent::EndReason::Replaced;
        });
        QVERIFY(settledProspectiveB);

        // PrepareNext now prepares C (shifted into index 1); arm handoff for C.
        QCOMPARE(resolver.resolveRequests.last().purpose, ResolvePurpose::PrepareNext);
        QCOMPARE(resolver.resolveRequests.last().track.queueOccurrenceId, std::string("occ-gap-c"));
        QVERIFY(resolver.completeResolve(resolver.resolveRequests.last().id, std::nullopt, m_clock.nowMs() + 300000));
        m_backend->setPosition(196000);
        QVERIFY(player().hasArmedServiceHandoff());
        QCOMPARE(player().playInstanceMintCount(), mintCountAfterA); // Still zero minted before commit!

        // Commit gapless advance via preparedTrackStarted() -> mints P4 at commit!
        const std::string prospectiveSessionC = resolver.admissionRequests.last().event.sessionId;
        sessionEvents.clear();
        m_backend->triggerPreparedTrackStarted();

        const PlayInstanceId p4 = player().playInstanceId();
        QVERIFY(!p4.empty());
        QVERIFY(p4 != p1);
        QCOMPARE(player().playInstanceMintCount(), mintCountAfterA + 1);
        QCOMPARE(player().playInstanceState(), PlayInstanceState::Audible);
        QCOMPARE(player().playInstanceOccurrenceId(), std::string("occ-gap-c"));
        QCOMPARE(player().currentPlaybackSessionId(), prospectiveSessionC);
        QVERIFY(p4 != prospectiveSessionC);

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
        QVERIFY(endedANatural);
        QVERIFY(startedCGapless);
    }

    // I11: Derived queue replacement retaining active + successor preserves armed handoff, lease & play_instance.
    void derivedReplacementRetainingActivePreservesHandoffAndLease()
    {
        ContractFakeMediaResolver resolver;
        resolver.autoResolve = false;
        resolver.requireAdmission = true;
        resolver.holdAdmissions = false;
        player().setMediaResolver(&resolver);
        const auto clearResolver = qScopeGuard([this] { player().setMediaResolver(nullptr); });
        m_backend->autoEmitFirstAudio = true;
        m_backend->allowServiceHandoff = true;
        m_backend->setDuration(200000);

        Track a = makeServiceTrack(QStringLiteral("der-a"), QStringLiteral("occ-der-a"));
        Track b = makeServiceTrack(QStringLiteral("der-b"), QStringLiteral("occ-der-b"));
        Track c = makeServiceTrack(QStringLiteral("der-c"), QStringLiteral("occ-der-c"));
        Track d = makeServiceTrack(QStringLiteral("der-d"), QStringLiteral("occ-der-d"));
        player().resetQueue({a, b, c}, 0, -1, PlayerCore::QueueResetIntent::IntentionalReplace, {}, false);

        player().playAt(0);
        QVERIFY(resolver.completeResolve(resolver.resolveRequests.last().id, std::nullopt, m_clock.nowMs() + 300000));
        QVERIFY(resolver.completeResolve(resolver.resolveRequests.last().id, std::nullopt, m_clock.nowMs() + 300000));
        m_backend->setPosition(195000);
        QVERIFY(player().hasArmedServiceHandoff());

        const PlayInstanceId p1 = player().playInstanceId();
        const std::string leaseB = player().preparedSource().lease.leaseId;
        const int resolvesBefore = resolver.resolveRequests.size();
        const Async::Revision qRev = player().queueRevision();

        CoreCommand derived;
        derived.kind = CoreCommand::Kind::ReplaceQueueDerived;
        derived.tracks = {a, b, d};
        derived.expectedQueueRevision = qRev;
        derived.resetIntent = PlayerCore::QueueResetIntent::DerivedEdit;
        const auto reply = submitAndAwait(*m_client, derived);
        QCOMPARE(reply.status, Async::Status::Ok);

        QCOMPARE(player().playInstanceId(), p1);
        QVERIFY(player().hasArmedServiceHandoff());
        QCOMPARE(player().preparedSource().lease.leaseId, leaseB);
        QCOMPARE(resolver.resolveRequests.size(), resolvesBefore);
    }

    // I9: Track-targeted commands refuse stale play_instance while global hardware transport stays accepted.
    void playInstanceFenceRefusesStaleSessionAllowsGlobal()
    {
        Track a = makeLocalTrack(QStringLiteral("fence-a"), QStringLiteral("occ-fence-a"));
        Track b = makeLocalTrack(QStringLiteral("fence-b"), QStringLiteral("occ-fence-b"));
        Track c = makeLocalTrack(QStringLiteral("fence-c"), QStringLiteral("occ-fence-c"));
        player().resetQueue({a, b, c}, 0, -1, PlayerCore::QueueResetIntent::IntentionalReplace, {}, false);

        player().playAt(0);
        const PlayInstanceId p1 = player().playInstanceId();
        player().playAt(1);
        const PlayInstanceId p2 = player().playInstanceId();
        QVERIFY(p1 != p2);
        QVERIFY(drain(*m_client));
        m_backend->resetCallCounters();

        // Stale pause, next, and seek targeting P1 all refuse cleanly with zero backend side effects.
        {
            CoreCommand cmd{.kind = CoreCommand::Kind::Pause};
            cmd.expectedPlayInstanceId = p1;
            const auto r = submitAndAwait(*m_client, cmd);
            QCOMPARE(r.status, Async::Status::Failed);
            QCOMPARE(r.error.code, QStringLiteral("stale-play-instance"));
        }
        {
            CoreCommand cmd{.kind = CoreCommand::Kind::Next};
            cmd.expectedPlayInstanceId = p1;
            const auto r = submitAndAwait(*m_client, cmd);
            QCOMPARE(r.status, Async::Status::Failed);
            QCOMPARE(r.error.code, QStringLiteral("stale-play-instance"));
        }
        {
            CoreCommand cmd{.kind = CoreCommand::Kind::Seek};
            cmd.number = 12000;
            cmd.expectedPlayInstanceId = p1;
            const auto r = submitAndAwait(*m_client, cmd);
            QCOMPARE(r.status, Async::Status::Failed);
            QCOMPARE(r.error.code, QStringLiteral("stale-play-instance"));
        }
        QCOMPARE(m_backend->pauseCalls, 0);
        QCOMPARE(m_backend->seekCalls, 0);
        QCOMPARE(player().queueIndex(), 1);
        QCOMPARE(player().playInstanceId(), p2);

        // Track-targeted seek & pause targeting active P2 succeed.
        {
            CoreCommand cmd{.kind = CoreCommand::Kind::Seek};
            cmd.number = 12000;
            cmd.expectedPlayInstanceId = p2;
            QCOMPARE(submitAndAwait(*m_client, cmd).status, Async::Status::Ok);
            QCOMPARE(m_backend->position(), qint64{12000});
        }
        {
            CoreCommand cmd{.kind = CoreCommand::Kind::Pause};
            cmd.expectedPlayInstanceId = p2;
            QCOMPARE(submitAndAwait(*m_client, cmd).status, Async::Status::Ok);
            QCOMPARE(player().playInstanceState(), PlayInstanceState::Paused);
        }

        // Expressly global hardware transport (`globalTransport = true`) succeeds without play_instance fence.
        {
            CoreCommand cmd{.kind = CoreCommand::Kind::Play};
            cmd.globalTransport = true;
            QCOMPARE(submitAndAwait(*m_client, cmd).status, Async::Status::Ok);
            QCOMPARE(player().playInstanceState(), PlayInstanceState::Audible);
        }
        {
            CoreCommand cmd{.kind = CoreCommand::Kind::Next};
            cmd.globalTransport = true;
            QCOMPARE(submitAndAwait(*m_client, cmd).status, Async::Status::Ok);
            QCOMPARE(player().queueIndex(), 2);
            QVERIFY(player().playInstanceId() != p2);
        }

        // After stop(), ended play_instance is no longer addressable by track-targeted commands.
        const PlayInstanceId p3 = player().playInstanceId();
        player().stop();
        QCOMPARE(player().playInstanceState(), PlayInstanceState::Ended);
        {
            CoreCommand cmd{.kind = CoreCommand::Kind::Seek};
            cmd.number = 3000;
            cmd.expectedPlayInstanceId = p3;
            const auto r = submitAndAwait(*m_client, cmd);
            QCOMPARE(r.status, Async::Status::Failed);
            QCOMPARE(r.error.code, QStringLiteral("stale-play-instance"));
        }
    }

    // I3: Buffering and terminal continuation stall immediately publish rate=0.0 without extrapolating position.
    void timebasePublishesActualPositionAndZeroRateOnStall()
    {
        ContractFakeMediaResolver resolver;
        resolver.autoResolve = true;
        resolver.requireAdmission = false;
        player().setMediaResolver(&resolver);
        const auto clearResolver = qScopeGuard([this] { player().setMediaResolver(nullptr); });
        m_backend->autoEmitFirstAudio = true;

        Track svc = makeServiceTrack(QStringLiteral("stall-track"), QStringLiteral("occ-stall"));
        player().resetQueue({svc}, 0, -1, PlayerCore::QueueResetIntent::IntentionalReplace, {}, false);
        player().playAt(0);

        const PlayInstanceId p1 = player().playInstanceId();
        m_backend->setPosition(22500);
        QCOMPARE(player().timebaseSnapshot().playInstanceId, p1);
        QCOMPARE(player().timebaseSnapshot().occurrenceId, QStringLiteral("occ-stall"));
        QCOMPARE(player().timebaseSnapshot().positionMs, qint64{22500});
        QCOMPARE(player().timebaseSnapshot().rate, 1.0);

        // Buffering immediately publishes rate = 0.0 without extrapolating position across clock advance.
        muzaiten::test::NativeSignalSpy tbSpy(player().timebaseChanged);
        m_backend->setBuffering(true);
        QVERIFY(tbSpy.size() >= 1);
        const auto tbBuffering = player().timebaseSnapshot();
        QCOMPARE(tbBuffering.playInstanceId, p1);
        QCOMPARE(tbBuffering.occurrenceId, QStringLiteral("occ-stall"));
        QCOMPARE(tbBuffering.positionMs, qint64{22500});
        QCOMPARE(tbBuffering.rate, 0.0);

        m_clock.advanceMs(15000);
        QCOMPARE(player().timebaseSnapshot().positionMs, qint64{22500});
        QCOMPARE(player().timebaseSnapshot().rate, 0.0);

        // Resuming restores rate = 1.0.
        m_backend->setBuffering(false);
        QCOMPARE(player().timebaseSnapshot().rate, 1.0);
        QCOMPARE(player().timebaseSnapshot().positionMs, qint64{22500});

        // Terminal continuation stall (two stalls at the same spot exhausts recovery -> terminal).
        m_backend->emitContinuationStalled(true); // recovery attempt 1 (auto-resolves)
        m_backend->setPosition(22500);
        tbSpy.clear();
        m_backend->emitContinuationStalled(true); // same-spot repeat -> terminal stall!
        QVERIFY(!player().playbackStallReason().empty());
        QVERIFY(tbSpy.size() >= 1);
        const auto tbTerminal = player().timebaseSnapshot();
        QCOMPARE(tbTerminal.playInstanceId, p1);
        QCOMPARE(tbTerminal.occurrenceId, std::string("occ-stall"));
        QCOMPARE(tbTerminal.positionMs, qint64{22500});
        QCOMPARE(tbTerminal.rate, 0.0);

        // Advancing ManualClock never extrapolates stalled position.
        m_clock.advanceMs(20000);
        QCOMPARE(player().timebaseSnapshot().positionMs, qint64{22500});
        QCOMPARE(player().timebaseSnapshot().rate, 0.0);
        QVERIFY(drain(*m_client));
        QCOMPARE(m_client->snapshot().timebase.rate, 0.0);
        QCOMPARE(m_client->snapshot().timebase.positionMs, qint64{22500});
        QCOMPARE(m_client->snapshot().timebase.playInstanceId, p1);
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
        const auto clearResolver = qScopeGuard([this] { player().setMediaResolver(nullptr); });
        m_backend->autoEmitFirstAudio = false;

        Track a = makeLocalTrack(QStringLiteral("m-a"), QStringLiteral("occ-m-a"));
        Track b = makeServiceTrack(QStringLiteral("m-b"), QStringLiteral("occ-m-b"));
        Track c = makeServiceTrack(QStringLiteral("m-c"), QStringLiteral("occ-m-c"));
        Track d = makeServiceTrack(QStringLiteral("m-d"), QStringLiteral("occ-m-d"));
        player().resetQueue({a, b, c, d}, 0, -1, PlayerCore::QueueResetIntent::IntentionalReplace, {}, false);
        QVERIFY(drain(*m_client));

        // Subscribed interactive client tracks exact causal arrival order of snapshots vs milestones.
        struct OrderedDelivery {
            bool isSnapshot = false;
            Async::Revision revision = 0;
            CommandMilestone milestone{};
        };
        QVector<OrderedDelivery> subscribedLog;
        Async::Revision lastSubscribedRev = 0;
        auto snapConn = m_client->snapshotChanged.connectScoped(
            [&subscribedLog, &lastSubscribedRev](const PlayerSnapshot &snap) {
                lastSubscribedRev = snap.revision;
                subscribedLog.push_back({true, snap.revision, {}});
            });
        auto msConn = m_client->commandMilestone.connectScoped(
            [&subscribedLog, &lastSubscribedRev](const CommandMilestone &ms) {
                // Covering state publication MUST already be observed on subscribed channel!
                QVERIFY2(lastSubscribedRev >= ms.effectWatermark,
                         qPrintable(QStringLiteral("Observed snapshot rev %1 < milestone watermark %2")
                                        .arg(lastSubscribedRev).arg(ms.effectWatermark)));
                subscribedLog.push_back({false, ms.effectWatermark, ms});
            });

        // Unsubscribed / paged client holds a stalled page read on FaultInjectingTransport.
        CoreClient pagedClient(*m_host, std::string("paged-agent"));
        pagedClient.setStateSubscribed(false);
        FaultInjectingTransport pagedTransport(QStringLiteral("gen-1"));
        pagedTransport.setRowPageLatencyEnabled(true);
        pagedTransport.seedRow(QStringLiteral("occ-m-b"), b);
        const auto stalledPage = pagedTransport.fetchRow(QStringLiteral("occ-m-b"));
        QCOMPARE(stalledPage.state, muzaiten::projections::RowState::Pending);
        QCOMPARE(pagedTransport.pendingTicketCount(), 1);

        int pagedSnapshotCount = 0;
        QVector<CommandMilestone> pagedMilestones;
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
        QVERIFY(admB.admitted());
        QCOMPARE(admB.commandId, quint64{101});
        QCOMPARE(admB.atEpoch, epochBefore);
        QVERIFY(!admB.playInstanceId.empty());
        QCOMPARE(resolver.resolveRequests.size(), 1);
        QVERIFY(!resolver.resolveRequests.first().completed);

        // Flush events: Executed milestone arrives after covering snapshot (P2 Pending) and unblocked on paged client.
        flushEvents();
        QCOMPARE(pagedSnapshotCount, 0);
        QCOMPARE(pagedTransport.pendingTicketCount(), 1); // page read still stalled!
        QCOMPARE(pagedMilestones.size(), 1);
        QCOMPARE(pagedMilestones.last().commandId, quint64{101});
        QCOMPARE(pagedMilestones.last().stage, CommandMilestone::Stage::Executed);
        QVERIFY(pagedMilestones.last().effectWatermark > epochBefore);
        QCOMPARE(m_client->snapshot().playInstanceId, admB.playInstanceId);
        QCOMPARE(m_client->snapshot().playInstanceState, PlayInstanceState::Pending);
        const Async::Revision wExecuted = pagedMilestones.last().effectWatermark;

        // Complete resolve(), then commit admitPlayback -> Durable milestone arrives.
        QVERIFY(resolver.completeResolve(resolver.resolveRequests.last().id));
        flushEvents();
        QCOMPARE(pagedMilestones.size(), 1); // Still awaiting admitPlayback commit!
        QVERIFY(resolver.completeAdmission(0, true));
        flushEvents();
        QCOMPARE(pagedMilestones.size(), 2);
        QCOMPARE(pagedMilestones.last().commandId, quint64{101});
        QCOMPARE(pagedMilestones.last().stage, CommandMilestone::Stage::Durable);
        QVERIFY(!pagedMilestones.last().reportingSessionId.empty());
        QVERIFY(pagedMilestones.last().effectWatermark >= wExecuted);
        const Async::Revision wDurable = pagedMilestones.last().effectWatermark;

        // Emit firstAudioRendered -> FirstAudible milestone arrives after covering Audible snapshot.
        m_backend->emitFirstAudio();
        flushEvents();
        QCOMPARE(pagedMilestones.size(), 3);
        QCOMPARE(pagedMilestones.last().commandId, quint64{101});
        QCOMPARE(pagedMilestones.last().stage, CommandMilestone::Stage::FirstAudible);
        QVERIFY(pagedMilestones.last().effectWatermark >= wDurable);
        QCOMPARE(m_client->snapshot().playInstanceState, PlayInstanceState::Audible);
        QCOMPARE(pagedTransport.pendingTicketCount(), 1); // Delivered without waiting on stalled page!

        // Superseded milestone: start C (cmd 102), supersede with D (cmd 103) while C is Pending.
        CoreCommand playC;
        playC.kind = CoreCommand::Kind::PlayAt;
        playC.row.occurrenceId = "occ-m-c";
        playC.envelope.commandId = 102;
        const CommandAdmission admC = m_client->submit(std::move(playC));
        QVERIFY(admC.admitted());
        flushEvents();

        CoreCommand playD;
        playD.kind = CoreCommand::Kind::PlayAt;
        playD.row.occurrenceId = "occ-m-d";
        playD.envelope.commandId = 103;
        const CommandAdmission admD = m_client->submit(std::move(playD));
        QVERIFY(admD.admitted());
        flushEvents();

        const bool sawSupersededC = std::ranges::any_of(pagedMilestones, [&](const CommandMilestone &ms) {
            return ms.commandId == 102
                && ms.stage == CommandMilestone::Stage::Superseded
                && ms.playInstanceId == admC.playInstanceId
                && ms.supersededByPlayInstanceId == admD.playInstanceId
                && ms.supersededByCommandId == 103;
        });
        QVERIFY(sawSupersededC);

        // Failed milestone: fail resolve for D (cmd 103).
        QVERIFY(resolver.failResolve(resolver.resolveRequests.last().id,
                                     {"upstream_unavailable", "Stream unavailable"}));
        flushEvents();
        const bool sawFailedD = std::ranges::any_of(pagedMilestones, [&](const CommandMilestone &ms) {
            return ms.commandId == 103
                && ms.stage == CommandMilestone::Stage::Failed
                && ms.playInstanceId == admD.playInstanceId
                && ms.error.code == QStringLiteral("upstream_unavailable");
        });
        QVERIFY(sawFailedD);
    }

    // I13: DSD takeover prompt carries unique request_id, monotonic deadline_ms, safe default = decline,
    // zero per-second SnapshotPublisher countdown churn, and deterministic ManualClock expiry.
    void promptCarriesMonotonicDeadlineAndSafeDefault()
    {
        FakeAudioGraph graph;
        graph.cards = {{42, 3, QStringLiteral("alsa_card.dsd"), QStringLiteral("Reference DAC"), true, true}};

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

        Track dsd = makeDsdTrack(QStringLiteral("sonata"), QStringLiteral("occ-dsd-1"));
        Track pcm = makeLocalTrack(QStringLiteral("after-dsd"), QStringLiteral("occ-pcm-after"));
        player().resetQueue({dsd, pcm}, 0, -1, PlayerCore::QueueResetIntent::IntentionalReplace, {}, false);
        QVERIFY(drain(*m_client));

        const qint64 openedAtMs = m_clock.nowMs();
        player().playAt(0);
        QVERIFY(drain(*m_client));

        const auto prompt = m_client->snapshot().activePrompt;
        QVERIFY(prompt.has_value());
        QVERIFY(prompt->requestId != 0);
        QCOMPARE(prompt->kind, RuntimePrompt::Kind::DsdTakeover);
        QCOMPARE(prompt->deviceLabel, QStringLiteral("Reference DAC"));
        QCOMPARE(prompt->deadlineMonotonicMs, openedAtMs + 10000);
        QCOMPARE(prompt->defaultAction, RuntimePrompt::Action::Decline);
        QVERIFY(prompt->allowsTier(ClientAccessTier::Interactive));
        QVERIFY(!prompt->allowsTier(ClientAccessTier::Semantic));
        QCOMPARE(m_client->snapshot().takeoverRequestId, prompt->requestId);
        QCOMPARE(m_client->snapshot().takeoverDeadlineMonotonicMs, openedAtMs + 10000);

        // Zero per-second SnapshotPublisher churn across 9 seconds of ManualClock advance!
        muzaiten::test::NativeSignalSpy pubSpy(publisher().snapshotChanged);
        for (int sec = 1; sec <= 9; ++sec) {
            m_clock.advanceMs(1000);
            QVERIFY(!m_host->pollPromptDeadlines());
            flushEvents();
        }
        QCOMPARE(pubSpy.size(), 0);
        QCOMPARE(output().takeoverRequestId(), prompt->requestId);

        // Advancing ManualClock past deadline deterministically applies safe default = decline (zero sleeps!).
        m_clock.advanceMs(1000);
        QVERIFY(m_host->pollPromptDeadlines());
        QVERIFY(drain(*m_client));

        QCOMPARE(output().takeoverRequestId(), quint64{0});
        QVERIFY(!m_client->snapshot().activePrompt.has_value());
        QVERIFY(!player().pendingDsdTakeoverRequest().has_value());
        // Declining DSD skipped forward to the PCM track.
        QCOMPARE(player().currentOccurrenceId(), std::string("occ-pcm-after"));
    }

    // I13: First authorized interactive client wins; second interactive responder gets already-resolved;
    // semantic-tier agent gets unauthorized-tier without closing the prompt.
    void firstAuthorizedResponseWinsSecondGetsAlreadyResolved()
    {
        FakeAudioGraph graph;
        graph.cards = {{42, 3, QStringLiteral("alsa_card.dsd"), QStringLiteral("Reference DAC"), true, true}};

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

        Track dsd = makeDsdTrack(QStringLiteral("concerto"), QStringLiteral("occ-dsd-2"));
        player().resetQueue({dsd}, 0, -1, PlayerCore::QueueResetIntent::IntentionalReplace, {}, false);
        player().playAt(0);
        QVERIFY(drain(*m_client));

        const quint64 reqId = output().takeoverRequestId();
        QVERIFY(reqId != 0);

        // Semantic-tier agent responds first -> refused (`unauthorized-tier`), prompt stays open!
        {
            CoreCommand cmd{.kind = CoreCommand::Kind::ResolveDsdTakeover};
            cmd.number = static_cast<qint64>(reqId);
            cmd.flag = true;
            const CommandAdmission adm = semanticAgent.submit(std::move(cmd));
            QVERIFY(!adm.admitted());
            QCOMPARE(adm.error.code, QStringLiteral("unauthorized-tier"));
            QCOMPARE(output().takeoverRequestId(), reqId);
        }

        // Interactive Client A responds first -> accepted & resolves prompt!
        {
            CoreCommand cmd{.kind = CoreCommand::Kind::ResolveDsdTakeover};
            cmd.number = static_cast<qint64>(reqId);
            cmd.flag = true;
            const CommandAdmission adm = m_client->submit(std::move(cmd));
            QVERIFY(adm.admitted());
            QCOMPARE(output().takeoverRequestId(), quint64{0});
        }

        // Interactive Client B responds second for same request_id -> already-resolved!
        {
            CoreCommand cmd{.kind = CoreCommand::Kind::ResolveDsdTakeover};
            cmd.number = static_cast<qint64>(reqId);
            cmd.flag = false;
            const CommandAdmission adm = clientB.submit(std::move(cmd));
            QVERIFY(!adm.admitted());
            QCOMPARE(adm.error.code, QStringLiteral("already-resolved"));
        }

        // Confirm DSD track started playing after Client A's acceptance.
        QCOMPARE(player().playInstanceState(), PlayInstanceState::Audible);
        QCOMPARE(player().currentOccurrenceId(), std::string("occ-dsd-2"));
    }

    // I13: Headless / semantic-tier agent only -> agent approval refused (`unauthorized-tier`) and
    // safe default (`decline`) applies at deadline (and immediately when interactive frontend detaches).
    void semanticAgentRefusedAndHeadlessDefaultsAtDeadline()
    {
        FakeAudioGraph graph;
        graph.cards = {{42, 3, QStringLiteral("alsa_card.dsd"), QStringLiteral("Reference DAC"), true, true}};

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

        Track dsd = makeDsdTrack(QStringLiteral("headless-dsd"), QStringLiteral("occ-h-dsd"));
        Track pcm = makeLocalTrack(QStringLiteral("headless-pcm"), QStringLiteral("occ-h-pcm"));
        headlessPlayer.resetQueue({dsd, pcm}, 0, -1, PlayerCore::QueueResetIntent::IntentionalReplace, {}, false);
        headlessPlayer.playAt(0);

        const quint64 reqId = headlessOutput.takeoverRequestId();
        QVERIFY(reqId != 0);
        QVERIFY(headlessOutput.activePrompt().has_value());
        QCOMPARE(headlessOutput.activePrompt()->defaultAction, RuntimePrompt::Action::Decline);

        // Semantic agent tries to approve -> unauthorized-tier, prompt remains pending.
        const auto agentReply = headlessOutput.resolveDsdTakeover(reqId, true, ClientAccessTier::Semantic);
        QCOMPARE(agentReply.status, PromptReplyStatus::Unauthorized);
        QCOMPARE(agentReply.errorCode, QStringLiteral("unauthorized-tier"));
        QCOMPARE(headlessOutput.takeoverRequestId(), reqId);

        // Advance ManualClock past deadline -> safe default (decline) applies deterministically.
        m_clock.advanceMs(10000);
        QVERIFY(headlessOutput.pollPromptDeadline());
        QCOMPARE(headlessOutput.takeoverRequestId(), quint64{0});
        QCOMPARE(headlessPlayer.currentOccurrenceId(), std::string("occ-h-pcm"));

        // When an interactive client attaches and later detaches (0 interactive clients), new prompt declines immediately.
        headlessOutput.setFrontendAvailable(true);
        headlessOutput.setFrontendAvailable(false);
        Track dsd2 = makeDsdTrack(QStringLiteral("headless-dsd-2"), QStringLiteral("occ-h-dsd-2"));
        headlessPlayer.resetQueue({dsd2, pcm}, 0, -1, PlayerCore::QueueResetIntent::IntentionalReplace, {}, false);
        headlessPlayer.playAt(0);
        QCOMPARE(headlessOutput.takeoverRequestId(), quint64{0});
        QCOMPARE(headlessPlayer.currentOccurrenceId(), std::string("occ-h-pcm"));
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
                QStringLiteral("track-%1").arg(i),
                QStringLiteral("occ-cache-%1").arg(i)));
        }
        player().resetQueue(bigQueue, 0, -1, PlayerCore::QueueResetIntent::IntentionalReplace, {}, false);
        QVERIFY(drain(*m_client));
        QCOMPARE(m_client->player()->queue().size(), std::size_t{200});

        const auto copiesAfterLoad = publisher().queueCopyCount();
        const auto buildsAfterLoad = publisher().snapshotBuildCount();
        const auto sharedPtrBefore = m_client->snapshot().queue.tracks;
        QVERIFY(sharedPtrBefore != nullptr);

        for (int tick = 1; tick <= 100; ++tick) {
            m_backend->seek(tick * 100);
        }
        flushEvents();
        QCOMPARE(m_client->snapshot().positionMs, std::int64_t{10000});
        QCOMPARE(publisher().queueCopyCount(), copiesAfterLoad);
        QVERIFY(publisher().snapshotBuildCount() >= buildsAfterLoad + 100);
        QCOMPARE(m_client->snapshot().queue.tracks.get(), sharedPtrBefore.get());

        // Mutating a track's metadata invalidates the cache and refreshes exactly once.
        player().updateTrackRating(bigQueue[0].path, 80, true, false);
        QVERIFY(drain(*m_client));
        QCOMPARE(publisher().queueCopyCount(), copiesAfterLoad + 1);
        QVERIFY(m_client->snapshot().queue.tracks.get() != sharedPtrBefore.get());
        QCOMPARE(m_client->player()->queue().at(0).effectiveRating0To100, 80);
        QVERIFY(m_client->player()->queue().at(0).hasUserRating);

        // 2. Unsubscribed standalone RuntimeHost (no CoreClient): position ticks skip snapshot().
        ContractFakeBackend *headlessBackend = nullptr;
        RuntimeHost headlessHost(RuntimeHost::Mode::Inline, [&headlessBackend]() -> PlaybackBackend * {
            headlessBackend = new ContractFakeBackend();
            return headlessBackend;
        });
        QTemporaryDir headlessDir;
        QVERIFY(headlessDir.isValid());
        const QString prevState = qEnvironmentVariable("MUZAITEN_STATE_ROOT");
        qputenv("MUZAITEN_STATE_ROOT", headlessDir.path().toUtf8());
        const auto restoreState = qScopeGuard([&] {
            if (prevState.isEmpty()) qunsetenv("MUZAITEN_STATE_ROOT");
            else qputenv("MUZAITEN_STATE_ROOT", prevState.toUtf8());
        });
        headlessHost.start(StoreGeneration::select());
        QVERIFY(QTest::qWaitFor([&] { return headlessHost.isReady(); }, 5000));
        QVERIFY(headlessHost.inlinePublisher() != nullptr);
        QVERIFY(headlessBackend != nullptr);

        const auto headlessBuildsBefore = headlessHost.inlinePublisher()->snapshotBuildCount();
        const auto headlessCopiesBefore = headlessHost.inlinePublisher()->queueCopyCount();
        const auto headlessRevBefore = headlessHost.inlinePublisher()->revision();
        for (int tick = 1; tick <= 50; ++tick) {
            headlessBackend->seek(tick * 100);
        }
        flushEvents();
        QVERIFY(headlessHost.inlinePublisher()->revision() >= headlessRevBefore + 50);
        QCOMPARE(headlessHost.inlinePublisher()->snapshotBuildCount(), headlessBuildsBefore);
        QCOMPARE(headlessHost.inlinePublisher()->queueCopyCount(), headlessCopiesBefore);

        headlessHost.shutdown();
        QVERIFY(QTest::qWaitFor([&] { return headlessHost.isDrained(); }, 5000));
    }
};

QTEST_GUILESS_MAIN(P4PlaybackInstanceTest)
#include "test_p4_playback_instance.moc"

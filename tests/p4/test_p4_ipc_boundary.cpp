#include "app/AppCore.h"
#include "app/DesktopControl.h"
#include "core/MediaRef.h"
#include "core/RuntimeIdentity.h"
#include "core/SecretRedactor.h"
#include "core/TimingHistory.h"
#include "extensions/ExtensionSecrets.h"
#include "harness/ContractFakeBackend.h"
#include "harness/ContractFakeMediaResolver.h"
#include "harness/FaultInjectingTransport.h"
#include "harness/ManualClock.h"
#include "ipc/IpcPolicy.h"
#include "ipc/IpcServer.h"
#include "ipc/IpcSocket.h"
#include "player/PlayerCore.h"
#include "runtime/CoreClient.h"
#include "runtime/OutputController.h"
#include "runtime/RuntimeHost.h"
#include "../AudioDeviceFixtures.h"
#include "../TestJsonQt.h"

#include <QCoreApplication>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include "../NativeTestSockets.h"
#include <QScopeGuard>
#include <QTemporaryDir>
#include <QTimer>
#include <QtTest>

#include <memory>

using namespace muzaiten;
using namespace muzaiten::ipc;
using namespace muzaiten::p4;

namespace {

class JsonLineClient final {
public:
    bool connectTo(const QString &path, int timeoutMs = 2000)
    {
        m_socket.connectToServer(path);
        return QTest::qWaitFor([this] { return m_socket.isConnected(); }, timeoutMs);
    }

    void disconnectNow()
    {
        m_socket.disconnectFromServer();
        (void)QTest::qWaitFor([this] { return m_socket.isUnconnected(); }, 1000);
        m_buffer.clear();
        m_frames.clear();
    }

    bool isConnected() const { return m_socket.isConnected(); }

    void sendRaw(const QJsonObject &request)
    {
        const QByteArray bytes = QJsonDocument(request).toJson(QJsonDocument::Compact) + '\n';
        m_socket.write(bytes);
        m_socket.flush();
    }

    void pumpRead()
    {
        m_buffer += m_socket.readAll();
        qsizetype nl = -1;
        while ((nl = m_buffer.indexOf('\n')) >= 0) {
            const QByteArray line = m_buffer.left(nl).trimmed();
            m_buffer.remove(0, nl + 1);
            if (!line.isEmpty()) {
                m_rawLines.push_back(line);
                m_frames.push_back(QJsonDocument::fromJson(line).object());
            }
        }
    }

    // Reads frames until a reply frame (carrying "ok") arrives; pushes any
    // interleaved event frames (delta / milestone / prompt / rebase-required)
    // into `eventsOut` in exact arrival order.
    QJsonObject requestReply(const QJsonObject &request, QVector<QJsonObject> *eventsOut = nullptr,
                             int timeoutMs = 3000)
    {
        sendRaw(request);
        QElapsedTimer timer;
        timer.start();
        while (timer.elapsed() < timeoutMs) {
            pumpRead();
            while (!m_frames.isEmpty()) {
                QJsonObject frame = m_frames.takeFirst();
                if (frame.contains(QStringLiteral("ok"))) {
                    return frame;
                }
                if (eventsOut != nullptr) {
                    eventsOut->push_back(std::move(frame));
                } else {
                    m_events.push_back(std::move(frame));
                }
            }
            QCoreApplication::processEvents(QEventLoop::AllEvents, 5);
        }
        return {};
    }

    QVector<QJsonObject> drainEvents(int waitMs = 30)
    {
        if (waitMs > 0) {
            QTest::qWait(waitMs);
        }
        pumpRead();
        QVector<QJsonObject> out = std::exchange(m_events, {});
        while (!m_frames.isEmpty()) {
            out.push_back(m_frames.takeFirst());
        }
        return out;
    }

    bool waitForEvent(const std::function<bool(const QJsonObject &)> &predicate,
                      QVector<QJsonObject> &collected, int timeoutMs = 3000)
    {
        QElapsedTimer timer;
        timer.start();
        while (timer.elapsed() < timeoutMs) {
            pumpRead();
            while (!m_frames.isEmpty()) {
                QJsonObject frame = m_frames.takeFirst();
                collected.push_back(frame);
                if (predicate(frame)) {
                    return true;
                }
            }
            QCoreApplication::processEvents(QEventLoop::AllEvents, 5);
        }
        return false;
    }

    QByteArray allRawBytes() const
    {
        QByteArray joined;
        for (const QByteArray &line : m_rawLines) {
            joined += line;
            joined += '\n';
        }
        return joined;
    }

    void clearRawLog() { m_rawLines.clear(); }

    muzaiten::test::NativeTestSocket &socket() { return m_socket; }

private:
    muzaiten::test::NativeTestSocket m_socket;
    QByteArray m_buffer;
    QVector<QJsonObject> m_frames;
    QVector<QJsonObject> m_events;
    QVector<QByteArray> m_rawLines;
};

QJsonObject makeTrackJson(const QString &name, const QString &occurrenceId = {})
{
    QJsonObject obj{
        {QStringLiteral("path"), QStringLiteral("/music/%1.flac").arg(name)},
        {QStringLiteral("title"), name},
        {QStringLiteral("artist"), QStringLiteral("Artist")},
        {QStringLiteral("duration_ms"), 180000},
    };
    if (!occurrenceId.isEmpty()) {
        obj.insert(QStringLiteral("occurrence_id"), occurrenceId);
    }
    return obj;
}

QJsonObject makeServiceTrackJson(const QString &item, const QString &occurrenceId)
{
    return {
        {QStringLiteral("path"), QString::fromStdString(MediaRef{"example.provider", item.toStdString()}.toUri())},
        {QStringLiteral("title"), item},
        {QStringLiteral("artist"), QStringLiteral("Service Artist")},
        {QStringLiteral("duration_ms"), 200000},
        {QStringLiteral("occurrence_id"), occurrenceId},
        {QStringLiteral("extension_connection_id"), QStringLiteral("conn-1")},
    };
}

Track makeDsdTrack(const QString &name, const QString &occurrenceId)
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

Track makeLocalTrack(const QString &name, const QString &occurrenceId)
{
    Track t;
    t.path = QStringLiteral("/music/%1.flac").arg(name).toStdString();
    t.title = name.toStdString();
    t.artistName = "Artist";
    t.durationMs = 180000;
    t.queueOccurrenceId = occurrenceId.toStdString();
    return t;
}

QStringList queueOccurrenceIds(const PlayerCore &player)
{
    QStringList out;
    for (const Track &t : player.queue()) {
        out.push_back(QString::fromStdString(t.queueOccurrenceId));
    }
    return out;
}

} // namespace

class P4IpcBoundaryTest final : public QObject {
    Q_OBJECT

private:
    std::unique_ptr<QTemporaryDir> m_stateRoot;
    std::unique_ptr<RuntimeHost> m_host;
    std::unique_ptr<CoreClient> m_client;
    ContractFakeBackend *m_backend = nullptr;
    ManualClock m_clock{50000, 1750000000000LL};

    AppCore &core() const
    {
        AppCore *c = m_host->inlineRuntime();
        Q_ASSERT(c != nullptr);
        return *c;
    }

    PlayerCore &player() const { return *core().player(); }
    OutputController &output() const { return *core().outputController(); }
    IpcServer &ipc() const { return *core().ipc(); }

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

private slots:
    void initTestCase()
    {
        m_stateRoot = std::make_unique<QTemporaryDir>();
        QVERIFY(m_stateRoot->isValid());
        qputenv("MUZAITEN_STATE_ROOT", m_stateRoot->path().toUtf8());
        qputenv("XDG_RUNTIME_DIR", m_stateRoot->path().toUtf8());

        m_host = std::make_unique<RuntimeHost>(RuntimeHost::Mode::Inline, [this]() -> PlaybackBackend * {
            m_backend = new ContractFakeBackend();
            return m_backend;
        });
        m_client = std::make_unique<CoreClient>(*m_host, "desktop-inline");

        QString startupErr;
        QEventLoop startLoop;
        auto failConn = m_host->startupFailed.connectScoped(
                [&startupErr, &startLoop](const StartupStorage::Report &r) {
                    startupErr = QString::fromStdString(r.summary());
                    startLoop.quit();
                });
        auto readyConn = m_client->ready.connectScoped([&startLoop] { startLoop.quit(); });

        m_host->setClock(m_clock.monotonicProvider());
        m_host->setStoreGeneration("gen-ipc-1");
        m_host->start(StoreGeneration::select());
        if (!m_client->isReady() && startupErr.isEmpty()) {
            QTimer::singleShot(10000, &startLoop, &QEventLoop::quit);
            startLoop.exec();
        }
        QVERIFY2(m_client->isReady(), qPrintable(startupErr));
        QVERIFY(drain(*m_client));
        QVERIFY2(!ipc().serverPath().empty(), ipc().lastError().c_str());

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
        m_clock.setNowMs(50000);
        m_clock.setWallMs(1750000000000LL);
        m_host->setStoreGeneration("gen-ipc-1");
        m_host->setDedupPolicy(5000, 64);
        core().setIpcDedupBounds(128, 2 * 1024 * 1024);
        m_host->bumpIncarnation();
        ipc().setLimits(IpcServer::ClientLimits{});
        ipc().setDefaultCapabilities(ClientCapabilities::legacyDefault());
        for (const auto &pin : ipc().externalPins()) {
            ipc().releaseExternalPin(pin.pinId);
        }

        player().setMediaResolver(nullptr);
        player().setPlaybackStartPlanner({});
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
        m_backend->clearSourceStartPendingOverride();
        m_backend->setDuration(180000);
        m_backend->setPosition(0);
        m_backend->resetCallCounters();
        QVERIFY(drain(*m_client));
    }

    // ---- I1 + I8 + I12: multi-client reconnect undo, generation fencing, dedup, mismatch, expiry, incarnation ----
    void multiClientReconnectUndoFencingAndDedup()
    {
        const QString sock = QString::fromStdString(ipc().serverPath());
        const QString gen = QStringLiteral("gen-ipc-1");
        const qint64 inc = static_cast<qint64>(core().ipcIncarnation());

        JsonLineClient clientA;
        JsonLineClient clientB;
        JsonLineClient agent1;
        QVERIFY(clientA.connectTo(sock));
        QVERIFY(clientB.connectTo(sock));
        QVERIFY(agent1.connectTo(sock));

        const QJsonObject helloA = clientA.requestReply({
            {QStringLiteral("command"), QStringLiteral("hello")},
            {QStringLiteral("args"), QJsonObject{
                {QStringLiteral("client_id"), QStringLiteral("client-a")},
                {QStringLiteral("tier"), QStringLiteral("interactive")},
                {QStringLiteral("require_generation"), true},
            }},
        });
        QVERIFY(helloA.value(QStringLiteral("ok")).toBool());
        QCOMPARE(helloA.value(QStringLiteral("generation")).toString(), gen);
        QCOMPARE(helloA.value(QStringLiteral("incarnation")).toInteger(), inc);

        QVERIFY(clientB.requestReply({
            {QStringLiteral("command"), QStringLiteral("hello")},
            {QStringLiteral("args"), QJsonObject{
                {QStringLiteral("client_id"), QStringLiteral("client-b")},
                {QStringLiteral("tier"), QStringLiteral("interactive")},
                {QStringLiteral("require_generation"), true},
            }},
        }).value(QStringLiteral("ok")).toBool());

        QVERIFY(agent1.requestReply({
            {QStringLiteral("command"), QStringLiteral("hello")},
            {QStringLiteral("args"), QJsonObject{
                {QStringLiteral("client_id"), QStringLiteral("agent-1")},
                {QStringLiteral("tier"), QStringLiteral("semantic")},
                {QStringLiteral("require_generation"), true},
            }},
        }).value(QStringLiteral("ok")).toBool());

        // I1: Foreign, empty, and omitted store_generation (when require_generation=true) all refused with zero side effects.
        {
            const QJsonObject foreign = clientA.requestReply({
                {QStringLiteral("command"), QStringLiteral("queue-append")},
                {QStringLiteral("store_generation"), QStringLiteral("gen-foreign")},
                {QStringLiteral("args"), QJsonObject{{QStringLiteral("tracks"), QJsonArray{makeTrackJson(QStringLiteral("Bad"), QStringLiteral("occ-bad"))}}}},
            });
            QVERIFY(!foreign.value(QStringLiteral("ok")).toBool());
            QCOMPARE(foreign.value(QStringLiteral("code")).toString(), QStringLiteral("wrong-generation"));

            const QJsonObject emptyGen = clientA.requestReply({
                {QStringLiteral("command"), QStringLiteral("queue-append")},
                {QStringLiteral("store_generation"), QStringLiteral("")},
                {QStringLiteral("args"), QJsonObject{{QStringLiteral("tracks"), QJsonArray{makeTrackJson(QStringLiteral("Bad2"), QStringLiteral("occ-bad2"))}}}},
            });
            QVERIFY(!emptyGen.value(QStringLiteral("ok")).toBool());
            QCOMPARE(emptyGen.value(QStringLiteral("code")).toString(), QStringLiteral("wrong-generation"));

            const QJsonObject missingGen = clientA.requestReply({
                {QStringLiteral("command"), QStringLiteral("queue-append")},
                {QStringLiteral("args"), QJsonObject{{QStringLiteral("tracks"), QJsonArray{makeTrackJson(QStringLiteral("Bad3"), QStringLiteral("occ-bad3"))}}}},
            });
            QVERIFY(!missingGen.value(QStringLiteral("ok")).toBool());
            QCOMPARE(missingGen.value(QStringLiteral("code")).toString(), QStringLiteral("wrong-generation"));
            QCOMPARE(player().queue().size(), 0);
        }

        // client-a appends track A and disconnects.
        const QJsonObject addA = clientA.requestReply({
            {QStringLiteral("command"), QStringLiteral("queue-append")},
            {QStringLiteral("store_generation"), gen},
            {QStringLiteral("incarnation"), inc},
            {QStringLiteral("command_id"), 1},
            {QStringLiteral("args"), QJsonObject{{QStringLiteral("tracks"), QJsonArray{makeTrackJson(QStringLiteral("A"), QStringLiteral("occ-a"))}}}},
        });
        QVERIFY(addA.value(QStringLiteral("ok")).toBool());
        QCOMPARE(addA.value(QStringLiteral("actor_id")).toString(), QStringLiteral("client-a"));
        clientA.disconnectNow();

        // client-b appends track B; verify foreign typed anchor generation refusal.
        QVERIFY(clientB.requestReply({
            {QStringLiteral("command"), QStringLiteral("queue-append")},
            {QStringLiteral("store_generation"), gen},
            {QStringLiteral("incarnation"), inc},
            {QStringLiteral("command_id"), 1},
            {QStringLiteral("args"), QJsonObject{{QStringLiteral("tracks"), QJsonArray{makeTrackJson(QStringLiteral("B"), QStringLiteral("occ-b"))}}}},
        }).value(QStringLiteral("ok")).toBool());

        const QJsonObject foreignRef = clientB.requestReply({
            {QStringLiteral("command"), QStringLiteral("queue-move")},
            {QStringLiteral("store_generation"), gen},
            {QStringLiteral("args"), QJsonObject{
                {QStringLiteral("occurrences"), QJsonArray{QStringLiteral("occ-b")}},
                {QStringLiteral("after_occurrence"), QStringLiteral("occ-a")},
                {QStringLiteral("after_occurrence_generation"), QStringLiteral("gen-other")},
            }},
        });
        QVERIFY(!foreignRef.value(QStringLiteral("ok")).toBool());
        QCOMPARE(foreignRef.value(QStringLiteral("code")).toString(), QStringLiteral("wrong-generation"));

        // agent-1 appends track C with command_id=10, then tests I8 dedup replay, payload mismatch, not_after, expiry, and incarnation!
        const QJsonObject addCReq{
            {QStringLiteral("command"), QStringLiteral("queue-append")},
            {QStringLiteral("store_generation"), gen},
            {QStringLiteral("incarnation"), inc},
            {QStringLiteral("command_id"), 10},
            {QStringLiteral("args"), QJsonObject{{QStringLiteral("tracks"), QJsonArray{makeTrackJson(QStringLiteral("C"), QStringLiteral("occ-c"))}}}},
        };
        const QJsonObject addC = agent1.requestReply(addCReq);
        QVERIFY(addC.value(QStringLiteral("ok")).toBool());
        QCOMPARE(addC.value(QStringLiteral("deduplicated")).toBool(), false);
        QCOMPARE(queueOccurrenceIds(player()), (QStringList{QStringLiteral("occ-a"), QStringLiteral("occ-b"), QStringLiteral("occ-c")}));

        // Exact retry -> deduplicated=true, no duplicate append!
        const QJsonObject replayC = agent1.requestReply(addCReq);
        QVERIFY(replayC.value(QStringLiteral("ok")).toBool());
        QCOMPARE(replayC.value(QStringLiteral("deduplicated")).toBool(), true);
        QCOMPARE(queueOccurrenceIds(player()), (QStringList{QStringLiteral("occ-a"), QStringLiteral("occ-b"), QStringLiteral("occ-c")}));

        // Reused command_id=10 with mutated payload -> idempotency-conflict!
        const QJsonObject conflictC = agent1.requestReply({
            {QStringLiteral("command"), QStringLiteral("queue-append")},
            {QStringLiteral("store_generation"), gen},
            {QStringLiteral("incarnation"), inc},
            {QStringLiteral("command_id"), 10},
            {QStringLiteral("args"), QJsonObject{{QStringLiteral("tracks"), QJsonArray{makeTrackJson(QStringLiteral("D"), QStringLiteral("occ-d"))}}}},
        });
        QVERIFY(!conflictC.value(QStringLiteral("ok")).toBool());
        QCOMPARE(conflictC.value(QStringLiteral("code")).toString(), QStringLiteral("idempotency-conflict"));
        QCOMPARE(queueOccurrenceIds(player()), (QStringList{QStringLiteral("occ-a"), QStringLiteral("occ-b"), QStringLiteral("occ-c")}));

        // Skewed not_after_ms in the past -> command-expired!
        const QJsonObject expiredFreshness = agent1.requestReply({
            {QStringLiteral("command"), QStringLiteral("volume")},
            {QStringLiteral("store_generation"), gen},
            {QStringLiteral("incarnation"), inc},
            {QStringLiteral("command_id"), 11},
            {QStringLiteral("not_after_ms"), m_clock.nowMs() - 100},
            {QStringLiteral("args"), QJsonObject{{QStringLiteral("percent"), 42}}},
        });
        QVERIFY(!expiredFreshness.value(QStringLiteral("ok")).toBool());
        QCOMPARE(expiredFreshness.value(QStringLiteral("code")).toString(), QStringLiteral("command-expired"));

        // Advance ManualClock past dedup window (5000 ms) -> retrying old command_id=10 yields `expired`,
        // distinctly from unseen command_id=12 which executes cleanly!
        m_clock.advanceMs(6000);
        const QJsonObject expiredOld = agent1.requestReply(addCReq);
        QVERIFY(!expiredOld.value(QStringLiteral("ok")).toBool());
        QCOMPARE(expiredOld.value(QStringLiteral("code")).toString(), QStringLiteral("expired"));

        const QJsonObject unseenNew = agent1.requestReply({
            {QStringLiteral("command"), QStringLiteral("volume")},
            {QStringLiteral("store_generation"), gen},
            {QStringLiteral("incarnation"), inc},
            {QStringLiteral("command_id"), 12},
            {QStringLiteral("args"), QJsonObject{{QStringLiteral("percent"), 55}}},
        });
        QVERIFY(unseenNew.value(QStringLiteral("ok")).toBool());
        QCOMPARE(unseenNew.value(QStringLiteral("deduplicated")).toBool(), false);

        // Bump runtime incarnation -> stale incarnation refused with `resync-required`; resync succeeds!
        m_host->bumpIncarnation();
        const qint64 newInc = static_cast<qint64>(core().ipcIncarnation());
        QVERIFY(newInc > inc);

        const QJsonObject staleInc = agent1.requestReply({
            {QStringLiteral("command"), QStringLiteral("volume")},
            {QStringLiteral("store_generation"), gen},
            {QStringLiteral("incarnation"), inc},
            {QStringLiteral("command_id"), 13},
            {QStringLiteral("args"), QJsonObject{{QStringLiteral("percent"), 60}}},
        });
        QVERIFY(!staleInc.value(QStringLiteral("ok")).toBool());
        QCOMPARE(staleInc.value(QStringLiteral("code")).toString(), QStringLiteral("resync-required"));
        QCOMPARE(staleInc.value(QStringLiteral("incarnation")).toInteger(), newInc);

        const QJsonObject syncedRes = agent1.requestReply({
            {QStringLiteral("command"), QStringLiteral("volume")},
            {QStringLiteral("store_generation"), gen},
            {QStringLiteral("incarnation"), newInc},
            {QStringLiteral("command_id"), 13},
            {QStringLiteral("args"), QJsonObject{{QStringLiteral("percent"), 60}}},
        });
        QVERIFY(syncedRes.value(QStringLiteral("ok")).toBool());

        // I12: client-a reconnects on a fresh socket with its persistent client_id and undoes ONLY occ-a!
        JsonLineClient clientAReconnected;
        QVERIFY(clientAReconnected.connectTo(sock));
        QVERIFY(clientAReconnected.requestReply({
            {QStringLiteral("command"), QStringLiteral("hello")},
            {QStringLiteral("args"), QJsonObject{
                {QStringLiteral("client_id"), QStringLiteral("client-a")},
                {QStringLiteral("tier"), QStringLiteral("interactive")},
                {QStringLiteral("require_generation"), true},
            }},
        }).value(QStringLiteral("ok")).toBool());

        const QJsonObject undoA = clientAReconnected.requestReply({
            {QStringLiteral("command"), QStringLiteral("queue-undo")},
            {QStringLiteral("store_generation"), gen},
            {QStringLiteral("incarnation"), newInc},
        });
        QVERIFY(undoA.value(QStringLiteral("ok")).toBool());
        QCOMPARE(undoA.value(QStringLiteral("applied")).toBool(), true);
        QCOMPARE(queueOccurrenceIds(player()), (QStringList{QStringLiteral("occ-b"), QStringLiteral("occ-c")}));

        // Redo restores occ-a without affecting client-b or agent-1 stacks.
        const QJsonObject redoA = clientAReconnected.requestReply({
            {QStringLiteral("command"), QStringLiteral("queue-redo")},
            {QStringLiteral("store_generation"), gen},
            {QStringLiteral("incarnation"), newInc},
        });
        QVERIFY(redoA.value(QStringLiteral("ok")).toBool());
        QCOMPARE(redoA.value(QStringLiteral("applied")).toBool(), true);
        QVERIFY(queueOccurrenceIds(player()).contains(QStringLiteral("occ-a")));

        // Start playing occ-a -> client-a undo with refuse-if-would-remove-active refuses with stack intact!
        QVERIFY(clientAReconnected.requestReply({
            {QStringLiteral("command"), QStringLiteral("queue-jump")},
            {QStringLiteral("store_generation"), gen},
            {QStringLiteral("incarnation"), newInc},
            {QStringLiteral("args"), QJsonObject{{QStringLiteral("occurrence"), QStringLiteral("occ-a")}}},
        }).value(QStringLiteral("ok")).toBool());
        QCOMPARE(player().currentOccurrenceId(), QStringLiteral("occ-a"));

        const QJsonObject conflictUndo = clientAReconnected.requestReply({
            {QStringLiteral("command"), QStringLiteral("queue-undo")},
            {QStringLiteral("store_generation"), gen},
            {QStringLiteral("incarnation"), newInc},
            {QStringLiteral("args"), QJsonObject{{QStringLiteral("policy"), QStringLiteral("refuse-if-would-remove-active")}}},
        });
        QVERIFY(!conflictUndo.value(QStringLiteral("ok")).toBool());
        QCOMPARE(conflictUndo.value(QStringLiteral("undo_status")).toString(), QStringLiteral("conflict"));
        QVERIFY(conflictUndo.value(QStringLiteral("undo_depth")).toInt() >= 1);
        QVERIFY(queueOccurrenceIds(player()).contains(QStringLiteral("occ-a")));

        // client-b undoes ONLY occ-b; agent-1 undoes ONLY occ-c.
        QVERIFY(clientB.requestReply({
            {QStringLiteral("command"), QStringLiteral("queue-undo")},
            {QStringLiteral("store_generation"), gen},
            {QStringLiteral("incarnation"), newInc},
        }).value(QStringLiteral("applied")).toBool());
        QCOMPARE(queueOccurrenceIds(player()), (QStringList{QStringLiteral("occ-a"), QStringLiteral("occ-c")}));

        QVERIFY(agent1.requestReply({
            {QStringLiteral("command"), QStringLiteral("queue-undo")},
            {QStringLiteral("store_generation"), gen},
            {QStringLiteral("incarnation"), newInc},
        }).value(QStringLiteral("applied")).toBool());
        QCOMPARE(queueOccurrenceIds(player()), (QStringList{QStringLiteral("occ-a")}));

        // Shared readable queue-history records accountable actors.
        const QJsonObject history = clientB.requestReply({
            {QStringLiteral("command"), QStringLiteral("queue-history")},
            {QStringLiteral("store_generation"), gen},
        });
        QVERIFY(history.value(QStringLiteral("ok")).toBool());
        QSet<QString> seenActors;
        for (const auto &entry : history.value(QStringLiteral("entries")).toArray()) {
            seenActors.insert(entry.toObject().value(QStringLiteral("actor_id")).toString());
        }
        QVERIFY(seenActors.contains(QStringLiteral("client-a")));
        QVERIFY(seenActors.contains(QStringLiteral("client-b")));
        QVERIFY(seenActors.contains(QStringLiteral("agent-1")));
    }

    // ---- I4 + I5 + I10: FaultInjectingTransport pages/acks/drops + IPC covering state ahead of milestones ----
    void faultTransportAndCoveringMilestonesOverIpc()
    {
        // I4 / I5: Delayed row pages (Pending -> Ready), out-of-order domain acks, delta drop -> compaction rebase.
        FaultInjectingTransport transport(QStringLiteral("gen-ipc-1"));
        transport.setRowPageLatencyEnabled(true);
        const Track rowTrack = makeLocalTrack(QStringLiteral("LazyRow"), QStringLiteral("occ-lazy-1"));
        transport.seedRow(QStringLiteral("occ-lazy-1"), rowTrack);

        const auto pendingSlot = transport.fetchRow(QStringLiteral("occ-lazy-1"));
        QCOMPARE(pendingSlot.state, muzaiten::projections::RowState::Pending);
        QVERIFY(pendingSlot.ticket != 0);
        QVERIFY(!pendingSlot.track.has_value());

        // Out-of-order domain acks never regress monotonic sequence.
        transport.enqueueDomainAck(QStringLiteral("queue"), 1, 3);
        transport.enqueueDomainAck(QStringLiteral("queue"), 1, 7);
        transport.enqueueDomainAck(QStringLiteral("queue"), 1, 4);
        transport.flushDomainAcksReversed();
        const auto manifest1 = transport.pinManifest();
        QVERIFY(manifest1 != nullptr);
        const auto qEntry = manifest1->domain("queue");
        QVERIFY(qEntry.has_value());
        QCOMPARE(qEntry->sequence, quint64{7});

        // Delta drop triggers rebase-required until compaction rebase acknowledged.
        transport.setDropNextDeltas(1);
        QVERIFY(!transport.deliverDelta(QStringLiteral("catalogue"), 1));
        QVERIFY(transport.needsRebase(QStringLiteral("catalogue")));
        transport.triggerCompactionRebase(QStringLiteral("catalogue"), 2);
        const auto manifest2 = transport.pinManifest();
        QCOMPARE(manifest2->domain("catalogue")->baseGeneration, quint64{2});
        transport.acknowledgeRebase(QStringLiteral("catalogue"));
        QVERIFY(!transport.needsRebase(QStringLiteral("catalogue")));

        // I10 over real IPC sockets: covering state delta strictly precedes Executed / Durable / FirstAudible,
        // and unsubscribed paged client receives outcomes + watermarks without blocking on its Pending row page!
        ContractFakeMediaResolver resolver;
        resolver.autoResolve = false;
        resolver.requireAdmission = true;
        resolver.holdAdmissions = true;
        player().setMediaResolver(&resolver);
        const auto clearResolver = qScopeGuard([this] { player().setMediaResolver(nullptr); });
        m_backend->autoEmitFirstAudio = false;

        const QString sock = QString::fromStdString(ipc().serverPath());
        const QString gen = QStringLiteral("gen-ipc-1");

        JsonLineClient subClient;
        JsonLineClient pagedClient;
        QVERIFY(subClient.connectTo(sock));
        QVERIFY(pagedClient.connectTo(sock));

        QVERIFY(subClient.requestReply({
            {QStringLiteral("command"), QStringLiteral("hello")},
            {QStringLiteral("args"), QJsonObject{{QStringLiteral("client_id"), QStringLiteral("sub-1")}, {QStringLiteral("tier"), QStringLiteral("interactive")}}},
        }).value(QStringLiteral("ok")).toBool());
        QVERIFY(subClient.requestReply({
            {QStringLiteral("command"), QStringLiteral("subscribe")},
            {QStringLiteral("store_generation"), gen},
            {QStringLiteral("args"), QJsonObject{{QStringLiteral("domains"), QJsonArray{
                QStringLiteral("queue"), QStringLiteral("playback"), QStringLiteral("milestones")}}}},
        }).value(QStringLiteral("ok")).toBool());

        QVERIFY(pagedClient.requestReply({
            {QStringLiteral("command"), QStringLiteral("hello")},
            {QStringLiteral("args"), QJsonObject{{QStringLiteral("client_id"), QStringLiteral("paged-1")}, {QStringLiteral("tier"), QStringLiteral("semantic")}}},
        }).value(QStringLiteral("ok")).toBool());

        // Seed 3 service tracks via IPC.
        QVector<QJsonObject> seedEvents;
        const QJsonObject seeded = subClient.requestReply({
            {QStringLiteral("command"), QStringLiteral("queue-append")},
            {QStringLiteral("store_generation"), gen},
            {QStringLiteral("command_id"), 199},
            {QStringLiteral("args"), QJsonObject{{QStringLiteral("tracks"), QJsonArray{
                makeServiceTrackJson(QStringLiteral("svc-1"), QStringLiteral("occ-svc-1")),
                makeServiceTrackJson(QStringLiteral("svc-2"), QStringLiteral("occ-svc-2")),
                makeServiceTrackJson(QStringLiteral("svc-3"), QStringLiteral("occ-svc-3")),
            }}}},
        }, &seedEvents);
        QVERIFY(seeded.value(QStringLiteral("ok")).toBool());
        subClient.drainEvents(10);

        // Start occ-svc-1 over IPC (cold resolve pending).
        QVector<QJsonObject> orderedEvents;
        const QJsonObject jumpReply = subClient.requestReply({
            {QStringLiteral("command"), QStringLiteral("queue-jump")},
            {QStringLiteral("store_generation"), gen},
            {QStringLiteral("command_id"), 200},
            {QStringLiteral("args"), QJsonObject{{QStringLiteral("occurrence"), QStringLiteral("occ-svc-1")}}},
        }, &orderedEvents);
        QVERIFY(jumpReply.value(QStringLiteral("ok")).toBool());
        const qint64 wExec = jumpReply.value(QStringLiteral("effect_watermark")).toInteger();
        const QString pi1 = jumpReply.value(QStringLiteral("play_instance_id")).toString();
        QVERIFY(wExec > jumpReply.value(QStringLiteral("at_epoch")).toInteger());
        QVERIFY(!pi1.isEmpty());
        QCOMPARE(resolver.resolveRequests.size(), 1);

        // Verify covering state delta arrived STRICTLY BEFORE Executed milestone on subClient!
        int deltaIdx = -1;
        int execIdx = -1;
        for (int i = 0; i < orderedEvents.size(); ++i) {
            const auto &ev = orderedEvents.at(i);
            if (ev.value(QStringLiteral("type")) == QLatin1String("delta")
                && ev.value(QStringLiteral("revision")).toInteger() >= wExec && deltaIdx < 0) {
                deltaIdx = i;
            }
            if (ev.value(QStringLiteral("type")) == QLatin1String("milestone")
                && ev.value(QStringLiteral("stage")) == QLatin1String("executed")
                && ev.value(QStringLiteral("command_id")).toInteger() == 200 && execIdx < 0) {
                execIdx = i;
            }
        }
        QVERIFY2(deltaIdx >= 0 && execIdx > deltaIdx,
                 qPrintable(QStringLiteral("Covering delta idx=%1 must precede executed milestone idx=%2")
                                .arg(deltaIdx).arg(execIdx)));

        // Unsubscribed pagedClient still holds Pending ticket on transport, yet gets immediate status + watermark!
        QCOMPARE(transport.pendingTicketCount(), 1);
        const QJsonObject pagedStatus = pagedClient.requestReply({
            {QStringLiteral("command"), QStringLiteral("status")},
            {QStringLiteral("store_generation"), gen},
        });
        QVERIFY(pagedStatus.value(QStringLiteral("ok")).toBool());
        QVERIFY(pagedStatus.value(QStringLiteral("effect_watermark")).toInteger() >= wExec);
        QCOMPARE(pagedStatus.value(QStringLiteral("play_instance_id")).toString(), pi1);
        QCOMPARE(pagedStatus.value(QStringLiteral("play_instance_state")).toString(), QStringLiteral("pending"));

        // Complete resolve + admission -> covering delta precedes Durable milestone!
        QVector<QJsonObject> durableEvents;
        QVERIFY(resolver.completeResolve(resolver.resolveRequests.last().id));
        QVERIFY(resolver.completeAdmission(0, true));
        QVERIFY(subClient.waitForEvent([&](const QJsonObject &ev) {
            return ev.value(QStringLiteral("type")) == QLatin1String("milestone")
                && ev.value(QStringLiteral("stage")) == QLatin1String("durable")
                && ev.value(QStringLiteral("play_instance_id")).toString() == pi1;
        }, durableEvents));
        int durDelta = -1, durMs = -1;
        qint64 durWatermark = 0;
        for (int i = 0; i < durableEvents.size(); ++i) {
            const auto &ev = durableEvents.at(i);
            if (ev.value(QStringLiteral("type")) == QLatin1String("milestone")
                && ev.value(QStringLiteral("stage")) == QLatin1String("durable")) {
                durMs = i;
                durWatermark = ev.value(QStringLiteral("effect_watermark")).toInteger();
                QVERIFY(!ev.value(QStringLiteral("reporting_session_id")).toString().isEmpty());
                break;
            }
        }
        for (int i = 0; i < durMs; ++i) {
            if (durableEvents.at(i).value(QStringLiteral("type")) == QLatin1String("delta")
                && durableEvents.at(i).value(QStringLiteral("revision")).toInteger() >= durWatermark) {
                durDelta = i;
                break;
            }
        }
        QVERIFY(durDelta >= 0 && durMs > durDelta);

        // FirstAudio -> covering delta precedes FirstAudible milestone!
        QVector<QJsonObject> audibleEvents;
        m_backend->emitFirstAudio();
        QVERIFY(subClient.waitForEvent([&](const QJsonObject &ev) {
            return ev.value(QStringLiteral("type")) == QLatin1String("milestone")
                && ev.value(QStringLiteral("stage")) == QLatin1String("first-audible")
                && ev.value(QStringLiteral("play_instance_id")).toString() == pi1;
        }, audibleEvents));
        int audDelta = -1, audMs = -1;
        qint64 audWatermark = 0;
        for (int i = 0; i < audibleEvents.size(); ++i) {
            const auto &ev = audibleEvents.at(i);
            if (ev.value(QStringLiteral("type")) == QLatin1String("milestone")
                && ev.value(QStringLiteral("stage")) == QLatin1String("first-audible")) {
                audMs = i;
                audWatermark = ev.value(QStringLiteral("effect_watermark")).toInteger();
                break;
            }
        }
        for (int i = 0; i < audMs; ++i) {
            if (audibleEvents.at(i).value(QStringLiteral("type")) == QLatin1String("delta")
                && audibleEvents.at(i).value(QStringLiteral("revision")).toInteger() >= audWatermark) {
                audDelta = i;
                break;
            }
        }
        QVERIFY(audDelta >= 0 && audMs > audDelta);

        // Pending row page still finishes independently (Pending -> Ready).
        QVERIFY(transport.completeTicket(pendingSlot.ticket));
        const auto readySlot = transport.fetchRow(QStringLiteral("occ-lazy-1"));
        QCOMPARE(readySlot.state, muzaiten::projections::RowState::Ready);
        QCOMPARE(readySlot.track->title, QStringLiteral("LazyRow"));

        // Superseded & Failed milestones over IPC.
        const QJsonObject jump2 = subClient.requestReply({
            {QStringLiteral("command"), QStringLiteral("queue-jump")},
            {QStringLiteral("store_generation"), gen},
            {QStringLiteral("command_id"), 201},
            {QStringLiteral("args"), QJsonObject{{QStringLiteral("occurrence"), QStringLiteral("occ-svc-2")}}},
        });
        const QString pi2 = jump2.value(QStringLiteral("play_instance_id")).toString();
        QVERIFY(!pi2.isEmpty());

        QVector<QJsonObject> supEvents;
        const QJsonObject jump3 = subClient.requestReply({
            {QStringLiteral("command"), QStringLiteral("queue-jump")},
            {QStringLiteral("store_generation"), gen},
            {QStringLiteral("command_id"), 202},
            {QStringLiteral("args"), QJsonObject{{QStringLiteral("occurrence"), QStringLiteral("occ-svc-3")}}},
        }, &supEvents);
        const QString pi3 = jump3.value(QStringLiteral("play_instance_id")).toString();
        QVERIFY(!pi3.isEmpty());
        const bool sawSuperseded = std::ranges::any_of(supEvents, [&](const QJsonObject &ev) {
            return ev.value(QStringLiteral("type")) == QLatin1String("milestone")
                && ev.value(QStringLiteral("stage")) == QLatin1String("superseded")
                && ev.value(QStringLiteral("play_instance_id")).toString() == pi2
                && ev.value(QStringLiteral("superseded_by_play_instance_id")).toString() == pi3
                && ev.value(QStringLiteral("superseded_by_command_id")).toInteger() == 202;
        });
        QVERIFY(sawSuperseded);

        QVector<QJsonObject> failEvents;
        QVERIFY(resolver.failResolve(resolver.resolveRequests.last().id,
                                     {"upstream_unavailable", "Stream unreachable"}));
        QVERIFY(subClient.waitForEvent([&](const QJsonObject &ev) {
            return ev.value(QStringLiteral("type")) == QLatin1String("milestone")
                && ev.value(QStringLiteral("stage")) == QLatin1String("failed")
                && ev.value(QStringLiteral("play_instance_id")).toString() == pi3
                && ev.value(QStringLiteral("error_code")).toString() == QStringLiteral("upstream_unavailable");
        }, failEvents));
    }

    // ---- I13 + I14: Prompt tier authorization, access-tier gating, non-escalation, and canary secret redaction ----
    void promptAuthorizationAccessTiersAndSecretRedaction()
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

        Track dsd = makeDsdTrack(QStringLiteral("ipc-sonata"), QStringLiteral("occ-dsd-ipc"));
        player().resetQueue({dsd}, 0, -1, PlayerCore::QueueResetIntent::IntentionalReplace, {}, false);
        player().playAt(0);
        QVERIFY(drain(*m_client));

        const quint64 promptId = output().takeoverRequestId();
        QVERIFY(promptId != 0);

        const QString sock = QString::fromStdString(ipc().serverPath());
        const QString gen = QStringLiteral("gen-ipc-1");

        JsonLineClient semanticAgent;
        JsonLineClient diagClient;
        JsonLineClient nonInteractiveAdmin;
        JsonLineClient interactiveA;
        JsonLineClient interactiveB;
        QVERIFY(semanticAgent.connectTo(sock));
        QVERIFY(diagClient.connectTo(sock));
        QVERIFY(nonInteractiveAdmin.connectTo(sock));
        QVERIFY(interactiveA.connectTo(sock));
        QVERIFY(interactiveB.connectTo(sock));

        QVERIFY(semanticAgent.requestReply({
            {QStringLiteral("command"), QStringLiteral("hello")},
            {QStringLiteral("args"), QJsonObject{{QStringLiteral("client_id"), QStringLiteral("agent-sem")}, {QStringLiteral("tier"), QStringLiteral("semantic")}}},
        }).value(QStringLiteral("ok")).toBool());

        QVERIFY(diagClient.requestReply({
            {QStringLiteral("command"), QStringLiteral("hello")},
            {QStringLiteral("args"), QJsonObject{{QStringLiteral("client_id"), QStringLiteral("observer-diag")}, {QStringLiteral("tier"), QStringLiteral("diagnostic")}}},
        }).value(QStringLiteral("ok")).toBool());

        QVERIFY(nonInteractiveAdmin.requestReply({
            {QStringLiteral("command"), QStringLiteral("hello")},
            {QStringLiteral("args"), QJsonObject{
                {QStringLiteral("client_id"), QStringLiteral("script-admin")},
                {QStringLiteral("tier"), QStringLiteral("administrative")},
                {QStringLiteral("interactive"), false},
            }},
        }).value(QStringLiteral("ok")).toBool());

        QVERIFY(interactiveA.requestReply({
            {QStringLiteral("command"), QStringLiteral("hello")},
            {QStringLiteral("args"), QJsonObject{{QStringLiteral("client_id"), QStringLiteral("desktop-a")}, {QStringLiteral("tier"), QStringLiteral("interactive")}}},
        }).value(QStringLiteral("ok")).toBool());

        QVERIFY(interactiveB.requestReply({
            {QStringLiteral("command"), QStringLiteral("hello")},
            {QStringLiteral("args"), QJsonObject{{QStringLiteral("client_id"), QStringLiteral("desktop-b")}, {QStringLiteral("tier"), QStringLiteral("interactive")}}},
        }).value(QStringLiteral("ok")).toBool());

        // Semantic agent can inspect prompt metadata, but CANNOT answer it or escalate or invoke diagnostic/admin commands!
        const QJsonObject pStatus = semanticAgent.requestReply({
            {QStringLiteral("command"), QStringLiteral("prompt-status")},
            {QStringLiteral("store_generation"), gen},
        });
        QVERIFY(pStatus.value(QStringLiteral("ok")).toBool());
        QVERIFY(pStatus.value(QStringLiteral("active")).toBool());
        QCOMPARE(pStatus.value(QStringLiteral("prompt")).toObject().value(QStringLiteral("request_id")).toInteger(),
                 static_cast<qint64>(promptId));

        for (const QJsonObject &forbidden : QVector<QJsonObject>{
                 {{QStringLiteral("command"), QStringLiteral("prompt-resolve")},
                  {QStringLiteral("store_generation"), gen},
                  {QStringLiteral("args"), QJsonObject{{QStringLiteral("request_id"), static_cast<qint64>(promptId)}, {QStringLiteral("accepted"), true}}}},
                 {{QStringLiteral("command"), QStringLiteral("diagnostic-status")}, {QStringLiteral("store_generation"), gen}},
                 {{QStringLiteral("command"), QStringLiteral("extensions-log")}, {QStringLiteral("store_generation"), gen}, {QStringLiteral("args"), QJsonObject{{QStringLiteral("id"), QStringLiteral("x")}}}},
                 {{QStringLiteral("command"), QStringLiteral("extensions-enable")}, {QStringLiteral("store_generation"), gen}, {QStringLiteral("args"), QJsonObject{{QStringLiteral("id"), QStringLiteral("x")}}}},
                 {{QStringLiteral("command"), QStringLiteral("portable-prepare")}, {QStringLiteral("store_generation"), gen}, {QStringLiteral("args"), QJsonObject{{QStringLiteral("ancestors"), 0}}}},
                 // Attempted connection-level & per-request tier escalation MUST fail!
                 {{QStringLiteral("command"), QStringLiteral("hello")}, {QStringLiteral("args"), QJsonObject{{QStringLiteral("tier"), QStringLiteral("administrative")}}}},
                 {{QStringLiteral("command"), QStringLiteral("diagnostic-status")}, {QStringLiteral("access_tier"), QStringLiteral("diagnostic")}, {QStringLiteral("store_generation"), gen}},
             }) {
            const QJsonObject r = semanticAgent.requestReply(forbidden);
            QVERIFY2(!r.value(QStringLiteral("ok")).toBool(), qPrintable(QJsonDocument(forbidden).toJson(QJsonDocument::Compact)));
            QCOMPARE(r.value(QStringLiteral("code")).toString(), QStringLiteral("unauthorized-tier"));
        }
        // Prompt MUST still be open after semantic refusal!
        QCOMPARE(output().takeoverRequestId(), promptId);

        // Diagnostic client can read diagnostic-status, CANNOT mutate or answer prompts or escalate!
        QVERIFY(diagClient.requestReply({
            {QStringLiteral("command"), QStringLiteral("diagnostic-status")},
            {QStringLiteral("store_generation"), gen},
        }).value(QStringLiteral("ok")).toBool());

        for (const QJsonObject &forbidden : QVector<QJsonObject>{
                 {{QStringLiteral("command"), QStringLiteral("play")}, {QStringLiteral("store_generation"), gen}},
                 {{QStringLiteral("command"), QStringLiteral("volume")}, {QStringLiteral("store_generation"), gen}, {QStringLiteral("args"), QJsonObject{{QStringLiteral("percent"), 50}}}},
                 {{QStringLiteral("command"), QStringLiteral("prompt-resolve")}, {QStringLiteral("store_generation"), gen}, {QStringLiteral("args"), QJsonObject{{QStringLiteral("request_id"), static_cast<qint64>(promptId)}, {QStringLiteral("accepted"), true}}}},
                 {{QStringLiteral("command"), QStringLiteral("hello")}, {QStringLiteral("args"), QJsonObject{{QStringLiteral("tier"), QStringLiteral("semantic")}}}},
             }) {
            const QJsonObject r = diagClient.requestReply(forbidden);
            QVERIFY(!r.value(QStringLiteral("ok")).toBool());
            QCOMPARE(r.value(QStringLiteral("code")).toString(), QStringLiteral("unauthorized-tier"));
        }
        QCOMPARE(output().takeoverRequestId(), promptId);

        // Non-interactive admin can read diagnostic-status, CANNOT answer an interactive-only DSD takeover prompt!
        QVERIFY(nonInteractiveAdmin.requestReply({
            {QStringLiteral("command"), QStringLiteral("diagnostic-status")},
            {QStringLiteral("store_generation"), gen},
        }).value(QStringLiteral("ok")).toBool());
        const QJsonObject adminPrompt = nonInteractiveAdmin.requestReply({
            {QStringLiteral("command"), QStringLiteral("prompt-resolve")},
            {QStringLiteral("store_generation"), gen},
            {QStringLiteral("args"), QJsonObject{{QStringLiteral("request_id"), static_cast<qint64>(promptId)}, {QStringLiteral("accepted"), true}}},
        });
        QVERIFY(!adminPrompt.value(QStringLiteral("ok")).toBool());
        QCOMPARE(adminPrompt.value(QStringLiteral("code")).toString(), QStringLiteral("unauthorized-tier"));
        QCOMPARE(output().takeoverRequestId(), promptId);

        // First authorized interactive client wins!
        const QJsonObject winA = interactiveA.requestReply({
            {QStringLiteral("command"), QStringLiteral("prompt-resolve")},
            {QStringLiteral("store_generation"), gen},
            {QStringLiteral("args"), QJsonObject{{QStringLiteral("request_id"), static_cast<qint64>(promptId)}, {QStringLiteral("accepted"), true}}},
        });
        QVERIFY(winA.value(QStringLiteral("ok")).toBool());
        QCOMPARE(winA.value(QStringLiteral("resolved")).toBool(), true);
        QCOMPARE(output().takeoverRequestId(), quint64{0});

        // Second interactive responder gets already-resolved!
        const QJsonObject loseB = interactiveB.requestReply({
            {QStringLiteral("command"), QStringLiteral("prompt-resolve")},
            {QStringLiteral("store_generation"), gen},
            {QStringLiteral("args"), QJsonObject{{QStringLiteral("request_id"), static_cast<qint64>(promptId)}, {QStringLiteral("accepted"), false}}},
        });
        QVERIFY(!loseB.value(QStringLiteral("ok")).toBool());
        QCOMPARE(loseB.value(QStringLiteral("code")).toString(), QStringLiteral("already-resolved"));

        // Verify DesktopControl tier enforcement as well.
        {
            QTemporaryDir ctlDir;
            QVERIFY(ctlDir.isValid());
            DesktopControl desktopCtl(ctlDir.path().toStdString(), gen.toStdString());
            QVERIFY(desktopCtl.listen());
            const QString ctlSock = QString::fromStdString(IpcSocket::controlPath(ctlDir.path().toStdString()));

            JsonLineClient semCtl;
            JsonLineClient diagCtl;
            QVERIFY(semCtl.connectTo(ctlSock));
            QVERIFY(diagCtl.connectTo(ctlSock));

            QVERIFY(semCtl.requestReply({
                {QStringLiteral("command"), QStringLiteral("hello")},
                {QStringLiteral("args"), QJsonObject{{QStringLiteral("tier"), QStringLiteral("semantic")}}},
            }).value(QStringLiteral("ok")).toBool());
            QCOMPARE(semCtl.requestReply({{QStringLiteral("command"), QStringLiteral("startup")}}).value(QStringLiteral("code")).toString(),
                     QStringLiteral("unauthorized-tier"));
            QCOMPARE(semCtl.requestReply({{QStringLiteral("command"), QStringLiteral("quit")}}).value(QStringLiteral("code")).toString(),
                     QStringLiteral("unauthorized-tier"));

            QVERIFY(diagCtl.requestReply({
                {QStringLiteral("command"), QStringLiteral("hello")},
                {QStringLiteral("args"), QJsonObject{{QStringLiteral("tier"), QStringLiteral("diagnostic")}}},
            }).value(QStringLiteral("ok")).toBool());
            QVERIFY(diagCtl.requestReply({{QStringLiteral("command"), QStringLiteral("instance")}}).value(QStringLiteral("ok")).toBool());
            QCOMPARE(diagCtl.requestReply({{QStringLiteral("command"), QStringLiteral("quit")}}).value(QStringLiteral("code")).toString(),
                     QStringLiteral("unauthorized-tier"));
        }

        // ---- I14 Secret redaction scan across ALL canary classes ----
        const QString canaryOAuth = QStringLiteral("ya29.CANARY_OAUTH_TOKEN_MZT_P4_111111");
        const QString canaryBearer = QStringLiteral("CANARY_BEARER_SECRET_MZT_P4_222222");
        const QString canaryCookie = QStringLiteral("CANARY_SAPISID_COOKIE_MZT_P4_333333");
        const QString canaryApiKey = QStringLiteral("CANARY_API_KEY_SECRET_MZT_P4_444444");
        const QString canarySessionMem = QStringLiteral("CANARY_SESSION_MEM_VAL_MZT_P4_555555");
        const QString canaryVaultPass = QStringLiteral("CANARY_VAULT_PASSPHRASE_MZT_P4_666666");
        const QString canaryProtected = QStringLiteral("CANARY_PROTECTED_FIELD_MZT_P4_777777");
        const QStringList allCanaries{
            canaryOAuth, canaryBearer, canaryCookie, canaryApiKey,
            canarySessionMem, canaryVaultPass, canaryProtected,
        };

        // Store a real session-memory secret in ExtensionSecrets AND construct a real vault passphrase Sensitive value.
        const std::string rootStd = m_stateRoot->path().toStdString();
        ExtensionSecrets secrets({rootStd}, rootStd, ExtensionSecretBackend::SessionMemory);
        bool putDone = false;
        ExtensionSecrets::Result putRes = ExtensionSecrets::Result::Unavailable;
        const std::string secretVal = canarySessionMem.toStdString();
        secrets.request("test.ext",
                        "fp-1",
                        "conn-1",
                        "oauth", ExtensionSecrets::Operation::Put,
                        secretVal,
                        muzaiten::native::Deadline(5000), [] { return true; },
                        [&](ExtensionSecrets::Result r, std::string_view) { putRes = r; putDone = true; });
        QVERIFY(QTest::qWaitFor([&] { return putDone; }, 2000));
        QCOMPARE(putRes, ExtensionSecrets::Result::Ok);
        const auto vaultPassVal = ExtensionSecrets::passphrase(canaryVaultPass.toStdString());
        QVERIFY(vaultPassVal != nullptr);
        SecretRedactor::ScopedSecret protectedFieldGuard(SecretRedactor::global(), canaryProtected.toUtf8());

        // Inject canaries into TimingHistory (traces) and verify redaction on read + diagnostic-status over IPC.
        TimingHistory::instance().host(9001, 1000, "attempt-canary", "play-request", true);
        TimingHistory::instance().bind(9001, 77, "attempt-canary");
        TimingHistory::instance().helper(77, muzaiten::native::Json{
            {"correlation", "attempt-canary"},
            {"stage", "helper-trace"},
            {"detail", muzaiten::jsonqt::jstr(QStringLiteral("Authorization: Bearer %1; Cookie: SAPISID=%2; api_key=%3; %4 %5 %6 %7")
                                           .arg(canaryBearer, canaryCookie, canaryApiKey, canaryOAuth,
                                                canarySessionMem, canaryVaultPass, canaryProtected))},
            {"access_token", muzaiten::jsonqt::jstr(canaryOAuth)},
            {"vault_payload", muzaiten::jsonqt::jstr(canaryVaultPass)},
        });

        diagClient.clearRawLog();
        const QJsonObject diagReply = diagClient.requestReply({
            {QStringLiteral("command"), QStringLiteral("diagnostic-status")},
            {QStringLiteral("store_generation"), gen},
        });
        QVERIFY(diagReply.value(QStringLiteral("ok")).toBool());

        // Also send a leaky command name that gets echoed back in an error message!
        (void)nonInteractiveAdmin.requestReply({
            {QStringLiteral("command"), QStringLiteral("bad-cmd Authorization: Bearer %1 %2").arg(canaryBearer, canarySessionMem)},
            {QStringLiteral("store_generation"), gen},
        });

        // Dedicated IpcServer whose handler emits EVERY canary class in projections, status, diagnostics, errors, and events!
        QTemporaryDir leakDir;
        QVERIFY(leakDir.isValid());
        IpcServer leakyServer;
        leakyServer.setHandler([&](const std::string &cmd, const muzaiten::native::Json &) -> muzaiten::native::Json {
            using muzaiten::native::Json;
            namespace jsonqt = muzaiten::jsonqt;
            if (cmd == "subscribe") {
                leakyServer.setCurrentClientSubscribed(true, {"trace"}, 0);
                return Json{{"subscribed", true}};
            }
            if (cmd == "leak-error") {
                return Json{{"error", jsonqt::jstr(
                         QStringLiteral("Failed with %1 Authorization: Bearer %2 Cookie: SAPISID=%3 api_key=%4 mem=%5 vault=%6 field=%7")
                             .arg(canaryOAuth, canaryBearer, canaryCookie, canaryApiKey,
                                  canarySessionMem, canaryVaultPass, canaryProtected))}};
            }
            return Json{
                {"projection", Json{
                    {"oauth", jsonqt::jstr(canaryOAuth)},
                    {"header", jsonqt::jstr(QStringLiteral("Authorization: Bearer %1").arg(canaryBearer))},
                    {"cookie_line", jsonqt::jstr(QStringLiteral("Cookie: SAPISID=%1").arg(canaryCookie))},
                    {"url", jsonqt::jstr(QStringLiteral("https://user:%1@api.example/x?api_key=%2").arg(canaryVaultPass, canaryApiKey))},
                    {"session_memory_value", jsonqt::jstr(canarySessionMem)},
                    {"keyring_payload", jsonqt::jstr(canaryVaultPass)},
                    {"input_box", Json{
                        {"protected", true},
                        {"value", jsonqt::jstr(canaryProtected)},
                        {"text", jsonqt::jstr(canaryProtected)},
                    }},
                }},
                {"raw_text", jsonqt::jstr(QStringLiteral("leaked: %1 %2 %3").arg(canarySessionMem, canaryVaultPass, canaryProtected))},
            };
        });
        const QString leakSock = leakDir.filePath(QStringLiteral("leak.sock"));
        QVERIFY(leakyServer.listen(leakSock.toStdString()));

        JsonLineClient leakProbe;
        QVERIFY(leakProbe.connectTo(leakSock));
        QVERIFY(leakProbe.requestReply({{QStringLiteral("command"), QStringLiteral("subscribe")}}).value(QStringLiteral("ok")).toBool());
        const QJsonObject projReply = leakProbe.requestReply({{QStringLiteral("command"), QStringLiteral("leak-projection")}});
        QVERIFY(projReply.value(QStringLiteral("ok")).toBool());
        const QJsonObject errReply = leakProbe.requestReply({{QStringLiteral("command"), QStringLiteral("leak-error")}});
        QVERIFY(!errReply.value(QStringLiteral("ok")).toBool());
        leakyServer.publishEvent("trace", 1, muzaiten::native::Json{
            {"type", "trace"},
            {"cookie", muzaiten::jsonqt::jstr(canaryCookie)},
            {"msg", muzaiten::jsonqt::jstr(QStringLiteral("event %1 %2 %3").arg(canaryOAuth, canarySessionMem, canaryProtected))},
        });
        (void)leakProbe.drainEvents(30);

        const QByteArray combinedWire = diagClient.allRawBytes()
            + nonInteractiveAdmin.allRawBytes()
            + leakProbe.allRawBytes()
            + muzaiten::jsonqt::toJsonBytes(TimingHistory::instance().playback("attempt-canary", false));
        QVERIFY(!combinedWire.isEmpty());
        for (const QString &canary : allCanaries) {
            QVERIFY2(!combinedWire.contains(canary.toUtf8()),
                     qPrintable(QStringLiteral("Canary secret leaked on wire/trace: %1").arg(canary)));
        }
        secrets.stop();
    }

    // ---- I15: Bounded per-client offering, stalled socket backpressure, non-blocking playback, external pins ----
    void boundedOfferingStalledSocketAndExternalPins()
    {
        IpcServer::ClientLimits tight;
        tight.maxRequestBytes = 64 * 1024;
        tight.maxOutboundBytes = 8 * 1024;
        tight.maxReadyReplyBytes = 8 * 1024;
        tight.maxPendingDeferredReplies = 4;
        tight.maxDeltaBacklog = 8;
        ipc().setLimits(tight);

        const QString sock = QString::fromStdString(ipc().serverPath());
        const QString gen = QStringLiteral("gen-ipc-1");

        // Start real audible playback on FakeBackend so we verify playback never blocks on a stalled client.
        Track playing = makeLocalTrack(QStringLiteral("LiveSong"), QStringLiteral("occ-live-1"));
        player().resetQueue({playing}, 0, -1, PlayerCore::QueueResetIntent::IntentionalReplace, {}, false);
        player().playAt(0);
        QVERIFY(drain(*m_client));
        QCOMPARE(player().playInstanceState(), PlayInstanceState::Audible);

        // Register an un-reclaimable external pin so diagnostic-status must report it explicitly.
        ipc().registerExternalPin({
            "pin-ext-compaction-1",
            "external-indexer",
            "Pinned base snapshot during external export",
            gen.toStdString(),
            1048576,
            false,
        });

        JsonLineClient slowSub;
        JsonLineClient healthyClient;
        JsonLineClient diagClient;
        QVERIFY(slowSub.connectTo(sock));
        QVERIFY(healthyClient.connectTo(sock));
        QVERIFY(diagClient.connectTo(sock));

        QVERIFY(slowSub.requestReply({
            {QStringLiteral("command"), QStringLiteral("hello")},
            {QStringLiteral("args"), QJsonObject{{QStringLiteral("client_id"), QStringLiteral("slow-sub")}, {QStringLiteral("tier"), QStringLiteral("semantic")}}},
        }).value(QStringLiteral("ok")).toBool());
        const QJsonObject subSlow = slowSub.requestReply({
            {QStringLiteral("command"), QStringLiteral("subscribe")},
            {QStringLiteral("store_generation"), gen},
            {QStringLiteral("args"), QJsonObject{{QStringLiteral("domains"), QJsonArray{QStringLiteral("queue"), QStringLiteral("playback")}}}},
        });
        QVERIFY(subSlow.value(QStringLiteral("ok")).toBool());
        const qint64 slowInitialAck = subSlow.value(QStringLiteral("acknowledged_revision")).toInteger();

        QVERIFY(healthyClient.requestReply({
            {QStringLiteral("command"), QStringLiteral("hello")},
            {QStringLiteral("args"), QJsonObject{{QStringLiteral("client_id"), QStringLiteral("healthy-1")}, {QStringLiteral("tier"), QStringLiteral("interactive")}}},
        }).value(QStringLiteral("ok")).toBool());
        QVERIFY(healthyClient.requestReply({
            {QStringLiteral("command"), QStringLiteral("subscribe")},
            {QStringLiteral("store_generation"), gen},
            {QStringLiteral("args"), QJsonObject{{QStringLiteral("domains"), QJsonArray{QStringLiteral("queue"), QStringLiteral("playback")}}}},
        }).value(QStringLiteral("ok")).toBool());

        QVERIFY(diagClient.requestReply({
            {QStringLiteral("command"), QStringLiteral("hello")},
            {QStringLiteral("args"), QJsonObject{{QStringLiteral("client_id"), QStringLiteral("diag-1")}, {QStringLiteral("tier"), QStringLiteral("diagnostic")}}},
        }).value(QStringLiteral("ok")).toBool());

        // Never read from `slowSub` while flooding 60 updates and checking healthyClient & playback stay unblocked!
        for (int i = 1; i <= 60; ++i) {
            QVector<QJsonObject> healthyEvents;
            const QJsonObject rep = healthyClient.requestReply({
                {QStringLiteral("command"), QStringLiteral("volume")},
                {QStringLiteral("store_generation"), gen},
                {QStringLiteral("args"), QJsonObject{{QStringLiteral("percent"), 20 + (i % 70)}}},
            }, &healthyEvents);
            QVERIFY(rep.value(QStringLiteral("ok")).toBool());
            const qint64 wm = rep.value(QStringLiteral("effect_watermark")).toInteger();
            QVERIFY(healthyClient.requestReply({
                {QStringLiteral("command"), QStringLiteral("ack")},
                {QStringLiteral("store_generation"), gen},
                {QStringLiteral("args"), QJsonObject{{QStringLiteral("revision"), wm}}},
            }).value(QStringLiteral("ok")).toBool());
            // Playback keeps progressing uninterrupted.
            m_backend->setPosition(i * 500);
            QCOMPARE(player().playInstanceState(), PlayInstanceState::Audible);
        }
        QCOMPARE(m_backend->position(), 30000);

        // Diagnostic status reports slow-sub rebase_required, dropped deltas, bounded outbound bytes, slow watermark, and external pin!
        const QJsonObject diag = diagClient.requestReply({
            {QStringLiteral("command"), QStringLiteral("diagnostic-status")},
            {QStringLiteral("store_generation"), gen},
        });
        QVERIFY(diag.value(QStringLiteral("ok")).toBool());
        const QJsonObject ipcDiag = diag.value(QStringLiteral("ipc")).toObject();
        QVERIFY(ipcDiag.value(QStringLiteral("slow_clients")).toInt() >= 1);
        QVERIFY(ipcDiag.value(QStringLiteral("total_dropped_deltas")).toInteger() > 0);
        QVERIFY(ipcDiag.value(QStringLiteral("total_rebase_transitions")).toInteger() >= 1);
        QCOMPARE(ipcDiag.value(QStringLiteral("min_acknowledged_revision")).toInteger(), slowInitialAck);

        bool foundSlow = false;
        bool foundHealthy = false;
        for (const auto &entryVal : ipcDiag.value(QStringLiteral("clients")).toArray()) {
            const QJsonObject c = entryVal.toObject();
            if (c.value(QStringLiteral("client_id")) == QLatin1String("slow-sub")) {
                foundSlow = true;
                QVERIFY(c.value(QStringLiteral("rebase_required")).toBool());
                QVERIFY(c.value(QStringLiteral("dropped_deltas")).toInteger() > 0);
                QVERIFY(c.value(QStringLiteral("outbound_queued_bytes")).toInteger() <= tight.maxOutboundBytes);
                QVERIFY(c.value(QStringLiteral("peak_outbound_bytes")).toInteger() <= tight.maxOutboundBytes);
            } else if (c.value(QStringLiteral("client_id")) == QLatin1String("healthy-1")) {
                foundHealthy = true;
                QVERIFY(!c.value(QStringLiteral("rebase_required")).toBool());
                QCOMPARE(c.value(QStringLiteral("dropped_deltas")).toInteger(), 0);
            }
        }
        QVERIFY(foundSlow && foundHealthy);

        bool foundPin = false;
        for (const auto &pinVal : diag.value(QStringLiteral("external_pins")).toArray()) {
            const QJsonObject pin = pinVal.toObject();
            if (pin.value(QStringLiteral("pin_id")) == QLatin1String("pin-ext-compaction-1")) {
                foundPin = true;
                QCOMPARE(pin.value(QStringLiteral("reclaimable")).toBool(), false);
                QCOMPARE(pin.value(QStringLiteral("bytes_held")).toInteger(), 1048576);
            }
        }
        QVERIFY(foundPin);

        // Slow client wakes up, drains socket, checks `ack` -> rebase_required=true, then `sync` -> clean rebase recovery!
        (void)slowSub.drainEvents(20);
        const QJsonObject slowAck = slowSub.requestReply({
            {QStringLiteral("command"), QStringLiteral("ack")},
            {QStringLiteral("store_generation"), gen},
            {QStringLiteral("args"), QJsonObject{{QStringLiteral("revision"), slowInitialAck}}},
        });
        QVERIFY(slowAck.value(QStringLiteral("ok")).toBool());
        QVERIFY(slowAck.value(QStringLiteral("rebase_required")).toBool());
        QVERIFY(slowAck.value(QStringLiteral("dropped_deltas")).toInteger() > 0);

        const QJsonObject slowSync = slowSub.requestReply({
            {QStringLiteral("command"), QStringLiteral("sync")},
            {QStringLiteral("store_generation"), gen},
        });
        QVERIFY(slowSync.value(QStringLiteral("ok")).toBool());
        QVERIFY(slowSync.value(QStringLiteral("rebased")).toBool());
        QCOMPARE(slowSync.value(QStringLiteral("rebase_required")).toBool(), false);

        // After sync, slowSub receives subsequent live deltas again cleanly!
        QVERIFY(healthyClient.requestReply({
            {QStringLiteral("command"), QStringLiteral("volume")},
            {QStringLiteral("store_generation"), gen},
            {QStringLiteral("args"), QJsonObject{{QStringLiteral("percent"), 77}}},
        }).value(QStringLiteral("ok")).toBool());
        QVector<QJsonObject> recoveredEvents;
        QVERIFY(slowSub.waitForEvent([](const QJsonObject &ev) {
            return ev.value(QStringLiteral("type")) == QLatin1String("delta");
        }, recoveredEvents));

        // Verify deferred-reply cap & direct-reply outbound overflow eviction on an isolated IpcServer.
        QTemporaryDir capDir;
        QVERIFY(capDir.isValid());
        IpcServer capServer;
        IpcServer::ClientLimits capLimits;
        capLimits.maxOutboundBytes = 2048;
        capLimits.maxReadyReplyBytes = 2048;
        capLimits.maxPendingDeferredReplies = 2;
        capLimits.maxDeltaBacklog = 4;
        capServer.setLimits(capLimits);

        QVector<IpcServer::Reply> heldReplies;
        capServer.setHandler([&](const std::string &cmd, const muzaiten::native::Json &) -> muzaiten::native::Json {
            if (cmd == "hold") {
                heldReplies.push_back(capServer.deferReply());
                return muzaiten::native::Json::object();
            }
            if (cmd == "big") {
                return muzaiten::native::Json{{"blob", std::string(3000, 'A')}};
            }
            return muzaiten::native::Json{{"pong", true}};
        });
        const QString capSock = capDir.filePath(QStringLiteral("cap.sock"));
        QVERIFY(capServer.listen(capSock.toStdString()));

        // 1. Pending deferred reply cap refuses 3rd concurrent deferral with `client-backpressure` while sibling stays healthy.
        JsonLineClient holdClient;
        JsonLineClient siblingClient;
        QVERIFY(holdClient.connectTo(capSock));
        QVERIFY(siblingClient.connectTo(capSock));

        holdClient.sendRaw({{QStringLiteral("command"), QStringLiteral("hold")}});
        holdClient.sendRaw({{QStringLiteral("command"), QStringLiteral("hold")}});
        holdClient.sendRaw({{QStringLiteral("command"), QStringLiteral("hold")}});
        QVERIFY(QTest::qWaitFor([&] { return capServer.stats().refusedDeferredReplies >= 1; }, 2000));
        QVERIFY(siblingClient.requestReply({{QStringLiteral("command"), QStringLiteral("ping")}}).value(QStringLiteral("pong")).toBool());
        // Release the 2 valid held replies; 3rd deferral returned empty and its reply in order is client-backpressure.
        QCOMPARE(heldReplies.size(), 3);
        QVERIFY(static_cast<bool>(heldReplies[0]));
        QVERIFY(static_cast<bool>(heldReplies[1]));
        QVERIFY(!static_cast<bool>(heldReplies[2]));
        for (int i = 0; i < 2; ++i) {
            heldReplies[i](muzaiten::native::Json{{"released", i}});
        }
        QVector<QJsonObject> holdFrames;
        QVERIFY(QTest::qWaitFor([&] {
            holdClient.pumpRead();
            while (true) {
                auto drained = holdClient.drainEvents(0);
                if (drained.isEmpty()) break;
                holdFrames += drained;
            }
            return holdFrames.size() >= 3;
        }, 2000));
        QCOMPARE(holdFrames[2].value(QStringLiteral("code")).toString(), QStringLiteral("client-backpressure"));

        // 2. A single legitimate head-of-line reply > maxOutboundBytes succeeds on a healthy empty socket.
        const QJsonObject bigOk = siblingClient.requestReply({{QStringLiteral("command"), QStringLiteral("big")}});
        QVERIFY(bigOk.value(QStringLiteral("ok")).toBool());
        QCOMPARE(bigOk.value(QStringLiteral("blob")).toString().size(), 3000);
        QCOMPARE(capServer.stats().evictedSlowClients, quint64{0});

        // 3. Out-of-order replies queued behind a pending deferral exceeding maxReadyReplyBytes evict ONLY that client.
        JsonLineClient readyOverflowClient;
        QVERIFY(readyOverflowClient.connectTo(capSock));
        readyOverflowClient.sendRaw({{QStringLiteral("command"), QStringLiteral("hold")}});
        readyOverflowClient.sendRaw({{QStringLiteral("command"), QStringLiteral("big")}});
        QVERIFY(QTest::qWaitFor([&] { return capServer.stats().evictedSlowClients >= 1; }, 2000));
        QCOMPARE(capServer.stats().lastEvictionReason, QStringLiteral("ready-reply-buffer-exceeded"));
        QVERIFY(siblingClient.requestReply({{QStringLiteral("command"), QStringLiteral("ping")}}).value(QStringLiteral("pong")).toBool());

        // 4. Stalled unread client saturating kernel + outbound userspace buffer is evicted with outbound-buffer-exceeded.
        const quint64 evictedBeforeFlood = capServer.stats().evictedSlowClients;
        JsonLineClient overflowClient;
        QVERIFY(overflowClient.connectTo(capSock));
        for (int i = 0; i < 256; ++i) {
            overflowClient.sendRaw({{QStringLiteral("command"), QStringLiteral("big")}});
        }
        QVERIFY(QTest::qWaitFor([&] { return capServer.stats().evictedSlowClients > evictedBeforeFlood; }, 3000));
        QCOMPARE(capServer.stats().lastEvictionReason, QStringLiteral("outbound-buffer-exceeded"));
        QVERIFY(siblingClient.requestReply({{QStringLiteral("command"), QStringLiteral("ping")}}).value(QStringLiteral("pong")).toBool());
    }

    // ---- Blocking #1 witness: >maxOutboundBytes queue/sync replies succeed on healthy clients ----
    void largeQueueDefaultLimitsAndSyncRecovery()
    {
        // Verify default production limits (2 MiB outbound / 2 MiB ready-reply caps),
        // then apply a 256 KiB cap to exercise replies exceeding maxOutboundBytes.
        const IpcServer::ClientLimits defaults;
        QCOMPARE(defaults.maxOutboundBytes, qsizetype{2 * 1024 * 1024});
        QCOMPARE(defaults.maxReadyReplyBytes, qsizetype{2 * 1024 * 1024});
        IpcServer::ClientLimits replyCapLimits = defaults;
        replyCapLimits.maxOutboundBytes = 256 * 1024;
        replyCapLimits.maxReadyReplyBytes = 256 * 1024;
        ipc().setLimits(replyCapLimits);

        const QString sock = QString::fromStdString(ipc().serverPath());
        const QString gen = QStringLiteral("gen-ipc-1");

        JsonLineClient healthy;
        JsonLineClient subClient;
        QVERIFY(healthy.connectTo(sock));
        QVERIFY(subClient.connectTo(sock));

        QVERIFY(healthy.requestReply({
            {QStringLiteral("command"), QStringLiteral("hello")},
            {QStringLiteral("args"), QJsonObject{{QStringLiteral("client_id"), QStringLiteral("healthy-large")}, {QStringLiteral("tier"), QStringLiteral("interactive")}}},
        }).value(QStringLiteral("ok")).toBool());

        // Append 2,100 rows in 100-row batches (each request stays under the 64 KiB request cap).
        constexpr int kBatchCount = 21;
        constexpr int kBatchSize = 100;
        constexpr int kTotalRows = kBatchCount * kBatchSize;
        for (int b = 0; b < kBatchCount; ++b) {
            QJsonArray batch;
            for (int j = 0; j < kBatchSize; ++j) {
                const int idx = b * kBatchSize + j;
                batch.append(makeTrackJson(QStringLiteral("LargeQueueTrack-%1").arg(idx, 4, 10, QLatin1Char('0')),
                                           QStringLiteral("occ-large-%1").arg(idx)));
            }
            const QJsonObject rep = healthy.requestReply({
                {QStringLiteral("command"), QStringLiteral("queue-append")},
                {QStringLiteral("store_generation"), gen},
                {QStringLiteral("args"), QJsonObject{{QStringLiteral("tracks"), batch}}},
            });
            QVERIFY2(rep.value(QStringLiteral("ok")).toBool(), qPrintable(QJsonDocument(rep).toJson(QJsonDocument::Compact)));
        }
        QCOMPARE(player().queue().size(), kTotalRows);

        const quint64 evictedBefore = ipc().stats().evictedSlowClients;

        // `queue` reply exceeds 256 KiB yet succeeds cleanly on a healthy client with 0 evictions.
        healthy.clearRawLog();
        const QJsonObject queueRep = healthy.requestReply({
            {QStringLiteral("command"), QStringLiteral("queue")},
            {QStringLiteral("store_generation"), gen},
        }, nullptr, 5000);
        QVERIFY(queueRep.value(QStringLiteral("ok")).toBool());
        QCOMPARE(queueRep.value(QStringLiteral("tracks")).toArray().size(), kTotalRows);
        QVERIFY2(healthy.allRawBytes().size() > replyCapLimits.maxOutboundBytes,
                 qPrintable(QStringLiteral("Expected queue reply > %1 bytes, got %2")
                                .arg(replyCapLimits.maxOutboundBytes).arg(healthy.allRawBytes().size())));
        QCOMPARE(ipc().stats().evictedSlowClients, evictedBefore);

        // Drive subscribed client into rebase-required, then verify `sync` (>256 KiB) recovers cleanly!
        QVERIFY(subClient.requestReply({
            {QStringLiteral("command"), QStringLiteral("hello")},
            {QStringLiteral("args"), QJsonObject{{QStringLiteral("client_id"), QStringLiteral("large-rebase-sub")}, {QStringLiteral("tier"), QStringLiteral("semantic")}}},
        }).value(QStringLiteral("ok")).toBool());
        const QJsonObject subRep = subClient.requestReply({
            {QStringLiteral("command"), QStringLiteral("subscribe")},
            {QStringLiteral("store_generation"), gen},
            {QStringLiteral("args"), QJsonObject{{QStringLiteral("domains"), QJsonArray{QStringLiteral("queue"), QStringLiteral("playback")}}}},
        });
        QVERIFY(subRep.value(QStringLiteral("ok")).toBool());
        const qint64 subInitialAck = subRep.value(QStringLiteral("acknowledged_revision")).toInteger();

        // Overflow maxDeltaBacklog (64) without acking so subClient transitions to rebase_required.
        for (int i = 0; i < defaults.maxDeltaBacklog + 16; ++i) {
            QVERIFY(healthy.requestReply({
                {QStringLiteral("command"), QStringLiteral("volume")},
                {QStringLiteral("store_generation"), gen},
                {QStringLiteral("args"), QJsonObject{{QStringLiteral("percent"), 20 + (i % 70)}}},
            }).value(QStringLiteral("ok")).toBool());
        }
        (void)subClient.drainEvents(20);
        const QJsonObject ackRep = subClient.requestReply({
            {QStringLiteral("command"), QStringLiteral("ack")},
            {QStringLiteral("store_generation"), gen},
            {QStringLiteral("args"), QJsonObject{{QStringLiteral("revision"), subInitialAck}}},
        });
        QVERIFY(ackRep.value(QStringLiteral("ok")).toBool());
        QVERIFY(ackRep.value(QStringLiteral("rebase_required")).toBool());

        subClient.clearRawLog();
        const QJsonObject syncRep = subClient.requestReply({
            {QStringLiteral("command"), QStringLiteral("sync")},
            {QStringLiteral("store_generation"), gen},
        }, nullptr, 5000);
        QVERIFY(syncRep.value(QStringLiteral("ok")).toBool());
        QVERIFY(syncRep.value(QStringLiteral("rebased")).toBool());
        QCOMPARE(syncRep.value(QStringLiteral("rebase_required")).toBool(), false);
        QCOMPARE(syncRep.value(QStringLiteral("tracks")).toArray().size(), kTotalRows);
        QVERIFY2(subClient.allRawBytes().size() > replyCapLimits.maxOutboundBytes,
                 qPrintable(QStringLiteral("Expected sync reply > %1 bytes, got %2")
                                .arg(replyCapLimits.maxOutboundBytes).arg(subClient.allRawBytes().size())));
        QCOMPARE(ipc().stats().evictedSlowClients, evictedBefore);

        // Live delta flow resumes after large sync rebase!
        QVERIFY(healthy.requestReply({
            {QStringLiteral("command"), QStringLiteral("volume")},
            {QStringLiteral("store_generation"), gen},
            {QStringLiteral("args"), QJsonObject{{QStringLiteral("percent"), 64}}},
        }).value(QStringLiteral("ok")).toBool());
        QVector<QJsonObject> resumedEvents;
        QVERIFY(subClient.waitForEvent([](const QJsonObject &ev) {
            return ev.value(QStringLiteral("type")) == QLatin1String("delta");
        }, resumedEvents));

        // Meanwhile, a stalled unread client pipelining large `queue` replies STILL gets evicted cleanly.
        JsonLineClient stalledClient;
        QVERIFY(stalledClient.connectTo(sock));
        for (int i = 0; i < 8; ++i) {
            stalledClient.sendRaw({
                {QStringLiteral("command"), QStringLiteral("queue")},
                {QStringLiteral("store_generation"), gen},
            });
        }
        QVERIFY(QTest::qWaitFor([&] { return ipc().stats().evictedSlowClients > evictedBefore; }, 3000));
        QCOMPARE(ipc().stats().lastEvictionReason, QStringLiteral("outbound-buffer-exceeded"));
        QVERIFY(healthy.requestReply({
            {QStringLiteral("command"), QStringLiteral("status")},
            {QStringLiteral("store_generation"), gen},
        }).value(QStringLiteral("ok")).toBool());
    }

    // ---- Blocking #2 witness: pipelining >32 deferring requests returns client-backpressure with zero side effects ----
    void refusedDeferReplyExecutesZeroSideEffects()
    {
        // 1. IpcServer at default limits (maxPendingDeferredReplies == 32).
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        IpcServer server;
        const int cap = server.limits().maxPendingDeferredReplies;
        QCOMPARE(cap, 32);

        int executedSideEffects = 0;
        QVector<IpcServer::Reply> held;
        server.setHandler([&](const std::string &cmd, const muzaiten::native::Json &args) -> muzaiten::native::Json {
            if (cmd == "defer-mutate") {
                auto reply = server.deferReply();
                if (!reply) {
                    return muzaiten::native::Json{{"error", "Deferred reply unavailable"}};
                }
                ++executedSideEffects;
                held.push_back(std::move(reply));
                return muzaiten::native::Json::object();
            }
            Q_UNUSED(args);
            return muzaiten::native::Json{{"ok_ping", true}};
        });
        const QString sock = dir.filePath(QStringLiteral("defer.sock"));
        QVERIFY(server.listen(sock.toStdString()));

        JsonLineClient client;
        QVERIFY(client.connectTo(sock));
        constexpr int kTotal = 40;
        for (int i = 0; i < kTotal; ++i) {
            client.sendRaw({
                {QStringLiteral("command"), QStringLiteral("defer-mutate")},
                {QStringLiteral("args"), QJsonObject{{QStringLiteral("seq"), i}}},
            });
        }
        QVERIFY(QTest::qWaitFor([&] {
            return held.size() == cap && server.stats().refusedDeferredReplies == static_cast<quint64>(kTotal - cap);
        }, 3000));
        // Requests 33..40 MUST NOT execute any side effects.
        QCOMPARE(executedSideEffects, cap);

        for (int i = 0; i < held.size(); ++i) {
            held[i](muzaiten::native::Json{{"seq", i}});
        }
        QVector<QJsonObject> frames;
        QVERIFY(QTest::qWaitFor([&] {
            client.pumpRead();
            frames += client.drainEvents(0);
            return frames.size() >= kTotal;
        }, 3000));
        QCOMPARE(frames.size(), kTotal);
        for (int i = 0; i < cap; ++i) {
            QVERIFY2(frames[i].value(QStringLiteral("ok")).toBool(), qPrintable(QString::number(i)));
            QCOMPARE(frames[i].value(QStringLiteral("seq")).toInt(), i);
        }
        for (int i = cap; i < kTotal; ++i) {
            QVERIFY(!frames[i].value(QStringLiteral("ok")).toBool());
            QCOMPARE(frames[i].value(QStringLiteral("code")).toString(), QStringLiteral("client-backpressure"));
        }
        QCOMPARE(executedSideEffects, cap);

        // 2. DesktopControl deferring callers (`navigate` wait=true and `quit` wait=true) execute zero side effects on refusal.
        QTemporaryDir ctlDir;
        QVERIFY(ctlDir.isValid());
        DesktopControl desktopCtl(ctlDir.path().toStdString(), "gen-ipc-1");
        int navigateCalls = 0;
        int shutdownCalls = 0;
        desktopCtl.navigate = [&](const std::string &) {
            ++navigateCalls;
            return false;
        };
        auto shutdownConn = desktopCtl.shutdownRequested.connectScoped([&] { ++shutdownCalls; });
        QVERIFY(desktopCtl.listen());

        JsonLineClient ctlClient;
        QVERIFY(ctlClient.connectTo(QString::fromStdString(IpcSocket::controlPath(ctlDir.path().toStdString()))));
        // Occupy all 32 deferred slots with short-lived `startup` wait requests.
        for (int i = 0; i < cap; ++i) {
            ctlClient.sendRaw({
                {QStringLiteral("command"), QStringLiteral("startup")},
                {QStringLiteral("args"), QJsonObject{{QStringLiteral("wait"), QStringLiteral("never_stage")}, {QStringLiteral("timeout_ms"), 120}}},
            });
        }
        // 33rd and 34th are mutating deferred commands; both must fail with client-backpressure and ZERO side effects!
        ctlClient.sendRaw({
            {QStringLiteral("command"), QStringLiteral("navigate")},
            {QStringLiteral("args"), QJsonObject{{QStringLiteral("target"), QStringLiteral("queue")}, {QStringLiteral("wait"), true}, {QStringLiteral("timeout_ms"), 120}}},
        });
        ctlClient.sendRaw({
            {QStringLiteral("command"), QStringLiteral("quit")},
            {QStringLiteral("args"), QJsonObject{{QStringLiteral("wait"), true}}},
        });

        QVector<QJsonObject> ctlFrames;
        QVERIFY(QTest::qWaitFor([&] {
            ctlClient.pumpRead();
            ctlFrames += ctlClient.drainEvents(0);
            return ctlFrames.size() >= cap + 2;
        }, 3000));
        QCOMPARE(ctlFrames.size(), cap + 2);
        QCOMPARE(ctlFrames[cap].value(QStringLiteral("ok")).toBool(), false);
        QCOMPARE(ctlFrames[cap].value(QStringLiteral("code")).toString(), QStringLiteral("client-backpressure"));
        QCOMPARE(ctlFrames[cap + 1].value(QStringLiteral("ok")).toBool(), false);
        QCOMPARE(ctlFrames[cap + 1].value(QStringLiteral("code")).toString(), QStringLiteral("client-backpressure"));
        QCOMPARE(navigateCalls, 0);
        QCOMPARE(shutdownCalls, 0);
    }

    // ---- Item #4 witness: global actor/byte bounds + read-only bypass + idle expiry sweep on dedup cache ----
    void dedupCacheGlobalBoundsAndReadOnlyBypass()
    {
        const QString sock = QString::fromStdString(ipc().serverPath());
        const QString gen = QStringLiteral("gen-ipc-1");
        const qint64 inc = static_cast<qint64>(core().ipcIncarnation());

        JsonLineClient diagClient;
        JsonLineClient mutClient;
        QVERIFY(diagClient.connectTo(sock));
        QVERIFY(mutClient.connectTo(sock));

        QVERIFY(diagClient.requestReply({
            {QStringLiteral("command"), QStringLiteral("hello")},
            {QStringLiteral("args"), QJsonObject{{QStringLiteral("client_id"), QStringLiteral("diag-flood")}, {QStringLiteral("tier"), QStringLiteral("diagnostic")}}},
        }).value(QStringLiteral("ok")).toBool());

        // 1. Read-only queries rotating 200 unique actor_ids with command_id MUST NOT allocate dedup windows or bytes!
        const auto beforeReads = core().ipcDedupStats();
        QCOMPARE(beforeReads.trackedActors, 0);
        QCOMPARE(beforeReads.totalEntries, 0);
        QCOMPARE(beforeReads.totalBytes, qsizetype{0});
        for (int i = 0; i < 200; ++i) {
            const QString actor = QStringLiteral("diag-actor-%1").arg(i);
            const QJsonObject rep = diagClient.requestReply({
                {QStringLiteral("command"), (i % 2 == 0) ? QStringLiteral("status") : QStringLiteral("diagnostic-status")},
                {QStringLiteral("actor_id"), actor},
                {QStringLiteral("command_id"), 1},
                {QStringLiteral("store_generation"), gen},
                {QStringLiteral("incarnation"), inc},
            });
            QVERIFY(rep.value(QStringLiteral("ok")).toBool());
        }
        const auto afterReads = core().ipcDedupStats();
        QCOMPARE(afterReads.trackedActors, 0);
        QCOMPARE(afterReads.totalEntries, 0);
        QCOMPARE(afterReads.totalBytes, qsizetype{0});

        // 2. Rotating 550 unique actor_ids on mutating commands stays strictly under default global bounds (128 actors, 2 MiB)!
        constexpr int kRotatedActors = 550;
        for (int i = 0; i < kRotatedActors; ++i) {
            const QString actor = QStringLiteral("mut-actor-%1").arg(i);
            const QJsonObject rep = mutClient.requestReply({
                {QStringLiteral("command"), QStringLiteral("volume")},
                {QStringLiteral("actor_id"), actor},
                {QStringLiteral("command_id"), 1},
                {QStringLiteral("store_generation"), gen},
                {QStringLiteral("incarnation"), inc},
                {QStringLiteral("args"), QJsonObject{{QStringLiteral("percent"), 20 + (i % 70)}}},
            });
            QVERIFY(rep.value(QStringLiteral("ok")).toBool());
            QCOMPARE(rep.value(QStringLiteral("deduplicated")).toBool(), false);
        }
        const auto stats = core().ipcDedupStats();
        QVERIFY2(stats.trackedActors > 0 && stats.trackedActors <= stats.maxActors,
                 qPrintable(QStringLiteral("trackedActors=%1 maxActors=%2").arg(stats.trackedActors).arg(stats.maxActors)));
        QVERIFY2(stats.totalBytes > 0 && stats.totalBytes <= stats.maxTotalBytes,
                 qPrintable(QStringLiteral("totalBytes=%1 maxTotalBytes=%2").arg(stats.totalBytes).arg(stats.maxTotalBytes)));

        // Diagnostic status reports matching dedup_cache bounds.
        const QJsonObject diag = diagClient.requestReply({
            {QStringLiteral("command"), QStringLiteral("diagnostic-status")},
            {QStringLiteral("store_generation"), gen},
        });
        QVERIFY(diag.value(QStringLiteral("ok")).toBool());
        const QJsonObject dedupJson = diag.value(QStringLiteral("dedup_cache")).toObject();
        QCOMPARE(dedupJson.value(QStringLiteral("tracked_actors")).toInt(), stats.trackedActors);
        QCOMPARE(dedupJson.value(QStringLiteral("total_bytes")).toInteger(), static_cast<qint64>(stats.totalBytes));

        // Most recent actor still deduplicates cleanly!
        const int lastIdx = kRotatedActors - 1;
        const QJsonObject replayLast = mutClient.requestReply({
            {QStringLiteral("command"), QStringLiteral("volume")},
            {QStringLiteral("actor_id"), QStringLiteral("mut-actor-%1").arg(lastIdx)},
            {QStringLiteral("command_id"), 1},
            {QStringLiteral("store_generation"), gen},
            {QStringLiteral("incarnation"), inc},
            {QStringLiteral("args"), QJsonObject{{QStringLiteral("percent"), 20 + (lastIdx % 70)}}},
        });
        QVERIFY(replayLast.value(QStringLiteral("ok")).toBool());
        QCOMPARE(replayLast.value(QStringLiteral("deduplicated")).toBool(), true);

        // 3. Advancing clock past dedup window reclaims expired entries even from idle actors that never return!
        m_clock.advanceMs(6000);
        QVERIFY(mutClient.requestReply({
            {QStringLiteral("command"), QStringLiteral("volume")},
            {QStringLiteral("actor_id"), QStringLiteral("fresh-post-expiry")},
            {QStringLiteral("command_id"), 1},
            {QStringLiteral("store_generation"), gen},
            {QStringLiteral("incarnation"), inc},
            {QStringLiteral("args"), QJsonObject{{QStringLiteral("percent"), 45}}},
        }).value(QStringLiteral("ok")).toBool());
        const auto afterSweep = core().ipcDedupStats();
        QCOMPARE(afterSweep.totalEntries, 1);
        QVERIFY(afterSweep.totalBytes < stats.totalBytes);

        // 4. Tight global byte bound evicts globally oldest entries to stay strictly <= maxTotalBytes.
        core().setIpcDedupBounds(128, 4096);
        for (int i = 0; i < 40; ++i) {
            QVERIFY(mutClient.requestReply({
                {QStringLiteral("command"), QStringLiteral("volume")},
                {QStringLiteral("actor_id"), QStringLiteral("byte-cap-actor-%1").arg(i)},
                {QStringLiteral("command_id"), 1},
                {QStringLiteral("store_generation"), gen},
                {QStringLiteral("incarnation"), inc},
                {QStringLiteral("args"), QJsonObject{{QStringLiteral("percent"), 30 + (i % 50)}}},
            }).value(QStringLiteral("ok")).toBool());
        }
        const auto tightStats = core().ipcDedupStats();
        QVERIFY2(tightStats.totalBytes <= 4096,
                 qPrintable(QStringLiteral("totalBytes=%1 exceeded 4096").arg(tightStats.totalBytes)));
    }

    // ---- Item #5 witness: SecretRedactor JSON object key redaction, deep (20-level) JSON preservation, live retention >1024 ----
    void secretRedactorKeysDeepJsonAndLiveRetention()
    {
        SecretRedactor redactor;
        const QString liveSecret = QStringLiteral("CANARY_KEY_SECRET_LIVE_998877");
        const QString patternBearer = QStringLiteral("CANARY_KEY_BEARER_887766");
        const QString patternOAuth = QStringLiteral("ya29.CANARY_KEY_OAUTH_776655");
        SecretRedactor::ScopedSecret guard(redactor, liveSecret.toUtf8());

        // 1. JSON object keys containing registered secrets or credential patterns are scrubbed.
        using muzaiten::native::Json;
        namespace jsonqt = muzaiten::jsonqt;
        const Json inputWithSecretKeys{
            {"safe_key", "safe_value"},
            {jsonqt::jstr(QStringLiteral("prefix_%1_suffix").arg(liveSecret)), "nested_val"},
            {jsonqt::jstr(QStringLiteral("Authorization: Bearer %1").arg(patternBearer)), 42},
            {jsonqt::jstr(QStringLiteral("oauth_%1").arg(patternOAuth)), Json{
                {jsonqt::jstr(QStringLiteral("inner_%1").arg(liveSecret)), "inner_safe"},
            }},
        };
        const Json redactedKeys = redactor.redactJson(inputWithSecretKeys);
        const QByteArray serializedKeys = jsonqt::toJsonBytes(redactedKeys);
        QVERIFY(!serializedKeys.contains(liveSecret.toUtf8()));
        QVERIFY(!serializedKeys.contains(patternBearer.toUtf8()));
        QVERIFY(!serializedKeys.contains(patternOAuth.toUtf8()));
        QCOMPARE(jsonqt::qstr(redactedKeys, "safe_key"), QStringLiteral("safe_value"));
        QVERIFY(redactedKeys.contains("prefix_[redacted]_suffix"));

        // 2. Deep (20-level) JSON is preserved (not prematurely blanked at ~16 levels), while secrets at depth 20 are redacted.
        Json deepLeaf{
            {"keep", "legitimate-leaf-20"},
            {"leak", jsonqt::jstr(QStringLiteral("wrapped %1").arg(liveSecret))},
        };
        Json nested20 = deepLeaf;
        for (int level = 19; level >= 0; --level) {
            nested20 = Json{{jsonqt::jstr(QStringLiteral("lvl_%1").arg(level)), std::move(nested20)}};
        }
        const Json redacted20 = redactor.redactJson(nested20);
        Json cursor = redacted20;
        for (int level = 0; level <= 19; ++level) {
            const QString k = QStringLiteral("lvl_%1").arg(level);
            const std::string ks = jsonqt::jstr(k);
            QVERIFY2(cursor.contains(ks), qPrintable(QStringLiteral("Missing %1 at level %2").arg(k).arg(level)));
            QVERIFY2(!jsonqt::boolField(cursor, "redacted"),
                     qPrintable(QStringLiteral("Prematurely blanked at level %1").arg(level)));
            cursor = jsonqt::fieldObject(cursor, ks);
        }
        QCOMPARE(jsonqt::qstr(cursor, "keep"), QStringLiteral("legitimate-leaf-20"));
        QCOMPARE(jsonqt::qstr(cursor, "leak"), QStringLiteral("wrapped [redacted]"));
        QVERIFY(!jsonqt::toJsonBytes(redacted20).contains(liveSecret.toUtf8()));

        // Excessively deep (36-level) JSON is still bounded cleanly at depth 32.
        Json nested36{{"too_deep", "value"}};
        for (int level = 35; level >= 0; --level) {
            nested36 = Json{{jsonqt::jstr(QStringLiteral("d_%1").arg(level)), std::move(nested36)}};
        }
        const Json redacted36 = redactor.redactJson(nested36);
        QVERIFY(!jsonqt::toJsonBytes(redacted36).contains("too_deep"));

        // 3. Registering >1,024 live secrets never silently evicts earlier still-live secrets; duplicate handles refcount cleanly.
        SecretRedactor manyRedactor;
        std::vector<SecretRedactor::ScopedSecret> liveGuards;
        constexpr int kSecretCount = 1100;
        liveGuards.reserve(kSecretCount);
        for (int i = 0; i < kSecretCount; ++i) {
            const QByteArray s = QStringLiteral("LIVE_SECRET_RETENTION_%1_CANARY").arg(i, 4, 10, QLatin1Char('0')).toUtf8();
            liveGuards.emplace_back(manyRedactor, s);
        }
        QCOMPARE(manyRedactor.registeredCount(), kSecretCount);
        const QString firstSecret = QStringLiteral("LIVE_SECRET_RETENTION_0000_CANARY");
        const QString lastSecret = QStringLiteral("LIVE_SECRET_RETENTION_1099_CANARY");
        QCOMPARE(QString::fromStdString(manyRedactor.redactString(QStringLiteral("a=%1 b=%2").arg(firstSecret, lastSecret).toStdString())),
                 QStringLiteral("a=[redacted] b=[redacted]"));

        // Duplicate registration + unregistration keeps original live secret redacted.
        {
            SecretRedactor::ScopedSecret dup(manyRedactor, firstSecret.toUtf8());
            QCOMPARE(manyRedactor.registeredCount(), kSecretCount + 1);
        }
        QCOMPARE(manyRedactor.registeredCount(), kSecretCount);
        QCOMPARE(QString::fromStdString(manyRedactor.redactString(firstSecret.toStdString())), QStringLiteral("[redacted]"));

        liveGuards.clear();
        QCOMPARE(manyRedactor.registeredCount(), 0);
        QCOMPARE(QString::fromStdString(manyRedactor.redactString(firstSecret.toStdString())), firstSecret);
    }

    void secretRedactorComprehensivePatternsAndThroughput()
    {
        SecretRedactor redactor;

        // 1. PEM private keys (RSA, EC, generic, multi-block, malformed begin).
        const std::string pemInput =
            "before -----BEGIN RSA PRIVATE KEY-----\nMIIEowIBAAKCAQEAsecret\n-----END RSA PRIVATE KEY----- "
            "mid -----BEGIN PRIVATE KEY-----\nABCD\n-----END PRIVATE KEY----- after";
        QCOMPARE(redactor.redactString(pemInput),
                 std::string("before [redacted private key] mid [redacted private key] after"));
        const std::string badPem = "-----BEGIN bad_label PRIVATE KEY-----body-----END PRIVATE KEY-----";
        QCOMPARE(redactor.redactString(badPem), badPem);

        // 2. Authorization / Proxy-Authorization headers (all schemes, raw, icase, hyphen prefix).
        QCOMPARE(redactor.redactString("Authorization: Bearer abc123456789 extra"),
                 std::string("Authorization: [redacted] extra"));
        QCOMPARE(redactor.redactString("proxy-authorization: Basic dXNlcjpwYXNz, next=1"),
                 std::string("proxy-authorization: [redacted], next=1"));
        QCOMPARE(redactor.redactString("Authorization: Digest resp123; realm=x"),
                 std::string("Authorization: [redacted]; realm=x"));
        QCOMPARE(redactor.redactString("Authorization: OAuth tok999"),
                 std::string("Authorization: [redacted]"));
        QCOMPARE(redactor.redactString("Authorization: Token mytok"),
                 std::string("Authorization: [redacted]"));
        QCOMPARE(redactor.redactString("Authorization: custom raw value, tail"),
                 std::string("Authorization: [redacted], tail"));
        QCOMPARE(redactor.redactString("foo-Authorization: secretVal"),
                 std::string("foo-Authorization: [redacted]"));

        // 3. Standalone Bearer / Basic credentials (>=8 chars redacted, <8 preserved).
        QCOMPARE(redactor.redactString("header bearer AbCdEf1234567890 done"),
                 std::string("header bearer [redacted] done"));
        QCOMPARE(redactor.redactString("header Basic 12345678 done"),
                 std::string("header Basic [redacted] done"));
        QCOMPARE(redactor.redactString("header Bearer short7 done"),
                 std::string("header Bearer short7 done"));
        QCOMPARE(redactor.redactString("myBearer 1234567890"),
                 std::string("myBearer 1234567890"));

        // 4. Cookie / Set-Cookie headers.
        const std::string cookieRes = redactor.redactString("Set-Cookie: sid=topsecret123; HttpOnly\nnext");
        QVERIFY(cookieRes.find("topsecret123") == std::string::npos);
        QVERIFY(cookieRes.find("HttpOnly") == std::string::npos);
        QVERIFY(cookieRes.find("[redacted]") != std::string::npos);
        QVERIFY(cookieRes.ends_with("\nnext"));
        const std::string plainCookieHeader = redactor.redactString("Cookie: a=secret_cookie_val\nline2");
        QVERIFY(plainCookieHeader.find("secret_cookie_val") == std::string::npos);
        QVERIFY(plainCookieHeader.find("[redacted]") != std::string::npos);
        QVERIFY(plainCookieHeader.ends_with("\nline2"));

        // 5. Auth cookie assignments in free text.
        const std::string authCookies =
            "__Secure-3PAPISID=val1; __Secure-3PSID=val2; __Secure-1PSID=val3; "
            "SAPISID=val4; APISID=val5; HSID=val6; SSID=val7; SID=val8; "
            "sessionid=val9; auth_cookie=val10; csrftoken=val11";
        const std::string redactedCookies = redactor.redactString(authCookies);
        QCOMPARE(redactedCookies,
                 std::string("__Secure-3PAPISID=[redacted]; __Secure-3PSID=[redacted]; __Secure-1PSID=[redacted]; "
                             "SAPISID=[redacted]; APISID=[redacted]; HSID=[redacted]; SSID=[redacted]; SID=[redacted]; "
                             "sessionid=[redacted]; auth_cookie=[redacted]; csrftoken=[redacted]"));

        // 6. Well-known tokens and JWTs (case-sensitive, no word boundary required).
        QCOMPARE(redactor.redactString("x_ya29.AbCdEf12345_y"), std::string("x_[redacted]"));
        QCOMPARE(redactor.redactString("key=AIzaSyAbCdEfGhIjKlMnOpQrStUv"), std::string("key=[redacted]"));
        QCOMPARE(redactor.redactString("ghp_1234567890abcdef12"), std::string("[redacted]"));
        QCOMPARE(redactor.redactString("gho_1234567890abcdef12"), std::string("[redacted]"));
        QCOMPARE(redactor.redactString("ghu_1234567890abcdef12"), std::string("[redacted]"));
        QCOMPARE(redactor.redactString("ghs_1234567890abcdef12"), std::string("[redacted]"));
        QCOMPARE(redactor.redactString("ghr_1234567890abcdef12"), std::string("[redacted]"));
        QCOMPARE(redactor.redactString("sk-live_1234567890abcdef12"), std::string("[redacted]"));
        QCOMPARE(redactor.redactString("sk-test_1234567890abcdef12"), std::string("[redacted]"));
        QCOMPARE(redactor.redactString("sk-proj-1234567890abcdef12"), std::string("[redacted]"));
        QCOMPARE(redactor.redactString("sk-1234567890abcdef"), std::string("[redacted]"));
        QCOMPARE(redactor.redactString("eyJ0123456789A.eyJ0123456789B.sig0123456789C"),
                 std::string("[redacted]"));
        // Short / non-matching tokens preserved verbatim.
        QCOMPARE(redactor.redactString("ya29.short"), std::string("ya29.short"));
        QCOMPARE(redactor.redactString("sk-short123"), std::string("sk-short123"));
        QCOMPARE(redactor.redactString("eyJshort.eyJshort.sig"), std::string("eyJshort.eyJshort.sig"));

        // 7. URL userinfo credentials.
        QCOMPARE(redactor.redactString("https://alice:s3cr3t@music.example.com/stream"),
                 std::string("https://[redacted]@music.example.com/stream"));
        QCOMPARE(redactor.redactString("wss://u:p@host:8443/ws ftp://a:b@files/x"),
                 std::string("wss://[redacted]@host:8443/ws ftp://[redacted]@files/x"));
        QCOMPARE(redactor.redactString("https://music.example.com/track/1?a=b"),
                 std::string("https://music.example.com/track/1?a=b"));

        // 8. Secret key/value assignments (quoted, unquoted, query params, word boundaries).
        QCOMPARE(redactor.redactString("https://api.example/v1?access_token=tok123&page=2"),
                 std::string("https://api.example/v1?access_token=[redacted]&page=2"));
        QCOMPARE(redactor.redactString(R"(password="my secret pass" passphrase='single secret' x-api-key: rawval)"),
                 std::string("password=[redacted] passphrase=[redacted] x-api-key:[redacted]"));
        QCOMPARE(redactor.redactString("my_token=keep_safe my-token=hide_me"),
                 std::string("my_token=keep_safe my-token=[redacted]"));

        // 9. Registered live secret in raw, percent-encoded, base64, and base64url forms.
        {
            const std::string live = "p@ss/w+rd?live=99";
            SecretRedactor::ScopedSecret guard(redactor, live);
            QCOMPARE(redactor.redactString("raw=" + live), std::string("raw=[redacted]"));
            const std::string pct = muzaiten::native::urlEncodeComponent(live);
            QCOMPARE(redactor.redactString("pct=" + pct), std::string("pct=[redacted]"));
            const std::string b64 = QByteArray::fromStdString(live).toBase64(QByteArray::OmitTrailingEquals).toStdString();
            QCOMPARE(redactor.redactString("b64=" + b64), std::string("b64=[redacted]"));
            const std::string b64u = QByteArray::fromStdString(live)
                .toBase64(QByteArray::Base64UrlEncoding | QByteArray::OmitTrailingEquals).toStdString();
            QCOMPARE(redactor.redactString("b64u=" + b64u), std::string("b64u=[redacted]"));
        }

        // 10. redactJsonInPlace preserves allowlisted metadata and clean strings, redacts sensitive/protected fields.
        using muzaiten::native::Json;
        Json doc{
            {"title", "Normal Track Title"},
            {"has_token", true},
            {"secret_storage", "keyring"},
            {"token_count", 3},
            {"prompt_secret", true},
            {"access_token", "must-hide"},
            {"my_custom_secret", "must-hide-2"},
            {"box", Json{{"protected", true}, {"value", "hidden-box"}, {"label", "visible"}}},
        };
        redactor.redactJsonInPlace(doc);
        QCOMPARE(doc.at("title").get<std::string>(), std::string("Normal Track Title"));
        QCOMPARE(doc.at("has_token").get<bool>(), true);
        QCOMPARE(doc.at("secret_storage").get<std::string>(), std::string("keyring"));
        QCOMPARE(doc.at("token_count").get<int>(), 3);
        QCOMPARE(doc.at("prompt_secret").get<bool>(), true);
        QCOMPARE(doc.at("access_token").get<std::string>(), std::string("[redacted]"));
        QCOMPARE(doc.at("my_custom_secret").get<std::string>(), std::string("[redacted]"));
        QCOMPARE(doc.at("box").at("value").get<std::string>(), std::string("[redacted]"));
        QCOMPARE(doc.at("box").at("label").get<std::string>(), std::string("visible"));

        // 11. Throughput benchmark on a 500-track IPC JSON payload.
        Json payload{{"ok", true}, {"revision", 42}, {"tracks", Json::array()}};
        for (int i = 0; i < 500; ++i) {
            payload["tracks"].push_back(Json{
                {"occurrence_id", "occ-" + std::to_string(i)},
                {"path", "/music/Artist Name/Album Title/01 Track Number " + std::to_string(i) + ".flac"},
                {"title", "Track Title " + std::to_string(i)},
                {"artist", "Artist Name"},
                {"album", "Album Title"},
                {"duration_ms", 215000 + i},
                {"rating", 4},
            });
        }
        QElapsedTimer timer;
        timer.start();
        constexpr int kIterations = 200;
        for (int i = 0; i < kIterations; ++i) {
            redactor.redactJsonInPlace(payload);
        }
        const qint64 elapsedUs = timer.nsecsElapsed() / 1000;
        const double usPerPayload = static_cast<double>(elapsedUs) / static_cast<double>(kIterations);
        qInfo().nospace() << "SecretRedactor::redactJsonInPlace 500-track payload: "
                          << usPerPayload << " us/call (" << elapsedUs << " us for " << kIterations << " calls)";
        // Sanity ceiling: should be sub-millisecond per 500-track payload (was ~10-50ms with std::regex).
        QVERIFY2(usPerPayload < 5000.0,
                 qPrintable(QStringLiteral("redactJsonInPlace too slow: %1 us/call").arg(usPerPayload)));
    }
};

QTEST_GUILESS_MAIN(P4IpcBoundaryTest)
#include "test_p4_ipc_boundary.moc"

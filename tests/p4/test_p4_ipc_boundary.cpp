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

#include <QCoreApplication>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLocalSocket>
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
        return QTest::qWaitFor([this] { return m_socket.state() == QLocalSocket::ConnectedState; }, timeoutMs);
    }

    void disconnectNow()
    {
        m_socket.disconnectFromServer();
        (void)QTest::qWaitFor([this] { return m_socket.state() == QLocalSocket::UnconnectedState; }, 1000);
        m_buffer.clear();
        m_frames.clear();
    }

    bool isConnected() const { return m_socket.state() == QLocalSocket::ConnectedState; }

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

    QLocalSocket &socket() { return m_socket; }

private:
    QLocalSocket m_socket;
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
        {QStringLiteral("path"), MediaRef{QStringLiteral("example.provider"), item}.toUri()},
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
    t.path = QStringLiteral("/music/%1.dsf").arg(name);
    t.title = name;
    t.artistName = QStringLiteral("DSD Artist");
    t.codec = QStringLiteral("dsf");
    t.durationMs = 240000;
    t.queueOccurrenceId = occurrenceId;
    return t;
}

Track makeLocalTrack(const QString &name, const QString &occurrenceId)
{
    Track t;
    t.path = QStringLiteral("/music/%1.flac").arg(name);
    t.title = name;
    t.artistName = QStringLiteral("Artist");
    t.durationMs = 180000;
    t.queueOccurrenceId = occurrenceId;
    return t;
}

QStringList queueOccurrenceIds(const PlayerCore &player)
{
    QStringList out;
    for (const Track &t : player.queue()) {
        out.push_back(t.queueOccurrenceId);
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
        client.barrier(&client, [&done, &loop] {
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
        m_client = std::make_unique<CoreClient>(*m_host, QStringLiteral("desktop-inline"));

        QString startupErr;
        QEventLoop startLoop;
        connect(m_host.get(), &RuntimeHost::startupFailed, this,
                [&startupErr, &startLoop](const StartupStorage::Report &r) {
                    startupErr = r.summary();
                    startLoop.quit();
                });
        connect(m_client.get(), &CoreClient::ready, this, [&startLoop] { startLoop.quit(); });

        m_host->setClock(m_clock.monotonicProvider());
        m_host->setStoreGeneration(QStringLiteral("gen-ipc-1"));
        m_host->start(StoreGeneration::select());
        if (!m_client->isReady() && startupErr.isEmpty()) {
            QTimer::singleShot(10000, &startLoop, &QEventLoop::quit);
            startLoop.exec();
        }
        QVERIFY2(m_client->isReady(), qPrintable(startupErr));
        QVERIFY(drain(*m_client));
        QVERIFY2(!ipc().serverPath().isEmpty(), qPrintable(ipc().lastError()));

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
            connect(m_host.get(), &RuntimeHost::stopped, this, [&stopped, &stopLoop](bool) {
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
        m_host->setStoreGeneration(QStringLiteral("gen-ipc-1"));
        m_host->setDedupPolicy(5000, 64);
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
        const QString sock = ipc().serverPath();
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
        const auto qEntry = manifest1->domain(QStringLiteral("queue"));
        QVERIFY(qEntry.has_value());
        QCOMPARE(qEntry->sequence, quint64{7});

        // Delta drop triggers rebase-required until compaction rebase acknowledged.
        transport.setDropNextDeltas(1);
        QVERIFY(!transport.deliverDelta(QStringLiteral("catalogue"), 1));
        QVERIFY(transport.needsRebase(QStringLiteral("catalogue")));
        transport.triggerCompactionRebase(QStringLiteral("catalogue"), 2);
        const auto manifest2 = transport.pinManifest();
        QCOMPARE(manifest2->domain(QStringLiteral("catalogue"))->baseGeneration, quint64{2});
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

        const QString sock = ipc().serverPath();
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
                                     {QStringLiteral("upstream_unavailable"), QStringLiteral("Stream unreachable")}));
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
        prof.mode = QStringLiteral("shared");
        prof.deviceId = QStringLiteral("alsa_card.dsd");
        prof.device = QStringLiteral("hw:3");
        prof.allowResample = false;
        output().initializeProfile(prof);

        player().setPlaybackStartPlanner([](const Track &t) {
            PlayerCore::PlaybackStartPlan plan;
            if (isDsdTrack(t)) {
                plan.action = PlayerCore::PlaybackStartPlan::Action::DeferForDsdTakeover;
                plan.device = QStringLiteral("hw:3");
            }
            return plan;
        });

        Track dsd = makeDsdTrack(QStringLiteral("ipc-sonata"), QStringLiteral("occ-dsd-ipc"));
        player().resetQueue({dsd}, 0, -1, PlayerCore::QueueResetIntent::IntentionalReplace, {}, false);
        player().playAt(0);
        QVERIFY(drain(*m_client));

        const quint64 promptId = output().takeoverRequestId();
        QVERIFY(promptId != 0);

        const QString sock = ipc().serverPath();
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
            DesktopControl desktopCtl(ctlDir.path(), gen);
            QVERIFY(desktopCtl.listen());
            const QString ctlSock = IpcSocket::controlPath(ctlDir.path());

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
        ExtensionSecrets secrets({m_stateRoot->path()}, m_stateRoot->path(), ExtensionSecretBackend::SessionMemory);
        bool putDone = false;
        ExtensionSecrets::Result putRes = ExtensionSecrets::Result::Unavailable;
        secrets.request(QStringLiteral("test.ext"), QByteArrayLiteral("fp-1"), QStringLiteral("conn-1"),
                        QStringLiteral("oauth"), ExtensionSecrets::Operation::Put, canarySessionMem.toUtf8(),
                        QDeadlineTimer(5000), [] { return true; },
                        [&](ExtensionSecrets::Result r, QByteArrayView) { putRes = r; putDone = true; });
        QVERIFY(QTest::qWaitFor([&] { return putDone; }, 2000));
        QCOMPARE(putRes, ExtensionSecrets::Result::Ok);
        const auto vaultPassVal = ExtensionSecrets::passphrase(canaryVaultPass);
        QVERIFY(vaultPassVal != nullptr);
        SecretRedactor::ScopedSecret protectedFieldGuard(SecretRedactor::global(), canaryProtected.toUtf8());

        // Inject canaries into TimingHistory (traces) and verify redaction on read + diagnostic-status over IPC.
        TimingHistory::instance().host(9001, 1000, "attempt-canary", "play-request", true);
        TimingHistory::instance().bind(9001, 77, "attempt-canary");
        TimingHistory::instance().helper(77, QJsonObject{
            {QStringLiteral("correlation"), QStringLiteral("attempt-canary")},
            {QStringLiteral("stage"), QStringLiteral("helper-trace")},
            {QStringLiteral("detail"), QStringLiteral("Authorization: Bearer %1; Cookie: SAPISID=%2; api_key=%3; %4 %5 %6 %7")
                                           .arg(canaryBearer, canaryCookie, canaryApiKey, canaryOAuth,
                                                canarySessionMem, canaryVaultPass, canaryProtected)},
            {QStringLiteral("access_token"), canaryOAuth},
            {QStringLiteral("vault_payload"), canaryVaultPass},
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
        leakyServer.setHandler([&](const QString &cmd, const QJsonObject &) -> QJsonObject {
            if (cmd == QLatin1String("subscribe")) {
                leakyServer.setCurrentClientSubscribed(true, {QStringLiteral("trace")}, 0);
                return {{QStringLiteral("subscribed"), true}};
            }
            if (cmd == QLatin1String("leak-error")) {
                return {{QStringLiteral("error"),
                         QStringLiteral("Failed with %1 Authorization: Bearer %2 Cookie: SAPISID=%3 api_key=%4 mem=%5 vault=%6 field=%7")
                             .arg(canaryOAuth, canaryBearer, canaryCookie, canaryApiKey,
                                  canarySessionMem, canaryVaultPass, canaryProtected)}};
            }
            return {
                {QStringLiteral("projection"), QJsonObject{
                    {QStringLiteral("oauth"), canaryOAuth},
                    {QStringLiteral("header"), QStringLiteral("Authorization: Bearer %1").arg(canaryBearer)},
                    {QStringLiteral("cookie_line"), QStringLiteral("Cookie: SAPISID=%1").arg(canaryCookie)},
                    {QStringLiteral("url"), QStringLiteral("https://user:%1@api.example/x?api_key=%2").arg(canaryVaultPass, canaryApiKey)},
                    {QStringLiteral("session_memory_value"), canarySessionMem},
                    {QStringLiteral("keyring_payload"), canaryVaultPass},
                    {QStringLiteral("input_box"), QJsonObject{
                        {QStringLiteral("protected"), true},
                        {QStringLiteral("value"), canaryProtected},
                        {QStringLiteral("text"), canaryProtected},
                    }},
                }},
                {QStringLiteral("raw_text"), QStringLiteral("leaked: %1 %2 %3").arg(canarySessionMem, canaryVaultPass, canaryProtected)},
            };
        });
        const QString leakSock = leakDir.filePath(QStringLiteral("leak.sock"));
        QVERIFY(leakyServer.listen(leakSock));

        JsonLineClient leakProbe;
        QVERIFY(leakProbe.connectTo(leakSock));
        QVERIFY(leakProbe.requestReply({{QStringLiteral("command"), QStringLiteral("subscribe")}}).value(QStringLiteral("ok")).toBool());
        const QJsonObject projReply = leakProbe.requestReply({{QStringLiteral("command"), QStringLiteral("leak-projection")}});
        QVERIFY(projReply.value(QStringLiteral("ok")).toBool());
        const QJsonObject errReply = leakProbe.requestReply({{QStringLiteral("command"), QStringLiteral("leak-error")}});
        QVERIFY(!errReply.value(QStringLiteral("ok")).toBool());
        leakyServer.publishEvent(QStringLiteral("trace"), 1, {
            {QStringLiteral("type"), QStringLiteral("trace")},
            {QStringLiteral("cookie"), canaryCookie},
            {QStringLiteral("msg"), QStringLiteral("event %1 %2 %3").arg(canaryOAuth, canarySessionMem, canaryProtected)},
        });
        (void)leakProbe.drainEvents(30);

        const QByteArray combinedWire = diagClient.allRawBytes()
            + nonInteractiveAdmin.allRawBytes()
            + leakProbe.allRawBytes()
            + QJsonDocument(TimingHistory::instance().playback(QStringLiteral("attempt-canary"), false)).toJson(QJsonDocument::Compact);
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

        const QString sock = ipc().serverPath();
        const QString gen = QStringLiteral("gen-ipc-1");

        // Start real audible playback on FakeBackend so we verify playback never blocks on a stalled client.
        Track playing = makeLocalTrack(QStringLiteral("LiveSong"), QStringLiteral("occ-live-1"));
        player().resetQueue({playing}, 0, -1, PlayerCore::QueueResetIntent::IntentionalReplace, {}, false);
        player().playAt(0);
        QVERIFY(drain(*m_client));
        QCOMPARE(player().playInstanceState(), PlayInstanceState::Audible);

        // Register an un-reclaimable external pin so diagnostic-status must report it explicitly.
        ipc().registerExternalPin({
            QStringLiteral("pin-ext-compaction-1"),
            QStringLiteral("external-indexer"),
            QStringLiteral("Pinned base snapshot during external export"),
            gen,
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
        capServer.setHandler([&](const QString &cmd, const QJsonObject &) -> QJsonObject {
            if (cmd == QLatin1String("hold")) {
                heldReplies.push_back(capServer.deferReply());
                return {};
            }
            if (cmd == QLatin1String("big")) {
                return {{QStringLiteral("blob"), QString(3000, QLatin1Char('A'))}};
            }
            return {{QStringLiteral("pong"), true}};
        });
        const QString capSock = capDir.filePath(QStringLiteral("cap.sock"));
        QVERIFY(capServer.listen(capSock));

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
        // Release the 2 valid held replies; 3rd reply in order is the backpressure error!
        for (int i = 0; i < 2 && i < heldReplies.size(); ++i) {
            heldReplies[i]({{QStringLiteral("released"), i}});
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

        // 2. Direct-reply exceeding maxOutboundBytes evicts ONLY the oversized/stalled client, sibling stays alive!
        JsonLineClient overflowClient;
        QVERIFY(overflowClient.connectTo(capSock));
        overflowClient.sendRaw({{QStringLiteral("command"), QStringLiteral("big")}});
        QVERIFY(QTest::qWaitFor([&] { return capServer.stats().evictedSlowClients >= 1; }, 2000));
        QVERIFY(siblingClient.requestReply({{QStringLiteral("command"), QStringLiteral("ping")}}).value(QStringLiteral("pong")).toBool());
    }
};

QTEST_GUILESS_MAIN(P4IpcBoundaryTest)
#include "test_p4_ipc_boundary.moc"

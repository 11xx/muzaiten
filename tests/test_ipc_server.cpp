#include "TestJsonQt.h"
#include "ipc/IpcServer.h"
#include "ipc/IpcSocket.h"
#include "ipc/RuntimeIpcClient.h"

#include <QCryptographicHash>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLockFile>
#include "NativeTestSockets.h"
#include <QProcess>
#include <QScopeGuard>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QTest>

#include <cerrno>
#include <cstring>
#include <ctime>
#include <fcntl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

namespace {

bool localSocketBindBlocked(const QString &path)
{
    const int fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) {
        return errno == EPERM;
    }

    const QByteArray encoded = QFile::encodeName(path);
    sockaddr_un address {};
    address.sun_family = AF_UNIX;
    if (encoded.size() >= static_cast<qsizetype>(sizeof(address.sun_path))) {
        ::close(fd);
        return false;
    }
    std::memcpy(address.sun_path, encoded.constData(), static_cast<size_t>(encoded.size() + 1));
    const bool blocked =
        ::bind(fd, reinterpret_cast<sockaddr *>(&address), sizeof(address)) != 0 && errno == EPERM;
    ::close(fd);
    QFile::remove(path);
    return blocked;
}

} // namespace

// Exercises the IPC transport: framing, dispatch to the handler, the ok/error
// reply envelope, and malformed input. The runtime command semantics
// are not under test here — the handler is a stub.
class IpcServerTest final : public QObject {
    Q_OBJECT

private slots:
    void init();
    void cleanup();
    void repliesToHandlerResult();
    void wrapsHandlerErrors();
    void rejectsMalformedRequests();
    void handlesMultipleRequestsPerConnection();
    void secondServerCannotStealLiveSocket();
    void recoversFreshDeadPidLockFile();
    void refusesLockFileOwnedByLiveProcess();
    void recoversAgedIncompleteLockFile();
    void rejectsOversizedCompleteRequest();
    void deferredReplyKeepsRequestOrder();
    void deferredReplyNotifiesOnClientDisconnect();
    void multiplexedRequestsBypassHeadOfLineBlockingAndPreserveFifo();
    void headOfLineLargeReplySucceedsWhileOutOfOrderAndBackloggedEvict();
    void refusedDeferReplyReturnsEmptyCallable();
    void bulkArtworkDeferCapReservesInteractiveSlots();
    void profileLockCoordinatesWithRuntimeListener();
    void desktopRemoteLockCoexistsWithProfileLockAndBlocksSecondDesktop();
    void socketPathsHandleShortLongAndOverlongCleanly();
    void argsTierDoesNotCollideWithEnvelopeTierAndHashesDistinctly();
    void unsetXdgRuntimeDirUsesPrivateFallbackDirectory();
    void updateWatchRearmsAfterDisableBoth();

private:
    QJsonObject roundTrip(const QByteArray &line);

    QTemporaryDir m_dir;
    IpcServer *m_server = nullptr;
    QString m_path;
    IpcServer::Reply m_deferred;
};

void IpcServerTest::init()
{
    m_server = new IpcServer();
    m_path = m_dir.filePath(QStringLiteral("ipc.sock"));
    m_deferred = {};
    m_server->setHandler([this](const std::string &command, const muzaiten::native::Json &args) -> muzaiten::native::Json {
        if (command == "echo") {
            return muzaiten::native::Json{{"echoed", args}};
        }
        if (command == "later") {
            m_deferred = m_server->deferReply();
            return muzaiten::native::Json{{"answered", "too early"}};
        }
        return muzaiten::native::Json{{"error", "unknown command \"" + command + "\""}};
    });
    if (!m_server->listen(m_path.toStdString())) {
        if (localSocketBindBlocked(m_dir.filePath(QStringLiteral("probe.sock")))) {
            QSKIP("local socket binding is blocked by this sandbox");
        }
        QVERIFY2(false, m_server->lastError().c_str());
    }
}

void IpcServerTest::cleanup()
{
    delete m_server;
    m_server = nullptr;
}

QJsonObject IpcServerTest::roundTrip(const QByteArray &line)
{
    // Server and client share this thread, so pump the event loop (qWaitFor)
    // instead of using the blocking waitFor* calls, which would starve the
    // server side.
    muzaiten::test::NativeTestSocket socket;
    socket.connectToServer(m_path);
    if (!QTest::qWaitFor([&] { return socket.isConnected(); }, 2000)) {
        return {};
    }
    socket.write(line + '\n');
    QByteArray reply;
    if (!QTest::qWaitFor([&] {
            reply += socket.readAll();
            return reply.contains('\n');
        }, 2000)) {
        return {};
    }
    return QJsonDocument::fromJson(reply.left(reply.indexOf('\n'))).object();
}

void IpcServerTest::rejectsOversizedCompleteRequest()
{
    const QByteArray request = QByteArray("{\"command\":\"echo\",\"args\":{\"value\":\"")
        + QByteArray(70 * 1024, 'x') + "\"}}";
    const auto reply = roundTrip(request);
    QCOMPARE(reply.value("error").toString(), QStringLiteral("request too large"));
}

void IpcServerTest::repliesToHandlerResult()
{
    const QJsonObject reply = roundTrip(R"({"command":"echo","args":{"value":42}})");
    QVERIFY(reply.value("ok").toBool());
    QCOMPARE(reply.value("echoed").toObject().value("value").toInt(), 42);
}

void IpcServerTest::wrapsHandlerErrors()
{
    const QJsonObject reply = roundTrip(R"({"command":"nope"})");
    QVERIFY(!reply.value("ok").toBool());
    QCOMPARE(reply.value("error").toString(), QStringLiteral("unknown command \"nope\""));
}

void IpcServerTest::rejectsMalformedRequests()
{
    QVERIFY(!roundTrip("this is not json").value("ok").toBool());
    QVERIFY(!roundTrip("[1,2,3]").value("ok").toBool());
    QVERIFY(!roundTrip(R"({"args":{}})").value("ok").toBool());
}

void IpcServerTest::handlesMultipleRequestsPerConnection()
{
    muzaiten::test::NativeTestSocket socket;
    socket.connectToServer(m_path);
    QVERIFY(QTest::qWaitFor([&] { return socket.isConnected(); }, 2000));
    // Two requests in one write: framing must split them into two replies.
    socket.write(R"({"command":"echo","args":{"n":1}})" "\n" R"({"command":"echo","args":{"n":2}})" "\n");
    QByteArray data;
    QVERIFY(QTest::qWaitFor([&] {
        data += socket.readAll();
        return data.count('\n') >= 2;
    }, 2000));
    const QList<QByteArray> lines = data.split('\n');
    QCOMPARE(QJsonDocument::fromJson(lines[0]).object().value("echoed").toObject().value("n").toInt(), 1);
    QCOMPARE(QJsonDocument::fromJson(lines[1]).object().value("echoed").toObject().value("n").toInt(), 2);
}

void IpcServerTest::secondServerCannotStealLiveSocket()
{
    IpcServer second;
    QVERIFY(!second.listen(m_path.toStdString()));
    QVERIFY(!second.lastError().empty());

    const QJsonObject reply = roundTrip(R"({"command":"echo","args":{"still":true}})");
    QVERIFY(reply.value("ok").toBool());
    QCOMPARE(reply.value("echoed").toObject().value("still").toBool(), true);
}

void IpcServerTest::recoversFreshDeadPidLockFile()
{
    const QString path = m_dir.filePath(QStringLiteral("dead-pid.sock"));
    const QString lockPath = path + QStringLiteral(".lock");
    QByteArray templateLock;
    {
        QLockFile seed(lockPath);
        QVERIFY(seed.tryLock(0));
        QFile file(lockPath);
        QVERIFY(file.open(QIODevice::ReadOnly));
        templateLock = file.readAll();
        seed.unlock();
    }
    const qsizetype firstNewline = templateLock.indexOf('\n');
    QVERIFY(firstNewline > 0);

    QProcess child;
    child.start(QStringLiteral("/bin/sh"), {QStringLiteral("-c"), QStringLiteral("echo $$")});
    QVERIFY(child.waitForFinished(5000));
    QCOMPARE(child.exitCode(), 0);
    bool ok = false;
    const qint64 deadPid = child.readAllStandardOutput().trimmed().toLongLong(&ok);
    QVERIFY(ok && deadPid > 0);

    QFile stale(lockPath);
    QVERIFY(stale.open(QIODevice::WriteOnly | QIODevice::Truncate));
    const QByteArray payload = QByteArray::number(deadPid) + templateLock.mid(firstNewline);
    QCOMPARE(stale.write(payload), payload.size());
    stale.close();

    IpcServer recovered;
    QVERIFY2(recovered.listen(path.toStdString()), recovered.lastError().c_str());
}

void IpcServerTest::refusesLockFileOwnedByLiveProcess()
{
    const QString path = m_dir.filePath(QStringLiteral("live-pid.sock"));
    const QString lockPath = path + QStringLiteral(".lock");
    QByteArray templateLock;
    {
        QLockFile seed(lockPath);
        QVERIFY(seed.tryLock(0));
        QFile file(lockPath);
        QVERIFY(file.open(QIODevice::ReadOnly));
        templateLock = file.readAll();
        seed.unlock();
    }
    const QList<QByteArray> lines = templateLock.split('\n');
    QVERIFY(lines.size() >= 3);

    QProcess holder;
    holder.start(QStringLiteral("/bin/sleep"), {QStringLiteral("30")});
    QVERIFY(holder.waitForStarted(5000));
    const QScopeGuard stopHolder([&] {
        holder.kill();
        holder.waitForFinished(5000);
    });
    const qint64 livePid = holder.processId();
    QVERIFY(livePid > 0);

    QList<QByteArray> liveLines = lines;
    liveLines[0] = QByteArray::number(livePid);
    liveLines[1] = QByteArrayLiteral("sleep");
    QFile lockFile(lockPath);
    QVERIFY(lockFile.open(QIODevice::WriteOnly | QIODevice::Truncate));
    const QByteArray payload = liveLines.join('\n');
    QCOMPARE(lockFile.write(payload), payload.size());
    lockFile.close();

    IpcServer contender;
    QVERIFY(!contender.listen(path.toStdString()));
    QVERIFY(QString::fromStdString(contender.lastError()).contains(lockPath));
}

void IpcServerTest::recoversAgedIncompleteLockFile()
{
    const QString path = m_dir.filePath(QStringLiteral("aged-incomplete.sock"));
    const QString lockPath = path + QStringLiteral(".lock");
    {
        QFile incomplete(lockPath);
        QVERIFY(incomplete.open(QIODevice::WriteOnly | QIODevice::Truncate));
        incomplete.close();
    }
    const QByteArray nativeLock = QFile::encodeName(lockPath);
    const std::time_t agedSeconds = std::time(nullptr) - 300;
    const timespec times[2]{{agedSeconds, 0}, {agedSeconds, 0}};
    QCOMPARE(::utimensat(AT_FDCWD, nativeLock.constData(), times, 0), 0);
    QCOMPARE(QFileInfo(lockPath).size(), 0);
    QVERIFY(QFileInfo(lockPath).lastModified().secsTo(QDateTime::currentDateTimeUtc()) >= 240);

    IpcServer recovered;
    QVERIFY2(recovered.listen(path.toStdString()), recovered.lastError().c_str());
}

// Claim: a handler that defers its reply answers the request through the
// Reply it was given, and the replies to later requests on that connection
// wait for it. Rejects a server that sends the handler's own return value, or
// writes a later request's reply ahead of the deferred one.
void IpcServerTest::deferredReplyKeepsRequestOrder()
{
    QVERIFY(!m_server->deferReply());
    muzaiten::test::NativeTestSocket socket;
    socket.connectToServer(m_path);
    QVERIFY(QTest::qWaitFor([&] { return socket.isConnected(); }, 2000));
    socket.write(R"({"command":"later"})" "\n" R"({"command":"echo","args":{"n":2}})" "\n");
    QVERIFY(QTest::qWaitFor([&] { return static_cast<bool>(m_deferred); }, 2000));
    QByteArray data;
    QTest::qWait(100);
    data += socket.readAll();
    QVERIFY2(data.isEmpty(), data.constData());

    m_deferred(muzaiten::native::Json{{"answered", "later"}});
    m_deferred(muzaiten::native::Json{{"answered", "twice"}});
    QVERIFY(QTest::qWaitFor([&] {
        data += socket.readAll();
        return data.count('\n') >= 2;
    }, 2000));
    const QList<QByteArray> lines = data.split('\n');
    QCOMPARE(lines.size(), 3);
    QCOMPARE(QJsonDocument::fromJson(lines[0]).object().value("answered").toString(), QStringLiteral("later"));
    QCOMPARE(QJsonDocument::fromJson(lines[1]).object().value("echoed").toObject().value("n").toInt(), 2);
}

void IpcServerTest::deferredReplyNotifiesOnClientDisconnect()
{
    int disconnects = 0;
    quint64 requester = 0;
    IpcServer::Reply deferred;
    m_server->setHandler([&](const std::string &command, const muzaiten::native::Json &) -> muzaiten::native::Json {
        if (command == "later") {
            requester = m_server->requester();
            deferred = m_server->deferReply([&disconnects]() { ++disconnects; });
            return muzaiten::native::Json::object();
        }
        return muzaiten::native::Json::object();
    });

    // Disconnect before answering fires onDisconnect and immediately marks the
    // requester disconnected before the event loop processes disconnected().
    {
        muzaiten::test::NativeTestSocket socket;
        socket.connectToServer(m_path);
        QVERIFY(QTest::qWaitFor([&] { return socket.isConnected(); }, 2000));
        socket.write(R"({"command":"later"})" "\n");
        QVERIFY(QTest::qWaitFor([&] { return static_cast<bool>(deferred); }, 2000));
        QVERIFY(m_server->isRequesterConnected(requester));

        socket.abort();
        QVERIFY(!m_server->isRequesterConnected(requester));
        QVERIFY(QTest::qWaitFor([&] { return disconnects == 1; }, 2000));
    }

    // Answering before disconnect disarms onDisconnect.
    disconnects = 0;
    deferred = {};
    requester = 0;
    {
        muzaiten::test::NativeTestSocket socket;
        socket.connectToServer(m_path);
        QVERIFY(QTest::qWaitFor([&] { return socket.isConnected(); }, 2000));
        socket.write(R"({"command":"later"})" "\n");
        QVERIFY(QTest::qWaitFor([&] { return static_cast<bool>(deferred); }, 2000));
        QVERIFY(m_server->isRequesterConnected(requester));

        deferred(muzaiten::native::Json{{"answered", "now"}});
        QByteArray reply;
        QVERIFY(QTest::qWaitFor([&] {
            reply += socket.readAll();
            return reply.contains('\n');
        }, 2000));
        QVERIFY(QJsonDocument::fromJson(reply.trimmed()).object().value("ok").toBool());

        socket.disconnectFromServer();
        QTest::qWait(50);
        QCOMPARE(disconnects, 0);
    }
}

void IpcServerTest::multiplexedRequestsBypassHeadOfLineBlockingAndPreserveFifo()
{
    QHash<QString, IpcServer::Reply> held;
    int disconnects = 0;
    m_server->setHandler([&](const std::string &command, const muzaiten::native::Json &args) -> muzaiten::native::Json {
        if (command == "hold") {
            const QString tag = muzaiten::jsonqt::qstr(args, "tag");
            auto r = m_server->deferReply([&disconnects]() { ++disconnects; });
            if (!r) return muzaiten::native::Json{{"error", "refused"}};
            held.insert(tag, std::move(r));
            return muzaiten::native::Json::object();
        }
        if (command == "echo") {
            return muzaiten::native::Json{{"echoed", args}};
        }
        return muzaiten::native::Json{{"error", "unknown command"}};
    });

    // 1. Multiplexed requests with integer and string request_id reply immediately
    //    out-of-order while earlier deferred multiplexed requests remain pending.
    {
        muzaiten::test::NativeTestSocket socket;
        socket.connectToServer(m_path);
        QVERIFY(QTest::qWaitFor([&] { return socket.isConnected(); }, 2000));

        socket.write(
            R"({"command":"hold","request_id":101,"args":{"tag":"m1"}})" "\n"
            R"({"command":"echo","request_id":102,"args":{"n":2}})" "\n"
            R"({"request_id":"err-3"})" "\n"
            R"({"command":"hold","request_id":"req-4","args":{"tag":"m4"}})" "\n");
        socket.flush();

        QByteArray data;
        QVERIFY(QTest::qWaitFor([&] {
            data += socket.readAll();
            return data.count('\n') >= 2 && held.contains(QStringLiteral("m1")) && held.contains(QStringLiteral("m4"));
        }, 2000));

        const QList<QByteArray> earlyLines = data.split('\n');
        QCOMPARE(earlyLines.size(), 3); // 2 lines + trailing empty
        const QJsonObject rep2 = QJsonDocument::fromJson(earlyLines[0]).object();
        QVERIFY(rep2.value(QStringLiteral("ok")).toBool());
        QCOMPARE(rep2.value(QStringLiteral("request_id")).toInteger(), qint64{102});
        QCOMPARE(rep2.value(QStringLiteral("echoed")).toObject().value(QStringLiteral("n")).toInt(), 2);

        const QJsonObject rep3 = QJsonDocument::fromJson(earlyLines[1]).object();
        QVERIFY(!rep3.value(QStringLiteral("ok")).toBool());
        QCOMPARE(rep3.value(QStringLiteral("request_id")).toString(), QStringLiteral("err-3"));

        // Answer m4 BEFORE m1 -> m4 must arrive immediately without waiting for m1.
        data.clear();
        held.value(QStringLiteral("m4"))(muzaiten::native::Json{{"tag", "m4"}});
        QVERIFY(QTest::qWaitFor([&] {
            data += socket.readAll();
            return data.count('\n') >= 1;
        }, 2000));
        const QJsonObject rep4 = QJsonDocument::fromJson(data.left(data.indexOf('\n'))).object();
        QVERIFY(rep4.value(QStringLiteral("ok")).toBool());
        QCOMPARE(rep4.value(QStringLiteral("request_id")).toString(), QStringLiteral("req-4"));
        QCOMPARE(rep4.value(QStringLiteral("tag")).toString(), QStringLiteral("m4"));

        // Answer m1 twice -> second call must be ignored.
        data.clear();
        held.value(QStringLiteral("m1"))(muzaiten::native::Json{{"tag", "m1"}});
        held.value(QStringLiteral("m1"))(muzaiten::native::Json{{"tag", "m1-dup"}});
        QVERIFY(QTest::qWaitFor([&] {
            data += socket.readAll();
            return data.count('\n') >= 1;
        }, 2000));
        QTest::qWait(50);
        data += socket.readAll();
        QCOMPARE(data.count('\n'), 1);
        const QJsonObject rep1 = QJsonDocument::fromJson(data.left(data.indexOf('\n'))).object();
        QVERIFY(rep1.value(QStringLiteral("ok")).toBool());
        QCOMPARE(rep1.value(QStringLiteral("request_id")).toInteger(), qint64{101});
        QCOMPARE(rep1.value(QStringLiteral("tag")).toString(), QStringLiteral("m1"));
    }

    // 2. Mixed FIFO + multiplexed on the same connection: multiplexed replies bypass
    //    pending FIFO requests while later FIFO requests still obey strict FIFO order.
    held.clear();
    {
        muzaiten::test::NativeTestSocket socket;
        socket.connectToServer(m_path);
        QVERIFY(QTest::qWaitFor([&] { return socket.isConnected(); }, 2000));

        socket.write(
            R"({"command":"hold","args":{"tag":"f0"}})" "\n"
            R"({"command":"echo","request_id":77,"args":{"mux":true}})" "\n"
            R"({"command":"echo","args":{"fifo":1}})" "\n");
        socket.flush();

        QByteArray data;
        QVERIFY(QTest::qWaitFor([&] {
            data += socket.readAll();
            return data.count('\n') >= 1 && held.contains(QStringLiteral("f0"));
        }, 2000));
        QTest::qWait(50);
        data += socket.readAll();
        QCOMPARE(data.count('\n'), 1); // Only mux reply 77 arrived; FIFO echo is still behind f0.
        const QJsonObject muxRep = QJsonDocument::fromJson(data.left(data.indexOf('\n'))).object();
        QVERIFY(muxRep.value(QStringLiteral("ok")).toBool());
        QCOMPARE(muxRep.value(QStringLiteral("request_id")).toInteger(), qint64{77});

        data.clear();
        held.value(QStringLiteral("f0"))(muzaiten::native::Json{{"tag", "f0"}});
        QVERIFY(QTest::qWaitFor([&] {
            data += socket.readAll();
            return data.count('\n') >= 2;
        }, 2000));
        const QList<QByteArray> fifoLines = data.split('\n');
        const QJsonObject f0Rep = QJsonDocument::fromJson(fifoLines[0]).object();
        const QJsonObject f1Rep = QJsonDocument::fromJson(fifoLines[1]).object();
        QVERIFY(!f0Rep.contains(QStringLiteral("request_id")));
        QCOMPARE(f0Rep.value(QStringLiteral("tag")).toString(), QStringLiteral("f0"));
        QVERIFY(!f1Rep.contains(QStringLiteral("request_id")));
        QCOMPARE(f1Rep.value(QStringLiteral("echoed")).toObject().value(QStringLiteral("fifo")).toInt(), 1);
    }

    // 3. Multiplexed deferred backpressure echoes request_id and disconnect handlers still fire.
    held.clear();
    disconnects = 0;
    IpcServer::ClientLimits tight;
    tight.maxPendingDeferredReplies = 1;
    m_server->setLimits(tight);
    {
        muzaiten::test::NativeTestSocket socket;
        socket.connectToServer(m_path);
        QVERIFY(QTest::qWaitFor([&] { return socket.isConnected(); }, 2000));

        socket.write(
            R"({"command":"hold","request_id":201,"args":{"tag":"bp1"}})" "\n"
            R"({"command":"hold","request_id":202,"args":{"tag":"bp2"}})" "\n");
        socket.flush();

        QByteArray data;
        QVERIFY(QTest::qWaitFor([&] {
            data += socket.readAll();
            return data.count('\n') >= 1;
        }, 2000));
        const QJsonObject bpRep = QJsonDocument::fromJson(data.left(data.indexOf('\n'))).object();
        QVERIFY(!bpRep.value(QStringLiteral("ok")).toBool());
        QCOMPARE(bpRep.value(QStringLiteral("code")).toString(), QStringLiteral("client-backpressure"));
        QCOMPARE(bpRep.value(QStringLiteral("request_id")).toInteger(), qint64{202});

        socket.abort();
        QVERIFY(QTest::qWaitFor([&] { return disconnects == 1; }, 2000));
    }
}

void IpcServerTest::headOfLineLargeReplySucceedsWhileOutOfOrderAndBackloggedEvict()
{
    IpcServer::ClientLimits tight;
    tight.maxOutboundBytes = 2048;
    tight.maxReadyReplyBytes = 2048;
    tight.maxPendingDeferredReplies = 4;
    m_server->setLimits(tight);

    IpcServer::Reply held;
    m_server->setHandler([&](const std::string &command, const muzaiten::native::Json &) -> muzaiten::native::Json {
        if (command == "hold") {
            held = m_server->deferReply();
            return muzaiten::native::Json::object();
        }
        if (command == "big") {
            return muzaiten::native::Json{{"blob", std::string(4096, 'Z')}};
        }
        return muzaiten::native::Json{{"ok_ping", true}};
    });

    // Head-of-line large reply > 2048 bytes succeeds on a healthy empty socket.
    const QJsonObject okBig = roundTrip(R"({"command":"big"})");
    QVERIFY(okBig.value(QStringLiteral("ok")).toBool());
    QCOMPARE(okBig.value(QStringLiteral("blob")).toString().size(), 4096);
    QCOMPARE(m_server->stats().evictedSlowClients, quint64{0});

    // Out-of-order large reply held behind a pending deferred request exceeds maxReadyReplyBytes and evicts.
    muzaiten::test::NativeTestSocket ooSocket;
    ooSocket.connectToServer(m_path);
    QVERIFY(QTest::qWaitFor([&] { return ooSocket.isConnected(); }, 2000));
    ooSocket.write(R"({"command":"hold"})" "\n" R"({"command":"big"})" "\n");
    QVERIFY(QTest::qWaitFor([&] { return m_server->stats().evictedSlowClients == 1; }, 2000));
    QCOMPARE(QString::fromStdString(m_server->stats().lastEvictionReason), QStringLiteral("ready-reply-buffer-exceeded"));
}

void IpcServerTest::refusedDeferReplyReturnsEmptyCallable()
{
    IpcServer::ClientLimits tight;
    tight.maxPendingDeferredReplies = 2;
    m_server->setLimits(tight);

    QVector<IpcServer::Reply> replies;
    int sideEffects = 0;
    m_server->setHandler([&](const std::string &command, const muzaiten::native::Json &) -> muzaiten::native::Json {
        if (command == "defer") {
            auto r = m_server->deferReply();
            if (!r) {
                return muzaiten::native::Json{{"error", "refused"}};
            }
            ++sideEffects;
            replies.push_back(std::move(r));
            return muzaiten::native::Json::object();
        }
        return muzaiten::native::Json::object();
    });

    muzaiten::test::NativeTestSocket socket;
    socket.connectToServer(m_path);
    QVERIFY(QTest::qWaitFor([&] { return socket.isConnected(); }, 2000));
    socket.write(R"({"command":"defer"})" "\n" R"({"command":"defer"})" "\n" R"({"command":"defer"})" "\n");
    QVERIFY(QTest::qWaitFor([&] { return m_server->stats().refusedDeferredReplies == 1; }, 2000));
    QCOMPARE(sideEffects, 2);
    QCOMPARE(replies.size(), 2);

    replies[0](muzaiten::native::Json{{"n", 0}});
    replies[1](muzaiten::native::Json{{"n", 1}});
    QByteArray data;
    QVERIFY(QTest::qWaitFor([&] {
        data += socket.readAll();
        return data.count('\n') >= 3;
    }, 2000));
    const QList<QByteArray> lines = data.split('\n');
    QCOMPARE(QJsonDocument::fromJson(lines[0]).object().value(QStringLiteral("n")).toInt(), 0);
    QCOMPARE(QJsonDocument::fromJson(lines[1]).object().value(QStringLiteral("n")).toInt(), 1);
    QCOMPARE(QJsonDocument::fromJson(lines[2]).object().value(QStringLiteral("code")).toString(),
             QStringLiteral("client-backpressure"));
    QCOMPARE(sideEffects, 2);
}

void IpcServerTest::bulkArtworkDeferCapReservesInteractiveSlots()
{
    IpcServer::ClientLimits limits = m_server->limits();
    limits.maxPendingDeferredReplies = 8;
    limits.maxPendingArtworkDeferredReplies = 3;
    m_server->setLimits(limits);

    QVector<IpcServer::Reply> artReplies;
    QVector<IpcServer::Reply> interactiveReplies;
    m_server->setHandler([this, &artReplies, &interactiveReplies](const std::string &command, const muzaiten::native::Json &) -> muzaiten::native::Json {
        if (command == "art") {
            auto reply = m_server->deferReply(IpcServer::DeferCategory::BulkArtwork);
            if (!reply) return muzaiten::native::Json::object();
            artReplies.push_back(std::move(reply));
            return muzaiten::native::Json::object();
        }
        if (command == "interactive") {
            auto reply = m_server->deferReply(IpcServer::DeferCategory::Interactive);
            if (!reply) return muzaiten::native::Json::object();
            interactiveReplies.push_back(std::move(reply));
            return muzaiten::native::Json::object();
        }
        return muzaiten::native::Json::object();
    });

    muzaiten::test::NativeTestSocket socket;
    socket.connectToServer(m_path);
    QVERIFY(QTest::qWaitFor([&] { return socket.isConnected(); }, 2000));

    // Saturate the bulk artwork cap (3) and trigger 1 backpressured artwork refusal,
    // then immediately send 5 interactive deferred requests (fills remaining 5 of 8 slots).
    QByteArray batch;
    for (int i = 1; i <= 4; ++i) {
        batch += QStringLiteral(R"({"command":"art","request_id":%1})" "\n").arg(i).toUtf8();
    }
    for (int i = 10; i < 15; ++i) {
        batch += QStringLiteral(R"({"command":"interactive","request_id":%1})" "\n").arg(i).toUtf8();
    }
    socket.write(batch);

    QVERIFY(QTest::qWaitFor([&] {
        return artReplies.size() == 3 && interactiveReplies.size() == 5
            && m_server->stats().refusedDeferredReplies == 1;
    }, 2000));

    // The 4th artwork request already replied immediately with client-backpressure.
    QByteArray data;
    QVERIFY(QTest::qWaitFor([&] {
        data += socket.readAll();
        return data.count('\n') >= 1;
    }, 2000));
    const QJsonObject refused = QJsonDocument::fromJson(data.split('\n').first()).object();
    QCOMPARE(refused.value(QStringLiteral("ok")).toBool(), false);
    QCOMPARE(refused.value(QStringLiteral("code")).toString(), QStringLiteral("client-backpressure"));
    QCOMPARE(refused.value(QStringLiteral("request_id")).toInt(), 4);

    // Answer all interactive & artwork replies; verify slots drain cleanly and bulk artwork works again.
    for (int i = 0; i < interactiveReplies.size(); ++i) {
        interactiveReplies[i](muzaiten::native::Json{{"kind", "interactive"}, {"idx", i}});
    }
    for (int i = 0; i < artReplies.size(); ++i) {
        artReplies[i](muzaiten::native::Json{{"kind", "art"}, {"idx", i}});
    }
    QVERIFY(QTest::qWaitFor([&] {
        data += socket.readAll();
        return data.count('\n') >= 9;
    }, 2000));
    artReplies.clear();

    socket.write(R"({"command":"art","request_id":99})" "\n");
    QVERIFY(QTest::qWaitFor([&] { return artReplies.size() == 1; }, 2000));
    artReplies[0](muzaiten::native::Json{{"kind", "art-after-drain"}});
    QVERIFY(QTest::qWaitFor([&] {
        data += socket.readAll();
        return data.count('\n') >= 10;
    }, 2000));
}

void IpcServerTest::profileLockCoordinatesWithRuntimeListener()
{
    QTemporaryDir stateRoot;
    QVERIFY(stateRoot.isValid());
    const QString prevRuntime = qEnvironmentVariable("XDG_RUNTIME_DIR");
    qputenv("XDG_RUNTIME_DIR", stateRoot.path().toUtf8());
    const auto restoreEnv = qScopeGuard([&] {
        if (prevRuntime.isEmpty()) qunsetenv("XDG_RUNTIME_DIR");
        else qputenv("XDG_RUNTIME_DIR", prevRuntime.toUtf8());
    });

    const std::string stateDir = stateRoot.path().toStdString();
    IpcServer::ProfileLock owner;
    QVERIFY2(owner.acquire(stateDir), owner.lastError().c_str());
    QVERIFY(owner.isHeld());

    IpcServer::ProfileLock contender;
    QVERIFY(!contender.acquire(stateDir));
    QVERIFY(!contender.lastError().empty());

    // Runtime socket in the same owning process succeeds while ProfileLock holds muzaiten.lock.
    IpcServer runtimeServer;
    QVERIFY2(runtimeServer.listenForRuntime(stateDir), runtimeServer.lastError().c_str());
    QCOMPARE(runtimeServer.serverPath(), IpcSocket::serverPath(stateDir));

    owner.release();
    QVERIFY(!owner.isHeld());
    QVERIFY2(contender.acquire(stateDir), contender.lastError().c_str());
}

void IpcServerTest::desktopRemoteLockCoexistsWithProfileLockAndBlocksSecondDesktop()
{
    QTemporaryDir stateRoot;
    QVERIFY(stateRoot.isValid());
    const QString prevRuntime = qEnvironmentVariable("XDG_RUNTIME_DIR");
    qputenv("XDG_RUNTIME_DIR", stateRoot.path().toUtf8());
    const auto restoreEnv = qScopeGuard([&] {
        if (prevRuntime.isEmpty()) qunsetenv("XDG_RUNTIME_DIR");
        else qputenv("XDG_RUNTIME_DIR", prevRuntime.toUtf8());
    });

    const std::string stateDir = stateRoot.path().toStdString();

    // 1. Standalone runtime owns ProfileLock + runtime socket; remote desktop
    //    acquires desktop.lock + desktop control socket without colliding.
    {
        IpcServer::ProfileLock runtimeLock;
        QVERIFY2(runtimeLock.acquire(stateDir), runtimeLock.lastError().c_str());
        IpcServer runtimeServer;
        QVERIFY2(runtimeServer.listenForRuntime(stateDir), runtimeServer.lastError().c_str());

        IpcServer remoteDesktop;
        QVERIFY2(remoteDesktop.listenForDesktopRemote(stateDir), remoteDesktop.lastError().c_str());
        QCOMPARE(remoteDesktop.serverPath(), IpcSocket::controlPath(stateDir));

        // A second remote desktop or in-process desktop is blocked.
        IpcServer secondRemote;
        QVERIFY(!secondRemote.listenForDesktopRemote(stateDir));
        IpcServer secondInProcess;
        QVERIFY(!secondInProcess.listenForDesktop(stateDir));
    }

    // 2. In-process desktop acquires both profile.lock and desktop.lock,
    //    preventing a remote desktop from stealing desktop.sock.
    {
        IpcServer inProcessDesktop;
        QVERIFY2(inProcessDesktop.listenForDesktop(stateDir), inProcessDesktop.lastError().c_str());
        IpcServer remoteContender;
        QVERIFY(!remoteContender.listenForDesktopRemote(stateDir));
        IpcServer::ProfileLock runtimeContender;
        QVERIFY(!runtimeContender.acquire(stateDir));
    }
}

void IpcServerTest::socketPathsHandleShortLongAndOverlongCleanly()
{
    const QString prevRuntime = qEnvironmentVariable("XDG_RUNTIME_DIR");
    const auto restoreEnv = qScopeGuard([&] {
        if (prevRuntime.isEmpty()) qunsetenv("XDG_RUNTIME_DIR");
        else qputenv("XDG_RUNTIME_DIR", prevRuntime.toUtf8());
    });

    // (a) Short paths stay byte-for-byte unchanged.
    {
        QTemporaryDir shortRoot;
        QVERIFY(shortRoot.isValid());
        const QString shortRun = shortRoot.filePath(QStringLiteral("r"));
        QVERIFY(QDir().mkpath(shortRun));
        qputenv("XDG_RUNTIME_DIR", shortRun.toUtf8());

        const QString stateDir = shortRoot.filePath(QStringLiteral("state"));
        const std::string stateDirStd = stateDir.toStdString();
        const QString sha1Hex = QString::fromLatin1(
            QCryptographicHash::hash(stateDir.toUtf8(), QCryptographicHash::Sha1).toHex().left(8));
        const QString expectedServer = QDir(shortRun).filePath(QStringLiteral("muzaiten-%1.sock").arg(sha1Hex));
        const QString expectedControl = QDir(shortRun).filePath(
            QStringLiteral("mzt-ctl-") + QString::fromStdString(IpcSocket::profileId(stateDirStd).substr(0, 24)));
        QVERIFY(QFile::encodeName(expectedServer).size() <= IpcSocket::kMaxAutoSocketPathBytes);
        QVERIFY(QFile::encodeName(expectedControl).size() <= IpcSocket::kMaxAutoSocketPathBytes);
        QCOMPARE(QString::fromStdString(IpcSocket::serverPath(stateDirStd)), expectedServer);
        QCOMPARE(QString::fromStdString(IpcSocket::controlPath(stateDirStd)), expectedControl);
    }

    // (b) Long profile/runtime root whose natural socket paths exceed 115 bytes
    //     uses the deterministic private fallback directory and serves cleanly.
    {
        QTemporaryDir base;
        QVERIFY(base.isValid());
        const QString longSegment = QStringLiteral("very-long-profile-runtime-segment-0123456789abcdef");
        const QString longRun = QDir(base.path()).filePath(longSegment + QLatin1Char('/') + longSegment);
        const QString longState = QDir(base.path()).filePath(longSegment + QStringLiteral("/profile/state"));
        const std::string longStateStd = longState.toStdString();
        QVERIFY(QDir().mkpath(longRun));
        QVERIFY(QDir().mkpath(longState));
        qputenv("XDG_RUNTIME_DIR", longRun.toUtf8());

        const QString naturalServer = QDir(longRun).filePath(QStringLiteral("muzaiten-01234567.sock"));
        QVERIFY(QFile::encodeName(naturalServer).size() >= 115);

        const QString expectedPrefix = QStringLiteral("/tmp/mzt-%1-%2")
            .arg(QString::number(static_cast<qulonglong>(::geteuid())),
                 QString::fromStdString(IpcSocket::profileId(longStateStd).substr(0, 16)));
        const QString runtimeSock = QString::fromStdString(IpcSocket::serverPath(longStateStd));
        const QString controlSock = QString::fromStdString(IpcSocket::controlPath(longStateStd));
        QCOMPARE(runtimeSock, expectedPrefix + QStringLiteral("/r.sock"));
        QCOMPARE(controlSock, expectedPrefix + QStringLiteral("/c.sock"));
        QVERIFY(QFile::encodeName(runtimeSock).size() <= IpcSocket::kMaxAutoSocketPathBytes);
        QVERIFY(QFile::encodeName(controlSock).size() <= IpcSocket::kMaxAutoSocketPathBytes);

        const auto cleanupFallbackDir = qScopeGuard([&] {
            QFile::remove(runtimeSock);
            QFile::remove(controlSock);
            QDir().rmdir(expectedPrefix);
        });

        IpcServer runtimeServer;
        runtimeServer.setHandler([](const std::string &cmd, const muzaiten::native::Json &) -> muzaiten::native::Json {
            return muzaiten::native::Json{{"cmd", cmd}};
        });
        QVERIFY2(runtimeServer.listenForRuntime(longStateStd), runtimeServer.lastError().c_str());
        QCOMPARE(QString::fromStdString(runtimeServer.serverPath()), runtimeSock);

        struct stat st {};
        QCOMPARE(::lstat(QFile::encodeName(expectedPrefix).constData(), &st), 0);
        QVERIFY(S_ISDIR(st.st_mode));
        QCOMPARE(st.st_uid, ::geteuid());
        QCOMPARE(st.st_mode & 0777, mode_t{0700});

        IpcServer desktopServer;
        QVERIFY2(desktopServer.listenForDesktopRemote(longStateStd), desktopServer.lastError().c_str());
        QCOMPARE(QString::fromStdString(desktopServer.serverPath()), controlSock);

        muzaiten::test::NativeTestSocket client;
        client.connectToServer(runtimeSock);
        QVERIFY2(QTest::qWaitFor([&] { return client.isConnected(); }, 2000),
                 "failed to connect to runtime socket");
        client.write("{\"command\":\"ping\"}\n");
        client.flush();
        QVERIFY(QTest::qWaitFor([&] { return client.canReadLine(); }, 2000));
        const QJsonObject reply = QJsonDocument::fromJson(client.readLine()).object();
        QVERIFY(reply.value(QStringLiteral("ok")).toBool());
        QCOMPARE(reply.value(QStringLiteral("cmd")).toString(), QStringLiteral("ping"));
        client.disconnectFromServer();
    }

    // (b2) Symlink at the private fallback directory is refused cleanly.
    {
        QTemporaryDir base;
        QVERIFY(base.isValid());
        const QString fakeState = base.filePath(QStringLiteral("symlink-target-state"));
        const QString fallbackDir = QStringLiteral("/tmp/mzt-%1-%2")
            .arg(QString::number(static_cast<qulonglong>(::geteuid())),
                 QString::fromStdString(IpcSocket::profileId(fakeState.toStdString()).substr(0, 16)));
        QFile::remove(fallbackDir);
        QCOMPARE(::symlink(QFile::encodeName(base.path()).constData(),
                           QFile::encodeName(fallbackDir).constData()), 0);
        const auto unlinkGuard = qScopeGuard([&] { ::unlink(QFile::encodeName(fallbackDir).constData()); });

        std::string err;
        QVERIFY(!IpcSocket::ensureSocketDirectory((fallbackDir + QStringLiteral("/r.sock")).toStdString(), &err));
        QVERIFY(!err.empty());
    }

    // (c) Overlong explicit socket override returns an actionable error without aborting.
    {
        const QString overlong = QStringLiteral("/tmp/") + QString(120, QLatin1Char('x')) + QStringLiteral(".sock");
        const std::string overlongStd = overlong.toStdString();
        QVERIFY(QFile::encodeName(overlong).size() > IpcSocket::kMaxUnixSocketPathBytes);

        std::string err;
        QVERIFY(!IpcSocket::validateSocketPath(overlongStd, &err));
        QVERIFY(err.find("107") != std::string::npos);

        IpcServer srv;
        QVERIFY(!srv.listen(overlongStd));
        QVERIFY(srv.lastError().find("107") != std::string::npos);

        RuntimeIpcClient client;
        QStringList errors;
        client.transportError.connect([&](const std::string &e) { errors.append(QString::fromStdString(e)); });
        client.connectToSocket(overlongStd);
        QCOMPARE(errors.count(), 1);
        QVERIFY(errors.first().contains(QStringLiteral("107")));
    }
}

void IpcServerTest::argsTierDoesNotCollideWithEnvelopeTierAndHashesDistinctly()
{
    std::vector<std::uint8_t> hash256;
    std::vector<std::uint8_t> hash512;
    m_server->setHandler([this, &hash256, &hash512](const std::string &command, const muzaiten::native::Json &args) -> muzaiten::native::Json {
        if (command == "explain") {
            const int tier = muzaiten::jsonqt::intField(args, "tier", -1);
            if (const auto *req = m_server->currentRequest()) {
                if (tier == 256) hash256 = req->canonicalPayloadHash;
                if (tier == 512) hash512 = req->canonicalPayloadHash;
            }
            return muzaiten::native::Json{{"received_tier", tier}};
        }
        return muzaiten::native::Json{{"cmd", command}};
    });

    const QJsonObject rep256 = roundTrip("{\"command\":\"explain\",\"args\":{\"tier\":256}}\n");
    QVERIFY2(rep256.value(QStringLiteral("ok")).toBool(),
             qPrintable(QJsonDocument(rep256).toJson(QJsonDocument::Compact)));
    QCOMPARE(rep256.value(QStringLiteral("received_tier")).toInt(), 256);

    const QJsonObject rep512 = roundTrip("{\"command\":\"explain\",\"args\":{\"tier\":512}}\n");
    QVERIFY2(rep512.value(QStringLiteral("ok")).toBool(),
             qPrintable(QJsonDocument(rep512).toJson(QJsonDocument::Compact)));
    QCOMPARE(rep512.value(QStringLiteral("received_tier")).toInt(), 512);
    QVERIFY(!hash256.empty());
    QVERIFY(!hash512.empty());
    QVERIFY(hash256 != hash512);

    // Top-level "tier" envelope still validates and rejects unknown access tiers.
    const QJsonObject badTopTier = roundTrip("{\"command\":\"explain\",\"tier\":\"bogus\",\"args\":{\"tier\":512}}\n");
    QVERIFY(!badTopTier.value(QStringLiteral("ok")).toBool());
    QCOMPARE(badTopTier.value(QStringLiteral("code")).toString(), QStringLiteral("invalid-tier"));
}

void IpcServerTest::unsetXdgRuntimeDirUsesPrivateFallbackDirectory()
{
    const QString prevRuntime = qEnvironmentVariable("XDG_RUNTIME_DIR");
    const auto restoreEnv = qScopeGuard([&] {
        if (prevRuntime.isEmpty()) qunsetenv("XDG_RUNTIME_DIR");
        else qputenv("XDG_RUNTIME_DIR", prevRuntime.toUtf8());
    });
    qunsetenv("XDG_RUNTIME_DIR");

    QTemporaryDir stateRoot;
    QVERIFY(stateRoot.isValid());
    const std::string stateDir = stateRoot.filePath(QStringLiteral("state")).toStdString();
    const QString expectedPrefix = QStringLiteral("/tmp/mzt-%1-%2")
        .arg(QString::number(static_cast<qulonglong>(::geteuid())),
             QString::fromStdString(IpcSocket::profileId(stateDir).substr(0, 16)));
    QCOMPARE(QString::fromStdString(IpcSocket::serverPath(stateDir)), expectedPrefix + QStringLiteral("/r.sock"));
    QCOMPARE(QString::fromStdString(IpcSocket::controlPath(stateDir)), expectedPrefix + QStringLiteral("/c.sock"));
}

void IpcServerTest::updateWatchRearmsAfterDisableBoth()
{
    std::uint64_t seenConnId = 0;
    m_server->setHandler([this, &seenConnId](const std::string &command, const muzaiten::native::Json &args) -> muzaiten::native::Json {
        seenConnId = m_server->currentIpcClientId();
        if (command == "echo") {
            return muzaiten::native::Json{{"echoed", args}};
        }
        return muzaiten::native::Json{{"cmd", command}};
    });

    muzaiten::test::NativeTestSocket socket;
    socket.connectToServer(m_path);
    QVERIFY(QTest::qWaitFor([&] { return socket.isConnected(); }, 2000));

    // 1. Initial request establishes connection and confirms fd is watched.
    socket.write(R"({"command":"echo","args":{"step":1}})" "\n");
    QByteArray firstReply;
    QVERIFY(QTest::qWaitFor([&] {
        firstReply += socket.readAll();
        return firstReply.contains('\n');
    }, 2000));
    QVERIFY(seenConnId != 0);
    QVERIFY(m_server->testIsClientWatched(seenConnId));

    // 2. Disable both read and write -> updateWatch removes fd from epoll.
    QVERIFY(m_server->testSetClientWatchFlags(seenConnId, false, false));
    QVERIFY(!m_server->testIsClientWatched(seenConnId));

    // Send a request while unwatched; server must not read it yet.
    socket.write(R"({"command":"echo","args":{"step":2}})" "\n");
    QTest::qWait(50);
    QVERIFY(socket.readAll().isEmpty());

    // 3. Re-enable read -> updateWatch must re-add fd to epoll and resume traffic.
    QVERIFY(m_server->testSetClientWatchFlags(seenConnId, true, false));
    QVERIFY(m_server->testIsClientWatched(seenConnId));

    QByteArray secondReply;
    QVERIFY(QTest::qWaitFor([&] {
        secondReply += socket.readAll();
        return secondReply.contains('\n');
    }, 2000));
    const QJsonObject secondObj = QJsonDocument::fromJson(secondReply.left(secondReply.indexOf('\n'))).object();
    QVERIFY(secondObj.value(QStringLiteral("ok")).toBool());
    QCOMPARE(secondObj.value(QStringLiteral("echoed")).toObject().value(QStringLiteral("step")).toInt(), 2);

    // 4. Disable both again, then push a large event that fills kernel send buffer
    //    so writeAndFlush triggers setWriteEnabled(true) from unwatched state.
    QVERIFY(m_server->testSetClientWatchFlags(seenConnId, false, false));
    QVERIFY(!m_server->testIsClientWatched(seenConnId));

    const std::string bigBlob(512 * 1024, 'z');
    QVERIFY(m_server->sendEventToClient(seenConnId, muzaiten::native::Json{
        {"type", "rearm-write-test"},
        {"blob", bigBlob},
    }));
    // Either all bytes fit in the socket buffer immediately or write watch re-armed.
    QByteArray pushed;
    QVERIFY(QTest::qWaitFor([&] {
        pushed += socket.readAll();
        return pushed.contains('\n');
    }, 3000));
    const QJsonObject pushedObj = QJsonDocument::fromJson(pushed.left(pushed.indexOf('\n'))).object();
    QCOMPARE(pushedObj.value(QStringLiteral("type")).toString(), QStringLiteral("rearm-write-test"));
    QCOMPARE(pushedObj.value(QStringLiteral("blob")).toString().size(), static_cast<qsizetype>(bigBlob.size()));
}

QTEST_GUILESS_MAIN(IpcServerTest)
#include "test_ipc_server.moc"

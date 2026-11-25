#include "StoreFixtureFile.h"
#include "scrobble/LastFmScrobbler.h"
#include "scrobble/ListenBrainzHub.h"
#include "scrobble/ListenBrainzScrobbler.h"
#include "scrobble/ListenBrainzUrl.h"
#include "scrobble/ListenHistoryStore.h"
#include "scrobble/ScrobbleDestination.h"

#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QPointer>
#include <QSignalSpy>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTemporaryDir>
#include <QTest>
#include <atomic>
#include <memory>

namespace {

// A minimal stand-in for a ListenBrainz-compatible server. It answers whatever
// status it is told to, which is the whole point: the tests below are about how
// one destination's answer affects the others, not about protocol detail.
class FakeServer final : public QTcpServer {
public:
    explicit FakeServer(int status, QObject *parent = nullptr)
        : QTcpServer(parent)
        , m_status(status)
    {
    }

    QString apiRoot() const
    {
        return ListenBrainzUrl::normalizeBase(QStringLiteral("http://127.0.0.1:%1").arg(serverPort())).apiRoot;
    }

    int submitCount() const { return m_submitCount; }
    QList<QByteArray> submittedBodies() const { return m_bodies; }
    void setStatus(int status) { m_status = status; }

protected:
    void incomingConnection(qintptr handle) override
    {
        auto *socket = new QTcpSocket(this);
        socket->setSocketDescriptor(handle);
        connect(socket, &QTcpSocket::readyRead, this, [this, socket]() {
            m_buffers[socket] += socket->readAll();
            const QByteArray &buffer = m_buffers[socket];
            const int headerEnd = buffer.indexOf("\r\n\r\n");
            if (headerEnd < 0) {
                return;
            }
            const QByteArray head = buffer.left(headerEnd);
            const int lengthAt = head.indexOf("Content-Length:");
            const int declared = lengthAt < 0
                ? 0
                : head.mid(lengthAt + 15, head.indexOf('\r', lengthAt) - lengthAt - 15).trimmed().toInt();
            if (buffer.size() < headerEnd + 4 + declared) {
                return;
            }

            if (head.startsWith("POST")) {
                ++m_submitCount;
                m_bodies.append(buffer.mid(headerEnd + 4, declared));
            }
            const QByteArray body = m_status == 200 ? QByteArray(R"({"status":"ok","valid":true})")
                                                    : QByteArray(R"({"code":401,"error":"Invalid token"})");
            socket->write("HTTP/1.1 " + QByteArray::number(m_status) + " X\r\n"
                          "Content-Type: application/json\r\n"
                          "Content-Length: " + QByteArray::number(body.size()) + "\r\n"
                          "Connection: close\r\n\r\n" + body);
            socket->flush();
            socket->disconnectFromHost();
            m_buffers.remove(socket);
            socket->deleteLater();
        });
    }

private:
    int m_status = 200;
    int m_submitCount = 0;
    QList<QByteArray> m_bodies;
    QHash<QTcpSocket *, QByteArray> m_buffers;
};

Track makeTrack(const QString &title)
{
    Track track;
    track.title = title;
    track.artistName = QStringLiteral("Artist");
    track.albumTitle = QStringLiteral("Album");
    track.path = QStringLiteral("/music/%1.flac").arg(title);
    track.durationMs = 200000;
    return track;
}

}   // namespace

class ListenBrainzMultiDestinationTest final : public QObject {
    Q_OBJECT

private slots:
    void aRejectedTokenDisablesOnlyItsOwnDestination();
    void anUnreachableDestinationDoesNotStallTheOthers();
    void validationReportsPerDestination();
    void anUnansweredTestIsNotARejection();
    void transientFailuresDoNotDisableADestination_data();
    void transientFailuresDoNotDisableADestination();
    void enablingMidTrackAnnouncesWhatIsPlaying();
    void adoptingTheSameTrackTwiceAnnouncesItOnce();
    void inFlightListenBrainzDeduplicatesAcrossDisconnectAndOfflineToggle();
    void inFlightLastFmDeduplicatesAcrossDisconnectAndOfflineToggle();
};

void ListenBrainzMultiDestinationTest::aRejectedTokenDisablesOnlyItsOwnDestination()
{
    QTemporaryDir dir;
    const QString historyPath = dir.filePath(QStringLiteral("history.sqlite"));

    FakeServer healthy(200);
    FakeServer rejecting(401);
    QVERIFY(healthy.listen(QHostAddress::LocalHost));
    QVERIFY(rejecting.listen(QHostAddress::LocalHost));

    ScrobbleDestinationSet destinations;
    const QString goodId = destinations.addCustom(QStringLiteral("Healthy"), healthy.apiRoot(), true);
    const QString badId = destinations.addCustom(QStringLiteral("Rejecting"), rejecting.apiRoot(), true);

    {
        ListenHistoryStore store(historyPath);
        QVERIFY(store.isOpen());
        store.recordListen(makeTrack(QStringLiteral("One")), 1000, {goodId, badId});
        store.recordListen(makeTrack(QStringLiteral("Two")), 2000, {goodId, badId});
        QCOMPARE(store.pendingCount(goodId), 2);
        QCOMPARE(store.pendingCount(badId), 2);
    }

    ListenBrainzHub hub;
    QSignalSpy disabled(&hub, &ListenBrainzHub::disabledAfterFailures);
    hub.configure(
        destinations, [](const QString &) { return QStringLiteral("token"); }, true, StoreFixtureFile::at(historyPath));

    // The rejecting destination turns itself off, and says which one it was.
    QTRY_VERIFY_WITH_TIMEOUT(disabled.count() >= 1, 10000);
    QCOMPARE(disabled.count(), 1);
    QCOMPARE(disabled.first().at(0).toString(), badId);

    ListenHistoryStore store(historyPath);
    // The healthy destination delivered both listens regardless.
    QTRY_COMPARE_WITH_TIMEOUT(store.pendingCount(goodId), 0, 10000);
    QCOMPARE(store.sentCount(goodId), 2);
    // The rejected one kept its backlog: a bad token loses no history.
    QCOMPARE(store.pendingCount(badId), 2);
    QCOMPARE(store.sentCount(badId), 0);
}

void ListenBrainzMultiDestinationTest::anUnreachableDestinationDoesNotStallTheOthers()
{
    QTemporaryDir dir;
    const QString historyPath = dir.filePath(QStringLiteral("history.sqlite"));

    FakeServer healthy(200);
    QVERIFY(healthy.listen(QHostAddress::LocalHost));

    // A port nothing is listening on: the request fails at connect time rather
    // than returning a status, which is the ordinary "server is down" case.
    FakeServer closed(200);
    QVERIFY(closed.listen(QHostAddress::LocalHost));
    const QString closedRoot = closed.apiRoot();
    closed.close();

    ScrobbleDestinationSet destinations;
    const QString goodId = destinations.addCustom(QStringLiteral("Healthy"), healthy.apiRoot(), true);
    const QString downId = destinations.addCustom(QStringLiteral("Down"), closedRoot, true);

    {
        ListenHistoryStore store(historyPath);
        store.recordListen(makeTrack(QStringLiteral("One")), 1000, {goodId, downId});
        store.recordListen(makeTrack(QStringLiteral("Two")), 2000, {goodId, downId});
    }

    ListenBrainzHub hub;
    QSignalSpy failed(&hub, &ListenBrainzHub::submissionFailed);
    hub.configure(
        destinations, [](const QString &) { return QStringLiteral("token"); }, true, StoreFixtureFile::at(historyPath));

    ListenHistoryStore store(historyPath);
    QTRY_COMPARE_WITH_TIMEOUT(store.pendingCount(goodId), 0, 10000);
    QCOMPARE(store.sentCount(goodId), 2);

    // The unreachable one reported its own failure and kept its backlog to
    // retry, without ever holding up the healthy destination.
    QTRY_VERIFY_WITH_TIMEOUT(failed.count() >= 1, 10000);
    QCOMPARE(failed.first().at(0).toString(), downId);
    QCOMPARE(store.pendingCount(downId), 2);
}

void ListenBrainzMultiDestinationTest::transientFailuresDoNotDisableADestination_data()
{
    QTest::addColumn<int>("status");
    QTest::newRow("unreachable") << 0;
    QTest::newRow("server-unavailable") << 503;
}

void ListenBrainzMultiDestinationTest::transientFailuresDoNotDisableADestination()
{
    QFETCH(int, status);
    QTemporaryDir dir;
    const QString historyPath = dir.filePath(QStringLiteral("history.sqlite"));

    FakeServer closed(status);
    QVERIFY(closed.listen(QHostAddress::LocalHost));
    const QString closedRoot = closed.apiRoot();
    if (status == 0) closed.close();

    ScrobbleDestinationSet destinations;
    const QString downId = destinations.addCustom(QStringLiteral("Down"), closedRoot, true);
    {
        ListenHistoryStore store(historyPath);
        store.recordListen(makeTrack(QStringLiteral("One")), 1000, {downId});
    }

    ListenBrainzHub hub;
    QSignalSpy failed(&hub, &ListenBrainzHub::submissionFailed);
    QSignalSpy disabled(&hub, &ListenBrainzHub::disabledAfterFailures);
    hub.configure(
        destinations, [](const QString &) { return QStringLiteral("token"); }, true, StoreFixtureFile::at(historyPath));

    // Repeated transient failures must preserve delivery obligations.
    for (int attempt = 0; attempt < 5; ++attempt) {
        QTRY_VERIFY_WITH_TIMEOUT(failed.count() >= attempt + 1, 10000);
        hub.uploadBacklog(downId);
    }

    QCOMPARE(disabled.count(), 0);
    ListenHistoryStore store(historyPath);
    QCOMPARE(store.pendingCount(downId), 1);
}

void ListenBrainzMultiDestinationTest::validationReportsPerDestination()
{
    QTemporaryDir dir;
    FakeServer accepting(200);
    FakeServer rejecting(401);
    QVERIFY(accepting.listen(QHostAddress::LocalHost));
    QVERIFY(rejecting.listen(QHostAddress::LocalHost));

    ListenBrainzHub hub;
    QSignalSpy validated(&hub, &ListenBrainzHub::tokenValidated);

    // Neither destination is configured: testing a server the user has typed but
    // not saved is the normal case when adding one.
    const QString acceptedId = QStringLiteral("c144daa3-617d-497d-82c4-f22d915aa354");
    const QString rejectedId = QStringLiteral("d31ed0b2-1dd3-49d4-b659-7849e06d4b07");
    hub.validateToken(acceptedId, 1, accepting.apiRoot(), QStringLiteral("token"));
    hub.validateToken(rejectedId, 2, rejecting.apiRoot(), QStringLiteral("token"));

    QTRY_COMPARE_WITH_TIMEOUT(validated.count(), 2, 10000);

    // Each answer carries back the request it belongs to, alongside its verdict.
    QHash<QString, ScrobbleTestResult::Outcome> results;
    QHash<QString, quint64> requests;
    for (const QList<QVariant> &call : validated) {
        results.insert(call.at(0).toString(), call.at(2).value<ScrobbleTestResult>().outcome);
        requests.insert(call.at(0).toString(), call.at(1).toULongLong());
    }
    QCOMPARE(results.value(acceptedId), ScrobbleTestResult::Outcome::Accepted);
    QCOMPARE(results.value(rejectedId), ScrobbleTestResult::Outcome::Rejected);
    QCOMPARE(requests.value(acceptedId), 1u);
    QCOMPARE(requests.value(rejectedId), 2u);
}

// A server that never answers is not a server that refused the token: the two
// call for different fixes, and only one of them is the user's credentials.
void ListenBrainzMultiDestinationTest::anUnansweredTestIsNotARejection()
{
    FakeServer down(200);
    QVERIFY(down.listen(QHostAddress::LocalHost));
    const QString downRoot = down.apiRoot();
    down.close();

    ListenBrainzHub hub;
    QSignalSpy validated(&hub, &ListenBrainzHub::tokenValidated);
    hub.validateToken(QStringLiteral("c144daa3-617d-497d-82c4-f22d915aa354"), 1, downRoot, QStringLiteral("token"));

    QTRY_COMPARE_WITH_TIMEOUT(validated.count(), 1, 10000);
    const ScrobbleTestResult result = validated.first().at(2).value<ScrobbleTestResult>();
    QCOMPARE(result.outcome, ScrobbleTestResult::Outcome::Unanswered);
    QVERIFY(!result.error.isEmpty());
}

void ListenBrainzMultiDestinationTest::enablingMidTrackAnnouncesWhatIsPlaying()
{
    QTemporaryDir dir;
    const QString historyPath = dir.filePath(QStringLiteral("history.sqlite"));

    FakeServer server(200);
    QVERIFY(server.listen(QHostAddress::LocalHost));

    ScrobbleDestinationSet destinations;
    const QString id = destinations.addCustom(QStringLiteral("Server"), server.apiRoot(), false);

    ListenBrainzHub hub;
    const auto tokenFor = [](const QString &) { return QStringLiteral("token"); };
    hub.configure(destinations, tokenFor, true, StoreFixtureFile::at(historyPath));

    // A track starts while the destination is off: nothing is sent.
    hub.trackStarted(makeTrack(QStringLiteral("One")));
    QTest::qWait(200);
    QCOMPARE(server.submitCount(), 0);

    // Turning it on mid-track announces what is already playing instead of
    // waiting for the next track.
    QVERIFY(destinations.setEnabled(id, true));
    hub.configure(destinations, tokenFor, true, StoreFixtureFile::at(historyPath));
    hub.adoptCurrentTrack(makeTrack(QStringLiteral("One")), true);

    QTRY_COMPARE_WITH_TIMEOUT(server.submitCount(), 1, 10000);
    const QJsonObject body = QJsonDocument::fromJson(server.submittedBodies().first()).object();
    QCOMPARE(body.value(QStringLiteral("listen_type")).toString(), QStringLiteral("playing_now"));
    const QJsonObject metadata = body.value(QStringLiteral("payload")).toArray().first().toObject()
                                     .value(QStringLiteral("track_metadata")).toObject();
    QCOMPARE(metadata.value(QStringLiteral("track_name")).toString(), QStringLiteral("One"));
}

void ListenBrainzMultiDestinationTest::adoptingTheSameTrackTwiceAnnouncesItOnce()
{
    QTemporaryDir dir;
    const QString historyPath = dir.filePath(QStringLiteral("history.sqlite"));

    FakeServer server(200);
    QVERIFY(server.listen(QHostAddress::LocalHost));

    ScrobbleDestinationSet destinations;
    destinations.addCustom(QStringLiteral("Server"), server.apiRoot(), true);

    ListenBrainzHub hub;
    const auto tokenFor = [](const QString &) { return QStringLiteral("token"); };
    hub.configure(destinations, tokenFor, true, StoreFixtureFile::at(historyPath));
    hub.adoptCurrentTrack(makeTrack(QStringLiteral("One")), true);
    QTRY_COMPARE_WITH_TIMEOUT(server.submitCount(), 1, 10000);

    // Saving settings again re-applies the same configuration; a destination
    // that has already announced this track must not announce it once more.
    hub.configure(destinations, tokenFor, true, StoreFixtureFile::at(historyPath));
    hub.adoptCurrentTrack(makeTrack(QStringLiteral("One")), true);
    QTest::qWait(500);
    QCOMPARE(server.submitCount(), 1);
}

namespace {

class HoldingHttpServer final : public QTcpServer {
public:
    explicit HoldingHttpServer(QObject *parent = nullptr) : QTcpServer(parent) {}

    QStringList paths;
    QByteArrayList bodies;
    QList<QPointer<QTcpSocket>> held;
    bool hold = true;

    void releaseOne(int status, const QByteArray &contentType, const QByteArray &body)
    {
        if (held.isEmpty()) return;
        QPointer<QTcpSocket> socket = held.takeFirst();
        if (!socket) return;
        const QByteArray statusLine = status == 200
            ? QByteArrayLiteral("HTTP/1.1 200 OK")
            : QByteArray("HTTP/1.1 ") + QByteArray::number(status) + " Error";
        socket->write(statusLine + "\r\n"
                      "Content-Type: " + contentType + "\r\n"
                      "Content-Length: " + QByteArray::number(body.size()) + "\r\n"
                      "Connection: close\r\n\r\n" + body);
        socket->flush();
        socket->disconnectFromHost();
        socket->deleteLater();
    }

protected:
    void incomingConnection(qintptr handle) override
    {
        auto *socket = new QTcpSocket(this);
        socket->setSocketDescriptor(handle);
        connect(socket, &QTcpSocket::readyRead, this, [this, socket]() {
            m_buffers[socket] += socket->readAll();
            const QByteArray &buffer = m_buffers[socket];
            const int headerEnd = buffer.indexOf("\r\n\r\n");
            if (headerEnd < 0) return;
            const QByteArray head = buffer.left(headerEnd);
            int contentLength = 0;
            const auto lines = head.split('\n');
            for (const QByteArray &rawLine : lines) {
                const QByteArray line = rawLine.trimmed();
                if (line.toLower().startsWith("content-length:")) {
                    contentLength = line.mid(15).trimmed().toInt();
                }
            }
            if (buffer.size() < headerEnd + 4 + contentLength) return;
            const auto firstLine = lines.value(0).trimmed().split(' ');
            if (firstLine.value(0) == "POST") {
                paths.append(QString::fromUtf8(firstLine.value(1)));
                bodies.append(buffer.mid(headerEnd + 4, contentLength));
            }
            m_buffers.remove(socket);
            if (hold) {
                held.append(socket);
                return;
            }
            const QByteArray okBody = firstLine.value(1).startsWith("/2.0/")
                ? QByteArrayLiteral(R"(<lfm status="ok"><scrobbles accepted="1" ignored="0"><scrobble><ignoredMessage code="0"/></scrobble></scrobbles></lfm>)")
                : QByteArrayLiteral(R"({"status":"ok"})");
            const QByteArray ct = firstLine.value(1).startsWith("/2.0/")
                ? QByteArrayLiteral("application/xml") : QByteArrayLiteral("application/json");
            socket->write("HTTP/1.1 200 OK\r\nContent-Type: " + ct
                          + "\r\nContent-Length: " + QByteArray::number(okBody.size())
                          + "\r\nConnection: close\r\n\r\n" + okBody);
            socket->flush();
            socket->disconnectFromHost();
            socket->deleteLater();
        });
    }

private:
    QHash<QTcpSocket *, QByteArray> m_buffers;
};

} // namespace

void ListenBrainzMultiDestinationTest::inFlightListenBrainzDeduplicatesAcrossDisconnectAndOfflineToggle()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString historyPath = dir.filePath(QStringLiteral("history.sqlite"));
    const StoreFile historyFile = StoreFixtureFile::at(historyPath);
    const QString destId = QStringLiteral("c144daa3-617d-497d-82c4-f22d915aa354");

    HoldingHttpServer server;
    QVERIFY(server.listen(QHostAddress::LocalHost, 0));
    const QString apiRoot = QStringLiteral("http://127.0.0.1:%1/lb/1").arg(server.serverPort());
    const QString movedRoot = QStringLiteral("http://127.0.0.1:%1/lb-moved/1").arg(server.serverPort());

    ListenHistoryStore store(historyPath);
    QVERIFY(store.isOpen());

    ListenBrainzScrobbler scrobbler;
    QSignalSpy disabled(&scrobbler, &ListenBrainzScrobbler::disabledAfterFailures);

    // (a) HTTP 200 arrives while disconnect permit is invalidated, then same route is restored.
    {
        QVERIFY(store.recordListen(makeTrack(QStringLiteral("PendingDisconnect")), 1000, {destId}) > 0);
        auto permit1 = std::make_shared<std::atomic_bool>(true);
        scrobbler.configureWithPermit(permit1, destId, QStringLiteral("LB"), apiRoot,
                                      true, true, QStringLiteral("tok-1"), historyFile);
        QTRY_COMPARE_WITH_TIMEOUT(server.held.size(), 1, 10000);
        QCOMPARE(server.paths.size(), 1);

        // Simulate disconnect starting: permit is invalidated before the HTTP 200 arrives.
        *permit1 = false;
        server.releaseOne(200, "application/json", R"({"status":"ok"})");
        QTest::qWait(150);
        // Must not settle while disconnect outcome is unknown.
        QCOMPARE(store.pendingCount(destId), 1);

        // Disconnect denied -> restore same route with a fresh permit: must settle
        // the retained HTTP 200 once and send zero second POST.
        auto permit2 = std::make_shared<std::atomic_bool>(true);
        scrobbler.configureWithPermit(permit2, destId, QStringLiteral("LB"), apiRoot,
                                      true, true, QStringLiteral("tok-1"), historyFile, {},
                                      /*preserveSameRouteInFlight=*/true);
        QTRY_COMPARE_WITH_TIMEOUT(store.pendingCount(destId), 0, 10000);
        QTest::qWait(150);
        QCOMPARE(server.paths.size(), 1);
    }

    // (b) Going offline and back online while HTTP 200 is held sends zero duplicate POST.
    {
        const int before = server.paths.size();
        QVERIFY(store.recordListen(makeTrack(QStringLiteral("OfflineToggle")), 2000, {destId}) > 0);
        scrobbler.uploadBacklog();
        QTRY_COMPARE_WITH_TIMEOUT(server.held.size(), 1, 10000);
        QCOMPARE(server.paths.size(), before + 1);

        // Toggle offline (including empty token as AppCore does) and back online.
        scrobbler.configure(destId, QStringLiteral("LB"), apiRoot, true, false, QString(), historyFile);
        scrobbler.configure(destId, QStringLiteral("LB"), apiRoot, true, true, QStringLiteral("tok-1"), historyFile);
        QTest::qWait(200);
        QCOMPARE(server.paths.size(), before + 1);
        QCOMPARE(store.pendingCount(destId), 1);

        server.releaseOne(200, "application/json", R"({"status":"ok"})");
        QTRY_COMPARE_WITH_TIMEOUT(store.pendingCount(destId), 0, 10000);
        QCOMPARE(server.paths.size(), before + 1);
    }

    // (c) Stale-route control: changing credential/endpoint while 401 is buffered
    // discards the old outcome cleanly and delivers on the new route.
    {
        const int before = server.paths.size();
        QVERIFY(store.recordListen(makeTrack(QStringLiteral("StaleControl")), 3000, {destId}) > 0);
        auto permitOld = std::make_shared<std::atomic_bool>(true);
        scrobbler.configureWithPermit(permitOld, destId, QStringLiteral("LB"), apiRoot,
                                      true, true, QStringLiteral("tok-1"), historyFile);
        QTRY_COMPARE_WITH_TIMEOUT(server.held.size(), 1, 10000);
        QCOMPARE(server.paths.size(), before + 1);

        *permitOld = false;
        server.releaseOne(401, "application/json", R"({"code":401,"error":"stale"})");
        QTest::qWait(150);

        server.hold = false;
        auto permitNew = std::make_shared<std::atomic_bool>(true);
        scrobbler.configureWithPermit(permitNew, destId, QStringLiteral("LB"), movedRoot,
                                      true, true, QStringLiteral("tok-2"), historyFile);
        QTRY_COMPARE_WITH_TIMEOUT(store.pendingCount(destId), 0, 10000);
        QCOMPARE(disabled.count(), 0);
        QVERIFY(server.paths.last().startsWith(QStringLiteral("/lb-moved/1/")));
    }
}

void ListenBrainzMultiDestinationTest::inFlightLastFmDeduplicatesAcrossDisconnectAndOfflineToggle()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString historyPath = dir.filePath(QStringLiteral("history.sqlite"));
    const StoreFile historyFile = StoreFixtureFile::at(historyPath);
    const QString destId = ListenHistoryStore::LastFm;

    HoldingHttpServer server;
    QVERIFY(server.listen(QHostAddress::LocalHost, 0));
    const QUrl endpoint(QStringLiteral("http://127.0.0.1:%1/2.0/").arg(server.serverPort()));
    const QUrl movedEndpoint(QStringLiteral("http://127.0.0.1:%1/2.0/moved").arg(server.serverPort()));
    const QByteArray okXml = QByteArrayLiteral(
        R"(<lfm status="ok"><scrobbles accepted="1" ignored="0"><scrobble><ignoredMessage code="0"/></scrobble></scrobbles></lfm>)");
    const QByteArray invalidSessionXml = QByteArrayLiteral(
        R"(<lfm status="failed"><error code="9">Invalid session key</error></lfm>)");

    ListenHistoryStore store(historyPath);
    QVERIFY(store.isOpen());

    LastFmScrobbler scrobbler;
    scrobbler.setApiEndpoint(endpoint);
    QSignalSpy disabled(&scrobbler, &LastFmScrobbler::disabledAfterFailures);

    // (a) HTTP 200 arrives while disconnect permit is invalidated, then same route is restored.
    {
        QVERIFY(store.recordListen(makeTrack(QStringLiteral("LastFmDisconnect")), 1000, {destId}) > 0);
        auto permit1 = std::make_shared<std::atomic_bool>(true);
        scrobbler.configureWithPermit(permit1, true, true, QStringLiteral("key-1"), QStringLiteral("sec-1"),
                                      QStringLiteral("sk-1"), historyFile);
        QTRY_COMPARE_WITH_TIMEOUT(server.held.size(), 1, 10000);
        QCOMPARE(server.paths.size(), 1);

        *permit1 = false;
        server.releaseOne(200, "application/xml", okXml);
        QTest::qWait(150);
        QCOMPARE(store.pendingCount(destId), 1);

        auto permit2 = std::make_shared<std::atomic_bool>(true);
        scrobbler.configureWithPermit(permit2, true, true, QStringLiteral("key-1"), QStringLiteral("sec-1"),
                                      QStringLiteral("sk-1"), historyFile, {},
                                      /*preserveSameRouteInFlight=*/true);
        QTRY_COMPARE_WITH_TIMEOUT(store.pendingCount(destId), 0, 10000);
        QTest::qWait(150);
        QCOMPARE(server.paths.size(), 1);
    }

    // (b) Going offline and back online while HTTP 200 is held sends zero duplicate POST.
    {
        const int before = server.paths.size();
        QVERIFY(store.recordListen(makeTrack(QStringLiteral("LastFmOffline")), 2000, {destId}) > 0);
        scrobbler.uploadBacklog();
        QTRY_COMPARE_WITH_TIMEOUT(server.held.size(), 1, 10000);
        QCOMPARE(server.paths.size(), before + 1);

        scrobbler.configure(true, false, QStringLiteral("key-1"), QStringLiteral("sec-1"), QString(), historyFile);
        scrobbler.configure(true, true, QStringLiteral("key-1"), QStringLiteral("sec-1"), QStringLiteral("sk-1"), historyFile);
        QTest::qWait(200);
        QCOMPARE(server.paths.size(), before + 1);
        QCOMPARE(store.pendingCount(destId), 1);

        server.releaseOne(200, "application/xml", okXml);
        QTRY_COMPARE_WITH_TIMEOUT(store.pendingCount(destId), 0, 10000);
        QCOMPARE(server.paths.size(), before + 1);
    }

    // (c) Stale-route control: changing session key/endpoint while error 9 is
    // buffered discards the old outcome cleanly and delivers on the new route.
    {
        const int before = server.paths.size();
        QVERIFY(store.recordListen(makeTrack(QStringLiteral("LastFmStale")), 3000, {destId}) > 0);
        auto permitOld = std::make_shared<std::atomic_bool>(true);
        scrobbler.configureWithPermit(permitOld, true, true, QStringLiteral("key-1"), QStringLiteral("sec-1"),
                                      QStringLiteral("sk-1"), historyFile);
        QTRY_COMPARE_WITH_TIMEOUT(server.held.size(), 1, 10000);
        QCOMPARE(server.paths.size(), before + 1);

        *permitOld = false;
        server.releaseOne(200, "application/xml", invalidSessionXml);
        QTest::qWait(150);

        server.hold = false;
        scrobbler.setApiEndpoint(movedEndpoint);
        auto permitNew = std::make_shared<std::atomic_bool>(true);
        scrobbler.configureWithPermit(permitNew, true, true, QStringLiteral("key-1"), QStringLiteral("sec-1"),
                                      QStringLiteral("sk-2"), historyFile);
        QTRY_COMPARE_WITH_TIMEOUT(store.pendingCount(destId), 0, 10000);
        QCOMPARE(disabled.count(), 0);
        QCOMPARE(server.paths.last(), QStringLiteral("/2.0/moved"));
    }
}

QTEST_MAIN(ListenBrainzMultiDestinationTest)
#include "test_listenbrainz_multi_destination.moc"

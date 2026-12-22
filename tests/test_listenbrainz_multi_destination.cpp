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
#include <QScopeGuard>
#include <QSemaphore>
#include <QSignalSpy>
#include <QSqlDatabase>
#include <QSqlQuery>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTemporaryDir>
#include <QTest>
#include <QUuid>
#include <atomic>
#include <memory>
#include <thread>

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
    void pendingMarkOwedAcknowledgesOnceAcrossBothScrobblers();
    void retainedHttpAcknowledgementSurvivesTemporaryLocalWriteFailure();
    void credentialPendingAndRetryPreserveInFlightAcrossBothScrobblers();
    void clearPendingWhilePostInFlightDoesNotStallSubsequentListens();
    void bridgedRaiseIgnoreTriggerRetainsHttp200WithoutReposting();
    void confirmedOfflineDisconnectRetiresInFlightFailureAcrossBothScrobblers();
    void pendingMarkOwedReplayRaiseIgnorePreservesNativeObligationThroughSettlement();
    void mixedBatchRetainsExactDeliveredCountAcrossPartialLocalRetry();
    void singleDestinationDisableAndReenableDoesNotDuplicatePost();
    void lastFmTracksAcceptedAndIgnoredDispositionsDirectlyAndAcrossLocalRetry();
    void permitRevokedAfterSkipSettlementPreventsPostAcrossBothScrobblers();
    void restartingWhileOfflineSettlesPersistedHttp200WithoutDuplicatePostAcrossBothScrobblers();
    void oldFormatSparseMarkOwedDoesNotBlockUnrelatedBridgedWorker();
    void clearPendingWhileOfflineFencesHeldReplyAndRequeueAcrossBothScrobblers();
    void transientReceiptWriteFailureRetriesThroughLifecycleWithoutDuplicatePost();
    void linearizedPermitRevocationAtDispatchBoundaryCoversBacklogNowPlayingAndValidateToken();
    void bridgedEpochDriftDoesNotRepostFreshNativeListensAcrossBothScrobblers();
    void coherentBacklogReadNeverSendsFreshObligationUnderStaleEpoch();
    void listenBrainzSubmissionClientVersionUsesSchemaInteger();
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
    QStringList getPaths;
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
            } else if (firstLine.value(0) == "GET") {
                getPaths.append(QString::fromUtf8(firstLine.value(1)));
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
        auto permit1 = makeScrobblePermit();
        scrobbler.configureWithPermit(permit1, destId, QStringLiteral("LB"), apiRoot,
                                      true, true, QStringLiteral("tok-1"), historyFile);
        QTRY_COMPARE_WITH_TIMEOUT(server.held.size(), 1, 10000);
        QCOMPARE(server.paths.size(), 1);

        // Simulate disconnect starting: permit is invalidated before the HTTP 200 arrives.
        revokeScrobblePermit(permit1);
        server.releaseOne(200, "application/json", R"({"status":"ok"})");
        QTest::qWait(150);
        // Must not settle while disconnect outcome is unknown.
        QCOMPARE(store.pendingCount(destId), 1);

        // Disconnect denied -> restore same route with a fresh permit: must settle
        // the retained HTTP 200 once and send zero second POST.
        auto permit2 = makeScrobblePermit();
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
        auto permitOld = makeScrobblePermit();
        scrobbler.configureWithPermit(permitOld, destId, QStringLiteral("LB"), apiRoot,
                                      true, true, QStringLiteral("tok-1"), historyFile);
        QTRY_COMPARE_WITH_TIMEOUT(server.held.size(), 1, 10000);
        QCOMPARE(server.paths.size(), before + 1);

        revokeScrobblePermit(permitOld);
        server.releaseOne(401, "application/json", R"({"code":401,"error":"stale"})");
        QTest::qWait(150);

        server.hold = false;
        auto permitNew = makeScrobblePermit();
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
        auto permit1 = makeScrobblePermit();
        scrobbler.configureWithPermit(permit1, true, true, QStringLiteral("key-1"), QStringLiteral("sec-1"),
                                      QStringLiteral("sk-1"), historyFile);
        QTRY_COMPARE_WITH_TIMEOUT(server.held.size(), 1, 10000);
        QCOMPARE(server.paths.size(), 1);

        revokeScrobblePermit(permit1);
        server.releaseOne(200, "application/xml", okXml);
        QTest::qWait(150);
        QCOMPARE(store.pendingCount(destId), 1);

        auto permit2 = makeScrobblePermit();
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
        auto permitOld = makeScrobblePermit();
        scrobbler.configureWithPermit(permitOld, true, true, QStringLiteral("key-1"), QStringLiteral("sec-1"),
                                      QStringLiteral("sk-1"), historyFile);
        QTRY_COMPARE_WITH_TIMEOUT(server.held.size(), 1, 10000);
        QCOMPARE(server.paths.size(), before + 1);

        revokeScrobblePermit(permitOld);
        server.releaseOne(200, "application/xml", invalidSessionXml);
        QTest::qWait(150);

        server.hold = false;
        scrobbler.setApiEndpoint(movedEndpoint);
        auto permitNew = makeScrobblePermit();
        scrobbler.configureWithPermit(permitNew, true, true, QStringLiteral("key-1"), QStringLiteral("sec-1"),
                                      QStringLiteral("sk-2"), historyFile);
        QTRY_COMPARE_WITH_TIMEOUT(store.pendingCount(destId), 0, 10000);
        QCOMPARE(disabled.count(), 0);
        QCOMPARE(server.paths.last(), QStringLiteral("/2.0/moved"));
    }
}

void ListenBrainzMultiDestinationTest::pendingMarkOwedAcknowledgesOnceAcrossBothScrobblers()
{
    const QByteArray okXml = QByteArrayLiteral(
        R"(<lfm status="ok"><scrobbles accepted="2" ignored="0"><scrobble><ignoredMessage code="0"/></scrobble></scrobbles></lfm>)");
    const QByteArray okJson = QByteArrayLiteral(R"({"status":"ok"})");

    // (a) Already-open Last.fm worker delivers a bridged + projected native
    // listen from a rolled-back markOwed batch and persists both on one HTTP 200.
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const StoreFile historyFile = StoreFixtureFile::at(dir.filePath(QStringLiteral("history.sqlite")));
        const StoreFile ledgerFile = StoreFixtureFile::at(dir.filePath(QStringLiteral("delivery.sqlite")));
        const QString dst = ListenHistoryStore::LastFm;
        const Track bridgedTrack = makeTrack(QStringLiteral("BridgedLastFm"));
        const Track nativeTrack = makeTrack(QStringLiteral("NativeLastFm"));

        ListenHistoryStore writer(historyFile.path());
        QVERIFY(writer.isOpen());
        const qint64 bridged = writer.recordListen(bridgedTrack, 1700000188, {dst});
        const qint64 native = writer.recordListen(nativeTrack, 1700000199, {dst});
        QVERIFY(bridged > 0 && native > 0);
        {
            ScrobbleDeliveryStore dl({ledgerFile, ScrobbleDeliveryStore::legacyGeneration});
            QVERIFY(dl.isOpen());
            QVERIFY(dl.seedLegacy(bridged, 1700000188, bridgedTrack, dst, false));
        }
        writer.setBridgedDeliveriesPath(ledgerFile.path());
        QCOMPARE(writer.clearPending(dst), 2);

        HoldingHttpServer server;
        QVERIFY(server.listen(QHostAddress::LocalHost, 0));
        LastFmScrobbler worker;
        worker.setApiEndpoint(QUrl(QStringLiteral("http://127.0.0.1:%1/2.0/").arg(server.serverPort())));
        worker.configure(true, true, QStringLiteral("key"), QStringLiteral("secret"), QStringLiteral("session"),
                         historyFile, {ledgerFile, {}, true});
        QCOMPARE(server.paths.size(), 0);

        QVERIFY(writer.beginBatch());
        QCOMPARE(writer.markOwed(dst, {bridged, native}), 2);
        writer.rollbackBatch();

        worker.uploadBacklog();
        QTRY_COMPARE_WITH_TIMEOUT(server.held.size(), 1, 10000);
        QVERIFY(server.bodies.first().contains("BridgedLastFm"));
        QVERIFY(server.bodies.first().contains("NativeLastFm"));

        server.releaseOne(200, "application/xml", okXml);
        QTest::qWait(250);
        QCOMPARE(server.paths.size(), 1);

        ListenHistoryStore recovered(historyFile.path());
        QVERIFY(recovered.isOpen());
        QVERIFY(recovered.bindBridgedDeliveries(ledgerFile.path()));
        QCOMPARE(recovered.pendingCount(dst), 0);
        QCOMPARE(recovered.sentCount(dst), 2);
    }

    // (b) Already-open ListenBrainz worker delivers a bridged + projected native
    // listen from a rolled-back markOwed batch and persists both on one HTTP 200.
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const StoreFile historyFile = StoreFixtureFile::at(dir.filePath(QStringLiteral("history.sqlite")));
        const StoreFile ledgerFile = StoreFixtureFile::at(dir.filePath(QStringLiteral("delivery.sqlite")));
        const QString dst = ListenHistoryStore::ListenBrainz;
        const Track bridgedTrack = makeTrack(QStringLiteral("BridgedLB"));
        const Track nativeTrack = makeTrack(QStringLiteral("NativeLB"));

        ListenHistoryStore writer(historyFile.path());
        QVERIFY(writer.isOpen());
        const qint64 bridged = writer.recordListen(bridgedTrack, 1700000288, {dst});
        const qint64 native = writer.recordListen(nativeTrack, 1700000299, {dst});
        QVERIFY(bridged > 0 && native > 0);
        {
            ScrobbleDeliveryStore dl({ledgerFile, ScrobbleDeliveryStore::legacyGeneration});
            QVERIFY(dl.isOpen());
            QVERIFY(dl.seedLegacy(bridged, 1700000288, bridgedTrack, dst, false));
        }
        writer.setBridgedDeliveriesPath(ledgerFile.path());
        QCOMPARE(writer.clearPending(dst), 2);

        HoldingHttpServer server;
        QVERIFY(server.listen(QHostAddress::LocalHost, 0));
        const QString apiRoot = ListenBrainzUrl::normalizeBase(
            QStringLiteral("http://127.0.0.1:%1/lb").arg(server.serverPort())).apiRoot;
        ListenBrainzScrobbler worker;
        worker.configure(dst, QStringLiteral("LB"), apiRoot, true, true, QStringLiteral("tok"),
                         historyFile, {ledgerFile, {}, true});
        QCOMPARE(server.paths.size(), 0);

        QVERIFY(writer.beginBatch());
        QCOMPARE(writer.markOwed(dst, {bridged, native}), 2);
        writer.rollbackBatch();

        worker.uploadBacklog();
        QTRY_COMPARE_WITH_TIMEOUT(server.held.size(), 1, 10000);
        QVERIFY(server.bodies.first().contains("BridgedLB"));
        QVERIFY(server.bodies.first().contains("NativeLB"));

        server.releaseOne(200, "application/json", okJson);
        QTest::qWait(250);
        QCOMPARE(server.paths.size(), 1);

        ListenHistoryStore recovered(historyFile.path());
        QVERIFY(recovered.isOpen());
        QVERIFY(recovered.bindBridgedDeliveries(ledgerFile.path()));
        QCOMPARE(recovered.pendingCount(dst), 0);
        QCOMPARE(recovered.sentCount(dst), 2);
    }
}

void ListenBrainzMultiDestinationTest::retainedHttpAcknowledgementSurvivesTemporaryLocalWriteFailure()
{
    const QByteArray okXml = QByteArrayLiteral(
        R"(<lfm status="ok"><scrobbles accepted="1" ignored="0"><scrobble><ignoredMessage code="0"/></scrobble></scrobbles></lfm>)");
    const QByteArray okJson = QByteArrayLiteral(R"({"status":"ok"})");

    auto execSql = [](const QString &dbPath, const QString &sql) {
        const QString conn = QStringLiteral("ack-fail-sql-") + QUuid::createUuid().toString(QUuid::WithoutBraces);
        bool ok = false;
        {
            QSqlDatabase db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), conn);
            db.setDatabaseName(dbPath);
            if (db.open()) {
                QSqlQuery q(db);
                ok = q.exec(sql);
                db.close();
            }
        }
        QSqlDatabase::removeDatabase(conn);
        return ok;
    };

    // (a) Last.fm paused-resume settlement retains HTTP 200 across temporary
    // local SQLite refusal and commits locally on retry with zero second POST.
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const StoreFile historyFile = StoreFixtureFile::at(dir.filePath(QStringLiteral("history.sqlite")));
        const StoreFile ledgerFile = StoreFixtureFile::at(dir.filePath(QStringLiteral("delivery.sqlite")));
        const QString dst = ListenHistoryStore::LastFm;
        const Track track = makeTrack(QStringLiteral("LastFmAckRetry"));

        ListenHistoryStore writer(historyFile.path());
        QVERIFY(writer.isOpen());
        const qint64 id = writer.recordListen(track, 1700000188, {dst});
        QVERIFY(id > 0);
        {
            ScrobbleDeliveryStore dl({ledgerFile, ScrobbleDeliveryStore::legacyGeneration});
            QVERIFY(dl.isOpen());
            QVERIFY(dl.seedLegacy(id, 1700000188, track, dst, false));
        }

        HoldingHttpServer server;
        QVERIFY(server.listen(QHostAddress::LocalHost, 0));
        LastFmScrobbler worker;
        worker.setApiEndpoint(QUrl(QStringLiteral("http://127.0.0.1:%1/2.0/").arg(server.serverPort())));
        QSignalSpy failed(&worker, &LastFmScrobbler::submissionFailed);

        auto configure = [&](bool online) {
            worker.configure(true, online, QStringLiteral("key"), QStringLiteral("secret"),
                             online ? QStringLiteral("session") : QString(), historyFile, {ledgerFile, {}, true});
        };
        configure(true);
        QTRY_COMPARE_WITH_TIMEOUT(server.held.size(), 1, 10000);
        configure(false);
        server.releaseOne(200, "application/xml", okXml);
        QTest::qWait(150);

        QVERIFY(execSql(ledgerFile.path(), QStringLiteral(
            "CREATE TRIGGER deny_lfm_ack BEFORE UPDATE OF sent ON scrobble_delivery "
            "BEGIN SELECT RAISE(ABORT, 'temporary refusal'); END")));
        configure(true);
        QTRY_COMPARE_WITH_TIMEOUT(failed.size(), 1, 10000);
        QCOMPARE(failed.first().first().toString(), QStringLiteral("Could not save scrobble delivery"));
        QCOMPARE(server.paths.size(), 1);

        QVERIFY(execSql(ledgerFile.path(), QStringLiteral("DROP TRIGGER deny_lfm_ack")));
        worker.uploadBacklog();
        QTest::qWait(200);
        QCOMPARE(server.paths.size(), 1);

        ListenHistoryStore verify(historyFile.path());
        QVERIFY(verify.isOpen());
        QVERIFY(verify.bindBridgedDeliveries(ledgerFile.path()));
        QCOMPARE(verify.pendingCount(dst), 0);
        QCOMPARE(verify.sentCount(dst), 1);
    }

    // (b) ListenBrainz paused-resume AND direct-reply settlement retain HTTP 200
    // across temporary local SQLite refusals with zero duplicate POST.
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const StoreFile historyFile = StoreFixtureFile::at(dir.filePath(QStringLiteral("history.sqlite")));
        const StoreFile ledgerFile = StoreFixtureFile::at(dir.filePath(QStringLiteral("delivery.sqlite")));
        const QString dst = ListenHistoryStore::ListenBrainz;
        const Track first = makeTrack(QStringLiteral("LBPausedAckRetry"));
        const Track second = makeTrack(QStringLiteral("LBDirectAckRetry"));

        ListenHistoryStore writer(historyFile.path());
        QVERIFY(writer.isOpen());
        const qint64 id1 = writer.recordListen(first, 1700000188, {dst});
        QVERIFY(id1 > 0);
        {
            ScrobbleDeliveryStore dl({ledgerFile, ScrobbleDeliveryStore::legacyGeneration});
            QVERIFY(dl.isOpen());
            QVERIFY(dl.seedLegacy(id1, 1700000188, first, dst, false));
        }

        HoldingHttpServer server;
        QVERIFY(server.listen(QHostAddress::LocalHost, 0));
        const QString apiRoot = ListenBrainzUrl::normalizeBase(
            QStringLiteral("http://127.0.0.1:%1/lb").arg(server.serverPort())).apiRoot;
        ListenBrainzScrobbler worker;
        QSignalSpy failed(&worker, &ListenBrainzScrobbler::submissionFailed);

        auto configure = [&](bool online) {
            worker.configure(dst, QStringLiteral("LB"), apiRoot, true, online,
                             online ? QStringLiteral("tok") : QString(), historyFile, {ledgerFile, {}, true});
        };
        configure(true);
        QTRY_COMPARE_WITH_TIMEOUT(server.held.size(), 1, 10000);
        configure(false);
        server.releaseOne(200, "application/json", okJson);
        QTest::qWait(150);

        QVERIFY(execSql(ledgerFile.path(), QStringLiteral(
            "CREATE TRIGGER deny_lb_ack BEFORE UPDATE OF sent ON scrobble_delivery "
            "BEGIN SELECT RAISE(ABORT, 'temporary refusal'); END")));
        configure(true);
        QTRY_COMPARE_WITH_TIMEOUT(failed.size(), 1, 10000);
        QCOMPARE(failed.first().at(1).toString(), QStringLiteral("Could not save scrobble delivery"));
        QCOMPARE(server.paths.size(), 1);

        QVERIFY(execSql(ledgerFile.path(), QStringLiteral("DROP TRIGGER deny_lb_ack")));
        worker.uploadBacklog();
        QTest::qWait(200);
        QCOMPARE(server.paths.size(), 1);

        // Direct online reply hitting a temporary refusal on history.sqlite.
        QVERIFY(writer.recordListen(second, 1700000199, {dst}) > 0);
        worker.uploadBacklog();
        QTRY_COMPARE_WITH_TIMEOUT(server.held.size(), 1, 10000);
        QCOMPARE(server.paths.size(), 2);

        QVERIFY(execSql(historyFile.path(), QStringLiteral(
            "CREATE TRIGGER deny_hist_ack BEFORE UPDATE OF sent ON listen_deliveries "
            "BEGIN SELECT RAISE(ABORT, 'temporary history refusal'); END")));
        failed.clear();
        server.releaseOne(200, "application/json", okJson);
        QTRY_COMPARE_WITH_TIMEOUT(failed.size(), 1, 10000);
        QCOMPARE(failed.first().at(1).toString(), QStringLiteral("Could not save scrobble delivery"));
        QCOMPARE(server.paths.size(), 2);

        QVERIFY(execSql(historyFile.path(), QStringLiteral("DROP TRIGGER deny_hist_ack")));
        worker.uploadBacklog();
        QTest::qWait(200);
        QCOMPARE(server.paths.size(), 2);

        ListenHistoryStore verify(historyFile.path());
        QVERIFY(verify.isOpen());
        QVERIFY(verify.bindBridgedDeliveries(ledgerFile.path()));
        QCOMPARE(verify.pendingCount(dst), 0);
        QCOMPARE(verify.sentCount(dst), 2);
    }
}

void ListenBrainzMultiDestinationTest::credentialPendingAndRetryPreserveInFlightAcrossBothScrobblers()
{
    const QByteArray okXml = QByteArrayLiteral(
        R"(<lfm status="ok"><scrobbles accepted="1" ignored="0"><scrobble><ignoredMessage code="0"/></scrobble></scrobbles></lfm>)");
    const QByteArray okJson = QByteArrayLiteral(R"({"status":"ok"})");

    // (a) Last.fm preserves in-flight across offline + Busy (credentialPending)
    // and across explicit retry on the matching route with zero duplicate POST.
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const StoreFile historyFile = StoreFixtureFile::at(dir.filePath(QStringLiteral("history.sqlite")));
        const QString dst = ListenHistoryStore::LastFm;
        ListenHistoryStore store(historyFile.path());
        QVERIFY(store.isOpen());
        QVERIFY(store.recordListen(makeTrack(QStringLiteral("LfmBusy")), 1000, {dst}) > 0);

        HoldingHttpServer server;
        QVERIFY(server.listen(QHostAddress::LocalHost, 0));
        LastFmScrobbler worker;
        worker.setApiEndpoint(QUrl(QStringLiteral("http://127.0.0.1:%1/2.0/").arg(server.serverPort())));

        auto p1 = makeScrobblePermit();
        worker.configureWithPermit(p1, true, true, QStringLiteral("key"), QStringLiteral("sec"),
                                   QStringLiteral("sk"), historyFile);
        QTRY_COMPARE_WITH_TIMEOUT(server.held.size(), 1, 10000);
        QCOMPARE(server.paths.size(), 1);

        // Simulate disconnect invalidation + offline toggle + online while Busy.
        revokeScrobblePermit(p1);
        auto p2 = makeScrobblePermit();
        worker.configureWithPermit(p2, true, false, QStringLiteral("key"), QStringLiteral("sec"),
                                   QString(), historyFile, {}, /*preserveSameRouteInFlight=*/true);
        worker.configureWithPermit(p2, true, true, QStringLiteral("key"), QStringLiteral("sec"),
                                   QString(), historyFile, {}, /*preserveSameRouteInFlight=*/true,
                                   /*credentialPending=*/true);
        server.releaseOne(200, "application/xml", okXml);
        QTest::qWait(150);
        QCOMPARE(store.pendingCount(dst), 1);

        // Restore surviving route: settles retained HTTP 200 with zero second POST.
        revokeScrobblePermit(p2);
        auto p3 = makeScrobblePermit();
        worker.configureWithPermit(p3, true, true, QStringLiteral("key"), QStringLiteral("sec"),
                                   QStringLiteral("sk"), historyFile, {}, /*preserveSameRouteInFlight=*/true);
        QTRY_COMPARE_WITH_TIMEOUT(store.pendingCount(dst), 0, 10000);
        QTest::qWait(150);
        QCOMPARE(server.paths.size(), 1);

        // Explicit retry while a POST is still held must not duplicate.
        QVERIFY(store.recordListen(makeTrack(QStringLiteral("LfmRetry")), 2000, {dst}) > 0);
        worker.uploadBacklog();
        QTRY_COMPARE_WITH_TIMEOUT(server.held.size(), 1, 10000);
        QCOMPARE(server.paths.size(), 2);

        revokeScrobblePermit(p3);
        auto p4 = makeScrobblePermit();
        worker.configureWithPermit(p4, true, true, QStringLiteral("key"), QStringLiteral("sec"),
                                   QStringLiteral("sk"), historyFile, {}, /*preserveSameRouteInFlight=*/true);
        QTest::qWait(200);
        QCOMPARE(server.paths.size(), 2);

        server.releaseOne(200, "application/xml", okXml);
        QTRY_COMPARE_WITH_TIMEOUT(store.pendingCount(dst), 0, 10000);
        QCOMPARE(server.paths.size(), 2);
    }

    // (b) ListenBrainz preserves in-flight across offline + Busy (credentialPending)
    // and explicit retry on the matching route with zero duplicate POST.
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const StoreFile historyFile = StoreFixtureFile::at(dir.filePath(QStringLiteral("history.sqlite")));
        const QString dst = ListenHistoryStore::ListenBrainz;
        ListenHistoryStore store(historyFile.path());
        QVERIFY(store.isOpen());
        QVERIFY(store.recordListen(makeTrack(QStringLiteral("LbBusy")), 1000, {dst}) > 0);

        HoldingHttpServer server;
        QVERIFY(server.listen(QHostAddress::LocalHost, 0));
        const QString apiRoot = ListenBrainzUrl::normalizeBase(
            QStringLiteral("http://127.0.0.1:%1/lb").arg(server.serverPort())).apiRoot;
        ListenBrainzScrobbler worker;

        auto p1 = makeScrobblePermit();
        worker.configureWithPermit(p1, dst, QStringLiteral("LB"), apiRoot, true, true,
                                   QStringLiteral("tok"), historyFile);
        QTRY_COMPARE_WITH_TIMEOUT(server.held.size(), 1, 10000);
        QCOMPARE(server.paths.size(), 1);

        revokeScrobblePermit(p1);
        auto p2 = makeScrobblePermit();
        worker.configureWithPermit(p2, dst, QStringLiteral("LB"), apiRoot, true, false,
                                   QString(), historyFile, {}, /*preserveSameRouteInFlight=*/true);
        worker.configureWithPermit(p2, dst, QStringLiteral("LB"), apiRoot, true, true,
                                   QString(), historyFile, {}, /*preserveSameRouteInFlight=*/true,
                                   /*credentialPending=*/true);
        server.releaseOne(200, "application/json", okJson);
        QTest::qWait(150);
        QCOMPARE(store.pendingCount(dst), 1);

        revokeScrobblePermit(p2);
        auto p3 = makeScrobblePermit();
        worker.configureWithPermit(p3, dst, QStringLiteral("LB"), apiRoot, true, true,
                                   QStringLiteral("tok"), historyFile, {}, /*preserveSameRouteInFlight=*/true);
        QTRY_COMPARE_WITH_TIMEOUT(store.pendingCount(dst), 0, 10000);
        QTest::qWait(150);
        QCOMPARE(server.paths.size(), 1);
    }
}

void ListenBrainzMultiDestinationTest::clearPendingWhilePostInFlightDoesNotStallSubsequentListens()
{
    const QByteArray okXml = QByteArrayLiteral(
        R"(<lfm status="ok"><scrobbles accepted="1" ignored="0"><scrobble><ignoredMessage code="0"/></scrobble></scrobbles></lfm>)");
    const QByteArray okJson = QByteArrayLiteral(R"({"status":"ok"})");

    // (a) Native clearPending while POST is in flight on both Last.fm and
    // ListenBrainz clears the canceled acknowledgement and drains subsequent listens.
    for (const bool lastfm : {false, true}) {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const StoreFile historyFile = StoreFixtureFile::at(dir.filePath(QStringLiteral("history.sqlite")));
        ListenHistoryStore store(historyFile.path());
        QVERIFY(store.isOpen());
        const QString dst = lastfm ? ListenHistoryStore::LastFm : ListenHistoryStore::ListenBrainz;

        HoldingHttpServer server;
        QVERIFY(server.listen(QHostAddress::LocalHost, 0));
        const QString baseUrl = QStringLiteral("http://127.0.0.1:%1").arg(server.serverPort());

        LastFmScrobbler fm;
        ListenBrainzScrobbler lb;
        QSignalSpy fmFail(&fm, &LastFmScrobbler::submissionFailed);
        QSignalSpy lbFail(&lb, &ListenBrainzScrobbler::submissionFailed);

        QVERIFY(store.recordListen(makeTrack(QStringLiteral("ClearedInFlight")), 1001, {dst}) > 0);
        if (lastfm) {
            fm.setApiEndpoint(QUrl(baseUrl + QStringLiteral("/2.0/")));
            fm.configure(true, true, QStringLiteral("key"), QStringLiteral("secret"), QStringLiteral("session"),
                         historyFile);
        } else {
            lb.configure(dst, QStringLiteral("LB"), ListenBrainzUrl::normalizeBase(baseUrl).apiRoot,
                         true, true, QStringLiteral("tok"), historyFile);
        }

        QTRY_COMPARE_WITH_TIMEOUT(server.held.size(), 1, 10000);
        QCOMPARE(server.paths.size(), 1);
        QCOMPARE(store.clearPending(dst), 1);
        QVERIFY(store.recordListen(makeTrack(QStringLiteral("SubsequentAfterClear")), 1002, {dst}) > 0);

        if (lastfm) server.releaseOne(200, "application/xml", okXml);
        else server.releaseOne(200, "application/json", okJson);

        QTRY_COMPARE_WITH_TIMEOUT(server.paths.size(), 2, 10000);
        QTRY_COMPARE_WITH_TIMEOUT(server.held.size(), 1, 10000);
        QVERIFY(server.bodies.last().contains("SubsequentAfterClear"));
        QCOMPARE(lastfm ? fmFail.count() : lbFail.count(), 0);

        if (lastfm) server.releaseOne(200, "application/xml", okXml);
        else server.releaseOne(200, "application/json", okJson);

        QTRY_COMPARE_WITH_TIMEOUT(store.pendingCount(dst), 0, 10000);
        QCOMPARE(store.sentCount(dst), 1);
        QCOMPARE(lastfm ? fmFail.count() : lbFail.count(), 0);
    }

    // (b) Bridged clearPending (ready=0) while POST is in flight also settles
    // cleanly and drains subsequent listens.
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const StoreFile historyFile = StoreFixtureFile::at(dir.filePath(QStringLiteral("history.sqlite")));
        const StoreFile ledgerFile = StoreFixtureFile::at(dir.filePath(QStringLiteral("delivery.sqlite")));
        const QString dst = ListenHistoryStore::ListenBrainz;
        const Track bridgedTrack = makeTrack(QStringLiteral("ClearedBridged"));

        ListenHistoryStore store(historyFile.path());
        QVERIFY(store.isOpen());
        const qint64 bridgedId = store.recordListen(bridgedTrack, 2001, {dst});
        QVERIFY(bridgedId > 0);
        {
            ScrobbleDeliveryStore ledger({ledgerFile, ScrobbleDeliveryStore::legacyGeneration});
            QVERIFY(ledger.isOpen());
            QVERIFY(ledger.seedLegacy(bridgedId, 2001, bridgedTrack, dst, false));
        }
        QVERIFY(store.bindBridgedDeliveries(ledgerFile.path()));

        HoldingHttpServer server;
        QVERIFY(server.listen(QHostAddress::LocalHost, 0));
        const QString apiRoot = ListenBrainzUrl::normalizeBase(
            QStringLiteral("http://127.0.0.1:%1").arg(server.serverPort())).apiRoot;
        ListenBrainzScrobbler lb;
        QSignalSpy lbFail(&lb, &ListenBrainzScrobbler::submissionFailed);
        lb.configure(dst, QStringLiteral("LB"), apiRoot, true, true, QStringLiteral("tok"),
                     historyFile, {ledgerFile, {}, true});

        QTRY_COMPARE_WITH_TIMEOUT(server.held.size(), 1, 10000);
        QCOMPARE(store.clearPending(dst), 1);
        QVERIFY(store.recordListen(makeTrack(QStringLiteral("SubsequentBridged")), 2002, {dst}) > 0);

        server.releaseOne(200, "application/json", okJson);
        QTRY_COMPARE_WITH_TIMEOUT(server.paths.size(), 2, 10000);
        QTRY_COMPARE_WITH_TIMEOUT(server.held.size(), 1, 10000);
        QVERIFY(server.bodies.last().contains("SubsequentBridged"));

        server.releaseOne(200, "application/json", okJson);
        QTRY_COMPARE_WITH_TIMEOUT(store.pendingCount(dst), 0, 10000);
        QCOMPARE(lbFail.count(), 0);
    }
}

void ListenBrainzMultiDestinationTest::bridgedRaiseIgnoreTriggerRetainsHttp200WithoutReposting()
{
    const QByteArray okXml = QByteArrayLiteral(
        R"(<lfm status="ok"><scrobbles accepted="1" ignored="0"><scrobble><ignoredMessage code="0"/></scrobble></scrobbles></lfm>)");
    const QByteArray okJson = QByteArrayLiteral(R"({"status":"ok"})");

    auto execSql = [](const QString &dbPath, const QString &sql) {
        const QString conn = QStringLiteral("raise-ignore-sql-") + QUuid::createUuid().toString(QUuid::WithoutBraces);
        bool ok = false;
        {
            QSqlDatabase db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), conn);
            db.setDatabaseName(dbPath);
            if (db.open()) {
                QSqlQuery q(db);
                ok = q.exec(sql);
                db.close();
            }
        }
        QSqlDatabase::removeDatabase(conn);
        return ok;
    };

    for (const bool lastfm : {false, true}) {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const StoreFile historyFile = StoreFixtureFile::at(dir.filePath(QStringLiteral("history.sqlite")));
        const StoreFile ledgerFile = StoreFixtureFile::at(dir.filePath(QStringLiteral("delivery.sqlite")));
        const QString dst = lastfm ? ListenHistoryStore::LastFm : ListenHistoryStore::ListenBrainz;
        const Track track = makeTrack(lastfm ? QStringLiteral("BridgedIgnoreFm") : QStringLiteral("BridgedIgnoreLb"));

        ListenHistoryStore store(historyFile.path());
        QVERIFY(store.isOpen());
        const qint64 id = store.recordListen(track, 1700000300, {dst});
        QVERIFY(id > 0);
        {
            ScrobbleDeliveryStore ledger({ledgerFile, ScrobbleDeliveryStore::legacyGeneration});
            QVERIFY(ledger.isOpen());
            QVERIFY(ledger.seedLegacy(id, 1700000300, track, dst, false));
        }

        QVERIFY(execSql(ledgerFile.path(), QStringLiteral(
            "CREATE TRIGGER skip_sent BEFORE UPDATE OF sent ON scrobble_delivery "
            "BEGIN SELECT RAISE(IGNORE); END")));

        HoldingHttpServer server;
        QVERIFY(server.listen(QHostAddress::LocalHost, 0));
        const QString baseUrl = QStringLiteral("http://127.0.0.1:%1").arg(server.serverPort());

        LastFmScrobbler fm;
        ListenBrainzScrobbler lb;
        QSignalSpy fmFail(&fm, &LastFmScrobbler::submissionFailed);
        QSignalSpy fmAck(&fm, &LastFmScrobbler::backlogProcessed);
        QSignalSpy lbFail(&lb, &ListenBrainzScrobbler::submissionFailed);
        QSignalSpy lbAck(&lb, &ListenBrainzScrobbler::backlogProcessed);

        if (lastfm) {
            fm.setApiEndpoint(QUrl(baseUrl + QStringLiteral("/2.0/")));
            fm.configure(true, true, QStringLiteral("key"), QStringLiteral("secret"), QStringLiteral("session"),
                         historyFile, {ledgerFile, {}, true});
        } else {
            lb.configure(dst, QStringLiteral("LB"), ListenBrainzUrl::normalizeBase(baseUrl).apiRoot,
                         true, true, QStringLiteral("tok"), historyFile, {ledgerFile, {}, true});
        }

        QTRY_COMPARE_WITH_TIMEOUT(server.held.size(), 1, 10000);
        QCOMPARE(server.paths.size(), 1);

        if (lastfm) server.releaseOne(200, "application/xml", okXml);
        else server.releaseOne(200, "application/json", okJson);

        QTRY_COMPARE_WITH_TIMEOUT(lastfm ? fmFail.count() : lbFail.count(), 1, 10000);
        QTest::qWait(200);
        QCOMPARE(lastfm ? fmAck.count() : lbAck.count(), 0);
        QCOMPARE(server.paths.size(), 1);

        QVERIFY(execSql(ledgerFile.path(), QStringLiteral("DROP TRIGGER skip_sent")));
        if (lastfm) fm.uploadBacklog();
        else lb.uploadBacklog();

        QTRY_COMPARE_WITH_TIMEOUT(lastfm ? fmAck.count() : lbAck.count(), 1, 10000);
        QTest::qWait(150);
        QCOMPARE(server.paths.size(), 1);

        ListenHistoryStore verify(historyFile.path());
        QVERIFY(verify.isOpen());
        QVERIFY(verify.bindBridgedDeliveries(ledgerFile.path()));
        QCOMPARE(verify.pendingCount(dst), 0);
        QCOMPARE(verify.sentCount(dst), 1);
    }
}

void ListenBrainzMultiDestinationTest::confirmedOfflineDisconnectRetiresInFlightFailureAcrossBothScrobblers()
{
    const QByteArray okXml = QByteArrayLiteral(
        R"(<lfm status="ok"><scrobbles accepted="1" ignored="0"><scrobble><ignoredMessage code="0"/></scrobble></scrobbles></lfm>)");
    const QByteArray invalidSessionXml = QByteArrayLiteral(
        R"(<lfm status="failed"><error code="9">Invalid session key</error></lfm>)");
    const QByteArray okJson = QByteArrayLiteral(R"({"status":"ok"})");
    const QByteArray rejectedJson = QByteArrayLiteral(R"({"code":401,"error":"old credential"})");

    for (const bool failureBeforeDisconnect : {false, true}) {
        // (a) ListenBrainz confirmed offline disconnect retires old submission
        // and held 401 even when reconnected with the exact same token.
        {
            QTemporaryDir dir;
            QVERIFY(dir.isValid());
            const StoreFile historyFile = StoreFixtureFile::at(dir.filePath(QStringLiteral("history.sqlite")));
            const QString dst = ListenHistoryStore::ListenBrainz;
            ListenHistoryStore store(historyFile.path());
            QVERIFY(store.isOpen());
            QVERIFY(store.recordListen(makeTrack(QStringLiteral("LbOfflineDisconnect")), 1001, {dst}) > 0);

            HoldingHttpServer server;
            QVERIFY(server.listen(QHostAddress::LocalHost, 0));
            const QString apiRoot = ListenBrainzUrl::normalizeBase(
                QStringLiteral("http://127.0.0.1:%1/lb").arg(server.serverPort())).apiRoot;

            ListenBrainzScrobbler worker;
            QSignalSpy disabled(&worker, &ListenBrainzScrobbler::disabledAfterFailures);

            auto p1 = makeScrobblePermit();
            worker.configureWithPermit(p1, dst, QStringLiteral("LB"), apiRoot,
                                       true, true, QStringLiteral("same-token"), historyFile);
            QTRY_COMPARE_WITH_TIMEOUT(server.held.size(), 1, 10000);
            QCOMPARE(server.paths.size(), 1);

            // Go offline while request is held (temporary pause).
            worker.configureWithPermit(p1, dst, QStringLiteral("LB"), apiRoot,
                                       true, false, QString(), historyFile, {},
                                       /*preserveSameRouteInFlight=*/true);

            if (failureBeforeDisconnect) {
                server.releaseOne(401, "application/json", rejectedJson);
                QTest::qWait(100);
            }

            // Confirmed disconnect while offline passes preserveSameRouteInFlight=false.
            revokeScrobblePermit(p1);
            auto p2 = makeScrobblePermit();
            worker.configureWithPermit(p2, dst, QStringLiteral("LB"), apiRoot,
                                       true, false, QString(), historyFile, {},
                                       /*preserveSameRouteInFlight=*/false);

            if (!failureBeforeDisconnect) {
                server.releaseOne(401, "application/json", rejectedJson);
                QTest::qWait(100);
            }

            // Reconnect with the same token and go back online.
            revokeScrobblePermit(p2);
            auto p3 = makeScrobblePermit();
            worker.configureWithPermit(p3, dst, QStringLiteral("LB"), apiRoot,
                                       true, true, QStringLiteral("same-token"), historyFile, {},
                                       /*preserveSameRouteInFlight=*/true);

            QTRY_COMPARE_WITH_TIMEOUT(server.paths.size(), 2, 10000);
            QTRY_COMPARE_WITH_TIMEOUT(server.held.size(), 1, 10000);
            QCOMPARE(disabled.count(), 0);

            server.releaseOne(200, "application/json", okJson);
            QTRY_COMPARE_WITH_TIMEOUT(store.pendingCount(dst), 0, 10000);
            QCOMPARE(store.sentCount(dst), 1);
            QCOMPARE(disabled.count(), 0);
        }

        // (b) Last.fm confirmed offline disconnect retires old submission and
        // held session rejection even when reconnected with the same session key.
        {
            QTemporaryDir dir;
            QVERIFY(dir.isValid());
            const StoreFile historyFile = StoreFixtureFile::at(dir.filePath(QStringLiteral("history.sqlite")));
            const QString dst = ListenHistoryStore::LastFm;
            ListenHistoryStore store(historyFile.path());
            QVERIFY(store.isOpen());
            QVERIFY(store.recordListen(makeTrack(QStringLiteral("FmOfflineDisconnect")), 1001, {dst}) > 0);

            HoldingHttpServer server;
            QVERIFY(server.listen(QHostAddress::LocalHost, 0));

            LastFmScrobbler worker;
            worker.setApiEndpoint(QUrl(QStringLiteral("http://127.0.0.1:%1/2.0/").arg(server.serverPort())));
            QSignalSpy disabled(&worker, &LastFmScrobbler::disabledAfterFailures);

            auto p1 = makeScrobblePermit();
            worker.configureWithPermit(p1, true, true, QStringLiteral("key"), QStringLiteral("sec"),
                                       QStringLiteral("same-sk"), historyFile);
            QTRY_COMPARE_WITH_TIMEOUT(server.held.size(), 1, 10000);
            QCOMPARE(server.paths.size(), 1);

            worker.configureWithPermit(p1, true, false, QStringLiteral("key"), QStringLiteral("sec"),
                                       QString(), historyFile, {}, /*preserveSameRouteInFlight=*/true);

            if (failureBeforeDisconnect) {
                server.releaseOne(200, "application/xml", invalidSessionXml);
                QTest::qWait(100);
            }

            revokeScrobblePermit(p1);
            auto p2 = makeScrobblePermit();
            worker.configureWithPermit(p2, true, false, QStringLiteral("key"), QStringLiteral("sec"),
                                       QString(), historyFile, {}, /*preserveSameRouteInFlight=*/false);

            if (!failureBeforeDisconnect) {
                server.releaseOne(200, "application/xml", invalidSessionXml);
                QTest::qWait(100);
            }

            revokeScrobblePermit(p2);
            auto p3 = makeScrobblePermit();
            worker.configureWithPermit(p3, true, true, QStringLiteral("key"), QStringLiteral("sec"),
                                       QStringLiteral("same-sk"), historyFile, {},
                                       /*preserveSameRouteInFlight=*/true);

            QTRY_COMPARE_WITH_TIMEOUT(server.paths.size(), 2, 10000);
            QTRY_COMPARE_WITH_TIMEOUT(server.held.size(), 1, 10000);
            QCOMPARE(disabled.count(), 0);

            server.releaseOne(200, "application/xml", okXml);
            QTRY_COMPARE_WITH_TIMEOUT(store.pendingCount(dst), 0, 10000);
            QCOMPARE(store.sentCount(dst), 1);
            QCOMPARE(disabled.count(), 0);
        }
    }
}

void ListenBrainzMultiDestinationTest::pendingMarkOwedReplayRaiseIgnorePreservesNativeObligationThroughSettlement()
{
    const QByteArray okXml = QByteArrayLiteral(
        R"(<lfm status="ok"><scrobbles accepted="2" ignored="0"><scrobble><ignoredMessage code="0"/></scrobble></scrobbles></lfm>)");
    const QByteArray okJson = QByteArrayLiteral(R"({"status":"ok"})");

    auto execSql = [](const QString &dbPath, const QString &sql) {
        const QString conn = QStringLiteral("mark-owed-ri-sql-") + QUuid::createUuid().toString(QUuid::WithoutBraces);
        bool ok = false;
        {
            QSqlDatabase db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), conn);
            db.setDatabaseName(dbPath);
            if (db.open()) {
                QSqlQuery q(db);
                ok = q.exec(sql);
                db.close();
            }
        }
        QSqlDatabase::removeDatabase(conn);
        return ok;
    };
    auto pendingOps = [](const QString &dbPath) {
        const QString conn = QStringLiteral("mark-owed-ri-ops-") + QUuid::createUuid().toString(QUuid::WithoutBraces);
        int count = -1;
        {
            QSqlDatabase db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), conn);
            db.setDatabaseName(dbPath);
            if (db.open()) {
                QSqlQuery q(db);
                if (q.exec(QStringLiteral("SELECT COUNT(*) FROM scrobble_bridge_pending_op")) && q.next()) {
                    count = q.value(0).toInt();
                }
                db.close();
            }
        }
        QSqlDatabase::removeDatabase(conn);
        return count;
    };

    for (const bool lastfm : {true, false}) {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const StoreFile historyFile = StoreFixtureFile::at(dir.filePath(QStringLiteral("history.sqlite")));
        const StoreFile ledgerFile = StoreFixtureFile::at(dir.filePath(QStringLiteral("delivery.sqlite")));
        const QString dst = lastfm ? ListenHistoryStore::LastFm : ListenHistoryStore::ListenBrainz;
        const Track bridgedTrack = makeTrack(QStringLiteral("MarkOwedBridged"));
        const Track nativeTrack = makeTrack(QStringLiteral("MarkOwedNative"));

        ListenHistoryStore writer(historyFile.path());
        QVERIFY(writer.isOpen());
        const qint64 bridged = writer.recordListen(bridgedTrack, 1700000701, {dst});
        const qint64 native = writer.recordListen(nativeTrack, 1700000702, {dst});
        QVERIFY(bridged > 0 && native > 0);
        {
            ScrobbleDeliveryStore ledger({ledgerFile, ScrobbleDeliveryStore::legacyGeneration});
            QVERIFY(ledger.isOpen());
            QVERIFY(ledger.seedLegacy(bridged, 1700000701, bridgedTrack, dst, false));
        }
        writer.setBridgedDeliveriesPath(ledgerFile.path());
        QCOMPARE(writer.clearPending(dst), 2);

        HoldingHttpServer server;
        QVERIFY(server.listen(QHostAddress::LocalHost, 0));
        const QString baseUrl = QStringLiteral("http://127.0.0.1:%1").arg(server.serverPort());

        LastFmScrobbler fm;
        ListenBrainzScrobbler lb;
        QSignalSpy fmFail(&fm, &LastFmScrobbler::submissionFailed);
        QSignalSpy fmAck(&fm, &LastFmScrobbler::backlogProcessed);
        QSignalSpy lbFail(&lb, &ListenBrainzScrobbler::submissionFailed);
        QSignalSpy lbAck(&lb, &ListenBrainzScrobbler::backlogProcessed);

        // Open the worker before the pending mark_owed intent is created.
        if (lastfm) {
            fm.setApiEndpoint(QUrl(baseUrl + QStringLiteral("/2.0/")));
            fm.configure(true, true, QStringLiteral("key"), QStringLiteral("secret"), QStringLiteral("session"),
                         historyFile, {ledgerFile, {}, true});
        } else {
            lb.configure(dst, QStringLiteral("LB"), ListenBrainzUrl::normalizeBase(baseUrl).apiRoot,
                         true, true, QStringLiteral("tok"), historyFile, {ledgerFile, {}, true});
        }
        QTest::qWait(100);
        QCOMPARE(server.paths.size(), 0);

        // Leave a durable mark_owed intent with native unmaterialized in main.
        QVERIFY(writer.beginBatch());
        QCOMPARE(writer.markOwed(dst, {bridged, native}), 2);
        writer.rollbackBatch();
        QCOMPARE(pendingOps(ledgerFile.path()), 1);

        if (lastfm) fm.uploadBacklog();
        else lb.uploadBacklog();

        QTRY_COMPARE_WITH_TIMEOUT(server.held.size(), 1, 10000);
        QCOMPARE(server.paths.size(), 1);
        QVERIFY(server.bodies.first().contains("MarkOwedBridged"));
        QVERIFY(server.bodies.first().contains("MarkOwedNative"));

        // Suppress only the native INSERT during replay, then release HTTP 200.
        QVERIFY(execSql(historyFile.path(), QStringLiteral(
            "CREATE TRIGGER block_native_replay BEFORE INSERT ON listen_deliveries "
            "WHEN NEW.listen_id = %1 BEGIN SELECT RAISE(IGNORE); END").arg(native)));

        if (lastfm) server.releaseOne(200, "application/xml", okXml);
        else server.releaseOne(200, "application/json", okJson);

        QTRY_COMPARE_WITH_TIMEOUT(lastfm ? fmFail.count() : lbFail.count(), 1, 10000);
        QTest::qWait(150);
        QCOMPARE(lastfm ? fmAck.count() : lbAck.count(), 0);
        QCOMPARE(pendingOps(ledgerFile.path()), 1);
        QCOMPARE(server.paths.size(), 1);

        // Lift the trigger and retry settlement locally without re-posting.
        QVERIFY(execSql(historyFile.path(), QStringLiteral("DROP TRIGGER block_native_replay")));
        if (lastfm) fm.uploadBacklog();
        else lb.uploadBacklog();

        QTRY_COMPARE_WITH_TIMEOUT(lastfm ? fmAck.count() : lbAck.count(), 1, 10000);
        QTest::qWait(150);
        QCOMPARE(server.paths.size(), 1);
        QCOMPARE(pendingOps(ledgerFile.path()), 0);
        const int reportedSent = lastfm ? fmAck.first().at(0).toInt() : lbAck.first().at(1).toInt();
        QCOMPARE(reportedSent, 2);

        ListenHistoryStore verify(historyFile.path());
        QVERIFY(verify.isOpen());
        QVERIFY(verify.bindBridgedDeliveries(ledgerFile.path()));
        QCOMPARE(verify.pendingCount(dst), 0);
        QCOMPARE(verify.sentCount(dst), 2);
    }
}

void ListenBrainzMultiDestinationTest::mixedBatchRetainsExactDeliveredCountAcrossPartialLocalRetry()
{
    const QByteArray okXml = QByteArrayLiteral(
        R"(<lfm status="ok"><scrobbles accepted="2" ignored="0"><scrobble><ignoredMessage code="0"/></scrobble></scrobbles></lfm>)");
    const QByteArray okJson = QByteArrayLiteral(R"({"status":"ok"})");

    auto execSql = [](const QString &dbPath, const QString &sql) {
        const QString conn = QStringLiteral("mixed-count-sql-") + QUuid::createUuid().toString(QUuid::WithoutBraces);
        bool ok = false;
        {
            QSqlDatabase db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), conn);
            db.setDatabaseName(dbPath);
            if (db.open()) {
                QSqlQuery q(db);
                ok = q.exec(sql);
                db.close();
            }
        }
        QSqlDatabase::removeDatabase(conn);
        return ok;
    };

    for (const bool lastfm : {false, true}) {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const StoreFile historyFile = StoreFixtureFile::at(dir.filePath(QStringLiteral("history.sqlite")));
        const StoreFile ledgerFile = StoreFixtureFile::at(dir.filePath(QStringLiteral("delivery.sqlite")));
        const QString dst = lastfm ? ListenHistoryStore::LastFm : ListenHistoryStore::ListenBrainz;
        const Track bridgedTrack = makeTrack(QStringLiteral("MixedBridged"));
        const Track nativeTrack = makeTrack(QStringLiteral("MixedNative"));

        ListenHistoryStore store(historyFile.path());
        QVERIFY(store.isOpen());
        const qint64 bridged = store.recordListen(bridgedTrack, 1700000801, {dst});
        const qint64 native = store.recordListen(nativeTrack, 1700000802, {dst});
        QVERIFY(bridged > 0 && native > 0);
        {
            ScrobbleDeliveryStore ledger({ledgerFile, ScrobbleDeliveryStore::legacyGeneration});
            QVERIFY(ledger.isOpen());
            QVERIFY(ledger.seedLegacy(bridged, 1700000801, bridgedTrack, dst, false));
        }

        // Suppress only the native sent UPDATE while letting the bridged
        // delivery acknowledgement commit cleanly.
        QVERIFY(execSql(historyFile.path(), QStringLiteral(
            "CREATE TRIGGER skip_native_sent BEFORE UPDATE OF sent ON listen_deliveries "
            "BEGIN SELECT RAISE(IGNORE); END")));

        HoldingHttpServer server;
        QVERIFY(server.listen(QHostAddress::LocalHost, 0));
        const QString baseUrl = QStringLiteral("http://127.0.0.1:%1").arg(server.serverPort());

        LastFmScrobbler fm;
        ListenBrainzScrobbler lb;
        QSignalSpy fmFail(&fm, &LastFmScrobbler::submissionFailed);
        QSignalSpy fmAck(&fm, &LastFmScrobbler::backlogProcessed);
        QSignalSpy lbFail(&lb, &ListenBrainzScrobbler::submissionFailed);
        QSignalSpy lbAck(&lb, &ListenBrainzScrobbler::backlogProcessed);

        if (lastfm) {
            fm.setApiEndpoint(QUrl(baseUrl + QStringLiteral("/2.0/")));
            fm.configure(true, true, QStringLiteral("key"), QStringLiteral("secret"), QStringLiteral("session"),
                         historyFile, {ledgerFile, {}, true});
        } else {
            lb.configure(dst, QStringLiteral("LB"), ListenBrainzUrl::normalizeBase(baseUrl).apiRoot,
                         true, true, QStringLiteral("tok"), historyFile, {ledgerFile, {}, true});
        }

        QTRY_COMPARE_WITH_TIMEOUT(server.held.size(), 1, 10000);
        QCOMPARE(server.paths.size(), 1);
        QVERIFY(server.bodies.first().contains("MixedBridged"));
        QVERIFY(server.bodies.first().contains("MixedNative"));

        if (lastfm) server.releaseOne(200, "application/xml", okXml);
        else server.releaseOne(200, "application/json", okJson);

        QTRY_COMPARE_WITH_TIMEOUT(lastfm ? fmFail.count() : lbFail.count(), 1, 10000);
        QTest::qWait(150);
        QCOMPARE(lastfm ? fmAck.count() : lbAck.count(), 0);
        QCOMPARE(server.paths.size(), 1);

        // Lift the native write refusal and retry local settlement.
        QVERIFY(execSql(historyFile.path(), QStringLiteral("DROP TRIGGER skip_native_sent")));
        if (lastfm) fm.uploadBacklog();
        else lb.uploadBacklog();

        QTRY_COMPARE_WITH_TIMEOUT(lastfm ? fmAck.count() : lbAck.count(), 1, 10000);
        QTest::qWait(150);
        QCOMPARE(server.paths.size(), 1);
        QCOMPARE(lastfm ? fmAck.count() : lbAck.count(), 1);
        const int reportedSent = lastfm ? fmAck.first().at(0).toInt() : lbAck.first().at(1).toInt();
        const int reportedSkipped = lastfm ? fmAck.first().at(1).toInt() : lbAck.first().at(2).toInt();
        const int reportedRemaining = lastfm ? fmAck.first().at(2).toInt() : lbAck.first().at(3).toInt();
        QCOMPARE(reportedSent, 2);
        QCOMPARE(reportedSkipped, 0);
        QCOMPARE(reportedRemaining, 0);

        ListenHistoryStore verify(historyFile.path());
        QVERIFY(verify.isOpen());
        QVERIFY(verify.bindBridgedDeliveries(ledgerFile.path()));
        QCOMPARE(verify.pendingCount(dst), 0);
        QCOMPARE(verify.sentCount(dst), 2);
    }
}

void ListenBrainzMultiDestinationTest::singleDestinationDisableAndReenableDoesNotDuplicatePost()
{
    const QByteArray okXml = QByteArrayLiteral(
        R"(<lfm status="ok"><scrobbles accepted="1" ignored="0"><scrobble><ignoredMessage code="0"/></scrobble></scrobbles></lfm>)");
    const QByteArray okJson = QByteArrayLiteral(R"({"status":"ok"})");

    for (const bool lastfm : {false, true}) {
        for (const bool respondWhileDisabled : {false, true}) {
            for (const bool emptyTokenOnDisable : {false, true}) {
                QTemporaryDir dir;
                QVERIFY(dir.isValid());
                const StoreFile historyFile = StoreFixtureFile::at(dir.filePath(QStringLiteral("history.sqlite")));
                const QString dst = lastfm ? ListenHistoryStore::LastFm : ListenHistoryStore::ListenBrainz;

                ListenHistoryStore store(historyFile.path());
                QVERIFY(store.isOpen());
                QVERIFY(store.recordListen(makeTrack(QStringLiteral("ToggleSingle")), 1700000901, {dst}) > 0);

                HoldingHttpServer server;
                QVERIFY(server.listen(QHostAddress::LocalHost, 0));
                const QString baseUrl = QStringLiteral("http://127.0.0.1:%1").arg(server.serverPort());
                const QString apiRoot = ListenBrainzUrl::normalizeBase(baseUrl).apiRoot;

                LastFmScrobbler fm;
                ListenBrainzScrobbler lb;
                QSignalSpy fmAck(&fm, &LastFmScrobbler::backlogProcessed);
                QSignalSpy lbAck(&lb, &ListenBrainzScrobbler::backlogProcessed);

                if (lastfm) {
                    fm.setApiEndpoint(QUrl(baseUrl + QStringLiteral("/2.0/")));
                    fm.configure(true, true, QStringLiteral("key"), QStringLiteral("sec"), QStringLiteral("sk"), historyFile);
                } else {
                    lb.configure(dst, QStringLiteral("LB"), apiRoot, true, true, QStringLiteral("tok"), historyFile);
                }

                QTRY_COMPARE_WITH_TIMEOUT(server.held.size(), 1, 10000);
                QCOMPARE(server.paths.size(), 1);

                // Toggle this single destination off while uploadAllowed remains true.
                if (lastfm) {
                    fm.configure(false, true, QStringLiteral("key"), QStringLiteral("sec"),
                                 emptyTokenOnDisable ? QString() : QStringLiteral("sk"), historyFile);
                } else {
                    lb.configure(dst, QStringLiteral("LB"), apiRoot, false, true,
                                 emptyTokenOnDisable ? QString() : QStringLiteral("tok"), historyFile);
                }

                if (respondWhileDisabled) {
                    if (lastfm) server.releaseOne(200, "application/xml", okXml);
                    else server.releaseOne(200, "application/json", okJson);
                    QTest::qWait(120);
                    // Outcome stays retained without settling while disabled.
                    QCOMPARE(store.pendingCount(dst), 1);
                    QCOMPARE(lastfm ? fmAck.count() : lbAck.count(), 0);
                }

                // Re-enable the same destination on the matching route.
                if (lastfm) {
                    fm.configure(true, true, QStringLiteral("key"), QStringLiteral("sec"), QStringLiteral("sk"), historyFile);
                } else {
                    lb.configure(dst, QStringLiteral("LB"), apiRoot, true, true, QStringLiteral("tok"), historyFile);
                }

                if (!respondWhileDisabled) {
                    QTest::qWait(150);
                    QCOMPARE(server.paths.size(), 1);
                    if (lastfm) server.releaseOne(200, "application/xml", okXml);
                    else server.releaseOne(200, "application/json", okJson);
                }

                QTRY_COMPARE_WITH_TIMEOUT(store.pendingCount(dst), 0, 10000);
                QTest::qWait(120);
                QCOMPARE(server.paths.size(), 1);
                QCOMPARE(store.sentCount(dst), 1);
                QCOMPARE(lastfm ? fmAck.count() : lbAck.count(), 1);
            }
        }
    }
}

void ListenBrainzMultiDestinationTest::lastFmTracksAcceptedAndIgnoredDispositionsDirectlyAndAcrossLocalRetry()
{
    const QByteArray acceptedThenIgnoredXml = QByteArrayLiteral(
        R"(<lfm status="ok"><scrobbles accepted="1" ignored="1">)"
        R"(<scrobble><ignoredMessage code="0"/></scrobble>)"
        R"(<scrobble><ignoredMessage code="3">Timestamp was too old</ignoredMessage></scrobble>)"
        R"(</scrobbles></lfm>)");
    const QByteArray ignoredThenAcceptedXml = QByteArrayLiteral(
        R"(<lfm status="ok"><scrobbles accepted="1" ignored="1">)"
        R"(<scrobble><ignoredMessage code="3">Timestamp was too old</ignoredMessage></scrobble>)"
        R"(<scrobble><ignoredMessage code="0"/></scrobble>)"
        R"(</scrobbles></lfm>)");
    const QByteArray allAcceptedXml = QByteArrayLiteral(
        R"(<lfm status="ok"><scrobbles accepted="2" ignored="0">)"
        R"(<scrobble><ignoredMessage code="0"/></scrobble>)"
        R"(<scrobble><ignoredMessage code="0"/></scrobble>)"
        R"(</scrobbles></lfm>)");

    auto execSql = [](const QString &dbPath, const QString &sql) {
        const QString conn = QStringLiteral("lfm-disp-sql-") + QUuid::createUuid().toString(QUuid::WithoutBraces);
        bool ok = false;
        {
            QSqlDatabase db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), conn);
            db.setDatabaseName(dbPath);
            if (db.open()) {
                QSqlQuery q(db);
                ok = q.exec(sql);
                db.close();
            }
        }
        QSqlDatabase::removeDatabase(conn);
        return ok;
    };

    struct Case {
        QByteArray xml;
        bool blockNativeFirst;
        int expectSent;
        int expectSkipped;
    };
    const QList<Case> cases = {
        {acceptedThenIgnoredXml, false, 1, 1},
        {acceptedThenIgnoredXml, true, 1, 1},
        {ignoredThenAcceptedXml, true, 1, 1},
        {allAcceptedXml, true, 2, 0},
    };

    for (const Case &c : cases) {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const StoreFile historyFile = StoreFixtureFile::at(dir.filePath(QStringLiteral("history.sqlite")));
        const StoreFile ledgerFile = StoreFixtureFile::at(dir.filePath(QStringLiteral("delivery.sqlite")));
        const QString dst = ListenHistoryStore::LastFm;
        const Track bridgedTrack = makeTrack(QStringLiteral("DispBridged"));
        const Track nativeTrack = makeTrack(QStringLiteral("DispNative"));

        ListenHistoryStore store(historyFile.path());
        QVERIFY(store.isOpen());
        const qint64 bridged = store.recordListen(bridgedTrack, 1700001001, {dst});
        const qint64 native = store.recordListen(nativeTrack, 1700001002, {dst});
        QVERIFY(bridged > 0 && native > 0);
        {
            ScrobbleDeliveryStore ledger({ledgerFile, ScrobbleDeliveryStore::legacyGeneration});
            QVERIFY(ledger.isOpen());
            QVERIFY(ledger.seedLegacy(bridged, 1700001001, bridgedTrack, dst, false));
        }

        if (c.blockNativeFirst) {
            QVERIFY(execSql(historyFile.path(), QStringLiteral(
                "CREATE TRIGGER skip_disp_native_sent BEFORE UPDATE OF sent ON listen_deliveries "
                "BEGIN SELECT RAISE(IGNORE); END")));
        }

        HoldingHttpServer server;
        QVERIFY(server.listen(QHostAddress::LocalHost, 0));
        LastFmScrobbler fm;
        QSignalSpy fmFail(&fm, &LastFmScrobbler::submissionFailed);
        QSignalSpy fmAck(&fm, &LastFmScrobbler::backlogProcessed);
        fm.setApiEndpoint(QUrl(QStringLiteral("http://127.0.0.1:%1/2.0/").arg(server.serverPort())));
        fm.configure(true, true, QStringLiteral("key"), QStringLiteral("secret"), QStringLiteral("session"),
                     historyFile, {ledgerFile, {}, true});

        QTRY_COMPARE_WITH_TIMEOUT(server.held.size(), 1, 10000);
        QCOMPARE(server.paths.size(), 1);
        server.releaseOne(200, "application/xml", c.xml);

        if (c.blockNativeFirst) {
            QTRY_COMPARE_WITH_TIMEOUT(fmFail.count(), 1, 10000);
            QTest::qWait(120);
            QCOMPARE(fmAck.count(), 0);
            QCOMPARE(server.paths.size(), 1);

            QVERIFY(execSql(historyFile.path(), QStringLiteral("DROP TRIGGER skip_disp_native_sent")));
            fm.uploadBacklog();
        }

        QTRY_COMPARE_WITH_TIMEOUT(fmAck.count(), 1, 10000);
        QTest::qWait(120);
        QCOMPARE(server.paths.size(), 1);
        QCOMPARE(fmAck.count(), 1);
        QCOMPARE(fmAck.first().at(0).toInt(), c.expectSent);
        QCOMPARE(fmAck.first().at(1).toInt(), c.expectSkipped);
        QCOMPARE(fmAck.first().at(2).toInt(), 0);

        ListenHistoryStore verify(historyFile.path());
        QVERIFY(verify.isOpen());
        QVERIFY(verify.bindBridgedDeliveries(ledgerFile.path()));
        QCOMPARE(verify.pendingCount(dst), 0);
        QCOMPARE(verify.sentCount(dst), 2);
    }
}

void ListenBrainzMultiDestinationTest::permitRevokedAfterSkipSettlementPreventsPostAcrossBothScrobblers()
{
    const QByteArray okXml = QByteArrayLiteral(
        R"(<lfm status="ok"><scrobbles accepted="1" ignored="0"><scrobble><ignoredMessage code="0"/></scrobble></scrobbles></lfm>)");
    const QByteArray okJson = QByteArrayLiteral(R"({"status":"ok"})");

    for (const bool lastfm : {false, true}) {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const StoreFile historyFile = StoreFixtureFile::at(dir.filePath(QStringLiteral("history.sqlite")));
        const StoreFile ledgerFile = StoreFixtureFile::at(dir.filePath(QStringLiteral("delivery.sqlite")));
        const QString dst = lastfm ? ListenHistoryStore::LastFm : ListenHistoryStore::ListenBrainz;

        Track skippedTrack = makeTrack(QStringLiteral("SkippedHead"));
        if (lastfm) {
            skippedTrack.durationMs = 10000;
        } else {
            skippedTrack.artistName.clear();
            skippedTrack.albumArtistName.clear();
        }
        const Track validTrack = makeTrack(QStringLiteral("ValidAfterSkip"));

        ListenHistoryStore store(historyFile.path());
        QVERIFY(store.isOpen());
        const qint64 skipId = store.recordListen(skippedTrack, 1700001101, {dst});
        const qint64 validId = store.recordListen(validTrack, 1700001102, {dst});
        QVERIFY(skipId > 0 && validId > 0);
        {
            ScrobbleDeliveryStore ledger({ledgerFile, ScrobbleDeliveryStore::legacyGeneration});
            QVERIFY(ledger.isOpen());
            QVERIFY(ledger.seedLegacy(skipId, 1700001101, skippedTrack, dst, false));
        }

        HoldingHttpServer server;
        QVERIFY(server.listen(QHostAddress::LocalHost, 0));
        const QString baseUrl = QStringLiteral("http://127.0.0.1:%1").arg(server.serverPort());
        const QString apiRoot = ListenBrainzUrl::normalizeBase(baseUrl).apiRoot;

        LastFmScrobbler fm;
        ListenBrainzScrobbler lb;
        QSignalSpy fmAck(&fm, &LastFmScrobbler::backlogProcessed);
        QSignalSpy lbAck(&lb, &ListenBrainzScrobbler::backlogProcessed);

        auto permit1 = makeScrobblePermit();
        QMetaObject::Connection revokeOnSkip;
        if (lastfm) {
            fm.setApiEndpoint(QUrl(baseUrl + QStringLiteral("/2.0/")));
            revokeOnSkip = connect(&fm, &LastFmScrobbler::backlogProcessed, this, [permit1](int, int skipped, int) {
                if (skipped > 0) revokeScrobblePermit(permit1);
            }, Qt::DirectConnection);
            fm.configureWithPermit(permit1, true, true, QStringLiteral("key"), QStringLiteral("sec"),
                                   QStringLiteral("sk"), historyFile, {ledgerFile, {}, true});
        } else {
            revokeOnSkip = connect(&lb, &ListenBrainzScrobbler::backlogProcessed, this,
                                   [permit1](const QString &, int, int skipped, int) {
                if (skipped > 0) revokeScrobblePermit(permit1);
            }, Qt::DirectConnection);
            lb.configureWithPermit(permit1, dst, QStringLiteral("LB"), apiRoot, true, true,
                                   QStringLiteral("tok"), historyFile, {ledgerFile, {}, true});
        }

        // Permit revoked right after skip settlement must stop dispatch before any POST starts.
        QCOMPARE(lastfm ? fmAck.count() : lbAck.count(), 1);
        QTest::qWait(150);
        QCOMPARE(server.paths.size(), 0);
        QCOMPARE(server.held.size(), 0);

        // Now-playing dispatch must also respect the revoked permit at the network boundary.
        if (lastfm) fm.trackStarted(validTrack);
        else lb.trackStarted(validTrack);
        QTest::qWait(100);
        QCOMPARE(server.paths.size(), 0);

        {
            ListenHistoryStore mid(historyFile.path());
            QVERIFY(mid.isOpen());
            QVERIFY(mid.bindBridgedDeliveries(ledgerFile.path()));
            QCOMPARE(mid.sentCount(dst), 1);
            QCOMPARE(mid.pendingCount(dst), 1);
        }

        // Live-permit control: replacing with a live permit dispatches the valid listen cleanly.
        disconnect(revokeOnSkip);
        auto permit2 = makeScrobblePermit();
        if (lastfm) {
            fm.configureWithPermit(permit2, true, true, QStringLiteral("key"), QStringLiteral("sec"),
                                   QStringLiteral("sk"), historyFile, {ledgerFile, {}, true});
        } else {
            lb.configureWithPermit(permit2, dst, QStringLiteral("LB"), apiRoot, true, true,
                                   QStringLiteral("tok"), historyFile, {ledgerFile, {}, true});
        }

        QTRY_COMPARE_WITH_TIMEOUT(server.held.size(), 1, 10000);
        QCOMPARE(server.paths.size(), 1);
        QVERIFY(server.bodies.first().contains("ValidAfterSkip"));

        if (lastfm) server.releaseOne(200, "application/xml", okXml);
        else server.releaseOne(200, "application/json", okJson);

        QTRY_COMPARE_WITH_TIMEOUT(lastfm ? fmAck.count() : lbAck.count(), 2, 10000);
        QCOMPARE(server.paths.size(), 1);

        ListenHistoryStore verify(historyFile.path());
        QVERIFY(verify.isOpen());
        QVERIFY(verify.bindBridgedDeliveries(ledgerFile.path()));
        QCOMPARE(verify.pendingCount(dst), 0);
        QCOMPARE(verify.sentCount(dst), 2);
    }
}

void ListenBrainzMultiDestinationTest::restartingWhileOfflineSettlesPersistedHttp200WithoutDuplicatePostAcrossBothScrobblers()
{
    const QByteArray okXml = QByteArrayLiteral(
        R"(<lfm status="ok"><scrobbles accepted="2" ignored="0">)"
        R"(<scrobble><ignoredMessage code="0"/></scrobble>)"
        R"(<scrobble><ignoredMessage code="0"/></scrobble>)"
        R"(</scrobbles></lfm>)");
    const QByteArray okJson = QByteArrayLiteral(R"({"status":"ok"})");

    auto metaValueSql = [](const QString &dbPath, const QString &key) {
        const QString conn = QStringLiteral("ack-meta-check-") + QUuid::createUuid().toString(QUuid::WithoutBraces);
        QString value;
        {
            QSqlDatabase db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), conn);
            db.setDatabaseName(dbPath);
            if (db.open()) {
                QSqlQuery q(db);
                if (q.prepare(QStringLiteral(
                        "SELECT value FROM scrobble_meta WHERE generation_id='legacy-installation' AND key=?"))) {
                    q.addBindValue(key);
                    if (q.exec() && q.next()) value = q.value(0).toString();
                }
                db.close();
            }
        }
        QSqlDatabase::removeDatabase(conn);
        return value;
    };

    enum class Mode { RestartSameRoute, SameWorkerControl, RestartDifferentRoute };

    for (const bool lastfm : {false, true}) {
        for (const Mode mode : {Mode::RestartSameRoute, Mode::SameWorkerControl, Mode::RestartDifferentRoute}) {
            QTemporaryDir dir;
            QVERIFY(dir.isValid());
            const StoreFile historyFile = StoreFixtureFile::at(dir.filePath(QStringLiteral("history.sqlite")));
            const StoreFile ledgerFile = StoreFixtureFile::at(dir.filePath(QStringLiteral("delivery.sqlite")));
            const QString dst = lastfm ? ListenHistoryStore::LastFm : ListenHistoryStore::ListenBrainz;
            const Track bridgedTrack = makeTrack(QStringLiteral("OfflineRestartBridged"));
            const Track nativeTrack = makeTrack(QStringLiteral("OfflineRestartNative"));

            {
                ListenHistoryStore store(historyFile.path());
                QVERIFY(store.isOpen());
                const qint64 bridgedId = store.recordListen(bridgedTrack, 1700001201, {dst});
                const qint64 nativeId = store.recordListen(nativeTrack, 1700001202, {dst});
                QVERIFY(bridgedId > 0 && nativeId > 0);
                ScrobbleDeliveryStore ledger({ledgerFile, ScrobbleDeliveryStore::legacyGeneration});
                QVERIFY(ledger.isOpen());
                QVERIFY(ledger.seedLegacy(bridgedId, 1700001201, bridgedTrack, dst, false));
            }

            HoldingHttpServer server;
            QVERIFY(server.listen(QHostAddress::LocalHost, 0));
            const QString baseUrl = QStringLiteral("http://127.0.0.1:%1").arg(server.serverPort());
            const QString apiRoot = ListenBrainzUrl::normalizeBase(baseUrl).apiRoot;
            const QString ackKey = QStringLiteral("pending-ack/") + dst;

            auto firstFm = std::make_unique<LastFmScrobbler>();
            auto firstLb = std::make_unique<ListenBrainzScrobbler>();
            QSignalSpy firstFmAck(firstFm.get(), &LastFmScrobbler::backlogProcessed);
            QSignalSpy firstLbAck(firstLb.get(), &ListenBrainzScrobbler::backlogProcessed);

            auto p1 = makeScrobblePermit();
            if (lastfm) {
                firstFm->setApiEndpoint(QUrl(baseUrl + QStringLiteral("/2.0/")));
                firstFm->configureWithPermit(p1, true, true, QStringLiteral("key"), QStringLiteral("secret-1"),
                                             QStringLiteral("session-1"), historyFile, {ledgerFile, {}, true});
            } else {
                firstLb->configureWithPermit(p1, dst, QStringLiteral("LB"), apiRoot, true, true,
                                             QStringLiteral("token-1"), historyFile, {ledgerFile, {}, true});
            }

            QTRY_COMPARE_WITH_TIMEOUT(server.held.size(), 1, 10000);
            QCOMPARE(server.paths.size(), 1);
            QVERIFY(server.bodies.first().contains("OfflineRestartBridged"));
            QVERIFY(server.bodies.first().contains("OfflineRestartNative"));

            // Transition offline before the provider's HTTP 200 arrives.
            revokeScrobblePermit(p1);
            auto pOffline = makeScrobblePermit();
            if (lastfm) {
                firstFm->configureWithPermit(pOffline, true, false, QStringLiteral("key"), QStringLiteral("secret-1"),
                                             QString(), historyFile, {ledgerFile, {}, true},
                                             /*preserveSameRouteInFlight=*/true);
            } else {
                firstLb->configureWithPermit(pOffline, dst, QStringLiteral("LB"), apiRoot, true, false,
                                             QString(), historyFile, {ledgerFile, {}, true},
                                             /*preserveSameRouteInFlight=*/true);
            }

            if (lastfm) server.releaseOne(200, "application/xml", okXml);
            else server.releaseOne(200, "application/json", okJson);
            QTest::qWait(150);

            // Acceptance must be durably recorded without settling delivery rows while offline
            // and without storing raw credentials in SQLite.
            const QString storedAck = metaValueSql(ledgerFile.path(), ackKey);
            QVERIFY(!storedAck.isEmpty());
            QVERIFY(!storedAck.contains(QStringLiteral("session-1")));
            QVERIFY(!storedAck.contains(QStringLiteral("secret-1")));
            QVERIFY(!storedAck.contains(QStringLiteral("token-1")));
            QCOMPARE(lastfm ? firstFmAck.count() : firstLbAck.count(), 0);
            {
                ListenHistoryStore check(historyFile.path());
                QVERIFY(check.isOpen());
                QVERIFY(check.bindBridgedDeliveries(ledgerFile.path()));
                QCOMPARE(check.pendingCount(dst), 2);
                QCOMPARE(check.sentCount(dst), 0);
            }

            if (mode == Mode::SameWorkerControl) {
                revokeScrobblePermit(pOffline);
                auto pOnline = makeScrobblePermit();
                if (lastfm) {
                    firstFm->configureWithPermit(pOnline, true, true, QStringLiteral("key"), QStringLiteral("secret-1"),
                                                 QStringLiteral("session-1"), historyFile, {ledgerFile, {}, true},
                                                 /*preserveSameRouteInFlight=*/true);
                } else {
                    firstLb->configureWithPermit(pOnline, dst, QStringLiteral("LB"), apiRoot, true, true,
                                                 QStringLiteral("token-1"), historyFile, {ledgerFile, {}, true},
                                                 /*preserveSameRouteInFlight=*/true);
                }
                QTRY_COMPARE_WITH_TIMEOUT(lastfm ? firstFmAck.count() : firstLbAck.count(), 1, 10000);
                QTest::qWait(150);
                QCOMPARE(server.paths.size(), 1);
                QCOMPARE(lastfm ? firstFmAck.first().at(0).toInt() : firstLbAck.first().at(1).toInt(), 2);
                QVERIFY(metaValueSql(ledgerFile.path(), ackKey).isEmpty());
            } else {
                // Tear down the worker while still offline (simulating process restart).
                revokeScrobblePermit(pOffline);
                firstFm.reset();
                firstLb.reset();

                LastFmScrobbler restartedFm;
                ListenBrainzScrobbler restartedLb;
                QSignalSpy restartedFmAck(&restartedFm, &LastFmScrobbler::backlogProcessed);
                QSignalSpy restartedLbAck(&restartedLb, &ListenBrainzScrobbler::backlogProcessed);

                // Boot offline first, then come back online.
                auto pBootOffline = makeScrobblePermit();
                if (lastfm) {
                    restartedFm.setApiEndpoint(QUrl(baseUrl + QStringLiteral("/2.0/")));
                    restartedFm.configureWithPermit(pBootOffline, true, false, QStringLiteral("key"),
                                                    QStringLiteral("secret-1"), QString(),
                                                    historyFile, {ledgerFile, {}, true});
                } else {
                    restartedLb.configureWithPermit(pBootOffline, dst, QStringLiteral("LB"), apiRoot, true, false,
                                                    QString(), historyFile, {ledgerFile, {}, true});
                }
                QTest::qWait(100);
                QCOMPARE(server.paths.size(), 1);
                QVERIFY(!metaValueSql(ledgerFile.path(), ackKey).isEmpty());

                revokeScrobblePermit(pBootOffline);
                auto pBootOnline = makeScrobblePermit();
                const QString nextCred = (mode == Mode::RestartSameRoute)
                    ? (lastfm ? QStringLiteral("session-1") : QStringLiteral("token-1"))
                    : (lastfm ? QStringLiteral("session-2") : QStringLiteral("token-2"));
                if (lastfm) {
                    restartedFm.configureWithPermit(pBootOnline, true, true, QStringLiteral("key"),
                                                    QStringLiteral("secret-1"), nextCred,
                                                    historyFile, {ledgerFile, {}, true});
                } else {
                    restartedLb.configureWithPermit(pBootOnline, dst, QStringLiteral("LB"), apiRoot, true, true,
                                                    nextCred, historyFile, {ledgerFile, {}, true});
                }

                if (mode == Mode::RestartSameRoute) {
                    QTRY_COMPARE_WITH_TIMEOUT(lastfm ? restartedFmAck.count() : restartedLbAck.count(), 1, 10000);
                    QTest::qWait(150);
                    QCOMPARE(server.paths.size(), 1);
                    QCOMPARE(lastfm ? restartedFmAck.first().at(0).toInt() : restartedLbAck.first().at(1).toInt(), 2);
                    QVERIFY(metaValueSql(ledgerFile.path(), ackKey).isEmpty());
                } else {
                    QTRY_COMPARE_WITH_TIMEOUT(server.paths.size(), 2, 10000);
                    QTRY_COMPARE_WITH_TIMEOUT(server.held.size(), 1, 10000);
                    if (lastfm) server.releaseOne(200, "application/xml", okXml);
                    else server.releaseOne(200, "application/json", okJson);
                    QTRY_COMPARE_WITH_TIMEOUT(lastfm ? restartedFmAck.count() : restartedLbAck.count(), 1, 10000);
                    QVERIFY(metaValueSql(ledgerFile.path(), ackKey).isEmpty());
                }
            }

            ListenHistoryStore verify(historyFile.path());
            QVERIFY(verify.isOpen());
            QVERIFY(verify.bindBridgedDeliveries(ledgerFile.path()));
            QCOMPARE(verify.pendingCount(dst), 0);
            QCOMPARE(verify.sentCount(dst), 2);
        }
    }
}

void ListenBrainzMultiDestinationTest::oldFormatSparseMarkOwedDoesNotBlockUnrelatedBridgedWorker()
{
    auto execSql = [](const QString &dbPath, const QString &sql) {
        const QString conn = QStringLiteral("sparse-worker-sql-") + QUuid::createUuid().toString(QUuid::WithoutBraces);
        bool ok = false;
        {
            QSqlDatabase db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), conn);
            db.setDatabaseName(dbPath);
            if (db.open()) {
                QSqlQuery q(db);
                ok = q.exec(sql);
                db.close();
            }
        }
        QSqlDatabase::removeDatabase(conn);
        return ok;
    };

    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const StoreFile historyFile = StoreFixtureFile::at(dir.filePath(QStringLiteral("history.sqlite")));
    const StoreFile ledgerFile = StoreFixtureFile::at(dir.filePath(QStringLiteral("delivery.sqlite")));
    const QString blockedDst = ListenHistoryStore::LastFm;
    const QString healthyDst = ListenHistoryStore::ListenBrainz;

    qint64 idOlderOther = 0;
    qint64 idBridged = 0;
    qint64 idNative = 0;
    {
        ListenHistoryStore seed(historyFile.path());
        QVERIFY(seed.isOpen());
        idOlderOther = seed.recordListen(makeTrack(QStringLiteral("OlderOtherOnly")), 1700001301, {healthyDst});
        idBridged = seed.recordListen(makeTrack(QStringLiteral("SparseBridged")), 1700001302, {blockedDst, healthyDst});
        idNative = seed.recordListen(makeTrack(QStringLiteral("SparseNative")), 1700001303, {blockedDst, healthyDst});
        QVERIFY(idOlderOther > 0 && idBridged > 0 && idNative > 0);
        ScrobbleDeliveryStore ledger({ledgerFile, ScrobbleDeliveryStore::legacyGeneration});
        QVERIFY(ledger.isOpen());
        QVERIFY(ledger.seedLegacy(idBridged, 1700001302, makeTrack(QStringLiteral("SparseBridged")), blockedDst, false));
        QVERIFY(ledger.seedLegacy(idBridged, 1700001302, makeTrack(QStringLiteral("SparseBridged")), healthyDst, false));
        QVERIFY(seed.bindBridgedDeliveries(ledgerFile.path()));
        QCOMPARE(seed.clearPending(blockedDst), 2);
    }

    // Seed a valid old-format 4-column sparse mark_owed selecting {idBridged, idNative}
    // for Last.fm while older unrelated idOlderOther has no obligation for Last.fm.
    QVERIFY(execSql(ledgerFile.path(), QStringLiteral("DROP TABLE scrobble_bridge_pending_op")));
    QVERIFY(execSql(ledgerFile.path(), QStringLiteral(R"(CREATE TABLE scrobble_bridge_pending_op(
        op_id TEXT PRIMARY KEY,
        kind TEXT NOT NULL CHECK(kind IN('clear_pending','forget_destination','mark_owed')),
        destination_id TEXT NOT NULL,
        cutoff_listen_id INTEGER NOT NULL) WITHOUT ROWID)")));
    QVERIFY(execSql(ledgerFile.path(), QStringLiteral(
        "UPDATE scrobble_delivery SET ready = 1 WHERE generation_id='legacy-installation' "
        "AND listen_id='legacy:%1' AND destination_id='%2'").arg(idBridged).arg(blockedDst)));
    QVERIFY(execSql(ledgerFile.path(), QStringLiteral(
        "INSERT INTO scrobble_bridge_pending_op(op_id, kind, destination_id, cutoff_listen_id) "
        "VALUES('op-old-sparse', 'mark_owed', '%1', %2)").arg(blockedDst).arg(idNative)));
    for (qint64 memberId : {idBridged, idNative}) {
        QVERIFY(execSql(ledgerFile.path(), QStringLiteral(
            "INSERT INTO scrobble_bridge_pending_listen(op_id, destination_id, listen_id) "
            "VALUES('op-old-sparse', '%1', %2)").arg(blockedDst).arg(memberId)));
    }

    HoldingHttpServer lbServer;
    HoldingHttpServer fmServer;
    lbServer.hold = false;
    QVERIFY(lbServer.listen(QHostAddress::LocalHost, 0));
    QVERIFY(fmServer.listen(QHostAddress::LocalHost, 0));

    LastFmScrobbler fm;
    fm.setApiEndpoint(QUrl(QStringLiteral("http://127.0.0.1:%1/2.0/").arg(fmServer.serverPort())));
    fm.configure(true, true, QStringLiteral("key"), QStringLiteral("sec"), QStringLiteral("sk"),
                 historyFile, {ledgerFile, {}, true});

    ListenBrainzScrobbler lb;
    QSignalSpy lbAck(&lb, &ListenBrainzScrobbler::backlogProcessed);
    lb.configure(healthyDst, QStringLiteral("LB"),
                 ListenBrainzUrl::normalizeBase(QStringLiteral("http://127.0.0.1:%1").arg(lbServer.serverPort())).apiRoot,
                 true, true, QStringLiteral("tok"), historyFile, {ledgerFile, {}, true});

    // Unrelated ListenBrainz worker opens and drains all 3 listens cleanly, while
    // Last.fm keeps its ambiguous old-format sparse intent safely withheld.
    QTRY_COMPARE_WITH_TIMEOUT(lbAck.count(), 1, 10000);
    QCOMPARE(lbAck.first().at(1).toInt(), 3);
    QTest::qWait(150);
    QCOMPARE(fmServer.paths.size(), 0);

    ListenHistoryStore verify(historyFile.path());
    QVERIFY(verify.isOpen());
    QVERIFY(verify.bindBridgedDeliveries(ledgerFile.path(), healthyDst));
    QCOMPARE(verify.pendingCount(healthyDst), 0);
    QCOMPARE(verify.sentCount(healthyDst), 3);
    QVERIFY(!verify.bindBridgedDeliveries(ledgerFile.path(), blockedDst));
}

void ListenBrainzMultiDestinationTest::clearPendingWhileOfflineFencesHeldReplyAndRequeueAcrossBothScrobblers()
{
    const QByteArray okXml = QByteArrayLiteral(
        R"(<lfm status="ok"><scrobbles accepted="2" ignored="0">)"
        R"(<scrobble><ignoredMessage code="0"/></scrobble>)"
        R"(<scrobble><ignoredMessage code="0"/></scrobble>)"
        R"(</scrobbles></lfm>)");
    const QByteArray okJson = QByteArrayLiteral(R"({"status":"ok"})");

    auto metaValueSql = [](const QString &dbPath, bool bridged, const QString &key) {
        const QString conn = QStringLiteral("fence-meta-") + QUuid::createUuid().toString(QUuid::WithoutBraces);
        QString value;
        {
            QSqlDatabase db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), conn);
            db.setDatabaseName(dbPath);
            if (db.open()) {
                QSqlQuery q(db);
                const QString sql = bridged
                    ? QStringLiteral("SELECT value FROM scrobble_meta WHERE generation_id='legacy-installation' AND key=?")
                    : QStringLiteral("SELECT value FROM meta WHERE key=?");
                if (q.prepare(sql)) {
                    q.addBindValue(key);
                    if (q.exec() && q.next()) value = q.value(0).toString();
                }
                db.close();
            }
        }
        QSqlDatabase::removeDatabase(conn);
        return value;
    };

    for (const bool lastfm : {false, true}) {
        for (const bool bridged : {true, false}) {
            QTemporaryDir dir;
            QVERIFY(dir.isValid());
            const StoreFile historyFile = StoreFixtureFile::at(dir.filePath(QStringLiteral("history.sqlite")));
            const StoreFile ledgerFile = StoreFixtureFile::at(dir.filePath(QStringLiteral("delivery.sqlite")));
            const QString dst = lastfm ? ListenHistoryStore::LastFm : ListenHistoryStore::ListenBrainz;
            const ScrobbleDeliveryPath deliveryPath = bridged
                ? ScrobbleDeliveryPath{ledgerFile, {}, true}
                : ScrobbleDeliveryPath{};
            const QString metaDbPath = bridged ? ledgerFile.path() : historyFile.path();
            const QString ackKey = QStringLiteral("pending-ack/") + dst;

            qint64 firstId = 0;
            qint64 secondId = 0;
            {
                ListenHistoryStore seed(historyFile.path());
                QVERIFY(seed.isOpen());
                const Track t1 = makeTrack(QStringLiteral("FenceTrackOne"));
                const Track t2 = makeTrack(QStringLiteral("FenceTrackTwo"));
                firstId = seed.recordListen(t1, 1700001401, {dst});
                secondId = seed.recordListen(t2, 1700001402, {dst});
                QVERIFY(firstId > 0 && secondId > 0);
                if (bridged) {
                    ScrobbleDeliveryStore ledger({ledgerFile, ScrobbleDeliveryStore::legacyGeneration});
                    QVERIFY(ledger.isOpen());
                    QVERIFY(ledger.seedLegacy(firstId, 1700001401, t1, dst, false));
                }
            }

            HoldingHttpServer server;
            QVERIFY(server.listen(QHostAddress::LocalHost, 0));
            const QString baseUrl = QStringLiteral("http://127.0.0.1:%1").arg(server.serverPort());
            const QString apiRoot = ListenBrainzUrl::normalizeBase(baseUrl).apiRoot;

            auto firstFm = std::make_unique<LastFmScrobbler>();
            auto firstLb = std::make_unique<ListenBrainzScrobbler>();
            QSignalSpy firstFmFail(firstFm.get(), &LastFmScrobbler::submissionFailed);
            QSignalSpy firstLbFail(firstLb.get(), &ListenBrainzScrobbler::submissionFailed);

            auto p1 = makeScrobblePermit();
            if (lastfm) {
                firstFm->setApiEndpoint(QUrl(baseUrl + QStringLiteral("/2.0/")));
                firstFm->configureWithPermit(p1, true, true, QStringLiteral("key"), QStringLiteral("sec"),
                                             QStringLiteral("sk"), historyFile, deliveryPath);
            } else {
                firstLb->configureWithPermit(p1, dst, QStringLiteral("LB"), apiRoot, true, true,
                                             QStringLiteral("tok"), historyFile, deliveryPath);
            }

            QTRY_COMPARE_WITH_TIMEOUT(server.held.size(), 1, 10000);
            QCOMPARE(server.paths.size(), 1);

            // Go offline while the POST reply is still held.
            revokeScrobblePermit(p1);
            auto pOffline = makeScrobblePermit();
            if (lastfm) {
                firstFm->configureWithPermit(pOffline, true, false, QStringLiteral("key"), QStringLiteral("sec"),
                                             QString(), historyFile, deliveryPath, /*preserveSameRouteInFlight=*/true);
            } else {
                firstLb->configureWithPermit(pOffline, dst, QStringLiteral("LB"), apiRoot, true, false,
                                             QString(), historyFile, deliveryPath, /*preserveSameRouteInFlight=*/true);
            }

            // Clear Pending runs on the writer store while offline and before the
            // provider's HTTP 200 arrives.
            {
                ListenHistoryStore writer(historyFile.path());
                QVERIFY(writer.isOpen());
                if (bridged) QVERIFY(writer.bindBridgedDeliveries(ledgerFile.path(), dst));
                QCOMPARE(writer.clearPending(dst), 2);
            }

            // Late HTTP 200 arrives while offline: the queue-epoch fence must reject
            // recreating any pending receipt.
            if (lastfm) server.releaseOne(200, "application/xml", okXml);
            else server.releaseOne(200, "application/json", okJson);
            QTest::qWait(150);

            QVERIFY(metaValueSql(metaDbPath, bridged, ackKey).isEmpty());
            QCOMPARE(lastfm ? firstFmFail.count() : firstLbFail.count(), 0);

            // Explicitly requeue the exact same listen IDs and restart the worker.
            {
                ListenHistoryStore writer(historyFile.path());
                QVERIFY(writer.isOpen());
                if (bridged) QVERIFY(writer.bindBridgedDeliveries(ledgerFile.path(), dst));
                QCOMPARE(writer.markOwed(dst, {firstId, secondId}), 2);
                QCOMPARE(writer.pendingCount(dst), 2);
                QCOMPARE(writer.sentCount(dst), 0);
            }

            revokeScrobblePermit(pOffline);
            firstFm.reset();
            firstLb.reset();

            LastFmScrobbler restartedFm;
            ListenBrainzScrobbler restartedLb;
            QSignalSpy restartedFmAck(&restartedFm, &LastFmScrobbler::backlogProcessed);
            QSignalSpy restartedLbAck(&restartedLb, &ListenBrainzScrobbler::backlogProcessed);

            auto pOnline = makeScrobblePermit();
            if (lastfm) {
                restartedFm.setApiEndpoint(QUrl(baseUrl + QStringLiteral("/2.0/")));
                restartedFm.configureWithPermit(pOnline, true, true, QStringLiteral("key"), QStringLiteral("sec"),
                                                QStringLiteral("sk"), historyFile, deliveryPath);
            } else {
                restartedLb.configureWithPermit(pOnline, dst, QStringLiteral("LB"), apiRoot, true, true,
                                                QStringLiteral("tok"), historyFile, deliveryPath);
            }

            // Both requeued listens must be freshly POSTed rather than settled by the stale reply.
            QTRY_COMPARE_WITH_TIMEOUT(server.paths.size(), 2, 10000);
            QTRY_COMPARE_WITH_TIMEOUT(server.held.size(), 1, 10000);
            QVERIFY(server.bodies.last().contains("FenceTrackOne"));
            QVERIFY(server.bodies.last().contains("FenceTrackTwo"));

            if (lastfm) server.releaseOne(200, "application/xml", okXml);
            else server.releaseOne(200, "application/json", okJson);

            QTRY_COMPARE_WITH_TIMEOUT(lastfm ? restartedFmAck.count() : restartedLbAck.count(), 1, 10000);
            ListenHistoryStore verify(historyFile.path());
            QVERIFY(verify.isOpen());
            if (bridged) QVERIFY(verify.bindBridgedDeliveries(ledgerFile.path(), dst));
            QCOMPARE(verify.pendingCount(dst), 0);
            QCOMPARE(verify.sentCount(dst), 2);
        }
    }
}

void ListenBrainzMultiDestinationTest::transientReceiptWriteFailureRetriesThroughLifecycleWithoutDuplicatePost()
{
    const QByteArray okXml = QByteArrayLiteral(
        R"(<lfm status="ok"><scrobbles accepted="1" ignored="0"><scrobble><ignoredMessage code="0"/></scrobble></scrobbles></lfm>)");
    const QByteArray okJson = QByteArrayLiteral(R"({"status":"ok"})");

    auto execSql = [](const QString &dbPath, const QString &sql) {
        const QString conn = QStringLiteral("receipt-fault-") + QUuid::createUuid().toString(QUuid::WithoutBraces);
        bool ok = false;
        {
            QSqlDatabase db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), conn);
            db.setDatabaseName(dbPath);
            if (db.open()) {
                QSqlQuery q(db);
                ok = q.exec(sql);
                db.close();
            }
        }
        QSqlDatabase::removeDatabase(conn);
        return ok;
    };

    for (const bool lastfm : {false, true}) {
        for (const bool bridged : {true, false}) {
            QTemporaryDir dir;
            QVERIFY(dir.isValid());
            const StoreFile historyFile = StoreFixtureFile::at(dir.filePath(QStringLiteral("history.sqlite")));
            const StoreFile ledgerFile = StoreFixtureFile::at(dir.filePath(QStringLiteral("delivery.sqlite")));
            const QString dst = lastfm ? ListenHistoryStore::LastFm : ListenHistoryStore::ListenBrainz;
            const ScrobbleDeliveryPath deliveryPath = bridged
                ? ScrobbleDeliveryPath{ledgerFile, {}, true}
                : ScrobbleDeliveryPath{};
            const QString metaDbPath = bridged ? ledgerFile.path() : historyFile.path();
            const QString metaTable = bridged ? QStringLiteral("scrobble_meta") : QStringLiteral("meta");

            {
                ListenHistoryStore seed(historyFile.path());
                QVERIFY(seed.isOpen());
                const Track t = makeTrack(QStringLiteral("ReceiptRetryTrack"));
                const qint64 id = seed.recordListen(t, 1700001501, {dst});
                QVERIFY(id > 0);
                if (bridged) {
                    ScrobbleDeliveryStore ledger({ledgerFile, ScrobbleDeliveryStore::legacyGeneration});
                    QVERIFY(ledger.isOpen());
                    QVERIFY(ledger.seedLegacy(id, 1700001501, t, dst, false));
                }
            }

            HoldingHttpServer server;
            QVERIFY(server.listen(QHostAddress::LocalHost, 0));
            const QString baseUrl = QStringLiteral("http://127.0.0.1:%1").arg(server.serverPort());
            const QString apiRoot = ListenBrainzUrl::normalizeBase(baseUrl).apiRoot;

            auto firstFm = std::make_unique<LastFmScrobbler>();
            auto firstLb = std::make_unique<ListenBrainzScrobbler>();
            QSignalSpy firstFmFail(firstFm.get(), &LastFmScrobbler::submissionFailed);
            QSignalSpy firstLbFail(firstLb.get(), &ListenBrainzScrobbler::submissionFailed);

            auto p1 = makeScrobblePermit();
            if (lastfm) {
                firstFm->setApiEndpoint(QUrl(baseUrl + QStringLiteral("/2.0/")));
                firstFm->configureWithPermit(p1, true, true, QStringLiteral("key"), QStringLiteral("sec"),
                                             QStringLiteral("sk"), historyFile, deliveryPath);
            } else {
                firstLb->configureWithPermit(p1, dst, QStringLiteral("LB"), apiRoot, true, true,
                                             QStringLiteral("tok"), historyFile, deliveryPath);
            }

            QTRY_COMPARE_WITH_TIMEOUT(server.held.size(), 1, 10000);
            QCOMPARE(server.paths.size(), 1);

            // Inject a temporary receipt-INSERT failure and transition offline.
            QVERIFY(execSql(metaDbPath, QStringLiteral(
                "CREATE TRIGGER fail_receipt_insert BEFORE INSERT ON %1 "
                "WHEN NEW.key LIKE 'pending-ack/%' "
                "BEGIN SELECT RAISE(ABORT, 'injected receipt write failure'); END").arg(metaTable)));

            revokeScrobblePermit(p1);
            auto pOffline = makeScrobblePermit();
            if (lastfm) {
                firstFm->configureWithPermit(pOffline, true, false, QStringLiteral("key"), QStringLiteral("sec"),
                                             QString(), historyFile, deliveryPath, /*preserveSameRouteInFlight=*/true);
            } else {
                firstLb->configureWithPermit(pOffline, dst, QStringLiteral("LB"), apiRoot, true, false,
                                             QString(), historyFile, deliveryPath, /*preserveSameRouteInFlight=*/true);
            }

            if (lastfm) server.releaseOne(200, "application/xml", okXml);
            else server.releaseOne(200, "application/json", okJson);

            // Receipt-write failure must be reported rather than silently discarded.
            QTRY_COMPARE_WITH_TIMEOUT(lastfm ? firstFmFail.count() : firstLbFail.count(), 1, 10000);

            // Clear the transient SQLite fault and tear down immediately; the worker
            // lifecycle retry/destructor flush must persist the receipt durably.
            QVERIFY(execSql(metaDbPath, QStringLiteral("DROP TRIGGER fail_receipt_insert")));
            revokeScrobblePermit(pOffline);
            firstFm.reset();
            firstLb.reset();

            // A fresh worker on the same route must settle locally with zero second POST.
            LastFmScrobbler restartedFm;
            ListenBrainzScrobbler restartedLb;
            QSignalSpy restartedFmAck(&restartedFm, &LastFmScrobbler::backlogProcessed);
            QSignalSpy restartedLbAck(&restartedLb, &ListenBrainzScrobbler::backlogProcessed);

            auto pOnline = makeScrobblePermit();
            if (lastfm) {
                restartedFm.setApiEndpoint(QUrl(baseUrl + QStringLiteral("/2.0/")));
                restartedFm.configureWithPermit(pOnline, true, true, QStringLiteral("key"), QStringLiteral("sec"),
                                                QStringLiteral("sk"), historyFile, deliveryPath);
            } else {
                restartedLb.configureWithPermit(pOnline, dst, QStringLiteral("LB"), apiRoot, true, true,
                                                QStringLiteral("tok"), historyFile, deliveryPath);
            }

            QTRY_COMPARE_WITH_TIMEOUT(lastfm ? restartedFmAck.count() : restartedLbAck.count(), 1, 10000);
            QTest::qWait(150);
            QCOMPARE(server.paths.size(), 1);

            ListenHistoryStore verify(historyFile.path());
            QVERIFY(verify.isOpen());
            if (bridged) QVERIFY(verify.bindBridgedDeliveries(ledgerFile.path(), dst));
            QCOMPARE(verify.pendingCount(dst), 0);
            QCOMPARE(verify.sentCount(dst), 1);
        }
    }
}

void ListenBrainzMultiDestinationTest::linearizedPermitRevocationAtDispatchBoundaryCoversBacklogNowPlayingAndValidateToken()
{
    // 1. Direct linearization check: revokeScrobblePermit() must wait for any
    //    in-flight dispatch critical section and block every subsequent dispatch.
    {
        auto permit = makeScrobblePermit();
        QSemaphore enteredDispatch;
        QSemaphore releaseDispatch;
        std::atomic<bool> revokeReturned{false};
        std::thread dispatchThread;
        std::thread revokeThread;
        const auto joinAll = qScopeGuard([&] {
            releaseDispatch.release(2);
            if (dispatchThread.joinable()) dispatchThread.join();
            if (revokeThread.joinable()) revokeThread.join();
        });

        bool firstRan = false;
        dispatchThread = std::thread([&] {
            scrobbleDispatchIfCurrent(permit, [&] {
                firstRan = true;
                enteredDispatch.release();
                (void)releaseDispatch.tryAcquire(1, 5000);
            });
        });
        QVERIFY(enteredDispatch.tryAcquire(1, 5000));

        revokeThread = std::thread([&] {
            revokeScrobblePermit(permit);
            revokeReturned.store(true, std::memory_order_release);
        });
        QTest::qWait(50);
        // Revocation cannot complete until the in-flight dispatch section finishes.
        QVERIFY(!revokeReturned.load(std::memory_order_acquire));

        releaseDispatch.release();
        dispatchThread.join();
        revokeThread.join();
        QVERIFY(firstRan);
        QVERIFY(revokeReturned.load(std::memory_order_acquire));
        QVERIFY(!scrobbleCurrent(permit));

        bool secondRan = false;
        QVERIFY(!scrobbleDispatchIfCurrent(permit, [&] { secondRan = true; }));
        QVERIFY(!secondRan);
    }

    // 2. ListenBrainz validateToken respects its independent credential permit
    //    at the HTTP GET dispatch boundary.
    {
        HoldingHttpServer server;
        QVERIFY(server.listen(QHostAddress::LocalHost, 0));
        const QString apiRoot = ListenBrainzUrl::normalizeBase(
            QStringLiteral("http://127.0.0.1:%1").arg(server.serverPort())).apiRoot;

        ListenBrainzScrobbler scrobbler;
        QSignalSpy validated(&scrobbler, &ListenBrainzScrobbler::tokenValidated);

        auto revokedPermit = makeScrobblePermit();
        revokeScrobblePermit(revokedPermit);
        scrobbler.validateToken(ListenHistoryStore::ListenBrainz, 1, apiRoot, QStringLiteral("tok"), revokedPermit);
        QTest::qWait(120);
        QCOMPARE(server.getPaths.size(), 0);
        QCOMPARE(server.held.size(), 0);
        QCOMPARE(validated.count(), 0);

        auto livePermit = makeScrobblePermit();
        scrobbler.validateToken(ListenHistoryStore::ListenBrainz, 2, apiRoot, QStringLiteral("tok"), livePermit);
        QTRY_COMPARE_WITH_TIMEOUT(server.held.size(), 1, 10000);
        QCOMPARE(server.getPaths.size(), 1);
        server.releaseOne(200, "application/json", R"({"valid":true,"user_name":"alice"})");
        QTRY_COMPARE_WITH_TIMEOUT(validated.count(), 1, 10000);
        const auto result = validated.first().at(2).value<ScrobbleTestResult>();
        QCOMPARE(result.outcome, ScrobbleTestResult::Outcome::Accepted);
        QCOMPARE(result.userName, QStringLiteral("alice"));
    }
}

void ListenBrainzMultiDestinationTest::bridgedEpochDriftDoesNotRepostFreshNativeListensAcrossBothScrobblers()
{
    const QByteArray okXml = QByteArrayLiteral(
        R"(<lfm status="ok"><scrobbles accepted="1" ignored="0"><scrobble><ignoredMessage code="0"/></scrobble></scrobbles></lfm>)");
    const QByteArray okJson = QByteArrayLiteral(R"({"status":"ok"})");

    enum class DriftKind { InterruptedBridgeOnlyClear, SelectedClearThenLegacyReopen };

    for (const bool lastfm : {false, true}) {
        for (const DriftKind drift : {DriftKind::InterruptedBridgeOnlyClear, DriftKind::SelectedClearThenLegacyReopen}) {
            QTemporaryDir dir;
            QVERIFY(dir.isValid());
            const StoreFile historyFile = StoreFixtureFile::at(dir.filePath(QStringLiteral("history.sqlite")));
            const StoreFile ledgerFile = StoreFixtureFile::at(dir.filePath(QStringLiteral("delivery.sqlite")));
            const QString dst = lastfm ? ListenHistoryStore::LastFm : ListenHistoryStore::ListenBrainz;

            {
                ListenHistoryStore seed(historyFile.path());
                QVERIFY(seed.isOpen());
                const Track bridgedTrack = makeTrack(QStringLiteral("DriftBridgedOld"));
                const qint64 bridgedId = seed.recordListen(bridgedTrack, 1700001601, {dst});
                QVERIFY(bridgedId > 0);
                {
                    ScrobbleDeliveryStore ledger({ledgerFile, ScrobbleDeliveryStore::legacyGeneration});
                    QVERIFY(ledger.isOpen());
                    QVERIFY(ledger.seedLegacy(bridgedId, 1700001601, bridgedTrack, dst, false));
                }

                if (drift == DriftKind::InterruptedBridgeOnlyClear) {
                    // Only the bridged row is pending (cutoffListenId == 0), so
                    // clearPending commits adopted deliveryEpoch=1 without writing a
                    // pending op, while rolling back main leaves legacyEpoch=0.
                    QVERIFY(seed.bindBridgedDeliveries(ledgerFile.path(), dst));
                    QVERIFY(seed.beginBatch());
                    QCOMPARE(seed.clearPending(dst), 1);
                    seed.rollbackBatch();
                } else {
                    // A selected-history clear bumps deliveryEpoch=1 in delivery.sqlite
                    // independently of history.sqlite's legacyEpoch=0.
                    ScrobbleDeliveryStore selected({ledgerFile, QStringLiteral("gen-selected-1"), true});
                    QVERIFY(selected.isOpen());
                    QCOMPARE(selected.clearPending(dst), 1);
                }

                // Verify the exact asymmetric epoch state: deliveryEpoch=1, legacyEpoch=0.
                ScrobbleDeliveryStore checkLedger({ledgerFile, ScrobbleDeliveryStore::legacyGeneration});
                QVERIFY(checkLedger.isOpen());
                const auto delEpoch = checkLedger.queueEpoch(dst);
                QVERIFY(delEpoch.has_value());
                QCOMPARE(*delEpoch, qint64(1));
                const auto legEpoch = seed.queueEpoch(dst);
                QVERIFY(legEpoch.has_value());
                QCOMPARE(*legEpoch, qint64(0));

                // Record a fresh native listen after the clear.
                const qint64 freshId = seed.recordListen(makeTrack(QStringLiteral("DriftFreshNative")), 1700001602, {dst});
                QVERIFY(freshId > 0);
            }

            HoldingHttpServer server;
            QVERIFY(server.listen(QHostAddress::LocalHost, 0));
            const QString baseUrl = QStringLiteral("http://127.0.0.1:%1").arg(server.serverPort());
            const QString apiRoot = ListenBrainzUrl::normalizeBase(baseUrl).apiRoot;

            LastFmScrobbler fm;
            ListenBrainzScrobbler lb;
            QSignalSpy fmAck(&fm, &LastFmScrobbler::backlogProcessed);
            QSignalSpy lbAck(&lb, &ListenBrainzScrobbler::backlogProcessed);

            auto permit = makeScrobblePermit();
            if (lastfm) {
                fm.setApiEndpoint(QUrl(baseUrl + QStringLiteral("/2.0/")));
                fm.configureWithPermit(permit, true, true, QStringLiteral("key"), QStringLiteral("sec"),
                                       QStringLiteral("sk"), historyFile, {ledgerFile, {}, true});
            } else {
                lb.configureWithPermit(permit, dst, QStringLiteral("LB"), apiRoot, true, true,
                                       QStringLiteral("tok"), historyFile, {ledgerFile, {}, true});
            }

            QTRY_COMPARE_WITH_TIMEOUT(server.held.size(), 1, 10000);
            QCOMPARE(server.paths.size(), 1);
            QVERIFY(server.bodies.first().contains("DriftFreshNative"));

            if (lastfm) server.releaseOne(200, "application/xml", okXml);
            else server.releaseOne(200, "application/json", okJson);

            QTRY_COMPARE_WITH_TIMEOUT(lastfm ? fmAck.count() : lbAck.count(), 1, 10000);
            QTest::qWait(150);
            // Must settle in exactly one POST with zero stale-epoch repost loop.
            QCOMPARE(server.paths.size(), 1);

            ListenHistoryStore verify(historyFile.path());
            QVERIFY(verify.isOpen());
            QVERIFY(verify.bindBridgedDeliveries(ledgerFile.path(), dst));
            QCOMPARE(verify.pendingCount(dst), 0);
            QCOMPARE(verify.sentCount(dst), 1);
        }
    }
}

void ListenBrainzMultiDestinationTest::coherentBacklogReadNeverSendsFreshObligationUnderStaleEpoch()
{
    const QByteArray okXml = QByteArrayLiteral(
        R"(<lfm status="ok"><scrobbles accepted="1" ignored="0"><scrobble><ignoredMessage code="0"/></scrobble></scrobbles></lfm>)");
    const QByteArray okJson = QByteArrayLiteral(R"({"status":"ok"})");

    for (const bool lastfm : {false, true}) {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const StoreFile historyFile = StoreFixtureFile::at(dir.filePath(QStringLiteral("history.sqlite")));
        const StoreFile ledgerFile = StoreFixtureFile::at(dir.filePath(QStringLiteral("delivery.sqlite")));
        const QString dst = lastfm ? ListenHistoryStore::LastFm : ListenHistoryStore::ListenBrainz;

        Track skippedTrack = makeTrack(QStringLiteral("CoherentSkipHead"));
        if (lastfm) {
            skippedTrack.durationMs = 10000;
        } else {
            skippedTrack.artistName.clear();
            skippedTrack.albumArtistName.clear();
        }
        const Track oldValidTrack = makeTrack(QStringLiteral("CoherentOldValid"));
        const Track freshPostClearTrack = makeTrack(QStringLiteral("CoherentFreshAfterClear"));

        qint64 skipId = 0;
        qint64 oldValidId = 0;
        {
            ListenHistoryStore seed(historyFile.path());
            QVERIFY(seed.isOpen());
            skipId = seed.recordListen(skippedTrack, 1700001701, {dst});
            oldValidId = seed.recordListen(oldValidTrack, 1700001702, {dst});
            QVERIFY(skipId > 0 && oldValidId > 0);
            ScrobbleDeliveryStore ledger({ledgerFile, ScrobbleDeliveryStore::legacyGeneration});
            QVERIFY(ledger.isOpen());
            QVERIFY(ledger.seedLegacy(skipId, 1700001701, skippedTrack, dst, false));
        }

        HoldingHttpServer server;
        QVERIFY(server.listen(QHostAddress::LocalHost, 0));
        const QString baseUrl = QStringLiteral("http://127.0.0.1:%1").arg(server.serverPort());
        const QString apiRoot = ListenBrainzUrl::normalizeBase(baseUrl).apiRoot;

        LastFmScrobbler fm;
        ListenBrainzScrobbler lb;
        QSignalSpy fmAck(&fm, &LastFmScrobbler::backlogProcessed);
        QSignalSpy lbAck(&lb, &ListenBrainzScrobbler::backlogProcessed);

        // Interleave Clear Pending + fresh listen right after skip settlement
        // and before HTTP POST dispatch: the worker must discard the pre-clear
        // snapshot and send a single coherent POST under the new epoch.
        bool interleaved = false;
        auto runInterleave = [&] {
            if (interleaved) return;
            interleaved = true;
            ListenHistoryStore writer(historyFile.path());
            QVERIFY(writer.isOpen());
            QVERIFY(writer.bindBridgedDeliveries(ledgerFile.path(), dst));
            QCOMPARE(writer.clearPending(dst), 1);
            QVERIFY(writer.recordListen(freshPostClearTrack, 1700001703, {dst}) > 0);
        };

        auto permit = makeScrobblePermit();
        if (lastfm) {
            fm.setApiEndpoint(QUrl(baseUrl + QStringLiteral("/2.0/")));
            connect(&fm, &LastFmScrobbler::backlogProcessed, this, [&](int, int skipped, int) {
                if (skipped > 0) runInterleave();
            }, Qt::DirectConnection);
            fm.configureWithPermit(permit, true, true, QStringLiteral("key"), QStringLiteral("sec"),
                                   QStringLiteral("sk"), historyFile, {ledgerFile, {}, true});
        } else {
            connect(&lb, &ListenBrainzScrobbler::backlogProcessed, this,
                    [&](const QString &, int, int skipped, int) {
                if (skipped > 0) runInterleave();
            }, Qt::DirectConnection);
            lb.configureWithPermit(permit, dst, QStringLiteral("LB"), apiRoot, true, true,
                                   QStringLiteral("tok"), historyFile, {ledgerFile, {}, true});
        }

        QVERIFY(interleaved);
        QTRY_COMPARE_WITH_TIMEOUT(server.held.size(), 1, 10000);
        QCOMPARE(server.paths.size(), 1);
        QVERIFY(server.bodies.first().contains("CoherentFreshAfterClear"));
        QVERIFY(!server.bodies.first().contains("CoherentOldValid"));

        if (lastfm) server.releaseOne(200, "application/xml", okXml);
        else server.releaseOne(200, "application/json", okJson);

        QTRY_COMPARE_WITH_TIMEOUT(lastfm ? fmAck.count() : lbAck.count(), 2, 10000);
        QTest::qWait(150);
        // Settled on the first POST without stale-epoch discard or duplicate upload.
        QCOMPARE(server.paths.size(), 1);

        ListenHistoryStore verify(historyFile.path());
        QVERIFY(verify.isOpen());
        QVERIFY(verify.bindBridgedDeliveries(ledgerFile.path(), dst));
        QCOMPARE(verify.pendingCount(dst), 0);
        QCOMPARE(verify.sentCount(dst), 2);
    }
}

void ListenBrainzMultiDestinationTest::listenBrainzSubmissionClientVersionUsesSchemaInteger()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const StoreFile historyFile = StoreFixtureFile::at(dir.filePath(QStringLiteral("history.sqlite")));
    const QString dst = ListenHistoryStore::ListenBrainz;

    ListenHistoryStore store(historyFile.path());
    QVERIFY(store.isOpen());
    QVERIFY(store.recordListen(makeTrack(QStringLiteral("SchemaVersionCheck")), 1700001801, {dst}) > 0);

    HoldingHttpServer server;
    QVERIFY(server.listen(QHostAddress::LocalHost, 0));
    const QString baseUrl = QStringLiteral("http://127.0.0.1:%1").arg(server.serverPort());
    const QString apiRoot = ListenBrainzUrl::normalizeBase(baseUrl).apiRoot;

    ListenBrainzScrobbler lb;
    lb.configure(dst, QStringLiteral("LB"), apiRoot, true, true, QStringLiteral("tok"), historyFile);

    QTRY_COMPARE_WITH_TIMEOUT(server.held.size(), 1, 10000);
    const QJsonDocument doc = QJsonDocument::fromJson(server.bodies.first());
    QVERIFY(doc.isObject());
    const QJsonArray payload = doc.object().value(QStringLiteral("payload")).toArray();
    QCOMPARE(payload.size(), 1);
    const QJsonObject additionalInfo =
        payload.first().toObject().value(QStringLiteral("track_metadata")).toObject()
            .value(QStringLiteral("additional_info")).toObject();
    QCOMPARE(additionalInfo.value(QStringLiteral("media_player")).toString(), QStringLiteral("muzaiten"));
    QCOMPARE(additionalInfo.value(QStringLiteral("submission_client")).toString(), QStringLiteral("muzaiten"));
    const QString version = additionalInfo.value(QStringLiteral("submission_client_version")).toString();
    QCOMPARE(version, QString::number(ListenBrainzScrobbler::kPayloadSchemaVersion));
    QCOMPARE(version, QStringLiteral("1"));
    QVERIFY(!version.contains(QLatin1Char('.')));

    server.releaseOne(200, "application/json", QByteArrayLiteral(R"({"status":"ok"})"));
    QTRY_COMPARE_WITH_TIMEOUT(store.pendingCount(dst), 0, 10000);
}

QTEST_MAIN(ListenBrainzMultiDestinationTest)
#include "test_listenbrainz_multi_destination.moc"

#include "core/MediaRef.h"
#include "core/PlaybackTiming.h"
#include "core/StreamRepresentation.h"
#include "core/TimingHistory.h"
#include "playback/GStreamerPlaybackBackend.h"
#include "playback/HostStreamFetcher.h"
#include "playback/OpeningCache.h"
#include "playback/PlaybackProfileJson.h"
#include "playback/StreamByteBuffer.h"
#include "playback/StreamWatermarks.h"
#include "player/PlayerCore.h"

#include <QCoreApplication>
#include <QDataStream>
#include <QDateTime>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMutex>
#include <QProcess>
#include <QRegularExpression>
#include <QScopeGuard>
#include <QSignalSpy>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTemporaryDir>
#include <QTimer>
#include <QUrl>
#include <QtTest/QtTest>

#include <gst/app/gstappsrc.h>
#include <gst/gst.h>

#include <algorithm>
#include <cmath>
#include <cstring>

using namespace Qt::StringLiterals;

namespace {

QByteArray makeWebmOpusBytes(int durationSeconds, bool withCues)
{
    QStringList args{u"-nostdin"_s, u"-y"_s, u"-v"_s, u"error"_s,
                     u"-f"_s, u"lavfi"_s, u"-i"_s,
                     QStringLiteral("sine=frequency=440:duration=%1").arg(durationSeconds),
                     u"-c:a"_s, u"libopus"_s, u"-b:a"_s, u"96k"_s};
    QProcess proc;
    proc.setStandardInputFile(QProcess::nullDevice());
    if (!withCues) {
        args << u"-f"_s << u"webm"_s << u"pipe:1"_s;
        proc.start(u"ffmpeg"_s, args);
        if (!proc.waitForFinished(30000) || proc.exitStatus() != QProcess::NormalExit || proc.exitCode() != 0) {
            return {};
        }
        return proc.readAllStandardOutput();
    }
    QTemporaryDir dir;
    if (!dir.isValid()) return {};
    const QString outPath = dir.filePath(u"out.webm"_s);
    args << u"-f"_s << u"webm"_s << outPath;
    proc.start(u"ffmpeg"_s, args);
    if (!proc.waitForFinished(30000) || proc.exitStatus() != QProcess::NormalExit || proc.exitCode() != 0) {
        return {};
    }
    QFile f(outPath);
    return f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray{};
}

QByteArray makeDashMp4Bytes(int durationSeconds)
{
    QTemporaryDir dir;
    if (!dir.isValid()) return {};
    const QString outPath = dir.filePath(u"dash.m4a"_s);
    QProcess proc;
    proc.setStandardInputFile(QProcess::nullDevice());
    proc.start(u"ffmpeg"_s, {
        u"-nostdin"_s, u"-y"_s, u"-v"_s, u"error"_s,
        u"-f"_s, u"lavfi"_s, u"-i"_s,
        QStringLiteral("anoisesrc=d=%1:c=pink:r=44100").arg(durationSeconds),
        u"-c:a"_s, u"aac"_s, u"-b:a"_s, u"256k"_s,
        u"-movflags"_s, u"+dash+frag_keyframe+empty_moov"_s,
        u"-frag_duration"_s, u"5000000"_s,
        u"-f"_s, u"mp4"_s, outPath,
    });
    if (!proc.waitForFinished(30000) || proc.exitStatus() != QProcess::NormalExit || proc.exitCode() != 0) {
        return {};
    }
    QFile f(outPath);
    return f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray{};
}

QByteArray makeToneWavBytes(double frequencyHz, int durationMs, quint32 sampleRate = 8000,
                            quint16 channels = 1, quint16 bitsPerSample = 16)
{
    const quint32 sampleCount = sampleRate * static_cast<quint32>(durationMs) / 1000;
    const quint32 dataBytes = sampleCount * channels * (bitsPerSample / 8);
    QByteArray out;
    out.reserve(static_cast<qsizetype>(44 + dataBytes));
    QDataStream stream(&out, QIODevice::WriteOnly);
    stream.setByteOrder(QDataStream::LittleEndian);
    stream.writeRawData("RIFF", 4);
    stream << quint32{36 + dataBytes};
    stream.writeRawData("WAVEfmt ", 8);
    stream << quint32{16} << quint16{1} << channels << sampleRate;
    stream << quint32{sampleRate * channels * (bitsPerSample / 8)};
    stream << static_cast<quint16>(channels * (bitsPerSample / 8)) << bitsPerSample;
    stream.writeRawData("data", 4);
    stream << dataBytes;

    constexpr double tau = 6.2831853071795864769;
    for (quint32 i = 0; i < sampleCount; ++i) {
        const double phase = tau * frequencyHz * static_cast<double>(i) / static_cast<double>(sampleRate);
        const qint16 sample = static_cast<qint16>(std::sin(phase) * 12000.0);
        for (quint16 ch = 0; ch < channels; ++ch) {
            stream << sample;
        }
    }
    return out;
}

bool hasTimingStage(quint64 attempt, QStringView stage, std::optional<bool> expectedOk = std::nullopt)
{
    const auto plays = TimingHistory::instance().playback(
        QString::fromLatin1(PlaybackTiming::attemptToken(attempt)), false)
        .value(QStringLiteral("plays")).toArray();
    if (plays.isEmpty()) return false;
    for (const auto &row : plays.first().toObject().value(QStringLiteral("rows")).toArray()) {
        const auto obj = row.toObject();
        if (obj.value(QStringLiteral("stage")).toString() == stage) {
            if (!expectedOk.has_value() || obj.value(QStringLiteral("ok")).toBool() == *expectedOk) {
                return true;
            }
        }
    }
    return false;
}

struct TrackedResolver final : MediaResolver {
    QUrl currentUrl;
    QUrl revalidateUrl;
    StreamRepresentation representation;
    std::optional<StreamRepresentation> revalidateRepresentation;
    QString deliveryKind = QStringLiteral("loopback-gateway");
    int bitrateKbps = 0;
    qint64 durationMs = 0;
    bool requireAdmission = false;
    bool holdAdmission = false;
    AdmissionDone admission;
    int admissions = 0;
    int resolutions = 0;
    int activeReads = 0;
    int totalBegunReads = 0;
    int totalEndedReads = 0;
    QStringList issuedLeases;
    QStringList releasedLeases;
    QVector<ResolvePurpose> purposes;
    bool allowBootRoute = false;
    LeaseInvalidated invalidateCb;

    std::optional<ServiceRouteResult> trackRoute(const Track &track,
        ServiceRoutingTable::TrackUse = ServiceRoutingTable::TrackUse::Playback) const override
    {
        if (!allowBootRoute) return std::nullopt;
        ServiceRouteResult route;
        route.status = ServiceRouteResult::Status::Routed;
        route.extensionId = QStringLiteral("example.fetcher");
        route.connectionId = QStringLiteral("acct-1");
        route.uri = track.path;
        return route;
    }

    void setLeaseInvalidatedCallback(LeaseInvalidated cb) override { invalidateCb = std::move(cb); }

    Async::RequestId resolve(const Track &track, ResolvePurpose purpose, Done done) override
    {
        purposes.append(purpose);
        const auto id = static_cast<Async::RequestId>(++resolutions);
        PlayableSource source;
        source.url = (purpose == ResolvePurpose::Revalidate && !revalidateUrl.isEmpty())
            ? revalidateUrl : currentUrl;
        source.local = false;
        source.deliveryKind = deliveryKind;
        source.extensionId = QStringLiteral("example.fetcher");
        source.expiresAtMs = QDateTime::currentMSecsSinceEpoch() + 60000;
        source.representation = purpose == ResolvePurpose::Revalidate && revalidateRepresentation
            ? *revalidateRepresentation : representation;
        source.actualRendition.bitrateKbps = bitrateKbps;
        source.metadata.durationMs = durationMs;
        const QString leaseId = QStringLiteral("lease-%1").arg(id);
        source.lease = {source.extensionId, leaseId, track.queueOccurrenceId,
                        QStringLiteral("acct-1"), 1, 1, source.expiresAtMs};
        source.connectionId = QStringLiteral("acct-1");
        source.connectionGeneration = 1;
        source.processGeneration = 1;
        issuedLeases.append(leaseId);
        done({id, 0, Async::Status::Ok, source, {}});
        return id;
    }

    void cancel(Async::RequestId) override {}

    void releaseLease(const MediaLease &lease) override
    {
        if (lease.valid()) releasedLeases.append(lease.leaseId);
    }

    std::optional<quint64> beginRead(const PlayableSource &, bool) override
    {
        ++activeReads;
        return static_cast<quint64>(++totalBegunReads);
    }

    void endRead(const QString &, quint64) override
    {
        --activeReads;
        ++totalEndedReads;
    }

    bool requiresPlaybackAdmission(const Track &) const override { return requireAdmission; }
    void admitPlayback(const PlaybackSessionEvent &, AdmissionDone done) override
    {
        ++admissions;
        if (holdAdmission) admission = std::move(done);
        else done(true, {});
    }
};

} // namespace

class HostStreamFetcherTest final : public QObject {
    Q_OBJECT

private slots:
    void canceledReaderReleasesCapacityAfterClose()
    {
        QTcpServer server;
        QVERIFY(server.listen(QHostAddress::LocalHost));
        std::atomic<int> closed{-1};
        std::shared_ptr<HostStreamSession> session;
        HostStreamFetcher fetcher;
        NetworkStreamRequest request;
        request.url = QUrl(QStringLiteral("http://127.0.0.1:%1/held").arg(server.serverPort()));
        request.readFinished = [&] { closed.store(session->readerOpen() ? 0 : 1); };
        session = fetcher.open(std::move(request));
        QTRY_VERIFY(server.hasPendingConnections());
        QVERIFY(session->readerOpen());
        session->cancel();
        QTRY_COMPARE(closed.load(), 1);
    }

    void openingCacheBudgetPriorityAndPurge()
    {
        OpeningCache cache(12);
        cache.put(u"spec"_s, QByteArray(4, 's'), u"ext"_s, u"one"_s, u"ls"_s,
                  OpeningCache::Priority::Speculative);
        cache.put(u"prev"_s, QByteArray(4, 'p'), u"ext"_s, u"one"_s, u"lp"_s,
                  OpeningCache::Priority::Previous);
        cache.put(u"next"_s, QByteArray(4, 'n'), u"ext"_s, u"one"_s, u"ln"_s,
                  OpeningCache::Priority::Next);
        QCOMPARE(cache.usedBytes(), 12);
        cache.put(u"current"_s, QByteArray(4, 'c'), u"ext"_s, u"one"_s, u"lc"_s,
                  OpeningCache::Priority::Current);
        QVERIFY(!cache.get(u"spec"_s));
        QVERIFY(cache.get(u"prev"_s));
        QVERIFY(cache.get(u"next"_s));
        QVERIFY(cache.get(u"current"_s));
        cache.setBudgetBytes(8);
        QVERIFY(!cache.get(u"prev"_s));
        QCOMPARE(cache.usedBytes(), 8);
        cache.purge(u"ext"_s, u"one"_s, u"ln"_s);
        QVERIFY(!cache.get(u"next"_s));
        QCOMPARE(cache.usedBytes(), 4);
        cache.put(u"other"_s, QByteArray(4, 'o'), u"ext"_s, u"two"_s, u"lo"_s,
                  OpeningCache::Priority::Speculative);
        cache.purge(u"ext"_s, u"one"_s);
        QCOMPARE(cache.usedBytes(), 4);
        QVERIFY(cache.get(u"other"_s));
        cache.purge(u"ext"_s);
        QCOMPARE(cache.usedBytes(), 0);
        QCOMPARE(cache.entryCount(), 0);
    }

    void preparedSequentialReaderIsAdopted()
    {
        const QByteArray wav = makeToneWavBytes(440.0, 20000);
        QTcpServer server;
        QVERIFY(server.listen(QHostAddress::LocalHost));
        int requests = 0;
        QTcpSocket *held = nullptr;
        connect(&server, &QTcpServer::newConnection, &server, [&] {
            auto *socket = server.nextPendingConnection();
            connect(socket, &QTcpSocket::disconnected, socket, &QObject::deleteLater);
            connect(socket, &QTcpSocket::readyRead, socket, [&, socket] {
                if (!socket->peek(4096).contains("\r\n\r\n")) return;
                socket->readAll();
                ++requests;
                if (requests == 1) held = socket;
                socket->write("HTTP/1.1 200 OK\r\nContent-Type: audio/wav\r\nContent-Length: "
                              + QByteArray::number(wav.size()) + "\r\nConnection: keep-alive\r\n\r\n"
                              + wav.left(12 * 16000 + 44));
                socket->flush();
            });
        });

        GStreamerPlaybackBackend backend;
        backend.setStreamFetcherModeOverride(StreamFetcherMode::Host);
        backend.setServiceSourceCheck([](const QUrl &) { return true; });
        const QUrl url(u"http://127.0.0.1:"_s + QString::number(server.serverPort()) + u"/seq"_s);
        PlaybackBackend::ServiceStreamInfo info;
        info.deliveryKind = u"loopback-gateway"_s;
        info.openingKey = u"seq-reader"_s;
        info.extensionId = u"example.fetcher"_s;
        info.connectionId = u"acct-1"_s;
        info.bitrateKbps = 128;
        info.durationMs = 20000;
        backend.prepareServiceOpening(url, info, false);
        QTRY_VERIFY_WITH_TIMEOUT(backend.preparedServiceOpeningUsable(url), 3000);
        QTRY_VERIFY_WITH_TIMEOUT(backend.serviceOpeningCacheBytes() > 100000, 3000);
        QCOMPARE(requests, 1);
        QVERIFY(held && held->state() == QAbstractSocket::ConnectedState);

        QElapsedTimer elapsed;
        elapsed.start();
        backend.setSourceIdentity(MediaRef{u"example.fetcher"_s, u"seq"_s}.toUri(), url);
        backend.setServiceStreamInfo(url, info);
        backend.play(url);
        QTRY_VERIFY_WITH_TIMEOUT(backend.position() >= 100, 2500);
        QVERIFY2(elapsed.elapsed() < 1000, "Prepared reader took too long to render");
        QCOMPARE(requests, 1);
        backend.stop();
    }

    void closedSequentialReaderIsNotAdopted()
    {
        const QByteArray wav = makeToneWavBytes(440.0, 20000);
        QTcpServer server;
        QVERIFY(server.listen(QHostAddress::LocalHost));
        int requests = 0;
        connect(&server, &QTcpServer::newConnection, &server, [&] {
            auto *socket = server.nextPendingConnection();
            connect(socket, &QTcpSocket::disconnected, socket, &QObject::deleteLater);
            connect(socket, &QTcpSocket::readyRead, socket, [&, socket] {
                if (!socket->peek(4096).contains("\r\n\r\n")) return;
                socket->readAll();
                ++requests;
                socket->write("HTTP/1.1 200 OK\r\nContent-Type: audio/wav\r\nContent-Length: "
                              + QByteArray::number(wav.size()) + "\r\nConnection: close\r\n\r\n"
                              + wav.left(4 * 16000 + 44));
                socket->disconnectFromHost();
            });
        });
        GStreamerPlaybackBackend backend;
        backend.setStreamFetcherModeOverride(StreamFetcherMode::Host);
        backend.setServiceSourceCheck([](const QUrl &) { return true; });
        const QUrl url(u"http://127.0.0.1:"_s + QString::number(server.serverPort()) + u"/seq"_s);
        PlaybackBackend::ServiceStreamInfo info;
        info.deliveryKind = u"loopback-gateway"_s;
        info.openingKey = u"closed-reader"_s;
        info.extensionId = u"example.fetcher"_s;
        info.bitrateKbps = 128;
        backend.prepareServiceOpening(url, info, false);
        QTRY_COMPARE_WITH_TIMEOUT(requests, 1, 3000);
        QTRY_VERIFY_WITH_TIMEOUT(!backend.preparedServiceOpeningUsable(url), 3000);
        backend.setSourceIdentity(MediaRef{u"example.fetcher"_s, u"seq"_s}.toUri(), url);
        backend.setServiceStreamInfo(url, info);
        backend.play(url);
        QTRY_VERIFY_WITH_TIMEOUT(requests >= 2, 3000);
        backend.stop();
    }

    void rangedOpeningCacheJoinsOnlyMatchingValidator()
    {
        for (const bool mismatch : {false, true}) {
            const QByteArray wav = makeToneWavBytes(440.0, 20000);
            QTcpServer server;
            QVERIFY(server.listen(QHostAddress::LocalHost));
            int initialRequests = 0;
            int rangeRequests = 0;
            qint64 continuationStart = -1;
            connect(&server, &QTcpServer::newConnection, &server, [&] {
                auto *socket = server.nextPendingConnection();
                connect(socket, &QTcpSocket::disconnected, socket, &QObject::deleteLater);
                connect(socket, &QTcpSocket::readyRead, socket, [&, socket] {
                    if (!socket->peek(4096).contains("\r\n\r\n")) return;
                    const QByteArray request = socket->readAll();
                    const QRegularExpression rangeRe(u"Range: bytes=(\\d+)-"_s,
                                                     QRegularExpression::CaseInsensitiveOption);
                    const auto match = rangeRe.match(QString::fromLatin1(request));
                    if (!match.hasMatch()) {
                        ++initialRequests;
                        socket->write("HTTP/1.1 200 OK\r\nContent-Type: audio/wav\r\nETag: \"v1\"\r\n"
                                      "Accept-Ranges: bytes\r\nContent-Length: "
                                      + QByteArray::number(wav.size()) + "\r\nConnection: keep-alive\r\n\r\n"
                                      + wav.left(12 * 16000 + 44));
                        socket->flush();
                        return;
                    }
                    ++rangeRequests;
                    continuationStart = match.captured(1).toLongLong();
                    const QByteArray remainder = wav.mid(continuationStart);
                    socket->write("HTTP/1.1 206 Partial Content\r\nContent-Type: audio/wav\r\nETag: "
                                  + QByteArray(mismatch ? "\"other\"" : "\"v1\"")
                                  + "\r\nAccept-Ranges: bytes\r\nContent-Range: bytes "
                                  + QByteArray::number(continuationStart) + "-"
                                  + QByteArray::number(wav.size() - 1) + "/"
                                  + QByteArray::number(wav.size()) + "\r\nContent-Length: "
                                  + QByteArray::number(remainder.size()) + "\r\nConnection: close\r\n\r\n"
                                  + remainder);
                    socket->disconnectFromHost();
                });
            });

            GStreamerPlaybackBackend backend;
            backend.setStreamFetcherModeOverride(StreamFetcherMode::Host);
            backend.setServiceSourceCheck([](const QUrl &) { return true; });
            const QUrl url(u"http://127.0.0.1:"_s + QString::number(server.serverPort()) + u"/range"_s);
            PlaybackBackend::ServiceStreamInfo info;
            info.deliveryKind = u"loopback-gateway"_s;
            info.openingKey = u"ranged-validator"_s;
            info.extensionId = u"example.fetcher"_s;
            info.connectionId = u"acct-1"_s;
            info.bitrateKbps = 128;
            info.durationMs = 20000;
            info.representation.mode = StreamRepresentation::Mode::Ranged;
            info.representation.contentLength = wav.size();
            info.representation.etag = u"\"v1\""_s;
            backend.prepareServiceOpening(url, info, false);
            QTRY_VERIFY_WITH_TIMEOUT(backend.serviceOpeningCacheBytes() > 100000, 3000);
            backend.discardPreparedServiceOpening();
            QSignalSpy blocked(&backend, &PlaybackBackend::serviceSourceOpenBlocked);
            backend.setSourceIdentity(MediaRef{u"example.fetcher"_s, u"range"_s}.toUri(), url);
            backend.setServiceStreamInfo(url, info);
            backend.play(url);
            QTRY_COMPARE_WITH_TIMEOUT(rangeRequests, 1, 3000);
            QCOMPARE(initialRequests, 1);
            QVERIFY(continuationStart > 100000 && continuationStart < wav.size());
            if (mismatch) {
                QTRY_VERIFY_WITH_TIMEOUT(!blocked.isEmpty(), 3000);
                QCOMPARE(backend.serviceOpeningCacheBytes(), 0);
            } else {
                QTRY_VERIFY_WITH_TIMEOUT(backend.position() >= 100, 3000);
                QVERIFY(blocked.isEmpty());
            }
            backend.stop();
        }
    }

    void nextTrackUsesPreparedOpeningWithoutAnotherResolve()
    {
        const QByteArray wav = makeToneWavBytes(440.0, 20000);
        QTcpServer server;
        QVERIFY(server.listen(QHostAddress::LocalHost));
        int requests = 0;
        connect(&server, &QTcpServer::newConnection, &server, [&] {
            auto *socket = server.nextPendingConnection();
            connect(socket, &QTcpSocket::disconnected, socket, &QObject::deleteLater);
            connect(socket, &QTcpSocket::readyRead, socket, [&, socket] {
                if (!socket->peek(4096).contains("\r\n\r\n")) return;
                socket->readAll();
                ++requests;
                socket->write("HTTP/1.1 200 OK\r\nContent-Type: audio/wav\r\nContent-Length: "
                              + QByteArray::number(wav.size()) + "\r\nConnection: keep-alive\r\n\r\n"
                              + wav.left(12 * 16000 + 44));
                socket->flush();
            });
        });
        TrackedResolver resolver;
        resolver.currentUrl = QUrl(u"http://127.0.0.1:"_s + QString::number(server.serverPort()) + u"/stream"_s);
        resolver.representation.mode = StreamRepresentation::Mode::Sequential;
        resolver.bitrateKbps = 128;
        resolver.durationMs = 20000;
        auto *backend = new GStreamerPlaybackBackend;
        backend->setStreamFetcherModeOverride(StreamFetcherMode::Host);
        PlayerCore player(backend);
        player.setMediaResolver(&resolver);
        Track first, next;
        first.path = MediaRef{u"example.fetcher"_s, u"one"_s}.toUri();
        next.path = MediaRef{u"example.fetcher"_s, u"two"_s}.toUri();
        player.resetQueue({first, next});
        QSignalSpy rendered(backend, &PlaybackBackend::firstAudioRendered);
        player.playAt(0);
        QTRY_VERIFY_WITH_TIMEOUT(!rendered.isEmpty(), 3000);
        QTRY_COMPARE_WITH_TIMEOUT(resolver.resolutions, 2, 3000);
        QCOMPARE(resolver.purposes.at(1), ResolvePurpose::PrepareNext);
        QTRY_VERIFY_WITH_TIMEOUT(backend->preparedServiceOpeningUsable(resolver.currentUrl), 3000);
        QCOMPARE(requests, 2);
        const int priorRenderCount = rendered.size();
        QElapsedTimer elapsed;
        elapsed.start();
        player.next();
        QTRY_VERIFY_WITH_TIMEOUT(rendered.size() > priorRenderCount, 3000);
        QCOMPARE(player.queueIndex(), 1);
        QCOMPARE(resolver.resolutions, 2);
        QCOMPARE(requests, 2);
        QVERIFY2(elapsed.elapsed() < 500, "Prepared successor missed the first-audio floor");
        player.stop();
        QTRY_COMPARE(resolver.activeReads, 0);
    }

    void bootPrefetchIsConsumedOrReleasedByPlay_data()
    {
        QTest::addColumn<bool>("sameTrack");
        QTest::addColumn<bool>("restorePaused");
        QTest::newRow("play current") << true << false;
        QTest::newRow("play other") << false << false;
        QTest::newRow("restore paused") << true << true;
    }

    void bootPrefetchIsConsumedOrReleasedByPlay()
    {
        QFETCH(bool, sameTrack);
        QFETCH(bool, restorePaused);
        const QByteArray wav = makeToneWavBytes(440.0, 20000);
        QTcpServer server;
        QVERIFY(server.listen(QHostAddress::LocalHost));
        int requests = 0;
        connect(&server, &QTcpServer::newConnection, &server, [&] {
            auto *socket = server.nextPendingConnection();
            connect(socket, &QTcpSocket::disconnected, socket, &QObject::deleteLater);
            connect(socket, &QTcpSocket::readyRead, socket, [&, socket] {
                if (!socket->peek(4096).contains("\r\n\r\n")) return;
                socket->readAll();
                ++requests;
                socket->write("HTTP/1.1 200 OK\r\nContent-Type: audio/wav\r\nContent-Length: "
                              + QByteArray::number(wav.size()) + "\r\nConnection: keep-alive\r\n\r\n"
                              + wav.left(12 * 16000 + 44));
                socket->flush();
            });
        });
        const QUrl url(u"http://127.0.0.1:"_s + QString::number(server.serverPort()) + u"/boot"_s);
        const auto makeTrack = [](QString item) {
            Track track;
            track.path = MediaRef{u"example.fetcher"_s, std::move(item)}.toUri();
            return track;
        };
        TrackedResolver resolver;
        resolver.currentUrl = url;
        resolver.bitrateKbps = 128;
        resolver.durationMs = 20000;
        resolver.allowBootRoute = true;
        resolver.requireAdmission = restorePaused;
        resolver.holdAdmission = restorePaused;
        auto *backend = new GStreamerPlaybackBackend;
        backend->setStreamFetcherModeOverride(StreamFetcherMode::Host);
        PlayerCore player(backend);
        player.setMediaResolver(&resolver);
        const Track first = makeTrack(u"one"_s);
        const Track other = makeTrack(u"other"_s);
        if (sameTrack) player.resetQueue({first}, 0);
        else player.resetQueue({first, other}, 0);
        player.presentTrack(player.queue().at(0));
        player.armBootPrefetchForRestoredCurrent();
        QTRY_COMPARE_WITH_TIMEOUT(resolver.resolutions, 1, 3000);
        QCOMPARE(resolver.purposes.at(0), ResolvePurpose::Prefetch);
        QTRY_VERIFY_WITH_TIMEOUT(backend->preparedServiceOpeningUsable(url), 3000);
        const int before = requests;
        QElapsedTimer elapsed;
        elapsed.start();
        if (restorePaused) {
            player.restoreServicePaused(0, 3000);
            QTRY_COMPARE(backend->state(), PlaybackBackend::State::Paused);
            QTRY_COMPARE(backend->position(), 3000);
            QCOMPARE(resolver.admissions, 0);
            QCOMPARE(requests, before);
            player.play();
            player.play();
            QCOMPARE(resolver.admissions, 1);
            QVERIFY(resolver.admission);
            QCOMPARE(backend->state(), PlaybackBackend::State::Paused);
            player.pause();
            resolver.admission(true, {});
            QCOMPARE(backend->state(), PlaybackBackend::State::Paused);
            player.play();
            QTRY_VERIFY_WITH_TIMEOUT(backend->position() > 3100, 3000);
            QCOMPARE(resolver.admissions, 1);
        } else {
            player.playAt(sameTrack ? 0 : 1);
            QVERIFY2(elapsed.elapsed() < 300, "An idle prefetch delayed an explicit play");
        }
        if (sameTrack) {
            QTRY_VERIFY_WITH_TIMEOUT(backend->position() >= 100, 3000);
            QCOMPARE(resolver.resolutions, 1);
            // The explicit Pause releases the sink, so its next Play reopens the same lease.
            QCOMPARE(requests, before + (restorePaused ? 1 : 0));
        } else {
            QTRY_VERIFY_WITH_TIMEOUT(resolver.resolutions >= 2, 3000);
            QCOMPARE(resolver.purposes.at(1), ResolvePurpose::Play);
            QVERIFY(resolver.releasedLeases.contains(u"lease-1"_s));
            QTRY_VERIFY_WITH_TIMEOUT(requests > before, 3000);
        }
        player.stop();
        QTRY_COMPARE(resolver.activeReads, 0);
    }

    void rangedBootPrefetchCachesWholeTrackWithinBudget()
    {
        const QByteArray wav = makeToneWavBytes(440.0, 40000);
        QTcpServer server;
        QVERIFY(server.listen(QHostAddress::LocalHost));
        connect(&server, &QTcpServer::newConnection, &server, [&] {
            auto *socket = server.nextPendingConnection();
            connect(socket, &QTcpSocket::disconnected, socket, &QObject::deleteLater);
            connect(socket, &QTcpSocket::readyRead, socket, [&, socket] {
                if (!socket->peek(4096).contains("\r\n\r\n")) return;
                socket->readAll();
                socket->write("HTTP/1.1 200 OK\r\nContent-Type: audio/wav\r\nETag: \"boot\"\r\n"
                              "Content-Length: " + QByteArray::number(wav.size())
                              + "\r\nConnection: close\r\n\r\n" + wav);
                socket->disconnectFromHost();
            });
        });
        GStreamerPlaybackBackend backend;
        backend.setStreamFetcherModeOverride(StreamFetcherMode::Host);
        const QUrl url(u"http://127.0.0.1:"_s + QString::number(server.serverPort()) + u"/boot"_s);
        PlaybackBackend::ServiceStreamInfo info;
        info.deliveryKind = u"loopback-gateway"_s;
        info.openingKey = u"whole-boot"_s;
        info.extensionId = u"example.fetcher"_s;
        info.durationMs = 40000;
        info.bitrateKbps = 128;
        info.representation.mode = StreamRepresentation::Mode::Ranged;
        info.representation.contentLength = wav.size();
        info.representation.etag = u"\"boot\""_s;
        backend.prepareServiceOpening(url, info, true);
        QTRY_COMPARE_WITH_TIMEOUT(backend.serviceOpeningCacheBytes(), qint64(wav.size()), 3000);
        QCOMPARE(backend.serviceOpeningCacheBudgetBytes(), 32LL * 1024 * 1024);
        backend.discardPreparedServiceOpening();
    }

    void closedBootSequentialReaderReResolves()
    {
        const QByteArray wav = makeToneWavBytes(440.0, 20000);
        QTcpServer server;
        QVERIFY(server.listen(QHostAddress::LocalHost));
        int requests = 0;
        connect(&server, &QTcpServer::newConnection, &server, [&] {
            auto *socket = server.nextPendingConnection();
            connect(socket, &QTcpSocket::disconnected, socket, &QObject::deleteLater);
            connect(socket, &QTcpSocket::readyRead, socket, [&, socket] {
                if (!socket->peek(4096).contains("\r\n\r\n")) return;
                socket->readAll();
                ++requests;
                socket->write("HTTP/1.1 200 OK\r\nContent-Type: audio/wav\r\nContent-Length: "
                              + QByteArray::number(wav.size()) + "\r\nConnection: keep-alive\r\n\r\n"
                              + wav.left(12 * 16000 + 44));
                socket->flush();
            });
        });
        TrackedResolver resolver;
        resolver.currentUrl = QUrl(u"http://127.0.0.1:"_s + QString::number(server.serverPort()) + u"/seq"_s);
        resolver.allowBootRoute = true;
        resolver.bitrateKbps = 128;
        resolver.durationMs = 20000;
        auto *backend = new GStreamerPlaybackBackend;
        backend->setStreamFetcherModeOverride(StreamFetcherMode::Host);
        PlayerCore player(backend);
        player.setMediaResolver(&resolver);
        Track track;
        track.path = MediaRef{u"example.fetcher"_s, u"boot-seq"_s}.toUri();
        player.resetQueue({track}, 0);
        player.presentTrack(player.queue().at(0));
        player.armBootPrefetchForRestoredCurrent();
        QTRY_VERIFY_WITH_TIMEOUT(backend->preparedServiceOpeningUsable(resolver.currentUrl), 3000);
        backend->discardPreparedServiceOpening();
        QVERIFY(!backend->preparedServiceOpeningUsable(resolver.currentUrl));
        player.playAt(0);
        QTRY_COMPARE_WITH_TIMEOUT(resolver.resolutions, 2, 3000);
        QCOMPARE(resolver.purposes, (QVector<ResolvePurpose>{ResolvePurpose::Prefetch, ResolvePurpose::Play}));
        QTRY_VERIFY_WITH_TIMEOUT(requests >= 2, 3000);
        player.stop();
        QTRY_COMPARE(resolver.activeReads, 0);
    }

    void cachedRangedMismatchReResolvesFreshStream()
    {
        const QByteArray wav = makeToneWavBytes(440.0, 20000);
        QTcpServer server;
        QVERIFY(server.listen(QHostAddress::LocalHost));
        int oldInitial = 0, oldRanges = 0, freshInitial = 0;
        connect(&server, &QTcpServer::newConnection, &server, [&] {
            auto *socket = server.nextPendingConnection();
            connect(socket, &QTcpSocket::disconnected, socket, &QObject::deleteLater);
            connect(socket, &QTcpSocket::readyRead, socket, [&, socket] {
                if (!socket->peek(4096).contains("\r\n\r\n")) return;
                const QByteArray request = socket->readAll();
                const bool fresh = request.contains("GET /fresh ");
                const QRegularExpression rangeRe(u"Range: bytes=(\\d+)-"_s,
                                                 QRegularExpression::CaseInsensitiveOption);
                const auto match = rangeRe.match(QString::fromLatin1(request));
                if (fresh) {
                    ++freshInitial;
                    socket->write("HTTP/1.1 200 OK\r\nContent-Type: audio/wav\r\nETag: \"v2\"\r\n"
                                  "Content-Length: " + QByteArray::number(wav.size())
                                  + "\r\nConnection: close\r\n\r\n" + wav);
                    socket->disconnectFromHost();
                } else if (match.hasMatch()) {
                    ++oldRanges;
                    const qint64 start = match.captured(1).toLongLong();
                    socket->write("HTTP/1.1 206 Partial Content\r\nContent-Type: audio/wav\r\n"
                                  "ETag: \"v2\"\r\nContent-Range: bytes " + QByteArray::number(start)
                                  + "-" + QByteArray::number(wav.size() - 1) + "/"
                                  + QByteArray::number(wav.size()) + "\r\nContent-Length: "
                                  + QByteArray::number(wav.size() - start) + "\r\nConnection: close\r\n\r\n"
                                  + wav.mid(start));
                    socket->disconnectFromHost();
                } else {
                    ++oldInitial;
                    socket->write("HTTP/1.1 200 OK\r\nContent-Type: audio/wav\r\nETag: \"v1\"\r\n"
                                  "Content-Length: " + QByteArray::number(wav.size())
                                  + "\r\nConnection: keep-alive\r\n\r\n"
                                  + wav.left(12 * 16000 + 44));
                    socket->flush();
                }
            });
        });
        TrackedResolver resolver;
        const QString origin = u"http://127.0.0.1:"_s + QString::number(server.serverPort());
        resolver.currentUrl = QUrl(origin + u"/old"_s);
        resolver.revalidateUrl = QUrl(origin + u"/fresh"_s);
        resolver.allowBootRoute = true;
        resolver.bitrateKbps = 128;
        resolver.durationMs = 20000;
        resolver.representation.mode = StreamRepresentation::Mode::Ranged;
        resolver.representation.contentLength = wav.size();
        resolver.representation.etag = u"\"v1\""_s;
        resolver.revalidateRepresentation = resolver.representation;
        resolver.revalidateRepresentation->etag = u"\"v2\""_s;
        auto *backend = new GStreamerPlaybackBackend;
        backend->setStreamFetcherModeOverride(StreamFetcherMode::Host);
        PlayerCore player(backend);
        player.setMediaResolver(&resolver);
        Track track;
        track.path = MediaRef{u"example.fetcher"_s, u"boot-range"_s}.toUri();
        player.resetQueue({track}, 0);
        player.presentTrack(player.queue().at(0));
        player.armBootPrefetchForRestoredCurrent();
        QTRY_VERIFY_WITH_TIMEOUT(backend->serviceOpeningCacheBytes() > 100000, 3000);
        backend->discardPreparedServiceOpening();
        player.playAt(0);
        QTRY_VERIFY_WITH_TIMEOUT(oldRanges >= 1, 3000);
        QTRY_VERIFY_WITH_TIMEOUT(resolver.resolutions >= 3, 4000);
        QTRY_VERIFY_WITH_TIMEOUT(freshInitial >= 1, 4000);
        QCOMPARE(oldInitial, 1);
        QCOMPARE(resolver.purposes.at(2), ResolvePurpose::Revalidate);
        QCOMPARE(player.activeSource().representation.etag, u"\"v2\""_s);
        player.stop();
        QTRY_COMPARE(resolver.activeReads, 0);
    }

    void initTestCase()
    {
        qputenv("MUZAITEN_DEMO_SILENT_AUDIO", "1");
    }

    void cleanupTestCase()
    {
        qunsetenv("MUZAITEN_DEMO_SILENT_AUDIO");
    }

    void watermarksTimeBasedAndCapacityBounded()
    {
        // Same seconds of playable audio correspond to completely different
        // byte counts at 128 kbps vs 1411 kbps (never fixed byte floors).
        StreamWatermarks lossy;
        lossy.setHandleHint(128, 0, 0, 0, QStringLiteral("mp3"), 0, 0);
        StreamWatermarks lossless;
        lossless.setHandleHint(1411, 0, 0, 0, QStringLiteral("flac"), 0, 0);

        QCOMPARE(lossy.bytesPerSecond(), 16000.0);
        QCOMPARE(lossless.bytesPerSecond(), 176375.0);
        QCOMPARE(lossy.lowWatermarkSec(), lossless.lowWatermarkSec());
        QCOMPARE(lossy.highWatermarkSec(), lossless.highWatermarkSec());

        // 80 KB is 5.0 s at 128 kbps (above low watermark), but only 0.45 s at 1411 kbps (below low watermark).
        QVERIFY(lossy.crossedLowWatermark(80000, false));
        QVERIFY(!lossless.crossedLowWatermark(80000, false));

        // Decoder progress refines bitrate when handle omits bitrate hints.
        StreamWatermarks unknown;
        unknown.observeDecoderProgress(0, 0);
        unknown.observeDecoderProgress(40000, 1000);
        QVERIFY(std::abs(unknown.bytesPerSecond() - 40000.0) < 100.0);

        // WAV header parsing derives exact container byte rate.
        const QByteArray wav = makeToneWavBytes(440.0, 2000, 16000, 2, 16); // 64000 bytes/s
        StreamWatermarks wavWm;
        wavWm.observeWavHeader(wav.left(64));
        QCOMPARE(wavWm.bytesPerSecond(), 64000.0);

        // Jitter and slow drip widen watermarks upward; underrun boosts further.
        const double baseLow = lossy.lowWatermarkSec();
        const double baseHigh = lossy.highWatermarkSec();
        lossy.noteReadResumed(0);
        qint64 t = 0;
        for (int i = 0; i < 12; ++i) {
            t += (i % 2 == 0) ? 40 : 420; // strong jittery drip
            lossy.noteNetworkChunk(2048, t);
        }
        QVERIFY(lossy.jitterSec() > 0.05);
        QVERIFY(lossy.lowWatermarkSec() > baseLow);
        QVERIFY(lossy.highWatermarkSec() > baseHigh);

        const double beforeUnderrunHigh = lossy.highWatermarkSec();
        lossy.noteUnderrun(t + 50);
        QVERIFY(lossy.highWatermarkSec() > beforeUnderrunHigh);

        // Tight capacity budget clamps watermarks so the buffer never deadlocks.
        StreamWatermarks::Config tightCfg;
        tightCfg.capacityBytes = 256 * 1024; // 256 KiB (~1.45 s at 1411 kbps)
        StreamWatermarks tight(tightCfg);
        tight.setHandleHint(1411, 0, 0, 0, QStringLiteral("flac"), 0, 0);
        QVERIFY(tight.highWatermarkSec() < tight.capacitySeconds());
        QVERIFY(tight.lowWatermarkSec() < tight.highWatermarkSec());

        // StreamByteBuffer strictly respects capacity, dynamic growth, eviction, and opening snapshot.
        StreamByteBuffer buf(32 * 1024);
        QCOMPARE(buf.storedBytes(), 0);
        const QByteArray a(16 * 1024, 'A');
        const QByteArray b(16 * 1024, 'B');
        const QByteArray c(16 * 1024, 'C');
        QCOMPARE(buf.append(a), a.size());
        QCOMPARE(buf.append(b), b.size());
        // Unread bytes cannot be evicted; append returns 0 at capacity.
        QCOMPARE(buf.append(c), 0);
        QCOMPARE(buf.storedBytes(), 32 * 1024);
        QCOMPARE(buf.snapshotOpening(8), QByteArray(8, 'A'));
        // Consume 'a', making it evictable behind readOffset.
        qint64 off = -1;
        QCOMPARE(buf.read(16 * 1024, &off), a);
        QCOMPARE(off, 0);
        // Seeking back to 0 still works while 'a' is retained.
        QVERIFY(buf.seekWithinBuffer(0));
        QCOMPARE(buf.read(16 * 1024, &off), a);
        // Now appending 'c' evicts 'a' behind readOffset while keeping 'b' intact.
        QCOMPARE(buf.append(c), c.size());
        QCOMPARE(buf.storedBytes(), 32 * 1024);
        QCOMPARE(buf.windowStart(), 16 * 1024);
        QVERIFY(!buf.canSeekWithinBuffer(0));
        QCOMPARE(buf.read(16 * 1024, &off), b);
        QCOMPARE(off, 16 * 1024);
        QCOMPARE(buf.read(16 * 1024, &off), c);
        QCOMPARE(off, 32 * 1024);
    }

    void watermarkBehaviorUnderDrip()
    {
        // 15 s of 8 kHz 16-bit mono WAV = 16000 bytes/s (~240 KB total).
        const QByteArray wav = makeToneWavBytes(440.0, 15000);
        QTcpServer server;
        QVERIFY(server.listen(QHostAddress::LocalHost));

        connect(&server, &QTcpServer::newConnection, &server, [&] {
            auto *socket = server.nextPendingConnection();
            connect(socket, &QTcpSocket::disconnected, socket, &QObject::deleteLater);
            connect(socket, &QTcpSocket::readyRead, socket, [&, socket] {
                if (!socket->peek(4096).contains("\r\n\r\n")) return;
                socket->readAll();
                socket->write("HTTP/1.1 200 OK\r\nContent-Type: audio/wav\r\nContent-Length: "
                              + QByteArray::number(wav.size()) + "\r\nConnection: close\r\n\r\n");
                // Deliver immediately enough for preroll (4 KiB), then drip with jittery gaps.
                socket->write(wav.left(4096));
                socket->flush();
                auto offset = std::make_shared<qsizetype>(4096);
                auto step = std::make_shared<int>(0);
                auto *timer = new QTimer(socket);
                timer->setSingleShot(true);
                connect(timer, &QTimer::timeout, socket, [socket, wav, offset, step, timer]() {
                    if (socket->state() != QAbstractSocket::ConnectedState || *offset >= wav.size()) {
                        socket->disconnectFromHost();
                        return;
                    }
                    const qsizetype chunk = std::min<qsizetype>(8192, wav.size() - *offset);
                    socket->write(wav.mid(*offset, chunk));
                    socket->flush();
                    *offset += chunk;
                    ++(*step);
                    // Alternating short/long intervals create measurable delivery jitter while staying above realtime.
                    const int delayMs = (*step % 2 == 0) ? 15 : 140;
                    timer->start(delayMs);
                });
                timer->start(40);
            });
        });

        const bool previousCollecting = PlaybackTiming::collecting;
        PlaybackTiming::collecting = true;
        const auto restoreCollecting = qScopeGuard([previousCollecting] {
            PlaybackTiming::collecting = previousCollecting;
        });

        GStreamerPlaybackBackend backend;
        backend.setStreamFetcherModeOverride(StreamFetcherMode::Host);
        // Tight 128 KiB buffer capacity (~8 s of 16 KB/s WAV) proves capacity bounding and high-watermark pause.
        backend.setStreamBufferCapacityOverride(128 * 1024);
        backend.setServiceSourceCheck([](const QUrl &) { return true; });

        const QUrl url(QStringLiteral("http://127.0.0.1:%1/drip").arg(server.serverPort()));
        const auto attempt = PlaybackTiming::request();
        backend.setTimingAttempt(attempt);
        backend.setSourceIdentity(MediaRef{QStringLiteral("example.drip"), QStringLiteral("song")}.toUri(), url);

        QElapsedTimer startTimer;
        startTimer.start();
        backend.play(url);

        // Playback starts as soon as preroll is possible — well before high watermark (~7.2 s) fills.
        QTRY_COMPARE_WITH_TIMEOUT(backend.state(), PlaybackBackend::State::Playing, 3000);
        const auto statsAtStart = backend.activeHostStreamStats();
        QVERIFY(statsAtStart.has_value());
        QVERIFY(statsAtStart->bufferedSeconds < statsAtStart->highWatermarkSec);
        QVERIFY(statsAtStart->storedBytes <= 128 * 1024);

        // Observe jitter adaptation and low-watermark crossing while drip continues.
        QTRY_VERIFY_WITH_TIMEOUT(hasTimingStage(attempt, u"fetcher-low-watermark", true), 5000);
        QTRY_VERIFY_WITH_TIMEOUT([&]() {
            const auto st = backend.activeHostStreamStats();
            return st.has_value() && st->jitterSec > 0.01 && st->storedBytes <= 128 * 1024;
        }(), 5000);

        const auto midStats = backend.activeHostStreamStats();
        QVERIFY(midStats.has_value());
        QVERIFY(std::abs(midStats->bytesPerSecond - 16000.0) < 10.0);
        QVERIFY(midStats->storedBytes <= 128 * 1024);
        QVERIFY(midStats->highWatermarkSec < (128.0 * 1024.0 / 16000.0));
        QVERIFY(hasTimingStage(attempt, u"first-audio-rendered", true));

        backend.stop();
    }

    void heldContinuationDetectedWhileBufferIsFull()
    {
        // 20 s WAV (320 KB). Server sends 8.5 seconds (136 KB) immediately — well
        // above low watermark (3.5 s) and below high watermark (10 s) — then holds!
        const QByteArray wav = makeToneWavBytes(520.0, 20000);
        QTcpServer server;
        QVERIFY(server.listen(QHostAddress::LocalHost));
        QPointer<QTcpSocket> heldSocket;

        connect(&server, &QTcpServer::newConnection, &server, [&] {
            auto *socket = server.nextPendingConnection();
            heldSocket = socket;
            connect(socket, &QTcpSocket::disconnected, socket, &QObject::deleteLater);
            connect(socket, &QTcpSocket::readyRead, socket, [&, socket] {
                if (!socket->peek(4096).contains("\r\n\r\n")) return;
                socket->readAll();
                socket->write("HTTP/1.1 200 OK\r\nContent-Type: audio/wav\r\nContent-Length: "
                              + QByteArray::number(wav.size()) + "\r\nConnection: close\r\n\r\n"
                              + wav.left(64044));
                socket->flush();
                QTimer::singleShot(70, socket, [socket, &wav] { socket->write(wav.mid(64044, 32000)); });
                QTimer::singleShot(150, socket, [socket, &wav] { socket->write(wav.mid(96044, 40000)); });
            });
        });

        const bool previousCollecting = PlaybackTiming::collecting;
        PlaybackTiming::collecting = true;
        const auto restoreCollecting = qScopeGuard([previousCollecting] {
            PlaybackTiming::collecting = previousCollecting;
        });

        GStreamerPlaybackBackend backend;
        backend.setStreamFetcherModeOverride(StreamFetcherMode::Host);
        backend.setContinuationStallTimeoutMs(450);
        backend.setServiceSourceCheck([](const QUrl &) { return true; });

        QSignalSpy continuationStalled(&backend, &PlaybackBackend::serviceContinuationStalled);
        QSignalSpy deliveryStalled(&backend, &PlaybackBackend::serviceDeliveryStalled);

        const QUrl url(QStringLiteral("http://127.0.0.1:%1/held").arg(server.serverPort()));
        const auto attempt = PlaybackTiming::request();
        backend.setTimingAttempt(attempt);
        backend.setSourceIdentity(MediaRef{QStringLiteral("example.held"), QStringLiteral("song")}.toUri(), url);
        backend.play(url);

        // Continuation stall must surface quickly WHILE the buffer is still full and audio is still playing!
        QTRY_COMPARE_WITH_TIMEOUT(continuationStalled.size(), 1, 3000);
        QCOMPARE(deliveryStalled.size(), 0);
        QCOMPARE(backend.state(), PlaybackBackend::State::Playing);
        QVERIFY(hasTimingStage(attempt, u"fetcher-continuation-stalled", false));

        const auto st = backend.activeHostStreamStats();
        QVERIFY(st.has_value());
        QCOMPARE(st->continuationState, StreamContinuationState::Stalled);
        // Still multiple seconds buffered ahead when the dead continuation surfaced!
        QVERIFY(st->bufferedSeconds >= 2.0);
        QVERIFY(backend.position() < 3000);

        // Unblocking the gateway recovers the stream without interrupting playback.
        // Because 11.5 s remain, the fetcher either resumes into high-watermark pause or completes.
        QVERIFY(heldSocket != nullptr);
        heldSocket->write(wav.mid(136044));
        heldSocket->flush();
        heldSocket->disconnectFromHost();

        QTRY_VERIFY_WITH_TIMEOUT([&]() {
            const auto after = backend.activeHostStreamStats();
            return after.has_value()
                && after->totalBytesReceived > 136044
                && (after->continuationState == StreamContinuationState::Active
                    || after->continuationState == StreamContinuationState::PausedAtHighWatermark
                    || after->continuationState == StreamContinuationState::Completed);
        }(), 3000);
        QCOMPARE(deliveryStalled.size(), 0);
        backend.stop();
    }

    void rangedJoinAndValidatorMismatchRefused()
    {
        const QByteArray payload = makeToneWavBytes(660.0, 4000); // 64044 bytes
        const qint64 splitOffset = 16044;

        // A. Byte-exact ranged join with strong ETag after initial connection drops mid-body.
        {
            QTcpServer server;
            QVERIFY(server.listen(QHostAddress::LocalHost));
            int rangeRequests = 0;
            connect(&server, &QTcpServer::newConnection, &server, [&] {
                auto *socket = server.nextPendingConnection();
                connect(socket, &QTcpSocket::disconnected, socket, &QObject::deleteLater);
                connect(socket, &QTcpSocket::readyRead, socket, [&, socket] {
                    if (!socket->peek(4096).contains("\r\n\r\n")) return;
                    const QString req = QString::fromLatin1(socket->readAll());
                    static const QRegularExpression re(QStringLiteral("^Range: bytes=(\\d+)-"),
                        QRegularExpression::CaseInsensitiveOption | QRegularExpression::MultilineOption);
                    const auto m = re.match(req);
                    if (m.hasMatch()) {
                        ++rangeRequests;
                        const qint64 start = m.captured(1).toLongLong();
                        const QByteArray tail = payload.mid(static_cast<qsizetype>(start));
                        socket->write("HTTP/1.1 206 Partial Content\r\nContent-Type: audio/wav\r\n"
                                      "ETag: \"exact-v1\"\r\nContent-Range: bytes "
                                      + QByteArray::number(start) + "-" + QByteArray::number(payload.size() - 1)
                                      + "/" + QByteArray::number(payload.size()) + "\r\nContent-Length: "
                                      + QByteArray::number(tail.size()) + "\r\nConnection: close\r\n\r\n" + tail);
                    } else {
                        socket->write("HTTP/1.1 200 OK\r\nContent-Type: audio/wav\r\nETag: \"exact-v1\"\r\n"
                                      "Content-Length: " + QByteArray::number(payload.size())
                                      + "\r\nConnection: close\r\n\r\n" + payload.left(splitOffset));
                    }
                    socket->disconnectFromHost();
                });
            });

            HostStreamFetcher fetcher;
            NetworkStreamRequest req;
            req.url = QUrl(QStringLiteral("http://127.0.0.1:%1/etag").arg(server.serverPort()));
            req.deliveryKind = QStringLiteral("loopback-gateway");
            req.representation.mode = StreamRepresentation::Mode::Ranged;
            req.representation.contentLength = payload.size();
            req.representation.etag = QStringLiteral("\"exact-v1\"");
            auto session = fetcher.open(std::move(req));

            QTRY_VERIFY_WITH_TIMEOUT(session->stats().eof, 3000);
            QVERIFY(rangeRequests >= 1);
            QByteArray joined;
            while (true) {
                const QByteArray part = session->readBytes(16384);
                if (part.isEmpty()) break;
                joined.append(part);
            }
            QCOMPARE(joined, payload);
        }

        // B. Byte-exact ranged join with X-Muzaiten-Representation-Id.
        {
            QTcpServer server;
            QVERIFY(server.listen(QHostAddress::LocalHost));
            int rangeRequests = 0;
            connect(&server, &QTcpServer::newConnection, &server, [&] {
                auto *socket = server.nextPendingConnection();
                connect(socket, &QTcpSocket::disconnected, socket, &QObject::deleteLater);
                connect(socket, &QTcpSocket::readyRead, socket, [&, socket] {
                    if (!socket->peek(4096).contains("\r\n\r\n")) return;
                    const QString req = QString::fromLatin1(socket->readAll());
                    static const QRegularExpression re(QStringLiteral("^Range: bytes=(\\d+)-"),
                        QRegularExpression::CaseInsensitiveOption | QRegularExpression::MultilineOption);
                    const auto m = re.match(req);
                    if (m.hasMatch()) {
                        ++rangeRequests;
                        const qint64 start = m.captured(1).toLongLong();
                        const QByteArray tail = payload.mid(static_cast<qsizetype>(start));
                        socket->write("HTTP/1.1 206 Partial Content\r\nContent-Type: audio/wav\r\n"
                                      "X-Muzaiten-Representation-Id: rep_abc.123\r\nContent-Range: bytes "
                                      + QByteArray::number(start) + "-" + QByteArray::number(payload.size() - 1)
                                      + "/" + QByteArray::number(payload.size()) + "\r\nContent-Length: "
                                      + QByteArray::number(tail.size()) + "\r\nConnection: close\r\n\r\n" + tail);
                    } else {
                        socket->write("HTTP/1.1 200 OK\r\nContent-Type: audio/wav\r\n"
                                      "X-Muzaiten-Representation-Id: rep_abc.123\r\nContent-Length: "
                                      + QByteArray::number(payload.size()) + "\r\nConnection: close\r\n\r\n"
                                      + payload.left(splitOffset));
                    }
                    socket->disconnectFromHost();
                });
            });

            HostStreamFetcher fetcher;
            NetworkStreamRequest req;
            req.url = QUrl(QStringLiteral("http://127.0.0.1:%1/repid").arg(server.serverPort()));
            req.deliveryKind = QStringLiteral("loopback-gateway");
            req.representation.mode = StreamRepresentation::Mode::Ranged;
            req.representation.contentLength = payload.size();
            req.representation.identity = QStringLiteral("rep_abc.123");
            auto session = fetcher.open(std::move(req));

            QTRY_VERIFY_WITH_TIMEOUT(session->stats().eof, 3000);
            QVERIFY(rangeRequests >= 1);
            QByteArray joined;
            while (true) {
                const QByteArray part = session->readBytes(16384);
                if (part.isEmpty()) break;
                joined.append(part);
            }
            QCOMPARE(joined, payload);
        }

        // C. Validator mismatch (changed ETag, wrong total, wrong status 200) refuses join with 0 mismatched bytes appended.
        for (const QByteArray &badContinuationHeaders : {
                 QByteArray("HTTP/1.1 206 Partial Content\r\nETag: \"changed-v2\"\r\nContent-Range: bytes "
                            + QByteArray::number(splitOffset) + "-" + QByteArray::number(payload.size() - 1)
                            + "/" + QByteArray::number(payload.size())),
                 QByteArray("HTTP/1.1 206 Partial Content\r\nETag: \"exact-v1\"\r\nContent-Range: bytes "
                            + QByteArray::number(splitOffset) + "-" + QByteArray::number(payload.size() - 1)
                            + "/" + QByteArray::number(payload.size() + 10)),
                 QByteArray("HTTP/1.1 200 OK\r\nETag: \"exact-v1\""),
             }) {
            QTcpServer server;
            QVERIFY(server.listen(QHostAddress::LocalHost));
            connect(&server, &QTcpServer::newConnection, &server, [&] {
                auto *socket = server.nextPendingConnection();
                connect(socket, &QTcpSocket::disconnected, socket, &QObject::deleteLater);
                connect(socket, &QTcpSocket::readyRead, socket, [&, socket] {
                    if (!socket->peek(4096).contains("\r\n\r\n")) return;
                    const QByteArray req = socket->readAll();
                    if (req.toLower().contains("\nrange:")) {
                        const QByteArray badBody(payload.size() - splitOffset, 'Z');
                        socket->write(badContinuationHeaders + "\r\nContent-Length: "
                                      + QByteArray::number(badBody.size()) + "\r\nConnection: close\r\n\r\n" + badBody);
                    } else {
                        socket->write("HTTP/1.1 200 OK\r\nETag: \"exact-v1\"\r\nContent-Length: "
                                      + QByteArray::number(payload.size()) + "\r\nConnection: close\r\n\r\n"
                                      + payload.left(splitOffset));
                    }
                    socket->disconnectFromHost();
                });
            });

            HostStreamFetcher fetcher;
            std::atomic<bool> rejected{false};
            NetworkStreamRequest req;
            req.url = QUrl(QStringLiteral("http://127.0.0.1:%1/mismatch").arg(server.serverPort()));
            req.deliveryKind = QStringLiteral("loopback-gateway");
            req.representation.mode = StreamRepresentation::Mode::Ranged;
            req.representation.contentLength = payload.size();
            req.representation.etag = QStringLiteral("\"exact-v1\"");
            req.continuationRejected = [&](const QString &) { rejected.store(true); };
            auto session = fetcher.open(std::move(req));

            QTRY_VERIFY_WITH_TIMEOUT(rejected.load(), 3000);
            const auto st = session->stats();
            QCOMPARE(st.continuationState, StreamContinuationState::Rejected);
            // Only the opening bytes before splitOffset were ever accepted; 0 corrupt bytes joined!
            QCOMPARE(st.windowEnd, splitOffset);
            QVERIFY(!st.eof);
        }

        // D. Ranged handle naming ETag or representation_id refuses an initial 200 that omits
        // the validator even when a later 206 continuation would echo it.
        for (const bool useEtag : {true, false}) {
            QTcpServer server;
            QVERIFY(server.listen(QHostAddress::LocalHost));
            int rangeRequests = 0;
            connect(&server, &QTcpServer::newConnection, &server, [&] {
                auto *socket = server.nextPendingConnection();
                connect(socket, &QTcpSocket::disconnected, socket, &QObject::deleteLater);
                connect(socket, &QTcpSocket::readyRead, socket, [&, socket] {
                    if (!socket->peek(4096).contains("\r\n\r\n")) return;
                    const QByteArray req = socket->readAll();
                    if (req.toLower().contains("\nrange:")) {
                        ++rangeRequests;
                        const QByteArray tail = payload.mid(static_cast<qsizetype>(splitOffset));
                        const QByteArray validatorHdr = useEtag
                            ? QByteArray("ETag: \"exact-v1\"\r\n")
                            : QByteArray("X-Muzaiten-Representation-Id: rep_abc.123\r\n");
                        socket->write("HTTP/1.1 206 Partial Content\r\n" + validatorHdr
                                      + "Content-Range: bytes " + QByteArray::number(splitOffset) + "-"
                                      + QByteArray::number(payload.size() - 1) + "/"
                                      + QByteArray::number(payload.size()) + "\r\nContent-Length: "
                                      + QByteArray::number(tail.size()) + "\r\nConnection: close\r\n\r\n" + tail);
                    } else {
                        // Missing ETag / X-Muzaiten-Representation-Id on initial 200 OK.
                        socket->write("HTTP/1.1 200 OK\r\nContent-Type: audio/wav\r\nContent-Length: "
                                      + QByteArray::number(payload.size()) + "\r\nConnection: close\r\n\r\n"
                                      + payload.left(splitOffset));
                    }
                    socket->disconnectFromHost();
                });
            });

            HostStreamFetcher fetcher;
            std::atomic<bool> failed{false};
            NetworkStreamRequest req;
            req.url = QUrl(QStringLiteral("http://127.0.0.1:%1/missing-init-validator").arg(server.serverPort()));
            req.deliveryKind = QStringLiteral("loopback-gateway");
            req.representation.mode = StreamRepresentation::Mode::Ranged;
            req.representation.contentLength = payload.size();
            if (useEtag) req.representation.etag = QStringLiteral("\"exact-v1\"");
            else req.representation.identity = QStringLiteral("rep_abc.123");
            req.fatalError = [&](const QString &) { failed.store(true); };
            auto session = fetcher.open(std::move(req));

            QTRY_VERIFY_WITH_TIMEOUT(failed.load(), 3000);
            const auto st = session->stats();
            QCOMPARE(st.continuationState, StreamContinuationState::Failed);
            QCOMPARE(st.windowEnd, qint64{0});
            QCOMPARE(rangeRequests, 0);
        }
    }

    void concurrentSeekPushDeliversOnlyPostSeekOffsets()
    {
        gst_init(nullptr, nullptr);
        constexpr qint64 kTotalBytes = 512 * 1024;
        QByteArray payload(static_cast<qsizetype>(kTotalBytes), Qt::Uninitialized);
        for (qint64 off = 0; off < kTotalBytes; off += 4) {
            const quint32 word = static_cast<quint32>(off / 4);
            payload[static_cast<qsizetype>(off + 0)] = static_cast<char>((word >> 24) & 0xFF);
            payload[static_cast<qsizetype>(off + 1)] = static_cast<char>((word >> 16) & 0xFF);
            payload[static_cast<qsizetype>(off + 2)] = static_cast<char>((word >> 8) & 0xFF);
            payload[static_cast<qsizetype>(off + 3)] = static_cast<char>(word & 0xFF);
        }

        // Stream rapidly in 4 KiB chunks so the fetcher worker continuously pushes to appsrc
        // while the main thread executes concurrent flushing seeks.
        QTcpServer server;
        QVERIFY(server.listen(QHostAddress::LocalHost));
        connect(&server, &QTcpServer::newConnection, &server, [&] {
            auto *socket = server.nextPendingConnection();
            connect(socket, &QTcpSocket::disconnected, socket, &QObject::deleteLater);
            connect(socket, &QTcpSocket::readyRead, socket, [&, socket] {
                if (!socket->peek(4096).contains("\r\n\r\n")) return;
                socket->readAll();
                socket->write("HTTP/1.1 200 OK\r\nContent-Type: application/octet-stream\r\nContent-Length: "
                              + QByteArray::number(payload.size()) + "\r\nConnection: close\r\n\r\n"
                              + payload.left(131072));
                socket->flush();
                auto sent = std::make_shared<qint64>(131072);
                auto *timer = new QTimer(socket);
                timer->setInterval(1);
                connect(timer, &QTimer::timeout, socket, [socket, &payload, sent, timer]() {
                    if (socket->state() != QAbstractSocket::ConnectedState || *sent >= payload.size()) {
                        timer->stop();
                        socket->disconnectFromHost();
                        return;
                    }
                    const qint64 n = std::min<qint64>(4096, payload.size() - *sent);
                    socket->write(payload.mid(static_cast<qsizetype>(*sent), static_cast<qsizetype>(n)));
                    socket->flush();
                    *sent += n;
                });
                timer->start();
            });
        });

        HostStreamFetcher fetcher;
        NetworkStreamRequest req;
        req.url = QUrl(QStringLiteral("http://127.0.0.1:%1/seek-race").arg(server.serverPort()));
        req.deliveryKind = QStringLiteral("loopback-gateway");
        req.representation.mode = StreamRepresentation::Mode::Sequential;
        req.bitrateKbps = 4096;
        auto session = fetcher.open(std::move(req));
        QTRY_VERIFY_WITH_TIMEOUT(session->stats().windowEnd >= 131072, 3000);

        GstElement *pipeline = gst_pipeline_new("seek-push-race");
        GstElement *appsrc = gst_element_factory_make("appsrc", "src");
        GstElement *sink = gst_element_factory_make("fakesink", "sink");
        QVERIFY(pipeline != nullptr && appsrc != nullptr && sink != nullptr);
        g_object_set(G_OBJECT(sink), "sync", FALSE, nullptr);
        gst_bin_add_many(GST_BIN(pipeline), appsrc, sink, nullptr);
        QVERIFY(gst_element_link(appsrc, sink));

        session->attachAppsrc(appsrc);

        struct Observer {
            std::mutex mutex;
            qint64 expectedNextOffset = -1;
            int segmentsObserved = 0;
            int buffersVerified = 0;
            int offsetMismatches = 0;
            int payloadMismatches = 0;
            qint64 firstMismatchGot = -1;
            qint64 firstMismatchExpected = -1;
            const QByteArray *payload = nullptr;
        } obs;
        obs.payload = &payload;

        GstPad *sinkPad = gst_element_get_static_pad(sink, "sink");
        QVERIFY(sinkPad != nullptr);
        gst_pad_add_probe(
            sinkPad,
            static_cast<GstPadProbeType>(GST_PAD_PROBE_TYPE_BUFFER | GST_PAD_PROBE_TYPE_EVENT_DOWNSTREAM),
            +[](GstPad *, GstPadProbeInfo *info, gpointer data) -> GstPadProbeReturn {
                auto *o = static_cast<Observer *>(data);
                const GstPadProbeType t = GST_PAD_PROBE_INFO_TYPE(info);
                if ((t & GST_PAD_PROBE_TYPE_EVENT_DOWNSTREAM) != 0) {
                    GstEvent *ev = GST_PAD_PROBE_INFO_EVENT(info);
                    if (ev != nullptr && GST_EVENT_TYPE(ev) == GST_EVENT_SEGMENT) {
                        const GstSegment *seg = nullptr;
                        gst_event_parse_segment(ev, &seg);
                        if (seg != nullptr && seg->format == GST_FORMAT_BYTES) {
                            std::lock_guard lock(o->mutex);
                            o->expectedNextOffset = static_cast<qint64>(seg->start);
                            ++o->segmentsObserved;
                        }
                    }
                } else if ((t & GST_PAD_PROBE_TYPE_BUFFER) != 0) {
                    GstBuffer *buf = GST_PAD_PROBE_INFO_BUFFER(info);
                    if (buf != nullptr) {
                        const qint64 off = static_cast<qint64>(GST_BUFFER_OFFSET(buf));
                        const qint64 sz = static_cast<qint64>(gst_buffer_get_size(buf));
                        std::lock_guard lock(o->mutex);
                        if (o->expectedNextOffset >= 0) {
                            if (off != o->expectedNextOffset) {
                                if (o->offsetMismatches == 0) {
                                    o->firstMismatchGot = off;
                                    o->firstMismatchExpected = o->expectedNextOffset;
                                }
                                ++o->offsetMismatches;
                            } else if (sz >= 4 && off + sz <= o->payload->size()) {
                                GstMapInfo map{};
                                if (gst_buffer_map(buf, &map, GST_MAP_READ)) {
                                    if (std::memcmp(map.data,
                                                    o->payload->constData() + off,
                                                    static_cast<size_t>(std::min<qint64>(sz, 64))) != 0) {
                                        ++o->payloadMismatches;
                                    }
                                    gst_buffer_unmap(buf, &map);
                                }
                            }
                            o->expectedNextOffset = off + sz;
                            ++o->buffersVerified;
                        }
                    }
                }
                return GST_PAD_PROBE_OK;
            },
            &obs, nullptr);
        gst_object_unref(sinkPad);

        gst_element_set_state(pipeline, GST_STATE_PLAYING);
        QTRY_VERIFY_WITH_TIMEOUT([&]() {
            std::lock_guard lock(obs.mutex);
            return obs.buffersVerified >= 4;
        }(), 3000);

        const QList<qint64> targets = {
            65536, 4096, 98304, 16384, 114688, 0, 81920, 32768, 122880, 8192,
            49152, 106496, 24576, 73728, 12288, 90112, 40960, 118784, 20480, 57344
        };
        for (const qint64 target : targets) {
            int segsBefore = 0;
            {
                std::lock_guard lock(obs.mutex);
                segsBefore = obs.segmentsObserved;
            }
            QVERIFY(gst_element_seek_simple(pipeline, GST_FORMAT_BYTES, GST_SEEK_FLAG_FLUSH, target));
            QTRY_VERIFY_WITH_TIMEOUT([&]() {
                std::lock_guard lock(obs.mutex);
                return obs.segmentsObserved > segsBefore && obs.expectedNextOffset > target;
            }(), 3000);
        }

        session->detachAppsrc();
        gst_element_set_state(pipeline, GST_STATE_NULL);
        gst_object_unref(pipeline);
        session->cancel();

        std::lock_guard lock(obs.mutex);
        QVERIFY(obs.segmentsObserved >= targets.size());
        QVERIFY(obs.buffersVerified >= targets.size());
        QVERIFY2(obs.offsetMismatches == 0,
                 qPrintable(QStringLiteral("Offset mismatch after seek: got %1 expected %2 (total mismatches %3)")
                                .arg(obs.firstMismatchGot).arg(obs.firstMismatchExpected).arg(obs.offsetMismatches)));
        QCOMPARE(obs.payloadMismatches, 0);
    }

    void deadContinuationDetectedWhilePausedAtHighWatermark()
    {
        const QByteArray wav = makeToneWavBytes(520.0, 30000); // 480,044 bytes (16 KB/s)

        // A. Healthy server fills past the 10 s high watermark and fills Qt's 64 KiB
        // reply read buffer: intentional backpressure must NOT be reported as a stall.
        {
            QTcpServer server;
            QVERIFY(server.listen(QHostAddress::LocalHost));
            QPointer<QTcpSocket> openSocket;
            connect(&server, &QTcpServer::newConnection, &server, [&] {
                auto *socket = server.nextPendingConnection();
                openSocket = socket;
                connect(socket, &QTcpSocket::disconnected, socket, &QObject::deleteLater);
                connect(socket, &QTcpSocket::readyRead, socket, [&, socket] {
                    if (!socket->peek(4096).contains("\r\n\r\n")) return;
                    socket->readAll();
                    // Send 18 s (288 KB): fills the 10 s high watermark (160 KB) plus > 64 KiB
                    // into QNetworkReply's read buffer, keeping the socket healthy and open.
                    socket->write("HTTP/1.1 200 OK\r\nContent-Type: audio/wav\r\nContent-Length: "
                                  + QByteArray::number(wav.size()) + "\r\nConnection: close\r\n\r\n"
                                  + wav.left(288044));
                    socket->flush();
                });
            });

            GStreamerPlaybackBackend backend;
            backend.setStreamFetcherModeOverride(StreamFetcherMode::Host);
            backend.setContinuationStallTimeoutMs(350);
            backend.setServiceSourceCheck([](const QUrl &) { return true; });
            QSignalSpy stalled(&backend, &PlaybackBackend::serviceContinuationStalled);

            const QUrl url(QStringLiteral("http://127.0.0.1:%1/backpressure").arg(server.serverPort()));
            backend.setSourceIdentity(MediaRef{QStringLiteral("example.hwm"), QStringLiteral("bp")}.toUri(), url);
            backend.play(url);

            QTRY_VERIFY_WITH_TIMEOUT([&]() {
                const auto st = backend.activeHostStreamStats();
                return st.has_value() && st->pausedAtHighWatermark;
            }(), 4000);

            QTest::qWait(800);
            QCOMPARE(stalled.size(), 0);
            backend.stop();
        }

        // B. Silent hold right after filling the 10 s high watermark (Qt's 64 KiB reply
        // buffer is not full): stall surfaces promptly while paused at high watermark.
        {
            QTcpServer server;
            QVERIFY(server.listen(QHostAddress::LocalHost));
            connect(&server, &QTcpServer::newConnection, &server, [&] {
                auto *socket = server.nextPendingConnection();
                connect(socket, &QTcpSocket::disconnected, socket, &QObject::deleteLater);
                connect(socket, &QTcpSocket::readyRead, socket, [&, socket] {
                    if (!socket->peek(4096).contains("\r\n\r\n")) return;
                    socket->readAll();
                    // Send 13.0 s (208 KB): after GStreamer preroll pulls ~2 s, > 10 s remains
                    // buffered ahead (triggering pausedAtHighWatermark) while < 64 KiB sits in reply.
                    socket->write("HTTP/1.1 200 OK\r\nContent-Type: audio/wav\r\nContent-Length: "
                                  + QByteArray::number(wav.size()) + "\r\nConnection: close\r\n\r\n"
                                  + wav.left(208044));
                    socket->flush();
                });
            });

            const bool previousCollecting = PlaybackTiming::collecting;
            PlaybackTiming::collecting = true;
            const auto restoreCollecting = qScopeGuard([previousCollecting] {
                PlaybackTiming::collecting = previousCollecting;
            });

            GStreamerPlaybackBackend backend;
            backend.setStreamFetcherModeOverride(StreamFetcherMode::Host);
            backend.setContinuationStallTimeoutMs(400);
            backend.setServiceSourceCheck([](const QUrl &) { return true; });
            QSignalSpy stalled(&backend, &PlaybackBackend::serviceContinuationStalled);

            const QUrl url(QStringLiteral("http://127.0.0.1:%1/hwm-hold").arg(server.serverPort()));
            const auto attempt = PlaybackTiming::request();
            backend.setTimingAttempt(attempt);
            backend.setSourceIdentity(MediaRef{QStringLiteral("example.hwm"), QStringLiteral("hold")}.toUri(), url);
            backend.play(url);

            QTRY_VERIFY_WITH_TIMEOUT([&]() {
                const auto st = backend.activeHostStreamStats();
                return st.has_value() && st->pausedAtHighWatermark;
            }(), 4000);
            QTRY_COMPARE_WITH_TIMEOUT(stalled.size(), 1, 2500);
            QCOMPARE(stalled.first().first().toBool(), false);
            QVERIFY(hasTimingStage(attempt, u"fetcher-continuation-stalled", false));
            const auto st = backend.activeHostStreamStats();
            QVERIFY(st.has_value());
            QVERIFY(st->bufferedSeconds >= 5.0);
            backend.stop();
        }

        // C. Premature socket close while paused at high watermark (even with > 64 KiB
        // sitting unread in QNetworkReply): dead continuation surfaces immediately as terminal.
        {
            QTcpServer server;
            QVERIFY(server.listen(QHostAddress::LocalHost));
            QPointer<QTcpSocket> peerSocket;
            connect(&server, &QTcpServer::newConnection, &server, [&] {
                auto *socket = server.nextPendingConnection();
                peerSocket = socket;
                connect(socket, &QTcpSocket::disconnected, socket, &QObject::deleteLater);
                connect(socket, &QTcpSocket::readyRead, socket, [&, socket] {
                    if (!socket->peek(4096).contains("\r\n\r\n")) return;
                    socket->readAll();
                    // Send 16 s (256 KB) of a 30 s (480 KB) track to engage backpressure at high watermark.
                    socket->write("HTTP/1.1 200 OK\r\nContent-Type: audio/wav\r\nContent-Length: "
                                  + QByteArray::number(wav.size()) + "\r\nConnection: close\r\n\r\n"
                                  + wav.left(256044));
                    socket->flush();
                });
            });

            GStreamerPlaybackBackend backend;
            backend.setStreamFetcherModeOverride(StreamFetcherMode::Host);
            backend.setContinuationStallTimeoutMs(2500);
            backend.setServiceSourceCheck([](const QUrl &) { return true; });
            QSignalSpy stalled(&backend, &PlaybackBackend::serviceContinuationStalled);
            QSignalSpy errors(&backend, &PlaybackBackend::errorOccurred);

            const QUrl url(QStringLiteral("http://127.0.0.1:%1/hwm-close").arg(server.serverPort()));
            backend.setSourceIdentity(MediaRef{QStringLiteral("example.hwm"), QStringLiteral("close")}.toUri(), url);
            backend.play(url);

            QTRY_VERIFY_WITH_TIMEOUT([&]() {
                const auto st = backend.activeHostStreamStats();
                return st.has_value() && st->pausedAtHighWatermark;
            }(), 4000);
            QCOMPARE(stalled.size(), 0);
            QVERIFY(peerSocket != nullptr);
            peerSocket->disconnectFromHost();

            QTRY_COMPARE_WITH_TIMEOUT(stalled.size(), 1, 2000);
            QCOMPARE(stalled.first().first().toBool(), true);
            QTRY_COMPARE_WITH_TIMEOUT(errors.size(), 1, 2000);
            backend.stop();
        }
    }

    void truncatedSequentialResponseRecoversOrFailsPromptly()
    {
        const QByteArray wav = makeToneWavBytes(440.0, 20000); // 320,044 bytes (20 s @ 16 KB/s)

        // A. Truncated Content-Length sequential stream recovers via re-resolve and time seek
        // without Range headers and well under the 10 s decoded-progress watchdog.
        {
            QTcpServer server;
            QVERIFY(server.listen(QHostAddress::LocalHost));
            QList<QByteArray> requests;
            connect(&server, &QTcpServer::newConnection, &server, [&] {
                auto *socket = server.nextPendingConnection();
                connect(socket, &QTcpSocket::disconnected, socket, &QObject::deleteLater);
                connect(socket, &QTcpSocket::readyRead, socket, [&, socket] {
                    if (!socket->peek(4096).contains("\r\n\r\n")) return;
                    const QByteArray req = socket->readAll();
                    requests.append(req);
                    if (req.contains("/trunc-1")) {
                        socket->write("HTTP/1.1 200 OK\r\nContent-Type: audio/wav\r\nContent-Length: "
                                      + QByteArray::number(wav.size()) + "\r\nConnection: close\r\n\r\n"
                                      + wav.left(48044)); // only 3 s before premature close
                    } else {
                        socket->write("HTTP/1.1 200 OK\r\nContent-Type: audio/wav\r\nContent-Length: "
                                      + QByteArray::number(wav.size()) + "\r\nConnection: close\r\n\r\n" + wav);
                    }
                    socket->disconnectFromHost();
                });
            });

            TrackedResolver resolver;
            resolver.currentUrl = QUrl(QStringLiteral("http://127.0.0.1:%1/trunc-1").arg(server.serverPort()));
            resolver.revalidateUrl = QUrl(QStringLiteral("http://127.0.0.1:%1/trunc-2").arg(server.serverPort()));
            resolver.representation.mode = StreamRepresentation::Mode::Sequential;

            auto *backend = new GStreamerPlaybackBackend;
            backend->setStreamFetcherModeOverride(StreamFetcherMode::Host);
            PlayerCore player(backend);
            player.setMediaResolver(&resolver);
            Track t;
            t.path = MediaRef{QStringLiteral("example.trunc"), QStringLiteral("recover")}.toUri();
            player.resetQueue({t});

            QElapsedTimer elapsed;
            elapsed.start();
            player.playAt(0);
            QTRY_COMPARE_WITH_TIMEOUT(resolver.resolutions, 2, 4000);
            QVERIFY2(elapsed.elapsed() < 4000, "Truncated sequential stream waited too long to recover");
            QTRY_VERIFY_WITH_TIMEOUT(backend->position() >= 800, 4000);
            QCOMPARE(backend->state(), PlaybackBackend::State::Playing);
            QVERIFY(player.playbackStallReason().isEmpty());
            for (const QByteArray &r : requests) {
                QVERIFY(!r.toLower().contains("\nrange:"));
            }
            player.stop();
        }

        // B. Repeatedly truncated sequential stream fails promptly with a clear error instead
        // of looping or hanging until the 10 s decoded-progress watchdog.
        {
            QTcpServer server;
            QVERIFY(server.listen(QHostAddress::LocalHost));
            connect(&server, &QTcpServer::newConnection, &server, [&] {
                auto *socket = server.nextPendingConnection();
                connect(socket, &QTcpSocket::disconnected, socket, &QObject::deleteLater);
                connect(socket, &QTcpSocket::readyRead, socket, [&, socket] {
                    if (!socket->peek(4096).contains("\r\n\r\n")) return;
                    socket->readAll();
                    socket->write("HTTP/1.1 200 OK\r\nContent-Type: audio/wav\r\nContent-Length: "
                                  + QByteArray::number(wav.size()) + "\r\nConnection: close\r\n\r\n"
                                  + wav.left(48044));
                    socket->disconnectFromHost();
                });
            });

            TrackedResolver resolver;
            resolver.requireAdmission = true;
            resolver.currentUrl = QUrl(QStringLiteral("http://127.0.0.1:%1/trunc-fail-1").arg(server.serverPort()));
            resolver.revalidateUrl = QUrl(QStringLiteral("http://127.0.0.1:%1/trunc-fail-2").arg(server.serverPort()));
            resolver.representation.mode = StreamRepresentation::Mode::Sequential;

            auto *backend = new GStreamerPlaybackBackend;
            backend->setStreamFetcherModeOverride(StreamFetcherMode::Host);
            PlayerCore player(backend);
            player.setMediaResolver(&resolver);
            QSignalSpy reports(&player, &PlayerCore::playbackSessionEvent);
            Track t;
            t.path = MediaRef{QStringLiteral("example.trunc"), QStringLiteral("fail")}.toUri();
            player.resetQueue({t});

            QElapsedTimer elapsed;
            elapsed.start();
            player.playAt(0);
            QTRY_VERIFY_WITH_TIMEOUT(!player.playbackStallReason().isEmpty(), 4000);
            QVERIFY2(elapsed.elapsed() < 4000, "Repeated truncation hung toward the 10 s watchdog");
            QCOMPARE(resolver.resolutions, 2);
            QCOMPARE(player.playbackStallReason(), QStringLiteral("Stream connection closed unexpectedly"));
            QTRY_COMPARE(resolver.activeReads, 0);
            bool sawTruncatedError = false;
            for (const auto &entry : reports) {
                const auto ev = entry.front().value<PlaybackSessionEvent>();
                if (ev.kind == PlaybackSessionEvent::Kind::Ended
                    && ev.endReason == PlaybackSessionEvent::EndReason::Error
                    && ev.error == QLatin1String("stream_truncated")) {
                    sawTruncatedError = true;
                }
            }
            QVERIFY(sawTruncatedError);
        }

        // C. Truncated chunked unknown-length sequential stream (no Content-Length, closed
        // without terminating 0-chunk) also triggers immediate recovery without Range headers.
        {
            QTcpServer server;
            QVERIFY(server.listen(QHostAddress::LocalHost));
            QList<QByteArray> requests;
            const auto writeChunk = [](QTcpSocket *s, const QByteArray &data) {
                s->write(QByteArray::number(data.size(), 16) + "\r\n" + data + "\r\n");
            };
            connect(&server, &QTcpServer::newConnection, &server, [&] {
                auto *socket = server.nextPendingConnection();
                connect(socket, &QTcpSocket::disconnected, socket, &QObject::deleteLater);
                connect(socket, &QTcpSocket::readyRead, socket, [&, socket] {
                    if (!socket->peek(4096).contains("\r\n\r\n")) return;
                    const QByteArray req = socket->readAll();
                    requests.append(req);
                    socket->write("HTTP/1.1 200 OK\r\nContent-Type: audio/wav\r\nAccept-Ranges: none\r\n"
                                  "Transfer-Encoding: chunked\r\nConnection: close\r\n\r\n");
                    if (req.contains("/chunk-1")) {
                        writeChunk(socket, wav.left(48044));
                        socket->flush();
                        // Deliberately omit terminating "0\r\n\r\n" chunk.
                        socket->disconnectFromHost();
                    } else {
                        writeChunk(socket, wav);
                        socket->write("0\r\n\r\n");
                        socket->disconnectFromHost();
                    }
                });
            });

            TrackedResolver resolver;
            resolver.currentUrl = QUrl(QStringLiteral("http://127.0.0.1:%1/chunk-1").arg(server.serverPort()));
            resolver.revalidateUrl = QUrl(QStringLiteral("http://127.0.0.1:%1/chunk-2").arg(server.serverPort()));
            resolver.representation.mode = StreamRepresentation::Mode::Sequential;

            auto *backend = new GStreamerPlaybackBackend;
            backend->setStreamFetcherModeOverride(StreamFetcherMode::Host);
            PlayerCore player(backend);
            player.setMediaResolver(&resolver);
            Track t;
            t.path = MediaRef{QStringLiteral("example.trunc"), QStringLiteral("chunked")}.toUri();
            player.resetQueue({t});

            QElapsedTimer elapsed;
            elapsed.start();
            player.playAt(0);
            QTRY_COMPARE_WITH_TIMEOUT(resolver.resolutions, 2, 4000);
            QVERIFY2(elapsed.elapsed() < 4000, "Truncated chunked stream waited too long to recover");
            QTRY_VERIFY_WITH_TIMEOUT(backend->position() >= 800, 4000);
            QCOMPARE(backend->state(), PlaybackBackend::State::Playing);
            for (const QByteArray &r : requests) {
                QVERIFY(!r.toLower().contains("\nrange:"));
            }
            player.stop();
        }
    }

    void sequentialSeekWithinAndBeyondBuffer()
    {
        const QByteArray wav = makeToneWavBytes(440.0, 20000);
        QTcpServer server;
        QVERIFY(server.listen(QHostAddress::LocalHost));
        QList<QByteArray> allRequests;
        int requestsFirst = 0;
        int requestsSecond = 0;

        connect(&server, &QTcpServer::newConnection, &server, [&] {
            auto *socket = server.nextPendingConnection();
            connect(socket, &QTcpSocket::disconnected, socket, &QObject::deleteLater);
            connect(socket, &QTcpSocket::readyRead, socket, [&, socket] {
                if (!socket->peek(4096).contains("\r\n\r\n")) return;
                const QByteArray req = socket->readAll();
                allRequests.append(req);
                if (req.contains("/first")) {
                    ++requestsFirst;
                    // Deliver 3.0 s (48044 bytes) and keep original sequential reader open.
                    socket->write("HTTP/1.1 200 OK\r\nContent-Type: audio/wav\r\nContent-Length: "
                                  + QByteArray::number(wav.size()) + "\r\nConnection: close\r\n\r\n"
                                  + wav.left(48044));
                    socket->flush();
                } else {
                    ++requestsSecond;
                    socket->write("HTTP/1.1 200 OK\r\nContent-Type: audio/wav\r\nContent-Length: "
                                  + QByteArray::number(wav.size()) + "\r\nConnection: close\r\n\r\n" + wav);
                    socket->disconnectFromHost();
                }
            });
        });

        TrackedResolver resolver;
        resolver.currentUrl = QUrl(QStringLiteral("http://127.0.0.1:%1/first").arg(server.serverPort()));
        resolver.revalidateUrl = QUrl(QStringLiteral("http://127.0.0.1:%1/second").arg(server.serverPort()));
        resolver.representation.mode = StreamRepresentation::Mode::Sequential;

        auto *backend = new GStreamerPlaybackBackend;
        backend->setStreamFetcherModeOverride(StreamFetcherMode::Host);
        PlayerCore player(backend);
        player.setMediaResolver(&resolver);
        Track track;
        track.path = MediaRef{QStringLiteral("example.fetcher"), QStringLiteral("seq")}.toUri();
        player.resetQueue({track});
        player.playAt(0);
        QTRY_VERIFY_WITH_TIMEOUT(backend->position() >= 800, 4000);

        // Seek within the 3.0 s buffer keeps original reader and does NOT re-resolve.
        player.seekTo(200);
        QTRY_VERIFY_WITH_TIMEOUT(backend->position() >= 200 && backend->position() < 1500, 3000);
        QCOMPARE(resolver.resolutions, 1);
        QCOMPARE(requestsFirst, 1);
        QCOMPARE(requestsSecond, 0);

        // Seek beyond the 3.0 s buffer re-resolves and seeks by time with 0 Range headers.
        player.seekTo(14000);
        QTRY_COMPARE_WITH_TIMEOUT(resolver.resolutions, 2, 4000);
        QTRY_VERIFY_WITH_TIMEOUT(backend->position() >= 14100, 5000);
        QCOMPARE(requestsSecond, 1);
        QVERIFY(resolver.releasedLeases.contains(QStringLiteral("lease-1")));
        for (const QByteArray &req : allRequests) {
            QVERIFY(!req.toLower().contains("\nrange:"));
        }
        player.stop();
        QTRY_COMPARE(resolver.activeReads, 0);
    }

    void leaseReleaseOnEveryExitPath()
    {
        const QByteArray wav = makeToneWavBytes(440.0, 20000);
        QTcpServer server;
        QVERIFY(server.listen(QHostAddress::LocalHost));
        int disconnectedSockets = 0;

        connect(&server, &QTcpServer::newConnection, &server, [&] {
            auto *socket = server.nextPendingConnection();
            connect(socket, &QTcpSocket::disconnected, socket, [&, socket] {
                ++disconnectedSockets;
                socket->deleteLater();
            });
            connect(socket, &QTcpSocket::readyRead, socket, [&, socket] {
                if (!socket->peek(4096).contains("\r\n\r\n")) return;
                socket->readAll();
                socket->write("HTTP/1.1 200 OK\r\nContent-Type: audio/wav\r\nContent-Length: "
                              + QByteArray::number(wav.size()) + "\r\nConnection: close\r\n\r\n"
                              + wav.left(48044));
                socket->flush();
            });
        });

        const auto makeTrack = [](const QString &item) {
            Track t;
            t.path = MediaRef{QStringLiteral("example.fetcher"), item}.toUri();
            t.title = item;
            return t;
        };

        TrackedResolver resolver;
        resolver.currentUrl = QUrl(QStringLiteral("http://127.0.0.1:%1/stream").arg(server.serverPort()));

        QString leaseShutdown;
        QString leasePreparedAtShutdown;
        {
            auto *backend = new GStreamerPlaybackBackend;
            backend->setStreamFetcherModeOverride(StreamFetcherMode::Host);
            PlayerCore player(backend);
            player.setMediaResolver(&resolver);
            player.resetQueue({makeTrack(QStringLiteral("t1")), makeTrack(QStringLiteral("t2")),
                               makeTrack(QStringLiteral("t3"))});

            // 1. Stop
            player.playAt(0);
            QTRY_VERIFY_WITH_TIMEOUT(backend->position() >= 150, 4000);
            const QString leaseStop = player.activeSource().lease.leaseId;
            QVERIFY(!leaseStop.isEmpty());
            player.stop();
            QVERIFY(resolver.releasedLeases.contains(leaseStop));
            QTRY_COMPARE(resolver.activeReads, 0);

            // 2. Skip (Next)
            player.playAt(0);
            QTRY_VERIFY_WITH_TIMEOUT(backend->position() >= 150, 4000);
            const QString leaseSkip = player.activeSource().lease.leaseId;
            player.next();
            QVERIFY(resolver.releasedLeases.contains(leaseSkip));
            QTRY_COMPARE_WITH_TIMEOUT(player.queueIndex(), 1, 4000);
            QTRY_VERIFY_WITH_TIMEOUT(backend->position() >= 150, 4000);

            // 3. Replace (explicit jump to another track)
            const QString leaseReplace = player.activeSource().lease.leaseId;
            player.playAt(2);
            QVERIFY(resolver.releasedLeases.contains(leaseReplace));
            QTRY_COMPARE_WITH_TIMEOUT(player.queueIndex(), 2, 4000);
            QTRY_VERIFY_WITH_TIMEOUT(backend->position() >= 150, 4000);

            // 4. Disable (extension_disabled invalidation)
            const QString leaseDisable = player.activeSource().lease.leaseId;
            QVERIFY(resolver.invalidateCb);
            resolver.invalidateCb(QStringLiteral("example.fetcher"), QStringLiteral("acct-1"),
                                  {}, QStringLiteral("extension_disabled"));
            QTRY_COMPARE(backend->state(), PlaybackBackend::State::Stopped);
            QTRY_COMPARE(resolver.activeReads, 0);
            QVERIFY(!player.activeSource().lease.valid());
            Q_UNUSED(leaseDisable);

            // 5. Shutdown (PlayerCore + backend destruction while stream is active)
            player.playAt(0);
            QTRY_VERIFY_WITH_TIMEOUT(backend->position() >= 150, 4000);
            leaseShutdown = player.activeSource().lease.leaseId;
            leasePreparedAtShutdown = resolver.issuedLeases.last();
            QVERIFY(!leaseShutdown.isEmpty());
            QVERIFY(!resolver.releasedLeases.contains(leaseShutdown));
        }

        // After PlayerCore scope exit (shutdown), active & prepared leases and read reservation must be released.
        QVERIFY(resolver.releasedLeases.contains(leaseShutdown));
        QVERIFY(resolver.releasedLeases.contains(leasePreparedAtShutdown));
        QCOMPARE(resolver.activeReads, 0);
        QTRY_VERIFY(disconnectedSockets >= 5);
    }

    void noUrlOrTokenInLogsOrErrors()
    {
        static QMutex logMutex;
        static QStringList capturedLogs;
        {
            QMutexLocker lock(&logMutex);
            capturedLogs.clear();
        }
        const QtMessageHandler prevHandler = qInstallMessageHandler([](QtMsgType, const QMessageLogContext &, const QString &msg) {
            QMutexLocker lock(&logMutex);
            capturedLogs.append(msg);
        });
        const auto restoreHandler = qScopeGuard([prevHandler] { qInstallMessageHandler(prevHandler); });

        const bool previousCollecting = PlaybackTiming::collecting;
        PlaybackTiming::collecting = true;
        const auto restoreCollecting = qScopeGuard([previousCollecting] {
            PlaybackTiming::collecting = previousCollecting;
        });

        const QByteArray wav = makeToneWavBytes(440.0, 500);
        QTcpServer server;
        QVERIFY(server.listen(QHostAddress::LocalHost));

        connect(&server, &QTcpServer::newConnection, &server, [&] {
            auto *socket = server.nextPendingConnection();
            connect(socket, &QTcpSocket::disconnected, socket, &QObject::deleteLater);
            connect(socket, &QTcpSocket::readyRead, socket, [&, socket] {
                if (!socket->peek(4096).contains("\r\n\r\n")) return;
                const QByteArray req = socket->readAll();
                if (req.contains("/ok")) {
                    socket->write("HTTP/1.1 200 OK\r\nContent-Type: audio/wav\r\nContent-Length: "
                                  + QByteArray::number(wav.size()) + "\r\nConnection: close\r\n\r\n" + wav);
                } else if (req.contains("/redir")) {
                    socket->write("HTTP/1.1 302 Found\r\nLocation: http://127.0.0.1:9/evil?secret=REDIRECT_SECRET_111\r\n"
                                  "Content-Length: 0\r\nConnection: close\r\n\r\n");
                } else if (req.contains("/hls")) {
                    const QByteArray body("#EXTM3U\n#EXT-X-VERSION:3\n");
                    socket->write("HTTP/1.1 200 OK\r\nContent-Type: application/vnd.apple.mpegurl\r\nContent-Length: "
                                  + QByteArray::number(body.size()) + "\r\nConnection: close\r\n\r\n" + body);
                } else {
                    socket->write("HTTP/1.1 500 Internal Server Error\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
                }
                socket->disconnectFromHost();
            });
        });

        const QString secretToken = QStringLiteral("SUPER_SECRET_STREAM_TOKEN_987654");
        const QString endpointToken = QStringLiteral("127.0.0.1:%1").arg(server.serverPort());
        QStringList observedErrors;
        QStringList observedTech;

        GStreamerPlaybackBackend backend;
        backend.setStreamFetcherModeOverride(StreamFetcherMode::Host);
        backend.setServiceSourceCheck([](const QUrl &) { return true; });
        connect(&backend, &PlaybackBackend::errorOccurred, this, [&](const QString &msg) {
            observedErrors.append(msg);
        });
        connect(&backend, &PlaybackBackend::technicalInfoChanged, this, [&](const QString &msg) {
            observedTech.append(msg);
        });

        QList<quint64> attempts;
        for (const QString &path : {QStringLiteral("/ok"), QStringLiteral("/redir"),
                                    QStringLiteral("/hls"), QStringLiteral("/err500")}) {
            const QUrl url(QStringLiteral("http://127.0.0.1:%1%2?token=%3").arg(server.serverPort()).arg(path, secretToken));
            const auto attempt = PlaybackTiming::request();
            attempts.append(attempt);
            backend.setTimingAttempt(attempt);
            backend.setSourceIdentity(MediaRef{QStringLiteral("example.secret"), path}.toUri(), url);
            QSignalSpy finished(&backend, &PlaybackBackend::finished);
            const int errBefore = observedErrors.size();
            backend.play(url);
            if (path == QLatin1String("/ok")) {
                QTRY_COMPARE_WITH_TIMEOUT(finished.size(), 1, 4000);
            } else {
                QTRY_VERIFY_WITH_TIMEOUT(observedErrors.size() > errBefore, 4000);
            }
            backend.stop();
        }

        QCOMPARE(observedErrors.size(), 3);
        const auto checkClean = [&](const QString &surface, const QString &text) {
            QVERIFY2(!text.contains(secretToken), qPrintable(surface + u": leaked secret token"_s));
            QVERIFY2(!text.contains(endpointToken), qPrintable(surface + u": leaked URL endpoint"_s));
            QVERIFY2(!text.contains(QStringLiteral("REDIRECT_SECRET_111")), qPrintable(surface + u": leaked redirect URL"_s));
            QVERIFY2(!text.contains(QStringLiteral("http://")), qPrintable(surface + u": leaked raw http:// URL"_s));
        };
        for (const QString &err : observedErrors) checkClean(QStringLiteral("errorOccurred"), err);
        for (const QString &info : observedTech) checkClean(QStringLiteral("technicalInfo"), info);
        {
            QMutexLocker lock(&logMutex);
            for (const QString &line : capturedLogs) checkClean(QStringLiteral("Qt log"), line);
        }
        for (const quint64 attempt : attempts) {
            const QString json = QString::fromUtf8(QJsonDocument(
                TimingHistory::instance().playback(
                    QString::fromLatin1(PlaybackTiming::attemptToken(attempt)), false)).toJson(QJsonDocument::Compact));
            checkClean(QStringLiteral("TimingHistory"), json);
        }
    }

    void loopbackProxyBypassAndAdaptiveRefusal()
    {
        const QByteArray wav = makeToneWavBytes(440.0, 500);
        QTcpServer origin, decoyProxy, redirectTarget;
        QVERIFY(origin.listen(QHostAddress::LocalHost));
        QVERIFY(decoyProxy.listen(QHostAddress::LocalHost));
        QVERIFY(redirectTarget.listen(QHostAddress::LocalHost));

        connect(&origin, &QTcpServer::newConnection, &origin, [&] {
            auto *socket = origin.nextPendingConnection();
            connect(socket, &QTcpSocket::disconnected, socket, &QObject::deleteLater);
            connect(socket, &QTcpSocket::readyRead, socket, [&, socket] {
                if (!socket->peek(4096).contains("\r\n\r\n")) return;
                const QByteArray req = socket->readAll();
                if (req.contains("/sniff-hls")) {
                    const QByteArray body("#EXTM3U\n#EXT-X-TARGETDURATION:10\n");
                    socket->write("HTTP/1.1 200 OK\r\nContent-Type: application/octet-stream\r\nContent-Length: "
                                  + QByteArray::number(body.size()) + "\r\nConnection: close\r\n\r\n" + body);
                } else if (req.contains("/dash")) {
                    const QByteArray body("<MPD xmlns=\"urn:mpeg:dash:schema:mpd:2011\"></MPD>");
                    socket->write("HTTP/1.1 200 OK\r\nContent-Type: application/dash+xml\r\nContent-Length: "
                                  + QByteArray::number(body.size()) + "\r\nConnection: close\r\n\r\n" + body);
                } else if (req.contains("/redir")) {
                    socket->write("HTTP/1.1 302 Found\r\nLocation: http://127.0.0.1:"
                                  + QByteArray::number(redirectTarget.serverPort())
                                  + "/other.wav\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
                } else {
                    socket->write("HTTP/1.1 200 OK\r\nContent-Type: audio/wav\r\nContent-Length: "
                                  + QByteArray::number(wav.size()) + "\r\nConnection: close\r\n\r\n" + wav);
                }
                socket->disconnectFromHost();
            });
        });

        const QByteArray oldProxy = qgetenv("http_proxy");
        qputenv("http_proxy", "http://127.0.0.1:" + QByteArray::number(decoyProxy.serverPort()));
        const auto restoreProxy = qScopeGuard([oldProxy] {
            if (oldProxy.isNull()) qunsetenv("http_proxy");
            else qputenv("http_proxy", oldProxy);
        });

        QSignalSpy proxyHits(&decoyProxy, &QTcpServer::newConnection);
        QSignalSpy redirectHits(&redirectTarget, &QTcpServer::newConnection);

        GStreamerPlaybackBackend backend;
        backend.setStreamFetcherModeOverride(StreamFetcherMode::Host);
        backend.setServiceSourceCheck([](const QUrl &) { return true; });

        // Loopback localhost URL bypasses proxy and succeeds.
        {
            const QUrl url(QStringLiteral("http://localhost:%1/good").arg(origin.serverPort()));
            backend.setSourceIdentity(MediaRef{QStringLiteral("example.proxy"), QStringLiteral("good")}.toUri(), url);
            QSignalSpy finished(&backend, &PlaybackBackend::finished);
            backend.play(url);
            QTRY_COMPARE_WITH_TIMEOUT(finished.size(), 1, 4000);
        }

        // Redirect, DASH MIME, and sniffed #EXTM3U are all refused.
        for (const QString &path : {QStringLiteral("/redir"), QStringLiteral("/dash"), QStringLiteral("/sniff-hls")}) {
            const QUrl url(QStringLiteral("http://127.0.0.1:%1%2").arg(origin.serverPort()).arg(path));
            backend.setSourceIdentity(MediaRef{QStringLiteral("example.proxy"), path}.toUri(), url);
            QSignalSpy errors(&backend, &PlaybackBackend::errorOccurred);
            backend.play(url);
            QTRY_VERIFY_WITH_TIMEOUT(!errors.isEmpty(), 4000);
            backend.stop();
        }

        QCOMPARE(proxyHits.size(), 0);
        QCOMPARE(redirectHits.size(), 0);
    }

    void profileSettingAndEnvSwitch()
    {
        PlaybackProfile p;
        QCOMPARE(p.streamFetcher, QStringLiteral("auto"));
        QCOMPARE(p.streamBufferMb, kDefaultStreamBufferMb);
        QCOMPARE(p.openingCacheMb, 32);
        QCOMPARE(kDefaultStreamBufferMb, 16);

        p.streamFetcher = QStringLiteral("host");
        p.streamBufferMb = 24;
        p.openingCacheMb = 48;
        const PlaybackProfile roundTripped = playbackProfileFromJson(playbackProfileToJson(p));
        QCOMPARE(roundTripped.streamFetcher, QStringLiteral("host"));
        QCOMPARE(roundTripped.streamBufferMb, 24);
        QCOMPARE(roundTripped.openingCacheMb, 48);

        const PlaybackProfile clamped = playbackProfileFromJson(
            QStringLiteral(R"({"streamFetcher":"invalid","streamBufferMb":9999,"openingCacheMb":9999})"));
        QCOMPARE(clamped.streamFetcher, QStringLiteral("auto"));
        QCOMPARE(clamped.streamBufferMb, 256);
        QCOMPARE(clamped.openingCacheMb, 256);

        const QByteArray oldFetcher = qgetenv("MUZAITEN_STREAM_FETCHER");
        const QByteArray oldBuf = qgetenv("MUZAITEN_STREAM_BUFFER_MB");
        const auto restore = qScopeGuard([oldFetcher, oldBuf] {
            if (oldFetcher.isNull()) qunsetenv("MUZAITEN_STREAM_FETCHER");
            else qputenv("MUZAITEN_STREAM_FETCHER", oldFetcher);
            if (oldBuf.isNull()) qunsetenv("MUZAITEN_STREAM_BUFFER_MB");
            else qputenv("MUZAITEN_STREAM_BUFFER_MB", oldBuf);
        });

        qunsetenv("MUZAITEN_STREAM_FETCHER");
        QCOMPARE(defaultStreamFetcherMode(), StreamFetcherMode::Host);
        QCOMPARE(resolveStreamFetcherMode(QStringLiteral("host")), StreamFetcherMode::Host);
        QCOMPARE(resolveStreamFetcherMode(QStringLiteral("gstreamer")), StreamFetcherMode::GStreamer);
        QCOMPARE(resolveStreamFetcherMode(QStringLiteral("auto")), defaultStreamFetcherMode());

        qputenv("MUZAITEN_STREAM_FETCHER", "host");
        QCOMPARE(resolveStreamFetcherMode(QStringLiteral("gstreamer")), StreamFetcherMode::Host);
        qputenv("MUZAITEN_STREAM_FETCHER", "gstreamer");
        QCOMPARE(resolveStreamFetcherMode(QStringLiteral("host")), StreamFetcherMode::GStreamer);

        qunsetenv("MUZAITEN_STREAM_BUFFER_MB");
        QCOMPARE(resolveStreamBufferBytes(16), qint64(16) * 1024 * 1024);
        qputenv("MUZAITEN_STREAM_BUFFER_MB", "8");
        QCOMPARE(resolveStreamBufferBytes(16), qint64(8) * 1024 * 1024);
    }

    void sequentialWebmCuesEndOversizedAndUnindexedSeeks()
    {
        const QByteArray cuesEnd = makeWebmOpusBytes(60, /*withCues=*/true);
        const QByteArray noCues = makeWebmOpusBytes(60, /*withCues=*/false);
        QVERIFY2(cuesEnd.size() > 300 * 1024, "Expected synthetic cues-end WebM/Opus bytes");
        QVERIFY2(noCues.size() > 300 * 1024, "Expected synthetic unindexed WebM/Opus bytes");

        QTcpServer server;
        QVERIFY(server.listen(QHostAddress::LocalHost));
        QList<QByteArray> allRequests;

        connect(&server, &QTcpServer::newConnection, &server, [&] {
            auto *socket = server.nextPendingConnection();
            connect(socket, &QTcpSocket::disconnected, socket, &QObject::deleteLater);
            connect(socket, &QTcpSocket::readyRead, socket, [&, socket] {
                if (!socket->peek(4096).contains("\r\n\r\n")) return;
                const QByteArray req = socket->readAll();
                allRequests.append(req);
                if (req.contains("/fail-500")) {
                    socket->write("HTTP/1.1 500 Internal Server Error\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
                    socket->disconnectFromHost();
                    return;
                }
                const QByteArray &body = req.contains("/no-cues") ? noCues : cuesEnd;
                socket->write("HTTP/1.1 200 OK\r\nContent-Type: audio/webm\r\nAccept-Ranges: bytes\r\nContent-Length: "
                              + QByteArray::number(body.size()) + "\r\nConnection: close\r\n\r\n" + body);
                socket->disconnectFromHost();
            });
        });

        // A. Sequential cues-end larger than buffer capacity recovers via audio-pad skip with 0 Range headers.
        {
            allRequests.clear();
            TrackedResolver resolver;
            resolver.currentUrl = QUrl(QStringLiteral("http://127.0.0.1:%1/cues-end").arg(server.serverPort()));
            resolver.revalidateUrl = resolver.currentUrl;
            resolver.representation.mode = StreamRepresentation::Mode::Sequential;

            auto *backend = new GStreamerPlaybackBackend;
            backend->setStreamFetcherModeOverride(StreamFetcherMode::Host);
            backend->setStreamBufferCapacityOverride(256 * 1024);
            PlayerCore player(backend);
            player.setMediaResolver(&resolver);
            Track track;
            track.path = MediaRef{QStringLiteral("example.fetcher"), QStringLiteral("oversized-cues")}.toUri();
            track.durationMs = 60000;
            player.resetQueue({track});
            player.playAt(0);
            QTRY_VERIFY_WITH_TIMEOUT(backend->state() == PlaybackBackend::State::Playing && backend->position() >= 250, 5000);

            player.seekTo(25000);
            QTRY_VERIFY_WITH_TIMEOUT(backend->state() == PlaybackBackend::State::Playing
                                         && backend->position() >= 25200 && backend->position() < 35000,
                                     10000);
            QVERIFY(player.playbackErrorCode().isEmpty());
            for (const QByteArray &req : allRequests) {
                QVERIFY2(!req.toLower().contains("\nrange:"), "Sequential oversized seek must not send Range");
            }
            player.stop();
        }

        // B. Sequential unindexed (no-cues) forward and backward seeks under both Host and GStreamer fetchers.
        for (const StreamFetcherMode mode : {StreamFetcherMode::Host, StreamFetcherMode::GStreamer}) {
            allRequests.clear();
            TrackedResolver resolver;
            resolver.currentUrl = QUrl(QStringLiteral("http://127.0.0.1:%1/no-cues").arg(server.serverPort()));
            resolver.revalidateUrl = resolver.currentUrl;
            resolver.representation.mode = StreamRepresentation::Mode::Sequential;

            auto *backend = new GStreamerPlaybackBackend;
            backend->setStreamFetcherModeOverride(mode);
            PlayerCore player(backend);
            player.setMediaResolver(&resolver);
            Track track;
            track.path = MediaRef{QStringLiteral("example.fetcher"), QStringLiteral("unindexed-webm")}.toUri();
            track.durationMs = 60000;
            player.resetQueue({track});
            player.playAt(0);
            QTRY_VERIFY_WITH_TIMEOUT(backend->state() == PlaybackBackend::State::Playing && backend->position() >= 250, 5000);

            player.seekTo(20000);
            QTRY_VERIFY_WITH_TIMEOUT(backend->state() == PlaybackBackend::State::Playing
                                         && backend->position() >= 20200 && backend->position() < 28000,
                                     8000);
            player.seekTo(8000);
            QTRY_VERIFY_WITH_TIMEOUT(backend->state() == PlaybackBackend::State::Playing
                                         && backend->position() >= 8200 && backend->position() < 15000,
                                     8000);
            QVERIFY(player.playbackErrorCode().isEmpty());
            if (mode == StreamFetcherMode::Host) {
                for (const QByteArray &req : allRequests) {
                    QVERIFY2(!req.toLower().contains("\nrange:"), "Host sequential unindexed seek must not send Range");
                }
            }
            player.stop();
        }

        // C. Forced HTTP 500 records fixed reason code source_open_failed in backend, PlayerCore, and TimingHistory.
        {
            const bool prevCollecting = PlaybackTiming::collecting;
            PlaybackTiming::collecting = true;
            const auto restoreTiming = qScopeGuard([prevCollecting] { PlaybackTiming::collecting = prevCollecting; });

            TrackedResolver resolver;
            resolver.currentUrl = QUrl(QStringLiteral("http://127.0.0.1:%1/fail-500").arg(server.serverPort()));
            resolver.representation.mode = StreamRepresentation::Mode::Sequential;

            auto *backend = new GStreamerPlaybackBackend;
            backend->setStreamFetcherModeOverride(StreamFetcherMode::Host);
            PlayerCore player(backend);
            player.setMediaResolver(&resolver);
            Track track;
            track.path = MediaRef{QStringLiteral("example.fetcher"), QStringLiteral("fail-500")}.toUri();
            player.resetQueue({track});
            const quint64 attempt = PlaybackTiming::request();
            player.playAt(0, true, false, false, true, ResolvePurpose::Play, attempt);

            QTRY_COMPARE_WITH_TIMEOUT(backend->state(), PlaybackBackend::State::Error, 5000);
            QCOMPARE(backend->lastErrorCode(), QStringLiteral("source_open_failed"));
            QCOMPARE(player.playbackErrorCode(), QStringLiteral("source_open_failed"));
            QVERIFY(!player.playbackErrorMessage().isEmpty());

            const QJsonObject timing = TimingHistory::instance().playback(
                QString::fromLatin1(PlaybackTiming::attemptToken(attempt)), false);
            bool sawReason = false;
            for (const QJsonValue &playVal : timing.value(QStringLiteral("plays")).toArray()) {
                for (const QJsonValue &rowVal : playVal.toObject().value(QStringLiteral("rows")).toArray()) {
                    const QJsonObject row = rowVal.toObject();
                    if (!row.value(QStringLiteral("ok")).toBool(true)
                        && row.value(QStringLiteral("reason")).toString() == QLatin1String("source_open_failed")) {
                        sawReason = true;
                    }
                }
            }
            QVERIFY2(sawReason, "Expected TimingHistory failed row with reason=source_open_failed");
            player.stop();
            QVERIFY(player.playbackErrorCode().isEmpty());
        }
    }

    void rangedFragmentedDashSeeksAfterOpeningEviction()
    {
        const QByteArray dash = makeDashMp4Bytes(60);
        QVERIFY2(dash.size() > 1024 * 1024, "Expected fragmented DASH MP4 larger than small test buffer");

        QTcpServer server;
        QVERIFY(server.listen(QHostAddress::LocalHost));
        int rangeRequests = 0;

        connect(&server, &QTcpServer::newConnection, &server, [&] {
            auto *socket = server.nextPendingConnection();
            connect(socket, &QTcpSocket::disconnected, socket, &QObject::deleteLater);
            connect(socket, &QTcpSocket::readyRead, socket, [&, socket] {
                if (!socket->peek(4096).contains("\r\n\r\n")) return;
                const QByteArray req = socket->readAll();
                const QRegularExpression rangeRe(u"Range: bytes=(\\d+)-(\\d*)"_s,
                                                 QRegularExpression::CaseInsensitiveOption);
                const auto m = rangeRe.match(QString::fromLatin1(req));
                if (m.hasMatch()) {
                    ++rangeRequests;
                    const qint64 start = m.captured(1).toLongLong();
                    const qint64 end = m.captured(2).isEmpty()
                        ? dash.size() - 1
                        : std::min<qint64>(m.captured(2).toLongLong(), dash.size() - 1);
                    const QByteArray slice = dash.mid(start, end - start + 1);
                    socket->write("HTTP/1.1 206 Partial Content\r\nContent-Type: audio/mp4\r\n"
                                  "ETag: \"dash-v1\"\r\nAccept-Ranges: bytes\r\nContent-Range: bytes "
                                  + QByteArray::number(start) + "-" + QByteArray::number(end) + "/"
                                  + QByteArray::number(dash.size()) + "\r\nContent-Length: "
                                  + QByteArray::number(slice.size()) + "\r\nConnection: close\r\n\r\n" + slice);
                } else {
                    socket->write("HTTP/1.1 200 OK\r\nContent-Type: audio/mp4\r\n"
                                  "ETag: \"dash-v1\"\r\nAccept-Ranges: bytes\r\nContent-Length: "
                                  + QByteArray::number(dash.size()) + "\r\nConnection: close\r\n\r\n" + dash);
                }
                socket->disconnectFromHost();
            });
        });

        TrackedResolver resolver;
        resolver.currentUrl = QUrl(QStringLiteral("http://127.0.0.1:%1/dash.m4a").arg(server.serverPort()));
        resolver.representation.mode = StreamRepresentation::Mode::Ranged;
        resolver.representation.contentLength = dash.size();
        resolver.representation.etag = u"\"dash-v1\""_s;
        resolver.durationMs = 60000;

        auto *backend = new GStreamerPlaybackBackend;
        backend->setStreamFetcherModeOverride(StreamFetcherMode::Host);
        backend->setStreamBufferCapacityOverride(256 * 1024);
        PlayerCore player(backend);
        player.setMediaResolver(&resolver);
        Track track;
        track.path = MediaRef{u"example.fetcher"_s, u"dash-evict"_s}.toUri();
        track.durationMs = 60000;
        player.resetQueue({track});
        player.playAt(0);
        QTRY_VERIFY_WITH_TIMEOUT(backend->state() == PlaybackBackend::State::Playing && backend->position() >= 250, 5000);

        player.seekTo(15000);
        QTRY_VERIFY_WITH_TIMEOUT(backend->state() == PlaybackBackend::State::Playing
                                     && backend->position() >= 15200 && backend->position() < 23000,
                                 8000);
        // Advance far enough to push the 256 KiB sliding buffer past byte 0.
        player.seekTo(45000);
        QTRY_VERIFY_WITH_TIMEOUT(backend->state() == PlaybackBackend::State::Playing
                                     && backend->position() >= 45200 && backend->position() < 53000,
                                 8000);
        // Backward seek after opening eviction must rewind via opening cache / Range without re-resolving.
        player.seekTo(20000);
        QTRY_VERIFY_WITH_TIMEOUT(backend->state() == PlaybackBackend::State::Playing
                                     && backend->position() >= 20200 && backend->position() < 28000,
                                 8000);
        QCOMPARE(resolver.resolutions, 1);
        QVERIFY(rangeRequests >= 1);
        QVERIFY(player.playbackErrorCode().isEmpty());
        player.stop();
    }

    void adoptedPreparedSessionRebindsRuntimeHooks()
    {
        const QByteArray wav = makeToneWavBytes(440.0, 20000);
        QTcpServer server;
        QVERIFY(server.listen(QHostAddress::LocalHost));
        int requests = 0;
        QTcpSocket *firstSocket = nullptr;

        connect(&server, &QTcpServer::newConnection, &server, [&] {
            auto *socket = server.nextPendingConnection();
            connect(socket, &QTcpSocket::disconnected, socket, &QObject::deleteLater);
            connect(socket, &QTcpSocket::readyRead, socket, [&, socket] {
                if (!socket->peek(4096).contains("\r\n\r\n")) return;
                const QByteArray req = socket->readAll();
                ++requests;
                const QRegularExpression rangeRe(u"Range: bytes=(\\d+)-"_s,
                                                 QRegularExpression::CaseInsensitiveOption);
                const auto m = rangeRe.match(QString::fromLatin1(req));
                if (!m.hasMatch()) {
                    firstSocket = socket;
                    socket->write("HTTP/1.1 200 OK\r\nContent-Type: audio/wav\r\nETag: \"v1\"\r\n"
                                  "Accept-Ranges: bytes\r\nContent-Length: "
                                  + QByteArray::number(wav.size()) + "\r\nConnection: keep-alive\r\n\r\n"
                                  + wav.left(12 * 16000 + 44));
                    socket->flush();
                    return;
                }
                const qint64 start = m.captured(1).toLongLong();
                const QByteArray tail = wav.mid(start);
                socket->write("HTTP/1.1 206 Partial Content\r\nContent-Type: audio/wav\r\nETag: \"v2-mismatch\"\r\n"
                              "Accept-Ranges: bytes\r\nContent-Range: bytes "
                              + QByteArray::number(start) + "-" + QByteArray::number(wav.size() - 1) + "/"
                              + QByteArray::number(wav.size()) + "\r\nContent-Length: "
                              + QByteArray::number(tail.size()) + "\r\nConnection: close\r\n\r\n" + tail);
                socket->disconnectFromHost();
            });
        });

        const bool prevCollecting = PlaybackTiming::collecting;
        PlaybackTiming::collecting = true;
        const auto restoreTiming = qScopeGuard([prevCollecting] { PlaybackTiming::collecting = prevCollecting; });

        GStreamerPlaybackBackend backend;
        backend.setStreamFetcherModeOverride(StreamFetcherMode::Host);
        backend.setServiceSourceCheck([](const QUrl &) { return true; });
        const QUrl url(u"http://127.0.0.1:"_s + QString::number(server.serverPort()) + u"/adopt"_s);
        PlaybackBackend::ServiceStreamInfo info;
        info.deliveryKind = u"loopback-gateway"_s;
        info.openingKey = u"adopt-rebind"_s;
        info.extensionId = u"example.fetcher"_s;
        info.connectionId = u"acct-1"_s;
        info.bitrateKbps = 128;
        info.durationMs = 20000;
        info.representation.mode = StreamRepresentation::Mode::Ranged;
        info.representation.contentLength = wav.size();
        info.representation.etag = u"\"v1\""_s;

        backend.prepareServiceOpening(url, info, false);
        QTRY_VERIFY_WITH_TIMEOUT(backend.preparedServiceOpeningUsable(url), 3000);
        QTRY_VERIFY_WITH_TIMEOUT(backend.serviceOpeningCacheBytes() > 100000, 3000);
        QVERIFY(firstSocket != nullptr);

        const quint64 attempt = PlaybackTiming::request();
        backend.setTimingAttempt(attempt);
        backend.setSourceIdentity(MediaRef{u"example.fetcher"_s, u"adopt"_s}.toUri(), url);
        backend.setServiceStreamInfo(url, info);
        backend.play(url);
        QTRY_VERIFY_WITH_TIMEOUT(backend.state() == PlaybackBackend::State::Playing && backend.position() >= 100, 3000);
        QVERIFY(hasTimingStage(attempt, u"prepared-hit", true));
        QCOMPARE(requests, 1);

        // Dropping the upstream socket after adoption forces a Range continuation whose validator mismatches.
        // Without rebindRuntimeHooks(), continuationRejected would remain unbound and never surface an error.
        firstSocket->disconnectFromHost();
        QTRY_COMPARE_WITH_TIMEOUT(backend.state(), PlaybackBackend::State::Error, 5000);
        QCOMPARE(backend.lastErrorCode(), u"continuation_rejected"_s);
        backend.stop();
    }

    void seekPastEndFinishesCleanlyAndClampsWhenPaused()
    {
        const QByteArray webm = makeWebmOpusBytes(30, /*withCues=*/false);
        QVERIFY(!webm.isEmpty());
        QTcpServer server;
        QVERIFY(server.listen(QHostAddress::LocalHost));
        int requests = 0;

        connect(&server, &QTcpServer::newConnection, &server, [&] {
            auto *socket = server.nextPendingConnection();
            connect(socket, &QTcpSocket::disconnected, socket, &QObject::deleteLater);
            connect(socket, &QTcpSocket::readyRead, socket, [&, socket] {
                if (!socket->peek(4096).contains("\r\n\r\n")) return;
                socket->readAll();
                ++requests;
                socket->write("HTTP/1.1 200 OK\r\nContent-Type: audio/webm\r\nAccept-Ranges: bytes\r\nContent-Length: "
                              + QByteArray::number(webm.size()) + "\r\nConnection: close\r\n\r\n" + webm);
                socket->disconnectFromHost();
            });
        });

        TrackedResolver resolver;
        resolver.currentUrl = QUrl(QStringLiteral("http://127.0.0.1:%1/past-end").arg(server.serverPort()));
        resolver.representation.mode = StreamRepresentation::Mode::Sequential;
        resolver.durationMs = 30000;

        auto *backend = new GStreamerPlaybackBackend;
        backend->setStreamFetcherModeOverride(StreamFetcherMode::Host);
        PlayerCore player(backend);
        player.setMediaResolver(&resolver);

        Track t1;
        t1.path = MediaRef{u"example.fetcher"_s, u"past-end-1"_s}.toUri();
        t1.durationMs = 30000;
        Track t2;
        t2.path = MediaRef{u"example.fetcher"_s, u"past-end-2"_s}.toUri();
        t2.durationMs = 30000;

        // 1. Playing single track: seek past end stops cleanly with no error and no extra fetch.
        player.resetQueue({t1});
        player.playAt(0);
        QTRY_VERIFY_WITH_TIMEOUT(backend->state() == PlaybackBackend::State::Playing && backend->position() >= 250, 5000);
        const int reqBefore = requests;
        player.seekTo(30000000);
        QTRY_COMPARE_WITH_TIMEOUT(backend->state(), PlaybackBackend::State::Stopped, 4000);
        QVERIFY(player.playbackErrorCode().isEmpty());
        QCOMPARE(requests, reqBefore);

        // 2. Playing 2-track queue: seek past end advances cleanly to track 2.
        player.resetQueue({t1, t2});
        player.playAt(0);
        QTRY_VERIFY_WITH_TIMEOUT(backend->state() == PlaybackBackend::State::Playing && backend->position() >= 250, 5000);
        player.seekTo(30000000);
        QTRY_VERIFY_WITH_TIMEOUT(player.queueIndex() == 1
                                     && backend->state() == PlaybackBackend::State::Playing
                                     && backend->position() >= 150,
                                 5000);
        QVERIFY(player.playbackErrorCode().isEmpty());

        // 3. Paused track: seek past end clamps near duration without error.
        player.pause();
        QTRY_COMPARE_WITH_TIMEOUT(backend->state(), PlaybackBackend::State::Paused, 3000);
        player.seekTo(30000000);
        QTRY_VERIFY_WITH_TIMEOUT(backend->state() == PlaybackBackend::State::Paused
                                     && backend->position() >= 28000 && backend->position() <= 30000,
                                 5000);
        QVERIFY(player.playbackErrorCode().isEmpty());
        player.stop();
    }

    void unrecoverableServiceSeekEmitsExplicitErrorCode()
    {
        const QByteArray webm = makeWebmOpusBytes(60, /*withCues=*/false);
        QVERIFY(webm.size() > 300 * 1024);
        QTcpServer server;
        QVERIFY(server.listen(QHostAddress::LocalHost));

        connect(&server, &QTcpServer::newConnection, &server, [&] {
            auto *socket = server.nextPendingConnection();
            connect(socket, &QTcpSocket::disconnected, socket, &QObject::deleteLater);
            connect(socket, &QTcpSocket::readyRead, socket, [&, socket] {
                if (!socket->peek(4096).contains("\r\n\r\n")) return;
                socket->readAll();
                socket->write("HTTP/1.1 200 OK\r\nContent-Type: audio/webm\r\nAccept-Ranges: bytes\r\nContent-Length: "
                              + QByteArray::number(webm.size()) + "\r\nConnection: close\r\n\r\n" + webm);
                socket->disconnectFromHost();
            });
        });

        // No serviceReResolve callback wired: once the 256 KiB sequential buffer evicts byte 0,
        // backward seek cannot rewind or re-resolve and must surface explicit seek_failed instead of ignoring.
        GStreamerPlaybackBackend backend;
        backend.setStreamFetcherModeOverride(StreamFetcherMode::Host);
        backend.setStreamBufferCapacityOverride(256 * 1024);
        backend.setServiceSourceCheck([](const QUrl &) { return true; });
        const QUrl url(QStringLiteral("http://127.0.0.1:%1/no-reresolve").arg(server.serverPort()));
        PlaybackBackend::ServiceStreamInfo info;
        info.deliveryKind = u"loopback-gateway"_s;
        info.extensionId = u"example.fetcher"_s;
        info.durationMs = 60000;
        info.representation.mode = StreamRepresentation::Mode::Sequential;
        backend.setSourceIdentity(MediaRef{u"example.fetcher"_s, u"no-reresolve"_s}.toUri(), url);
        backend.setServiceStreamInfo(url, info);
        backend.play(url);
        QTRY_VERIFY_WITH_TIMEOUT(backend.state() == PlaybackBackend::State::Playing && backend.position() >= 250, 5000);

        backend.seek(45000);
        QTRY_VERIFY_WITH_TIMEOUT(backend.state() == PlaybackBackend::State::Playing
                                     && backend.position() >= 45200 && backend.position() < 54000,
                                 8000);

        backend.seek(10000);
        QTRY_COMPARE_WITH_TIMEOUT(backend.state(), PlaybackBackend::State::Error, 5000);
        QCOMPARE(backend.lastErrorCode(), u"seek_failed"_s);
        backend.stop();
    }

    void backwardSeekDuringReadAndSmallBufferForwardSkipNeverDropBytes()
    {
        // Build deterministic 320 KiB payload where every 4-byte word encodes its index.
        constexpr qint64 kTotalBytes = 320 * 1024;
        QByteArray payload(static_cast<qsizetype>(kTotalBytes), Qt::Uninitialized);
        for (qint64 i = 0; i < kTotalBytes / 4; ++i) {
            const quint32 v = static_cast<quint32>(i);
            std::memcpy(payload.data() + i * 4, &v, 4);
        }

        // 1. Concurrent backward in-buffer seeks while chunks trickle into a small buffer
        //    must retain spillover bytes and deliver an exact byte-for-byte stream.
        {
            QTcpServer server;
            QVERIFY(server.listen(QHostAddress::LocalHost));
            QPointer<QTcpSocket> activeSocket;
            qint64 sent = 0;
            QTimer trickle;
            trickle.setInterval(2);
            connect(&server, &QTcpServer::newConnection, &server, [&] {
                auto *socket = server.nextPendingConnection();
                activeSocket = socket;
                connect(socket, &QTcpSocket::disconnected, socket, &QObject::deleteLater);
                connect(socket, &QTcpSocket::readyRead, socket, [&, socket] {
                    if (!socket->peek(4096).contains("\r\n\r\n")) return;
                    socket->readAll();
                    socket->write("HTTP/1.1 200 OK\r\nContent-Type: application/octet-stream\r\nContent-Length: "
                                  + QByteArray::number(payload.size()) + "\r\nConnection: close\r\n\r\n");
                    // Send initial 48 KiB immediately, then trickle 16 KiB per tick.
                    const qint64 first = 48 * 1024;
                    socket->write(payload.constData(), first);
                    sent = first;
                    trickle.start();
                });
            });
            connect(&trickle, &QTimer::timeout, &server, [&] {
                if (!activeSocket || sent >= payload.size()) {
                    trickle.stop();
                    if (activeSocket) activeSocket->disconnectFromHost();
                    return;
                }
                const qint64 chunk = std::min<qint64>(16 * 1024, payload.size() - sent);
                activeSocket->write(payload.constData() + sent, chunk);
                sent += chunk;
            });

            HostStreamFetcher fetcher;
            NetworkStreamRequest req;
            req.url = QUrl(QStringLiteral("http://127.0.0.1:%1/spillover").arg(server.serverPort()));
            req.deliveryKind = u"loopback-gateway"_s;
            req.representation.mode = StreamRepresentation::Mode::Sequential;
            req.bufferCapacityBytes = 64 * 1024;
            req.bitrateKbps = 512;

            auto session = fetcher.open(std::move(req));
            QTRY_VERIFY_WITH_TIMEOUT(session->stats().windowEnd >= 48 * 1024, 3000);

            // Read forward near the end of the 64 KiB buffer, then seek back to 0 repeatedly
            // while network chunks are arriving, triggering the TOCTOU spillover path.
            QByteArray collected;
            collected.reserve(static_cast<qsizetype>(kTotalBytes));
            int backwardSeeks = 0;
            QElapsedTimer guard;
            guard.start();
            while (collected.size() < payload.size() && guard.elapsed() < 8000) {
                if (backwardSeeks < 4) {
                    const auto st = session->stats();
                    if (st.readOffset >= 32 * 1024 && st.windowStart == 0 && !st.eof) {
                        QVERIFY(session->requestSeek(0));
                        collected.clear();
                        ++backwardSeeks;
                    }
                }
                qint64 offset = -1;
                const QByteArray slice = session->readBytes(4096, &offset);
                if (!slice.isEmpty()) {
                    QCOMPARE(offset, static_cast<qint64>(collected.size()));
                    const QByteArray expected = payload.mid(static_cast<qsizetype>(offset), slice.size());
                    QCOMPARE(slice, expected);
                    collected.append(slice);
                } else {
                    QCoreApplication::processEvents(QEventLoop::AllEvents, 5);
                }
            }
            QCOMPARE(collected.size(), payload.size());
            QCOMPARE(collected, payload);
            session->cancel();
        }

        // 2. Forward-skip with a 16 KiB buffer (smaller than 64 KiB reply read chunk)
        //    must land cleanly at the exact target offset without dropping trailing bytes.
        {
            QTcpServer server;
            QVERIFY(server.listen(QHostAddress::LocalHost));
            connect(&server, &QTcpServer::newConnection, &server, [&] {
                auto *socket = server.nextPendingConnection();
                connect(socket, &QTcpSocket::disconnected, socket, &QObject::deleteLater);
                connect(socket, &QTcpSocket::readyRead, socket, [&, socket] {
                    if (!socket->peek(4096).contains("\r\n\r\n")) return;
                    socket->readAll();
                    socket->write("HTTP/1.1 200 OK\r\nContent-Type: application/octet-stream\r\nContent-Length: "
                                  + QByteArray::number(payload.size()) + "\r\nConnection: close\r\n\r\n" + payload);
                    socket->disconnectFromHost();
                });
            });

            HostStreamFetcher fetcher;
            NetworkStreamRequest req;
            req.url = QUrl(QStringLiteral("http://127.0.0.1:%1/small-skip").arg(server.serverPort()));
            req.deliveryKind = u"loopback-gateway"_s;
            req.representation.mode = StreamRepresentation::Mode::Sequential;
            req.bufferCapacityBytes = 16 * 1024;
            req.allowSequentialForwardSkip = true;

            auto session = fetcher.open(std::move(req));
            QTRY_VERIFY_WITH_TIMEOUT(session->stats().windowEnd >= 16 * 1024, 3000);

            constexpr qint64 kSkipTarget = 100 * 1024;
            QVERIFY(session->requestSeek(kSkipTarget));

            QByteArray tail;
            tail.reserve(static_cast<qsizetype>(kTotalBytes - kSkipTarget));
            QElapsedTimer guard;
            guard.start();
            while (tail.size() < (kTotalBytes - kSkipTarget) && guard.elapsed() < 8000) {
                qint64 offset = -1;
                const QByteArray slice = session->readBytes(4096, &offset);
                if (!slice.isEmpty()) {
                    QCOMPARE(offset, kSkipTarget + static_cast<qint64>(tail.size()));
                    const QByteArray expected = payload.mid(static_cast<qsizetype>(offset), slice.size());
                    QCOMPARE(slice, expected);
                    tail.append(slice);
                } else {
                    QCoreApplication::processEvents(QEventLoop::AllEvents, 5);
                }
            }
            QCOMPARE(tail.size(), static_cast<qsizetype>(kTotalBytes - kSkipTarget));
            QCOMPARE(tail, payload.mid(static_cast<qsizetype>(kSkipTarget)));
            session->cancel();
        }
    }

    void purgeServiceOpeningsRevokesActiveRangeContinuation()
    {
        const QByteArray wav = makeToneWavBytes(440.0, 4000, 44100);
        QVERIFY(wav.size() > 160 * 1024);
        QTcpServer server;
        QVERIFY(server.listen(QHostAddress::LocalHost));
        QPointer<QTcpSocket> firstSocket;
        int requests = 0;

        connect(&server, &QTcpServer::newConnection, &server, [&] {
            auto *socket = server.nextPendingConnection();
            connect(socket, &QTcpSocket::disconnected, socket, &QObject::deleteLater);
            connect(socket, &QTcpSocket::readyRead, socket, [&, socket] {
                if (!socket->peek(4096).contains("\r\n\r\n")) return;
                socket->readAll();
                ++requests;
                if (requests == 1) {
                    firstSocket = socket;
                    socket->write("HTTP/1.1 200 OK\r\nContent-Type: audio/wav\r\nAccept-Ranges: bytes\r\n"
                                  "ETag: \"rev-1\"\r\nContent-Length: "
                                  + QByteArray::number(wav.size()) + "\r\nConnection: keep-alive\r\n\r\n"
                                  + wav.left(128 * 1024));
                } else {
                    socket->write("HTTP/1.1 206 Partial Content\r\nContent-Type: audio/wav\r\n"
                                  "ETag: \"rev-1\"\r\nContent-Range: bytes "
                                  + QByteArray::number(128 * 1024) + "-" + QByteArray::number(wav.size() - 1)
                                  + "/" + QByteArray::number(wav.size()) + "\r\nContent-Length: "
                                  + QByteArray::number(wav.size() - 128 * 1024) + "\r\nConnection: close\r\n\r\n"
                                  + wav.mid(128 * 1024));
                    socket->disconnectFromHost();
                }
            });
        });

        GStreamerPlaybackBackend backend;
        backend.setStreamFetcherModeOverride(StreamFetcherMode::Host);
        backend.setServiceSourceCheck([](const QUrl &) { return true; });
        const QUrl url(QStringLiteral("http://127.0.0.1:%1/revoke-cont").arg(server.serverPort()));

        PlaybackBackend::ServiceStreamInfo info;
        info.deliveryKind = u"loopback-gateway"_s;
        info.extensionId = u"example.fetcher"_s;
        info.connectionId = u"conn-1"_s;
        info.leaseId = u"lease-1"_s;
        info.openingKey = u"example.fetcher:revoke-cont"_s;
        info.durationMs = 4000;
        info.representation.mode = StreamRepresentation::Mode::Ranged;
        info.representation.contentLength = wav.size();
        info.representation.etag = u"\"rev-1\""_s;
        backend.setSourceIdentity(MediaRef{u"example.fetcher"_s, u"revoke-cont"_s}.toUri(), url);
        backend.setServiceStreamInfo(url, info);
        backend.play(url);

        QTRY_VERIFY_WITH_TIMEOUT(backend.state() == PlaybackBackend::State::Playing && backend.position() >= 100, 3000);
        QVERIFY(firstSocket != nullptr);
        QCOMPARE(requests, 1);

        // Revoking the active lease prevents any further HTTP Range continuation after disconnect.
        backend.purgeServiceOpenings(u"example.fetcher"_s, u"conn-1"_s, u"lease-1"_s);
        firstSocket->disconnectFromHost();

        QTRY_COMPARE_WITH_TIMEOUT(backend.state(), PlaybackBackend::State::Error, 5000);
        QCOMPARE(backend.lastErrorCode(), u"continuation_rejected"_s);
        QCOMPARE(requests, 1);
        backend.stop();
    }
};

QTEST_GUILESS_MAIN(HostStreamFetcherTest)
#include "test_host_stream_fetcher.moc"

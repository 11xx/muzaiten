#include "core/MediaRef.h"
#include "core/PlaybackTiming.h"
#include "core/StreamRepresentation.h"
#include "core/TimingHistory.h"
#include "playback/GStreamerPlaybackBackend.h"
#include "playback/HostStreamFetcher.h"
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
#include <QRegularExpression>
#include <QScopeGuard>
#include <QSignalSpy>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTemporaryDir>
#include <QTimer>
#include <QUrl>
#include <QtTest/QtTest>

#include <algorithm>
#include <cmath>

using namespace Qt::StringLiterals;

namespace {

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
    QString deliveryKind = QStringLiteral("loopback-gateway");
    int bitrateKbps = 0;
    qint64 durationMs = 0;
    int resolutions = 0;
    int activeReads = 0;
    int totalBegunReads = 0;
    int totalEndedReads = 0;
    QStringList issuedLeases;
    QStringList releasedLeases;
    LeaseInvalidated invalidateCb;

    void setLeaseInvalidatedCallback(LeaseInvalidated cb) override { invalidateCb = std::move(cb); }

    Async::RequestId resolve(const Track &track, ResolvePurpose purpose, Done done) override
    {
        const auto id = static_cast<Async::RequestId>(++resolutions);
        PlayableSource source;
        source.url = (purpose == ResolvePurpose::Revalidate && !revalidateUrl.isEmpty())
            ? revalidateUrl : currentUrl;
        source.local = false;
        source.deliveryKind = deliveryKind;
        source.extensionId = QStringLiteral("example.fetcher");
        source.expiresAtMs = QDateTime::currentMSecsSinceEpoch() + 60000;
        source.representation = representation;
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
};

} // namespace

class HostStreamFetcherTest final : public QObject {
    Q_OBJECT

private slots:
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
                              + wav.left(136044)); // 8.5 s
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
        QCOMPARE(kDefaultStreamBufferMb, 16);

        p.streamFetcher = QStringLiteral("host");
        p.streamBufferMb = 24;
        const PlaybackProfile roundTripped = playbackProfileFromJson(playbackProfileToJson(p));
        QCOMPARE(roundTripped.streamFetcher, QStringLiteral("host"));
        QCOMPARE(roundTripped.streamBufferMb, 24);

        const PlaybackProfile clamped = playbackProfileFromJson(
            QStringLiteral(R"({"streamFetcher":"invalid","streamBufferMb":9999})"));
        QCOMPARE(clamped.streamFetcher, QStringLiteral("auto"));
        QCOMPARE(clamped.streamBufferMb, 256);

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
};

QTEST_GUILESS_MAIN(HostStreamFetcherTest)
#include "test_host_stream_fetcher.moc"

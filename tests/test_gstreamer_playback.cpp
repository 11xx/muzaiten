#include <QMutex>
#include <QTimer>

#define private public
#include "playback/GStreamerPlaybackBackend.h"
#undef private
#include "core/MediaRef.h"
#include "core/PlaybackTiming.h"
#include "core/TimingHistory.h"
#include "playback/OutputEndpointMonitor.h"
#include "playback/QtPlaybackBackend.h"
#include "player/PlayerCore.h"

#include <QDataStream>
#include <QElapsedTimer>
#include <QFile>
#include <QRegularExpression>
#include <QScopeGuard>
#include <QSignalSpy>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTemporaryDir>
#include <QUrl>
#include <QtTest/QtTest>

#include <algorithm>
#include <cmath>

#include <gst/gst.h>

namespace {

bool writeToneWav(const QString &path, double frequencyHz, int durationMs)
{
    constexpr quint32 sampleRate = 8000;
    constexpr quint16 channels = 1;
    constexpr quint16 bitsPerSample = 16;
    const quint32 sampleCount = sampleRate * static_cast<quint32>(durationMs) / 1000;
    const quint32 dataBytes = sampleCount * channels * (bitsPerSample / 8);

    QFile file(path);
    if (!file.open(QIODevice::WriteOnly)) {
        return false;
    }
    QDataStream out(&file);
    out.setByteOrder(QDataStream::LittleEndian);
    out.writeRawData("RIFF", 4);
    out << quint32{36 + dataBytes};
    out.writeRawData("WAVEfmt ", 8);
    out << quint32{16} << quint16{1} << channels << sampleRate;
    out << quint32{sampleRate * channels * (bitsPerSample / 8)};
    out << quint16{channels * (bitsPerSample / 8)} << bitsPerSample;
    out.writeRawData("data", 4);
    out << dataBytes;

    constexpr double tau = 6.2831853071795864769;
    for (quint32 sample = 0; sample < sampleCount; ++sample) {
        const double phase = tau * frequencyHz * static_cast<double>(sample)
            / static_cast<double>(sampleRate);
        out << static_cast<qint16>(std::sin(phase) * 12000.0);
    }
    return out.status() == QDataStream::Ok;
}

// The initial response delivers 1.5 seconds of PCM. A flushing seek must
// request a new byte range before it can preroll at the requested position.
class RangeAudioServer final : public QTcpServer {
public:
    RangeAudioServer(QByteArray wav, int seekDelayMs)
        : m_wav(std::move(wav)), m_seekDelayMs(seekDelayMs)
    {
        connect(this, &QTcpServer::newConnection, this, [this] {
            auto *socket = nextPendingConnection();
            connect(socket, &QTcpSocket::readyRead, socket, [this, socket] {
                if (!socket->peek(socket->bytesAvailable()).contains("\r\n\r\n")) return;
                const auto request = QString::fromLatin1(socket->readAll());
                static const QRegularExpression range(QStringLiteral("^Range: bytes=(\\d+)-(\\d*)"),
                    QRegularExpression::CaseInsensitiveOption | QRegularExpression::MultilineOption);
                const auto match = range.match(request);
                const auto first = match.captured(1).toLongLong();
                const auto last = match.capturedLength(2) > 0
                    ? match.captured(2).toLongLong() : m_wav.size() - 1;
                offsets.append(first);
                QByteArray headers = "HTTP/1.1 ";
                if (match.hasMatch()) {
                    headers += "206 Partial Content\r\nContent-Range: bytes " + QByteArray::number(first)
                        + "-" + QByteArray::number(last) + "/" + QByteArray::number(m_wav.size());
                } else {
                    headers += "200 OK";
                }
                socket->write(headers + "\r\nContent-Type: audio/wav\r\nAccept-Ranges: bytes\r\n"
                              "ETag: \"range-v1\"\r\nContent-Length: "
                              + QByteArray::number(last - first + 1) + "\r\nConnection: close\r\n\r\n");
                if (offsets.size() == 1) {
                    socket->write(m_wav.first(24044));
                } else if (m_seekDelayMs >= 0) {
                    QTimer::singleShot(m_seekDelayMs, Qt::PreciseTimer, socket, [this, socket, first, last] {
                        socket->write(m_wav.mid(first, last - first + 1));
                        socket->disconnectFromHost();
                    });
                }
            });
        });
    }

    QList<qint64> offsets;

private:
    const QByteArray m_wav;
    const int m_seekDelayMs;
};

class DelayedServiceResolver final : public MediaResolver {
public:
    QUrl original, replacement;
    bool grantLease = false;
    QString connectionId;
    StreamRepresentation representation;
    qint64 now = 1000;
    int resolutions = 0;
    QList<PlaybackSessionEvent> admissions;
    std::function<void()> replace;
    LeaseInvalidated invalidate;
    void setLeaseInvalidatedCallback(LeaseInvalidated callback) override { invalidate = std::move(callback); }

    Async::RequestId resolve(const Track &track, ResolvePurpose purpose, Done done) override
    {
        const auto id = static_cast<Async::RequestId>(++resolutions);
        PlayableSource source;
        source.url = purpose == ResolvePurpose::Revalidate ? replacement : original;
        source.extensionId = QStringLiteral("example.native");
        source.connectionId = connectionId;
        source.expiresAtMs = now + 60000;
        source.representation = representation;
        if (grantLease) {
            source.lease = {source.extensionId, QString::number(id), track.queueOccurrenceId,
                connectionId, 0, 1, source.expiresAtMs};
        }
        auto resolved = [id, source, done = std::move(done)] {
            done({id, 0, Async::Status::Ok, source, {}});
        };
        if (purpose == ResolvePurpose::Revalidate) replace = std::move(resolved);
        else resolved();
        return id;
    }
    void cancel(Async::RequestId) override { replace = {}; }
    bool requiresPlaybackAdmission(const Track &) const override { return true; }
    void admitPlayback(const PlaybackSessionEvent &event, AdmissionDone done) override
    {
        admissions.append(event);
        done(true, {});
    }
};

} // namespace

class GStreamerPlaybackTest final : public QObject {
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

    void networkContinuationDripAndHold()
    {
        QTemporaryDir dir;
        const auto audioPath = dir.filePath(QStringLiteral("drip.wav"));
        QVERIFY(writeToneWav(audioPath, 440.0, 3000));
        QFile audio(audioPath);
        QVERIFY(audio.open(QIODevice::ReadOnly));
        const QByteArray bytes = audio.readAll();
        QTcpServer server;
        QVERIFY(server.listen(QHostAddress::LocalHost));
        const QUrl url(QStringLiteral("http://127.0.0.1:%1/drip").arg(server.serverPort()));
        GStreamerPlaybackBackend backend;
        backend.setServiceSourceCheck([](const QUrl &) { return true; });
        const auto previousCollecting = PlaybackTiming::collecting;
        PlaybackTiming::collecting = true;
        const auto restore = qScopeGuard([previousCollecting] { PlaybackTiming::collecting = previousCollecting; });
        const auto attempt = PlaybackTiming::request();
        backend.setStreamFetcherModeOverride(StreamFetcherMode::Host);
        backend.setContinuationStallTimeoutMs(350);
        backend.setTimingAttempt(attempt);
        backend.setSourceIdentity(MediaRef{QStringLiteral("example.drip"), QStringLiteral("song")}.toUri(), url);
        backend.play(url);
        QTRY_VERIFY(server.hasPendingConnections());
        auto *socket = server.nextPendingConnection();
        QTRY_VERIFY(socket->canReadLine());
        socket->readAll();
        socket->write("HTTP/1.1 200 OK\r\nContent-Type: audio/wav\r\nContent-Length: "
                      + QByteArray::number(bytes.size()) + "\r\n\r\n" + bytes.first(1024));
        socket->flush();
        const auto hasStage = [attempt](QStringView stage) {
            const auto plays = TimingHistory::instance().playback(
                QString::fromLatin1(PlaybackTiming::attemptToken(attempt)), false).value(QStringLiteral("plays")).toArray();
            if (plays.isEmpty()) return false;
            for (const auto &row : plays.first().toObject().value(QStringLiteral("rows")).toArray())
                if (row.toObject().value(QStringLiteral("stage")).toString() == stage) return true;
            return false;
        };
        QTRY_VERIFY(hasStage(u"source-first-buffer"));
        QVERIFY(!hasStage(u"network-continuation-progress"));
        socket->write(bytes.mid(1024, 8000));
        socket->flush();
        QTRY_VERIFY(hasStage(u"fetcher-continuation-stalled"));
        QVERIFY(!hasStage(u"network-continuation-progress"));
        socket->write(bytes.mid(9024));
        socket->disconnectFromHost();
    }

    void stalledHttpOpenPausesUntilExplicitPlay()
    {
        QTcpServer server;
        QVERIFY(server.listen(QHostAddress::LocalHost));
        DelayedServiceResolver resolver;
        resolver.grantLease = true;
        resolver.connectionId = QStringLiteral("fixture-account");
        resolver.original = QUrl(QStringLiteral("http://127.0.0.1:%1/audio").arg(server.serverPort()));
        auto *backend = new GStreamerPlaybackBackend;
        PlayerCore player(backend);
        player.setClock([&] { return resolver.now; });
        player.setMediaResolver(&resolver);
        QSignalSpy reports(&player, &PlayerCore::playbackSessionEvent);
        QSignalSpy skipped(&player, &PlayerCore::trackStartSkipped);
        Track track;
        track.path = MediaRef{QStringLiteral("example.native"), QStringLiteral("item")}.toUri();
        player.resetQueue({track});
        player.playAt(0);
        QTRY_VERIFY(server.hasPendingConnections());
        auto *socket = server.nextPendingConnection();
        QTRY_VERIFY(socket->canReadLine());
        socket->write("HTTP/1.1 200 OK\r\nContent-Type: audio/wav\r\nContent-Length: 64000\r\n\r\n");
        socket->flush();
        QVERIFY(backend->m_transitionTimer.isActive());
        backend->m_transitionTimer.start(30);
        player.play();
        QVERIFY(backend->m_transitionTimer.remainingTime() <= 30);
        QTRY_COMPARE(backend->state(), PlaybackBackend::State::Paused);
        QVERIFY(!backend->hasSource());
        QVERIFY(!backend->m_pollTimer.isActive());
        QCOMPARE(player.playbackStallReason(), QStringLiteral("Playback timed out waiting for audio"));
        QCOMPARE(player.queueIndex(), 0);
        QCOMPARE(skipped.size(), 0);
        QCOMPARE(std::ranges::count_if(reports, [](const auto &args) {
            return qvariant_cast<PlaybackSessionEvent>(args.front()).kind == PlaybackSessionEvent::Kind::Ended;
        }), 1);
        const auto terminal = qvariant_cast<PlaybackSessionEvent>(reports.last().at(0));
        QCOMPARE(terminal.endReason, PlaybackSessionEvent::EndReason::Error);
        QCOMPARE(terminal.error, QStringLiteral("stream_start_timeout"));
        const auto reason = player.playbackStallReason();
        resolver.invalidate(QStringLiteral("other.extension"), {}, {}, QStringLiteral("extension_disabled"));
        resolver.invalidate(QStringLiteral("example.native"), QStringLiteral("other-account"), {},
                            QStringLiteral("signed_out"));
        QCOMPARE(player.playbackStallReason(), reason);
        player.resumeCurrentAfterOutputSwitch(0, 0, true);
        QCOMPARE(resolver.resolutions, 1);

        QTemporaryDir dir;
        resolver.original = QUrl::fromLocalFile(dir.filePath(QStringLiteral("retry.wav")));
        QVERIFY(writeToneWav(resolver.original.toLocalFile(), 440.0, 2000));
        player.play();
        QTRY_VERIFY(backend->position() > 0);
        QCOMPARE(player.queueIndex(), 0);
        QCOMPARE(resolver.resolutions, 2);
        QVERIFY(player.playbackStallReason().isEmpty());
    }

    void openDeadlineChecksPipelineWhenBusNotificationsAreMissing()
    {
        QTemporaryDir dir;
        const auto url = QUrl::fromLocalFile(dir.filePath(QStringLiteral("audio.wav")));
        QVERIFY(writeToneWav(url.toLocalFile(), 440.0, 4000));
        GStreamerPlaybackBackend backend;
        backend.setServiceSourceCheck([](const QUrl &) { return true; });
        backend.setSourceIdentity(MediaRef{QStringLiteral("example.native"), QStringLiteral("item")}.toUri(), url);
        backend.play(url);
        backend.m_pollTimer.stop();
        GstState current = GST_STATE_NULL;
        gst_element_get_state(backend.m_playbin, &current, nullptr, 2 * GST_SECOND);
        QCOMPARE(current, GST_STATE_PLAYING);
        auto *bus = gst_element_get_bus(backend.m_playbin);
        gst_bus_set_flushing(bus, TRUE);
        gst_bus_set_flushing(bus, FALSE);
        gst_object_unref(bus);
        QVERIFY(backend.m_waitingForTargetState);
        backend.m_transitionTimer.start(30);
        QTRY_COMPARE(backend.state(), PlaybackBackend::State::Playing);
        QVERIFY(backend.hasSource());
        QTRY_VERIFY(backend.position() >= 200);
    }

    void repeatedServiceTransportRequest_data()
    {
        QTest::addColumn<bool>("paused");
        QTest::newRow("play-while-playing") << false;
        QTest::newRow("pause-while-paused") << true;
    }

    void repeatedServiceTransportRequest()
    {
        QFETCH(bool, paused);
        QTemporaryDir dir;
        DelayedServiceResolver resolver;
        resolver.grantLease = true;
        resolver.original = QUrl::fromLocalFile(dir.filePath(QStringLiteral("audio.wav")));
        QVERIFY(writeToneWav(resolver.original.toLocalFile(), 440.0, 30000));
        auto *backend = new GStreamerPlaybackBackend;
        PlaybackProfile profile;
        profile.releaseSinkOnPause = false;
        backend->setProfile(profile);
        PlayerCore player(backend);
        player.setClock([&] { return resolver.now; });
        player.setMediaResolver(&resolver);
        Track track;
        track.path = MediaRef{QStringLiteral("example.native"), QStringLiteral("item")}.toUri();
        player.resetQueue({track});
        player.playAt(0);
        QTRY_VERIFY(backend->position() >= 300);
        const auto session = player.currentPlaybackSessionId();
        const auto lease = player.activeSource().lease;
        if (paused) {
            backend->pause();
            QTRY_COMPARE(backend->state(), PlaybackBackend::State::Paused);
            backend->pause();
        } else {
            player.play();
        }
        const qint64 held = backend->position();
        QVERIFY(!backend->m_transitionTimer.isActive());
        if (!paused) QTRY_VERIFY_WITH_TIMEOUT(backend->position() > held + 150, 1000);
        QTest::qWait(8250);
        QCOMPARE(player.currentPlaybackSessionId(), session);
        QCOMPARE(player.activeSource().lease, lease);
        QCOMPARE(resolver.resolutions, 1);
        QVERIFY(backend->hasSource());
        QVERIFY(player.playbackStallReason().isEmpty());
        QCOMPARE(backend->state(), paused ? PlaybackBackend::State::Paused : PlaybackBackend::State::Playing);
        if (paused) QVERIFY(std::abs(backend->position() - held) < 250);
        else QVERIFY(backend->position() >= held + 7500);
    }

    void bufferingAfterServiceSeek_data()
    {
        QTest::addColumn<int>("waitBeforeSeekMs");
        QTest::addColumn<int>("seekDelayMs");
        QTest::newRow("slow-healthy") << 0 << 4500;
        QTest::newRow("stalled") << 0 << -1;
        QTest::newRow("healthy-after-gap") << 8500 << 3500;
    }

    void bufferingAfterServiceSeek()
    {
        QFETCH(int, waitBeforeSeekMs);
        QFETCH(int, seekDelayMs);
        QTemporaryDir dir;
        QFile wav(dir.filePath(QStringLiteral("audio.wav")));
        QVERIFY(writeToneWav(wav.fileName(), 440.0, 30000));
        QVERIFY(wav.open(QIODevice::ReadOnly));
        const QByteArray wavBytes = wav.readAll();
        RangeAudioServer server(wavBytes, seekDelayMs);
        QVERIFY(server.listen(QHostAddress::LocalHost));
        DelayedServiceResolver resolver;
        resolver.grantLease = true;
        resolver.connectionId = QStringLiteral("fixture-account");
        resolver.original = QUrl(QStringLiteral("http://127.0.0.1:%1/audio").arg(server.serverPort()));
        resolver.representation = {StreamRepresentation::Mode::Ranged, wavBytes.size(),
                                   QStringLiteral("\"range-v1\""), {}};
        auto *backend = new GStreamerPlaybackBackend;
        if (waitBeforeSeekMs > 0) {
            // Allow the pre-seek stall gap to elapse without auto-reopening so the
            // seek itself drives the Range request and resets the 10 s progress timer.
            backend->setContinuationStallTimeoutMs(waitBeforeSeekMs + 4000);
        }
        PlayerCore player(backend);
        player.setClock([&] { return resolver.now; });
        player.setMediaResolver(&resolver);
        QSignalSpy reports(&player, &PlayerCore::playbackSessionEvent);
        QSignalSpy skipped(&player, &PlayerCore::trackStartSkipped);
        Track track;
        track.path = MediaRef{QStringLiteral("example.native"), QStringLiteral("item")}.toUri();
        player.resetQueue({track});
        player.playAt(0);
        QTRY_VERIFY(backend->position() >= 300);
        const auto session = player.currentPlaybackSessionId();
        QTest::qWait(waitBeforeSeekMs);
        QCOMPARE(backend->state(), PlaybackBackend::State::Playing);
        QElapsedTimer elapsed;
        elapsed.start();
        QSignalSpy states(backend, &PlaybackBackend::stateChanged);
        QSignalSpy positions(backend, &PlaybackBackend::positionChanged);
        player.seekTo(15000);
        QTRY_VERIFY(server.offsets.size() >= 2);
        if (seekDelayMs < 0) {
            QVERIFY(QTest::qWaitFor([&] { return !backend->hasSource(); }, 13500));
            QVERIFY(elapsed.elapsed() >= 10000);
            QCOMPARE(backend->state(), PlaybackBackend::State::Paused);
            QCOMPARE(backend->position(), 15000);
            QCOMPARE(player.playbackStallReason(), QStringLiteral("Playback timed out after audio stopped"));
            QSignalSpy changed(&player, &PlayerCore::playbackStallChanged);
            resolver.invalidate(QStringLiteral("example.native"), QStringLiteral("fixture-account"), {},
                                QStringLiteral("signed_out"));
            QVERIFY(player.playbackStallReason().isEmpty());
            QCOMPARE(changed.count(), 1);
        } else {
            QVERIFY(QTest::qWaitFor([&] { return backend->position() > 15200; }, seekDelayMs + 2500));
            QCOMPARE(backend->state(), PlaybackBackend::State::Playing);
            QCOMPARE(player.currentPlaybackSessionId(), session);
            QVERIFY(player.playbackStallReason().isEmpty());
        }
        QCOMPARE(std::ranges::count_if(states, [](const auto &args) {
            return qvariant_cast<PlaybackBackend::State>(args.front()) == PlaybackBackend::State::Paused;
        }), seekDelayMs < 0 ? 1 : 0);
        for (const auto &args : positions) QVERIFY(args.front().toLongLong() >= 15000);
        QCOMPARE(server.offsets, (QList<qint64>{0, 240044}));
        QCOMPARE(skipped.size(), 0);
        int ended = 0;
        for (const auto &report : reports) {
            const auto event = report.front().value<PlaybackSessionEvent>();
            if (event.kind != PlaybackSessionEvent::Kind::Ended) continue;
            ++ended;
            QCOMPARE(event.sessionId, session);
            QCOMPARE(event.error, QStringLiteral("stream_stalled"));
            QCOMPARE(event.endReason, PlaybackSessionEvent::EndReason::Error);
        }
        QCOMPARE(ended, seekDelayMs < 0 ? 1 : 0);
    }

    void terminalStallObserverCanPlayAnotherOccurrence()
    {
        QTemporaryDir dir;
        DelayedServiceResolver resolver;
        resolver.grantLease = true;
        resolver.original = QUrl::fromLocalFile(dir.filePath(QStringLiteral("audio.wav")));
        QVERIFY(writeToneWav(resolver.original.toLocalFile(), 440.0, 4000));
        auto *backend = new GStreamerPlaybackBackend;
        PlayerCore player(backend);
        player.setClock([&] { return resolver.now; });
        player.setMediaResolver(&resolver);
        Track track;
        track.path = MediaRef{QStringLiteral("example.native"), QStringLiteral("item")}.toUri();
        player.resetQueue({track, track});
        player.playAt(0);
        QTRY_VERIFY(backend->position() > 0);
        const auto second = player.queue().at(1).queueOccurrenceId;
        connect(&player, &PlayerCore::playbackSessionEvent, &player, [&](const PlaybackSessionEvent &event) {
            if (event.kind == PlaybackSessionEvent::Kind::Ended && event.error == QStringLiteral("stream_stalled"))
                player.playAt(1);
        });
        backend->failServiceDelivery(true);
        QCOMPARE(player.queueIndex(), 1);
        QCOMPARE(player.activeSource().lease.occurrenceId, second);
        QVERIFY(player.playbackStallReason().isEmpty());
        QTRY_VERIFY(backend->position() > 0);
    }

    void streamErrorWhileReplacementIsPending_data()
    {
        QTest::addColumn<bool>("grantLease");
        QTest::addColumn<bool>("seekDuringRecovery");
        QTest::newRow("leased") << true << false;
        QTest::newRow("optional-lease") << false << false;
        QTest::newRow("seek-during-recovery") << true << true;
    }

    void streamErrorWhileReplacementIsPending()
    {
        QFETCH(bool, grantLease);
        QFETCH(bool, seekDuringRecovery);
        QTemporaryDir dir;
        DelayedServiceResolver resolver;
        resolver.grantLease = grantLease;
        resolver.original = QUrl::fromLocalFile(dir.filePath(QStringLiteral("first.wav")));
        resolver.replacement = QUrl::fromLocalFile(dir.filePath(QStringLiteral("replacement.wav")));
        QVERIFY(writeToneWav(resolver.original.toLocalFile(), 440.0, 8000));
        QVERIFY(writeToneWav(resolver.replacement.toLocalFile(), 660.0, 8000));
        struct Opens {
            QMutex mutex;
            QList<QUrl> urls;
        } opens;
        auto *backend = new GStreamerPlaybackBackend;
        QList<std::pair<GstElement *, gulong>> observedPipelines;
        const auto observePipeline = [&] {
            auto *pipeline = backend->m_playbin;
            if (!pipeline || (!observedPipelines.isEmpty() && observedPipelines.back().first == pipeline)) return;
            gst_object_ref(pipeline);
            const auto handler = g_signal_connect(pipeline, "source-setup",
                G_CALLBACK(+[](GstElement *, GstElement *source, gpointer data) {
                    auto &seen = *static_cast<Opens *>(data);
                    if (!GST_IS_URI_HANDLER(source)) return;
                    const auto uri = gst_uri_handler_get_uri(GST_URI_HANDLER(source));
                    const QMutexLocker lock(&seen.mutex);
                    seen.urls.append(QUrl::fromEncoded(uri));
                    g_free(uri);
                }), &opens);
            observedPipelines.append({pipeline, handler});
        };
        observePipeline();
        connect(backend, &PlaybackBackend::technicalInfoChanged, this, observePipeline);
        PlayerCore player(backend);
        const auto disconnectSource = qScopeGuard([&] {
            for (const auto &[pipeline, handler] : observedPipelines) {
                g_signal_handler_disconnect(pipeline, handler);
                gst_object_unref(pipeline);
            }
        });
        const auto opened = [&] {
            const QMutexLocker lock(&opens.mutex);
            return opens.urls;
        };
        player.setClock([&] { return resolver.now; });
        player.setMediaResolver(&resolver);
        QSignalSpy reports(&player, &PlayerCore::playbackSessionEvent);
        QSignalSpy errors(backend, &PlaybackBackend::errorOccurred);
        Track track;
        track.path = MediaRef{QStringLiteral("example.native"), QStringLiteral("item")}.toUri();
        player.resetQueue({track});
        player.playAt(0);
        QTRY_COMPARE(backend->state(), PlaybackBackend::State::Playing);
        QTRY_VERIFY(backend->position() >= 400);
        QCOMPARE(opened(), QList{resolver.original});
        QCOMPARE(resolver.admissions.size(), 1);
        const auto session = resolver.admissions.front().sessionId;
        QCOMPARE(player.currentPlaybackSessionId(), session);

        player.setQualityPolicy({QualityPolicy::Mode::Strict, {.bitDepth = 24}});
        QVERIFY(resolver.replace);
        QCOMPARE(backend->state(), PlaybackBackend::State::Playing);
        const auto held = backend->position();
        auto *error = g_error_new_literal(GST_STREAM_ERROR, GST_STREAM_ERROR_DECODE, "synthetic stream failure");
        QVERIFY(gst_element_post_message(backend->m_playbin,
            gst_message_new_error(GST_OBJECT(backend->m_playbin), error, nullptr)));
        g_error_free(error);
        backend->pollBus();
        QVERIFY(!backend->hasSource());
        backend->pause();
        QCoreApplication::processEvents();
        QCOMPARE(opened(), QList{resolver.original});
        QCOMPARE(resolver.resolutions, 2);
        QCOMPARE(errors.size(), 0);
        QCOMPARE(player.currentPlaybackSessionId(), session);

        qint64 target = held;
        if (seekDuringRecovery) {
            player.seekTo(4000);
            player.seekRelative(-500);
            target = 3500;
        }
        QSignalSpy positions(backend, &PlaybackBackend::positionChanged);
        std::exchange(resolver.replace, {})();
        QTRY_COMPARE(backend->state(), PlaybackBackend::State::Playing);
        QTRY_VERIFY(backend->position() >= target + 200);
        const auto firstProgress = std::ranges::find_if(positions, [](const auto &sample) {
            return sample.front().toLongLong() > 0;
        });
        QVERIFY(firstProgress != positions.end());
        QVERIFY(std::abs(firstProgress->front().toLongLong() - target) < 400);
        QCOMPARE(opened(), (QList{resolver.original, resolver.replacement}));
        QCOMPARE(player.currentPlaybackSessionId(), session);
        QCOMPARE(resolver.admissions.size(), 1);
        player.stop();
        QCOMPARE(errors.size(), 0);
        QList<PlaybackSessionEvent> terminals;
        for (const auto &report : reports) {
            const auto event = report.front().value<PlaybackSessionEvent>();
            if (event.kind == PlaybackSessionEvent::Kind::Ended) terminals.append(event);
        }
        QCOMPARE(terminals.size(), 1);
        QCOMPARE(terminals.front().sessionId, session);
        QCOMPARE(terminals.front().endReason, PlaybackSessionEvent::EndReason::Stopped);
    }

    void releasingPauseRestoresPositionOnTheCorrectSinkState_data()
    {
        QTest::addColumn<bool>("native");
        QTest::newRow("native") << true;
        QTest::newRow("other-sink") << false;
    }

    void releasingPauseRestoresPositionOnTheCorrectSinkState()
    {
        QFETCH(bool, native);
        QTemporaryDir dir;
        const QString tone = dir.filePath(QStringLiteral("resume.wav"));
        QVERIFY(writeToneWav(tone, 440.0, 30'000));
        struct Observation {
            GstElement *pipeline = nullptr;
            std::atomic<int> flushState{GST_STATE_NULL};
            std::atomic<bool> muted{false};
        } observation;
        GStreamerPlaybackBackend backend;
        PlaybackProfile profile;
        profile.releaseSinkOnPause = true;
        backend.setProfile(profile);
        backend.play(QUrl::fromLocalFile(tone));
        QTRY_COMPARE_WITH_TIMEOUT(backend.state(), PlaybackBackend::State::Playing, 3000);
        QTRY_VERIFY_WITH_TIMEOUT(backend.position() >= 1500, 3000);
        backend.pause();
        const qint64 held = backend.m_resumePositionMs;
        QVERIFY(held >= 1500);
        GstState state = GST_STATE_NULL;
        gst_element_get_state(backend.m_playbin, &state, nullptr, 0);
        QCOMPARE(state, GST_STATE_READY);
        // The silent sink exercises transport ordering without a sound server.
        if (native) {
            backend.m_sinkFactory = QStringLiteral("pipewiresink");
        }
        observation.pipeline = backend.m_playbin;
        GstPad *pad = gst_element_get_static_pad(backend.m_audioSink, "sink");
        gst_pad_add_probe(pad,
                          static_cast<GstPadProbeType>(GST_PAD_PROBE_TYPE_EVENT_DOWNSTREAM | GST_PAD_PROBE_TYPE_EVENT_FLUSH),
                          [](GstPad *, GstPadProbeInfo *info, gpointer data) -> GstPadProbeReturn {
                              auto *observed = static_cast<Observation *>(data);
                              if (GST_EVENT_TYPE(GST_PAD_PROBE_INFO_EVENT(info)) == GST_EVENT_FLUSH_START) {
                                  GstState current = GST_STATE_NULL;
                                  gst_element_get_state(observed->pipeline, &current, nullptr, 0);
                                  observed->flushState.store(current);
                                  gboolean muted = FALSE;
                                  g_object_get(G_OBJECT(observed->pipeline), "mute", &muted, nullptr);
                                  observed->muted.store(muted);
                              }
                              return GST_PAD_PROBE_OK;
                          }, &observation, nullptr);
        gst_object_unref(pad);
        QSignalSpy positions(&backend, &PlaybackBackend::positionChanged);
        backend.resume();
        QTRY_COMPARE_WITH_TIMEOUT(backend.state(), PlaybackBackend::State::Playing, 3000);
        QTRY_VERIFY_WITH_TIMEOUT(backend.position() >= held + 300, 3000);
        QCOMPARE(observation.flushState.load(), native ? GST_STATE_PLAYING : GST_STATE_PAUSED);
        QCOMPARE(observation.muted.load(), native);
        for (const auto &position : positions) {
            QVERIFY(position.first().toLongLong() >= held - 250);
        }
        gboolean muted = TRUE;
        g_object_get(G_OBJECT(backend.m_playbin), "mute", &muted, nullptr);
        QVERIFY(!muted);
        QVERIFY(backend.m_profile.releaseSinkOnPause);
        backend.stop();
    }

    void nativeRestoreKeepsTheLatestPauseAndSeekIntent_data()
    {
        QTest::addColumn<bool>("release");
        QTest::newRow("release") << true;
        QTest::newRow("keep-open") << false;
    }

    void nativeRestoreKeepsTheLatestPauseAndSeekIntent()
    {
        QFETCH(bool, release);
        QTemporaryDir dir;
        const QString tone = dir.filePath(QStringLiteral("intent.wav"));
        QVERIFY(writeToneWav(tone, 440.0, 30'000));
        GStreamerPlaybackBackend backend;
        PlaybackProfile profile;
        profile.releaseSinkOnPause = release;
        backend.setProfile(profile);
        backend.play(QUrl::fromLocalFile(tone));
        QTRY_COMPARE_WITH_TIMEOUT(backend.state(), PlaybackBackend::State::Playing, 3000);
        backend.m_sinkFactory = QStringLiteral("pipewiresink");
        QSignalSpy positions(&backend, &PlaybackBackend::positionChanged);
        backend.reloadCurrentAtPosition(5000, PlaybackBackend::State::Playing);
        backend.seek(6000);
        QCOMPARE(backend.position(), qint64{6000});
        QVERIFY(!positions.isEmpty());
        QCOMPARE(positions.last().at(0).toLongLong(), qint64{6000});
        backend.pause();
        QTRY_COMPARE_WITH_TIMEOUT(backend.state(), PlaybackBackend::State::Paused, 3000);
        QVERIFY(std::abs(backend.position() - 6000) < 250);
        GstState state = GST_STATE_NULL;
        gst_element_get_state(backend.m_playbin, &state, nullptr, 0);
        QCOMPARE(state, release ? GST_STATE_READY : GST_STATE_PAUSED);
        QTest::qWait(200);
        QCOMPARE(backend.state(), PlaybackBackend::State::Paused);
        QVERIFY(std::abs(backend.position() - 6000) < 250);
        backend.resume();
        QTRY_COMPARE_WITH_TIMEOUT(backend.state(), PlaybackBackend::State::Playing, 3000);
        QTRY_VERIFY_WITH_TIMEOUT(backend.position() > 6300, 3000);
        backend.stop();
        gboolean muted = TRUE;
        g_object_get(G_OBJECT(backend.m_playbin), "mute", &muted, nullptr);
        QVERIFY(!muted);
    }

    void nativeRestoreCanReloadPausedAndCancelForAnotherTrack()
    {
        QTemporaryDir dir;
        const QString tone = dir.filePath(QStringLiteral("reload.wav"));
        const QString next = dir.filePath(QStringLiteral("next.wav"));
        QVERIFY(writeToneWav(tone, 440.0, 30'000));
        QVERIFY(writeToneWav(next, 660.0, 30'000));
        GStreamerPlaybackBackend backend;
        backend.play(QUrl::fromLocalFile(tone));
        QTRY_COMPARE_WITH_TIMEOUT(backend.state(), PlaybackBackend::State::Playing, 3000);
        backend.prepareNext(QUrl::fromLocalFile(next));
        backend.m_sinkFactory = QStringLiteral("pipewiresink");
        backend.reloadCurrentAtPosition(5000, PlaybackBackend::State::Paused);
        QTRY_COMPARE_WITH_TIMEOUT(backend.state(), PlaybackBackend::State::Paused, 3000);
        QVERIFY(std::abs(backend.position() - 5000) < 250);
        QVERIFY(backend.m_preparedUri.endsWith(QStringLiteral("next.wav")));
        backend.resume();
        QTRY_COMPARE_WITH_TIMEOUT(backend.state(), PlaybackBackend::State::Playing, 3000);
        backend.pause();
        backend.resume();
        backend.stop();
        backend.play(QUrl::fromLocalFile(next));
        QTRY_COMPARE_WITH_TIMEOUT(backend.state(), PlaybackBackend::State::Playing, 3000);
        QTRY_VERIFY_WITH_TIMEOUT(backend.position() > 300, 3000);
        QVERIFY(backend.position() < 3000);
        gboolean muted = TRUE;
        g_object_get(G_OBJECT(backend.m_playbin), "mute", &muted, nullptr);
        QVERIFY(!muted);
        backend.stop();
    }

    // The transition deadline passes while the restore still waits for its
    // first seek. The handler is invoked directly instead of waiting out the
    // 15 s deadline, then the queued preroll is released through the bus.
    void nativeRestoreTimeoutFailsClosedBeforeItsSeek()
    {
        QTemporaryDir dir;
        const QString tone = dir.filePath(QStringLiteral("timeout.wav"));
        QVERIFY(writeToneWav(tone, 440.0, 30'000));
        GStreamerPlaybackBackend backend;
        PlaybackProfile profile;
        profile.releaseSinkOnPause = true;
        backend.setProfile(profile);
        backend.play(QUrl::fromLocalFile(tone));
        QTRY_COMPARE_WITH_TIMEOUT(backend.state(), PlaybackBackend::State::Playing, 3000);
        QTRY_VERIFY_WITH_TIMEOUT(backend.position() >= 1500, 3000);
        backend.pause();
        backend.m_sinkFactory = QStringLiteral("pipewiresink");
        QSignalSpy errors(&backend, &PlaybackBackend::errorOccurred);
        backend.seek(5000);
        backend.resume();
        QVERIFY(backend.m_nativePositionRestore);
        backend.seek(6000);
        backend.handleTargetTransitionTimeout();

        QCOMPARE(errors.count(), 1);
        QCOMPARE(backend.state(), PlaybackBackend::State::Error);
        QVERIFY(!backend.m_nativePositionRestore);
        QVERIFY(backend.m_pendingSeekMs < 0);
        gboolean muted = TRUE;
        g_object_get(G_OBJECT(backend.m_playbin), "mute", &muted, nullptr);
        QVERIFY(!muted);

        // The stale preroll completes after the deadline. It must neither
        // restore the held position nor publish a transport state.
        GstState settled = GST_STATE_NULL;
        gst_element_get_state(backend.m_playbin, &settled, nullptr, 2 * GST_SECOND);
        QVERIFY(settled == GST_STATE_READY || settled == GST_STATE_NULL);
        backend.pollBus();
        QCOMPARE(backend.state(), PlaybackBackend::State::Error);
        QCOMPARE(errors.count(), 1);

        // The released stream keeps the latest requested position, so resume
        // restores 6000 ms rather than starting from zero.
        backend.resume();
        QTRY_COMPARE_WITH_TIMEOUT(backend.state(), PlaybackBackend::State::Playing, 3000);
        QTRY_VERIFY_WITH_TIMEOUT(backend.position() > 6300, 3000);
        g_object_get(G_OBJECT(backend.m_playbin), "mute", &muted, nullptr);
        QVERIFY(!muted);
        backend.stop();
    }

    // The restore seek is refused by a pipeline that cannot seek. The pipeline
    // is taken to NULL before the preroll completes, so gst_element_seek_simple
    // reports failure; the PAUSED-to-PLAYING completion that would issue the
    // seek is then delivered to the handler directly, since NULL cancels the
    // real preroll before it can post it.
    void nativeRestoreRefusedSeekPublishesOneError_data()
    {
        QTest::addColumn<bool>("stopInCallback");
        QTest::newRow("publish") << false;
        QTest::newRow("stop-in-callback") << true;
    }

    void nativeRestoreRefusedSeekPublishesOneError()
    {
        QFETCH(bool, stopInCallback);
        QTemporaryDir dir;
        const QString tone = dir.filePath(QStringLiteral("refused.wav"));
        QVERIFY(writeToneWav(tone, 440.0, 30'000));
        const QString playing = QStringLiteral("state:%1")
                                    .arg(static_cast<int>(PlaybackBackend::State::Playing));
        const QString error = QStringLiteral("error");
        QStringList log;
        GStreamerPlaybackBackend backend;
        PlaybackProfile profile;
        profile.releaseSinkOnPause = true;
        backend.setProfile(profile);
        backend.play(QUrl::fromLocalFile(tone));
        QTRY_COMPARE_WITH_TIMEOUT(backend.state(), PlaybackBackend::State::Playing, 3000);
        QTRY_VERIFY_WITH_TIMEOUT(backend.position() >= 1500, 3000);
        backend.pause();
        backend.m_sinkFactory = QStringLiteral("pipewiresink");
        connect(&backend, &PlaybackBackend::stateChanged, this, [&log](PlaybackBackend::State state) {
            log << QStringLiteral("state:%1").arg(static_cast<int>(state));
        });
        connect(&backend, &PlaybackBackend::errorOccurred, this, [&backend, &log, stopInCallback](const QString &) {
            log << QStringLiteral("error");
            if (stopInCallback) {
                backend.stop();
            }
        });
        backend.resume();
        QVERIFY(backend.m_nativePositionRestore);
        gst_element_set_state(backend.m_playbin, GST_STATE_NULL);
        GstMessage *preroll = gst_message_new_state_changed(GST_OBJECT(backend.m_playbin),
                                                            GST_STATE_PAUSED,
                                                            GST_STATE_PLAYING,
                                                            GST_STATE_VOID_PENDING);
        backend.handleMessage(preroll);
        gst_message_unref(preroll);

        QCOMPARE(log.count(error), 1);
        QVERIFY(!log.mid(log.indexOf(error) + 1).contains(playing));
        QCOMPARE(backend.state(),
                 stopInCallback ? PlaybackBackend::State::Stopped : PlaybackBackend::State::Error);
        QVERIFY(!backend.m_seekInFlight);
        QVERIFY(!backend.m_nativePositionRestore);
        GstState settled = GST_STATE_NULL;
        gst_element_get_state(backend.m_playbin, &settled, nullptr, 2 * GST_SECOND);
        QVERIFY(settled == GST_STATE_READY || settled == GST_STATE_NULL);
        backend.pollBus();
        QCOMPARE(log.count(error), 1);
        QCOMPARE(backend.state(),
                 stopInCallback ? PlaybackBackend::State::Stopped : PlaybackBackend::State::Error);
        gboolean muted = TRUE;
        g_object_get(G_OBJECT(backend.m_playbin), "mute", &muted, nullptr);
        QVERIFY(!muted);
    }

    // The first restore seek is accepted and a newer retarget queues behind it.
    // When the source refuses the retarget, the restore still owes the newest
    // position, and the failure keeps that position as the resume point.
    void nativeRestoreRefusedQueuedSeekPublishesOneError()
    {
        QTemporaryDir dir;
        const QString tone = dir.filePath(QStringLiteral("queued.wav"));
        QVERIFY(writeToneWav(tone, 440.0, 30'000));
        const QString playing = QStringLiteral("state:%1")
                                    .arg(static_cast<int>(PlaybackBackend::State::Playing));
        const QString error = QStringLiteral("error");
        QStringList log;
        GStreamerPlaybackBackend backend;
        PlaybackProfile profile;
        profile.releaseSinkOnPause = true;
        backend.setProfile(profile);
        backend.play(QUrl::fromLocalFile(tone));
        QTRY_COMPARE_WITH_TIMEOUT(backend.state(), PlaybackBackend::State::Playing, 3000);
        QTRY_VERIFY_WITH_TIMEOUT(backend.position() >= 1500, 3000);
        backend.pause();
        backend.m_sinkFactory = QStringLiteral("pipewiresink");
        connect(&backend, &PlaybackBackend::stateChanged, this, [&log](PlaybackBackend::State state) {
            log << QStringLiteral("state:%1").arg(static_cast<int>(state));
        });
        connect(&backend, &PlaybackBackend::errorOccurred, this, [&log](const QString &) {
            log << QStringLiteral("error");
        });
        QSignalSpy errors(&backend, &PlaybackBackend::errorOccurred);
        backend.resume();
        QVERIFY(backend.m_nativePositionRestore);

        // The preroll completes, PLAYING starts the restore, and the seek it
        // issues is accepted by the playing pipeline.
        GstState current = GST_STATE_NULL;
        gst_element_get_state(backend.m_playbin, &current, nullptr, 3 * GST_SECOND);
        QCOMPARE(current, GST_STATE_PAUSED);
        GstMessage *prerolled = gst_message_new_async_done(GST_OBJECT(backend.m_playbin),
                                                           GST_CLOCK_TIME_NONE);
        backend.handleMessage(prerolled);
        gst_message_unref(prerolled);
        gst_element_get_state(backend.m_playbin, &current, nullptr, 3 * GST_SECOND);
        QCOMPARE(current, GST_STATE_PLAYING);
        GstMessage *started = gst_message_new_state_changed(GST_OBJECT(backend.m_playbin),
                                                            GST_STATE_PAUSED,
                                                            GST_STATE_PLAYING,
                                                            GST_STATE_VOID_PENDING);
        backend.handleMessage(started);
        gst_message_unref(started);
        QVERIFY(backend.m_seekInFlight);
        QVERIFY(backend.m_nativePositionRestore);

        const qint64 latest = 6000;
        backend.seek(latest);
        QCOMPARE(backend.m_queuedSeekMs, latest);
        // NULL refuses the queued seek; its completion is delivered directly.
        gst_element_set_state(backend.m_playbin, GST_STATE_NULL);
        GstMessage *completed = gst_message_new_async_done(GST_OBJECT(backend.m_playbin),
                                                           GST_CLOCK_TIME_NONE);
        backend.handleMessage(completed);
        gst_message_unref(completed);

        QCOMPARE(errors.count(), 1);
        QCOMPARE(backend.state(), PlaybackBackend::State::Error);
        QVERIFY(!log.mid(log.indexOf(error) + 1).contains(playing));
        QCOMPARE(backend.m_resumePositionMs, latest);
        QVERIFY(backend.m_softPaused);
        QVERIFY(!backend.m_seekInFlight);
        QVERIFY(!backend.m_nativePositionRestore);
        GstState settled = GST_STATE_NULL;
        gst_element_get_state(backend.m_playbin, &settled, nullptr, 2 * GST_SECOND);
        QVERIFY(settled == GST_STATE_READY || settled == GST_STATE_NULL);
        backend.pollBus();
        QCOMPARE(errors.count(), 1);
        QCOMPARE(backend.state(), PlaybackBackend::State::Error);
        gboolean muted = TRUE;
        g_object_get(G_OBJECT(backend.m_playbin), "mute", &muted, nullptr);
        QVERIFY(!muted);

        // The released stream keeps the newest position, so resume restores it.
        backend.resume();
        QTRY_COMPARE_WITH_TIMEOUT(backend.state(), PlaybackBackend::State::Playing, 3000);
        QTRY_VERIFY_WITH_TIMEOUT(backend.position() > latest + 300, 3000);
        backend.stop();
    }

    // A stalled flushing seek during a native PipeWire restore must fail closed
    // instead of reloading on every watchdog tick (which would extend the
    // transition deadline indefinitely and flip play/pause intent).
    void nativeRestoreSeekWatchdogFailsClosed_data()
    {
        QTest::addColumn<bool>("pauseDuringRestore");
        QTest::addColumn<bool>("releaseOnPause");
        QTest::newRow("resume-from-soft-pause") << false << true;
        QTest::newRow("pause-during-restore-release") << true << true;
        QTest::newRow("pause-during-restore-keep-open") << true << false;
    }

    void nativeRestoreSeekWatchdogFailsClosed()
    {
        QFETCH(bool, pauseDuringRestore);
        QFETCH(bool, releaseOnPause);
        QTemporaryDir dir;
        const QString tone = dir.filePath(QStringLiteral("watchdog.wav"));
        QVERIFY(writeToneWav(tone, 440.0, 30'000));
        GStreamerPlaybackBackend backend;
        PlaybackProfile profile;
        profile.releaseSinkOnPause = releaseOnPause;
        backend.setProfile(profile);
        backend.play(QUrl::fromLocalFile(tone));
        QTRY_COMPARE_WITH_TIMEOUT(backend.state(), PlaybackBackend::State::Playing, 3000);
        QTRY_VERIFY_WITH_TIMEOUT(backend.position() >= 1500, 3000);
        QSignalSpy errors(&backend, &PlaybackBackend::errorOccurred);

        qint64 expectedOwed = 0;
        if (pauseDuringRestore) {
            backend.m_sinkFactory = QStringLiteral("pipewiresink");
            backend.reloadCurrentAtPosition(5000, PlaybackBackend::State::Playing);
            expectedOwed = 5000;
        } else {
            backend.pause();
            backend.m_sinkFactory = QStringLiteral("pipewiresink");
            backend.seek(5000);
            backend.resume();
            expectedOwed = 6500;
        }
        QVERIFY(backend.m_nativePositionRestore);

        // Drive preroll to PLAYING so GST_MESSAGE_STATE_CHANGED arms issueSeek()
        // and the seek watchdog while m_nativePositionRestore is active.
        GstState current = GST_STATE_NULL;
        gst_element_get_state(backend.m_playbin, &current, nullptr, 3 * GST_SECOND);
        QCOMPARE(current, GST_STATE_PAUSED);
        GstMessage *prerolled = gst_message_new_async_done(GST_OBJECT(backend.m_playbin),
                                                           GST_CLOCK_TIME_NONE);
        backend.handleMessage(prerolled);
        gst_message_unref(prerolled);
        gst_element_get_state(backend.m_playbin, &current, nullptr, 3 * GST_SECOND);
        QCOMPARE(current, GST_STATE_PLAYING);
        GstMessage *started = gst_message_new_state_changed(GST_OBJECT(backend.m_playbin),
                                                            GST_STATE_PAUSED,
                                                            GST_STATE_PLAYING,
                                                            GST_STATE_VOID_PENDING);
        backend.handleMessage(started);
        gst_message_unref(started);
        QVERIFY(backend.m_seekInFlight);
        QVERIFY(backend.m_nativePositionRestore);
        QVERIFY(backend.m_seekWatchdog.isActive());

        if (pauseDuringRestore) {
            backend.pause();
            QCOMPARE(backend.m_targetState, PlaybackBackend::State::Paused);
            QCOMPARE(backend.m_nativeRestoreRelease, releaseOnPause);
        } else {
            backend.seek(expectedOwed);
            QCOMPARE(backend.m_queuedSeekMs, expectedOwed);
        }

        backend.handleSeekWatchdogTimeout();

        QCOMPARE(errors.count(), 1);
        QCOMPARE(backend.state(), PlaybackBackend::State::Error);
        QVERIFY(!backend.m_nativePositionRestore);
        QVERIFY(!backend.m_nativeRestoreRelease);
        QVERIFY(!backend.m_seekInFlight);
        QCOMPARE(backend.m_pendingSeekMs, qint64{-1});
        QCOMPARE(backend.m_queuedSeekMs, qint64{-1});
        QVERIFY(!backend.m_waitingForTargetState);
        QVERIFY(!backend.m_transitionTimer.isActive());
        QVERIFY(!backend.m_seekWatchdog.isActive());
        QVERIFY(backend.m_softPaused);
        QCOMPARE(backend.m_resumePositionMs, expectedOwed);
        gboolean muted = TRUE;
        g_object_get(G_OBJECT(backend.m_playbin), "mute", &muted, nullptr);
        QVERIFY(!muted);
        GstState settled = GST_STATE_NULL;
        gst_element_get_state(backend.m_playbin, &settled, nullptr, 2 * GST_SECOND);
        QVERIFY(settled == GST_STATE_READY || settled == GST_STATE_NULL);

        // Stale bus events must not revive audible playback or loop reloads.
        QTest::qWait(200);
        backend.pollBus();
        QCOMPARE(backend.state(), PlaybackBackend::State::Error);
        QCOMPARE(errors.count(), 1);
        QVERIFY(!backend.m_nativePositionRestore);

        // An explicit resume retries from the newest owed position.
        backend.resume();
        QTRY_COMPARE_WITH_TIMEOUT(backend.state(), PlaybackBackend::State::Playing, 3000);
        QTRY_VERIFY_WITH_TIMEOUT(backend.position() > expectedOwed + 300, 3000);
        g_object_get(G_OBJECT(backend.m_playbin), "mute", &muted, nullptr);
        QVERIFY(!muted);
        backend.stop();
    }

    // Reaching EOS while a native PipeWire position restore is armed clears
    // pending-seek bookkeeping, restore flags, and playbin mute before
    // publishing Stopped/finished.
    void nativeRestoreEosClearsRestoreAndMute()
    {
        QTemporaryDir dir;
        const QString tone = dir.filePath(QStringLiteral("eos-restore.wav"));
        QVERIFY(writeToneWav(tone, 440.0, 1500));
        GStreamerPlaybackBackend backend;
        PlaybackProfile profile;
        profile.releaseSinkOnPause = true;
        backend.setProfile(profile);
        backend.play(QUrl::fromLocalFile(tone));
        QTRY_COMPARE_WITH_TIMEOUT(backend.state(), PlaybackBackend::State::Playing, 3000);
        backend.pause();
        backend.m_sinkFactory = QStringLiteral("pipewiresink");

        // Pre-seek EOS: mute and restore state must be cleared before finished() fires.
        backend.seek(900);
        backend.resume();
        backend.pause();
        QVERIFY(backend.m_nativePositionRestore);
        QVERIFY(backend.m_nativeRestoreRelease);
        QVERIFY(backend.m_pendingSeekMs >= 0);

        bool mutedAtFinished = true;
        bool restoreArmedAtFinished = true;
        qint64 pendingSeekAtFinished = 0;
        QSignalSpy finished(&backend, &PlaybackBackend::finished);
        const auto conn = connect(&backend, &PlaybackBackend::finished, this, [&]() {
            gboolean muted = TRUE;
            g_object_get(G_OBJECT(backend.m_playbin), "mute", &muted, nullptr);
            mutedAtFinished = muted;
            restoreArmedAtFinished = backend.m_nativePositionRestore || backend.m_nativeRestoreRelease;
            pendingSeekAtFinished = backend.m_pendingSeekMs;
        });

        GstMessage *eos = gst_message_new_eos(GST_OBJECT(backend.m_playbin));
        backend.handleMessage(eos);
        gst_message_unref(eos);

        QCOMPARE(finished.count(), 1);
        QCOMPARE(backend.state(), PlaybackBackend::State::Stopped);
        QVERIFY(!mutedAtFinished);
        QVERIFY(!restoreArmedAtFinished);
        QCOMPARE(pendingSeekAtFinished, qint64{-1});
        QVERIFY(!backend.m_seekInFlight);

        // Real pipeline EOS: a restore seek targeting past the end of a short
        // track finishes cleanly with mute lifted and restore flags cleared.
        disconnect(conn);
        finished.clear();
        backend.play(QUrl::fromLocalFile(tone));
        QTRY_COMPARE_WITH_TIMEOUT(backend.state(), PlaybackBackend::State::Playing, 3000);
        backend.pause();
        backend.m_sinkFactory = QStringLiteral("pipewiresink");
        backend.seek(5000);
        backend.resume();
        QVERIFY(backend.m_nativePositionRestore);

        QTRY_COMPARE_WITH_TIMEOUT(finished.count(), 1, 5000);
        QCOMPARE(backend.state(), PlaybackBackend::State::Stopped);
        QVERIFY(!backend.m_nativePositionRestore);
        QVERIFY(!backend.m_nativeRestoreRelease);
        QCOMPARE(backend.m_pendingSeekMs, qint64{-1});
        QVERIFY(!backend.m_seekInFlight);
        gboolean muted = TRUE;
        g_object_get(G_OBJECT(backend.m_playbin), "mute", &muted, nullptr);
        QVERIFY(!muted);
        backend.stop();
    }

    // A restore on a sink without a native seek path owes its position until the
    // PAUSED preroll accepts the positive seek. A refused seek fails the restore,
    // and PLAYING is never requested without the held position.
    void nonNativeRestoreRefusedSeekPublishesOneError()
    {
        QTemporaryDir dir;
        const QString tone = dir.filePath(QStringLiteral("refused-other.wav"));
        QVERIFY(writeToneWav(tone, 440.0, 30'000));
        const QString playing = QStringLiteral("state:%1")
                                    .arg(static_cast<int>(PlaybackBackend::State::Playing));
        const QString error = QStringLiteral("error");
        QStringList log;
        GStreamerPlaybackBackend backend;
        PlaybackProfile profile;
        profile.releaseSinkOnPause = true;
        backend.setProfile(profile);
        backend.play(QUrl::fromLocalFile(tone));
        QTRY_COMPARE_WITH_TIMEOUT(backend.state(), PlaybackBackend::State::Playing, 3000);
        QTRY_VERIFY_WITH_TIMEOUT(backend.position() >= 1500, 3000);
        backend.pause();
        const qint64 held = backend.m_resumePositionMs;
        QVERIFY(held >= 1500);
        connect(&backend, &PlaybackBackend::stateChanged, this, [&log](PlaybackBackend::State state) {
            log << QStringLiteral("state:%1").arg(static_cast<int>(state));
        });
        connect(&backend, &PlaybackBackend::errorOccurred, this, [&log](const QString &) {
            log << QStringLiteral("error");
        });
        QSignalSpy errors(&backend, &PlaybackBackend::errorOccurred);
        backend.resume();
        QVERIFY(!backend.m_nativePositionRestore);
        QCOMPARE(backend.m_pendingSeekMs, held);

        // NULL refuses the preroll's seek; its ASYNC_DONE is delivered directly.
        gst_element_set_state(backend.m_playbin, GST_STATE_NULL);
        GstMessage *prerolled = gst_message_new_async_done(GST_OBJECT(backend.m_playbin),
                                                           GST_CLOCK_TIME_NONE);
        backend.handleMessage(prerolled);
        gst_message_unref(prerolled);

        QCOMPARE(errors.count(), 1);
        QCOMPARE(backend.state(), PlaybackBackend::State::Error);
        QVERIFY(!log.mid(log.indexOf(error) + 1).contains(playing));
        QCOMPARE(backend.m_resumePositionMs, held);
        QCOMPARE(backend.m_pendingSeekMs, qint64{-1});
        QVERIFY(backend.m_softPaused);
        GstState settled = GST_STATE_NULL;
        gst_element_get_state(backend.m_playbin, &settled, nullptr, 2 * GST_SECOND);
        QVERIFY(settled == GST_STATE_READY || settled == GST_STATE_NULL);
        backend.pollBus();
        QCOMPARE(errors.count(), 1);
        QCOMPARE(backend.state(), PlaybackBackend::State::Error);

        backend.resume();
        QTRY_COMPARE_WITH_TIMEOUT(backend.state(), PlaybackBackend::State::Playing, 3000);
        QTRY_VERIFY_WITH_TIMEOUT(backend.position() > held + 300, 3000);
        backend.stop();
    }

    // A pipeline error during the restore whose in-place recovery is declined
    // (a repeat error at the same spot) must release the restore it interrupts.
    void nativeRestoreDecodeErrorFailsClosed()
    {
        QTemporaryDir dir;
        const QString tone = dir.filePath(QStringLiteral("decode.wav"));
        QVERIFY(writeToneWav(tone, 440.0, 30'000));
        GStreamerPlaybackBackend backend;
        PlaybackProfile profile;
        profile.releaseSinkOnPause = true;
        backend.setProfile(profile);
        backend.play(QUrl::fromLocalFile(tone));
        QTRY_COMPARE_WITH_TIMEOUT(backend.state(), PlaybackBackend::State::Playing, 3000);
        QTRY_VERIFY_WITH_TIMEOUT(backend.position() >= 1500, 3000);
        backend.pause();
        backend.m_sinkFactory = QStringLiteral("pipewiresink");
        QSignalSpy errors(&backend, &PlaybackBackend::errorOccurred);
        backend.seek(5000);
        backend.resume();
        QVERIFY(backend.m_nativePositionRestore);
        backend.m_lastRecoveryUri = backend.m_playingUri;
        backend.m_lastRecoveryPositionMs = backend.m_positionMs;
        GError *error = g_error_new_literal(GST_CORE_ERROR, GST_CORE_ERROR_FAILED, "decode failure");
        GstMessage *message = gst_message_new_error(GST_OBJECT(backend.m_playbin), error, "probe");
        g_error_free(error);
        backend.handleMessage(message);
        gst_message_unref(message);

        QCOMPARE(errors.count(), 1);
        QCOMPARE(errors.first().first().toString(), QStringLiteral("decode failure"));
        QCOMPARE(backend.state(), PlaybackBackend::State::Error);
        QVERIFY(!backend.m_nativePositionRestore);
        gboolean muted = TRUE;
        g_object_get(G_OBJECT(backend.m_playbin), "mute", &muted, nullptr);
        QVERIFY(!muted);

        backend.resume();
        QTRY_COMPARE_WITH_TIMEOUT(backend.state(), PlaybackBackend::State::Playing, 3000);
        QTRY_VERIFY_WITH_TIMEOUT(backend.position() > 5300, 3000);
        g_object_get(G_OBJECT(backend.m_playbin), "mute", &muted, nullptr);
        QVERIFY(!muted);
        backend.stop();
    }

    // A pipeline error queued behind a refused restore seek belongs to a failure
    // that was already reported. It must not reload the source; playback starts
    // again only through an explicit resume.
    void lateErrorAfterRestoreFailureDoesNotRecover()
    {
        QTemporaryDir dir;
        const QString tone = dir.filePath(QStringLiteral("late-error.wav"));
        QVERIFY(writeToneWav(tone, 440.0, 30'000));
        GStreamerPlaybackBackend backend;
        PlaybackProfile profile;
        profile.releaseSinkOnPause = true;
        backend.setProfile(profile);
        backend.play(QUrl::fromLocalFile(tone));
        QTRY_COMPARE_WITH_TIMEOUT(backend.state(), PlaybackBackend::State::Playing, 3000);
        QTRY_VERIFY_WITH_TIMEOUT(backend.position() >= 1500, 3000);
        backend.pause();
        backend.m_sinkFactory = QStringLiteral("pipewiresink");
        const qint64 held = backend.m_resumePositionMs;
        QSignalSpy errors(&backend, &PlaybackBackend::errorOccurred);
        QSignalSpy technical(&backend, &PlaybackBackend::technicalInfoChanged);
        backend.resume();
        QVERIFY(backend.m_nativePositionRestore);
        gst_element_set_state(backend.m_playbin, GST_STATE_NULL);
        GstMessage *started = gst_message_new_state_changed(GST_OBJECT(backend.m_playbin),
                                                            GST_STATE_PAUSED,
                                                            GST_STATE_PLAYING,
                                                            GST_STATE_VOID_PENDING);
        backend.handleMessage(started);
        gst_message_unref(started);
        QCOMPARE(errors.count(), 1);
        QCOMPARE(backend.state(), PlaybackBackend::State::Error);
        // No recovery is on record, so nothing else declines the late error.
        QVERIFY(backend.m_lastRecoveryUri.isEmpty());

        // The same failed preroll also left a pipeline error on the bus.
        GError *error = g_error_new_literal(GST_CORE_ERROR, GST_CORE_ERROR_FAILED, "late failure");
        GstMessage *late = gst_message_new_error(GST_OBJECT(backend.m_playbin), error, "probe");
        g_error_free(error);
        gst_element_post_message(backend.m_playbin, late);
        backend.pollBus();

        QCOMPARE(errors.count(), 1);
        QCOMPARE(backend.state(), PlaybackBackend::State::Error);
        QCOMPARE(backend.m_targetState, PlaybackBackend::State::Error);
        QVERIFY(!backend.m_waitingForTargetState);
        QVERIFY(backend.m_softPaused);
        QCOMPARE(backend.m_resumePositionMs, held);
        int recoveries = 0;
        for (const auto &info : technical) {
            recoveries += info.first().toString().startsWith(QStringLiteral("Recovered")) ? 1 : 0;
        }
        QCOMPARE(recoveries, 0);
        GstState settled = GST_STATE_NULL;
        gst_element_get_state(backend.m_playbin, &settled, nullptr, 2 * GST_SECOND);
        QVERIFY(settled == GST_STATE_READY || settled == GST_STATE_NULL);

        // Only an explicit resume starts playback again, at the held position.
        backend.resume();
        QTRY_COMPARE_WITH_TIMEOUT(backend.state(), PlaybackBackend::State::Playing, 3000);
        QTRY_VERIFY_WITH_TIMEOUT(backend.position() > held + 300, 3000);
        backend.stop();
    }

    // The preferred output leaves while a held restore is armed, and the restore then
    // fails. The failure ends the output wait, so the output's return changes nothing.
    void endpointReturnDoesNotResumeAfterRestoreFailure_data()
    {
        QTest::addColumn<bool>("refuseSeek");
        QTest::newRow("timeout") << false;
        QTest::newRow("refused-seek") << true;
    }

    void endpointReturnDoesNotResumeAfterRestoreFailure()
    {
        QFETCH(bool, refuseSeek);
        QTemporaryDir dir;
        const QString tone = dir.filePath(QStringLiteral("endpoint-failure.wav"));
        QVERIFY(writeToneWav(tone, 440.0, 30'000));
        const QString endpoint = QStringLiteral("muzaiten-test-sink");
        GStreamerPlaybackBackend backend;
        PlaybackProfile profile;
        profile.releaseSinkOnPause = true;
        backend.setProfile(profile);
        backend.play(QUrl::fromLocalFile(tone));
        QTRY_COMPARE_WITH_TIMEOUT(backend.state(), PlaybackBackend::State::Playing, 3000);
        QTRY_VERIFY_WITH_TIMEOUT(backend.position() >= 1500, 3000);
        backend.pause();
        const qint64 held = backend.m_resumePositionMs;
        // A preferred shared endpoint without fallback. The endpoint monitor never
        // runs here, so the endpoint counts as present until it is removed below.
        backend.m_sinkFactory = QStringLiteral("pipewiresink");
        backend.m_profile.mode = QStringLiteral("shared");
        backend.m_profile.sharedEndpoint = endpoint;
        backend.m_profile.sharedEndpointFallback = false;
        QSignalSpy errors(&backend, &PlaybackBackend::errorOccurred);
        backend.resume();
        QVERIFY(backend.m_nativePositionRestore);

        // The release waits behind the armed restore, which keeps the wait and the resume intent.
        backend.handleEndpointRemoved(endpoint);
        QVERIFY(backend.m_waitingForOutput);
        QVERIFY(backend.m_resumeOnOutput);

        if (refuseSeek) {
            gst_element_set_state(backend.m_playbin, GST_STATE_NULL);
            GstMessage *started = gst_message_new_state_changed(GST_OBJECT(backend.m_playbin),
                                                                GST_STATE_PAUSED,
                                                                GST_STATE_PLAYING,
                                                                GST_STATE_VOID_PENDING);
            backend.handleMessage(started);
            gst_message_unref(started);
        } else {
            backend.handleTargetTransitionTimeout();
        }
        QCOMPARE(errors.count(), 1);
        QCOMPARE(backend.state(), PlaybackBackend::State::Error);
        QCOMPARE(backend.m_resumePositionMs, held);
        QVERIFY(!backend.m_waitingForOutput);
        QVERIFY(!backend.m_resumeOnOutput);

        int stateEvents = 0;
        connect(&backend, &PlaybackBackend::stateChanged, this, [&stateEvents](PlaybackBackend::State) {
            ++stateEvents;
        });
        backend.handleEndpointAdded(endpoint);
        QTest::qWait(200);
        QCOMPARE(stateEvents, 0);
        QCOMPARE(errors.count(), 1);
        QCOMPARE(backend.state(), PlaybackBackend::State::Error);
        QVERIFY(backend.m_softPaused);
        QCOMPARE(backend.m_targetState, PlaybackBackend::State::Error);
        QVERIFY(!backend.m_waitingForTargetState);
        GstState settled = GST_STATE_NULL;
        gst_element_get_state(backend.m_playbin, &settled, nullptr, 2 * GST_SECOND);
        QVERIFY(settled == GST_STATE_READY || settled == GST_STATE_NULL);

        // Only an explicit resume starts playback again, at the held position.
        backend.resume();
        QTRY_COMPARE_WITH_TIMEOUT(backend.state(), PlaybackBackend::State::Playing, 3000);
        QTRY_VERIFY_WITH_TIMEOUT(backend.position() > held + 300, 3000);
        backend.stop();
    }

    // Control: the output leaves while a restore is armed, the restore completes with
    // the output still missing, and the output's return resumes the held stream.
    void endpointReturnStillResumesAfterArmedRestoreCompletes()
    {
        QTemporaryDir dir;
        const QString tone = dir.filePath(QStringLiteral("endpoint-resume.wav"));
        QVERIFY(writeToneWav(tone, 440.0, 30'000));
        const QString endpoint = QStringLiteral("muzaiten-test-sink");
        GStreamerPlaybackBackend backend;
        PlaybackProfile profile;
        profile.releaseSinkOnPause = true;
        backend.setProfile(profile);
        backend.play(QUrl::fromLocalFile(tone));
        QTRY_COMPARE_WITH_TIMEOUT(backend.state(), PlaybackBackend::State::Playing, 3000);
        QTRY_VERIFY_WITH_TIMEOUT(backend.position() >= 1500, 3000);
        backend.pause();
        backend.m_sinkFactory = QStringLiteral("pipewiresink");
        backend.m_profile.mode = QStringLiteral("shared");
        backend.m_profile.sharedEndpoint = endpoint;
        backend.m_profile.sharedEndpointFallback = false;
        backend.resume();
        QVERIFY(backend.m_nativePositionRestore);
        backend.handleEndpointRemoved(endpoint);

        // The real preroll and seek complete through the poll; the deferred release then holds the stream.
        QTRY_VERIFY_WITH_TIMEOUT(backend.m_softPaused, 5000);
        QCOMPARE(backend.state(), PlaybackBackend::State::Buffering);
        QVERIFY(backend.m_waitingForOutput);
        QVERIFY(backend.m_resumeOnOutput);

        backend.handleEndpointAdded(endpoint);
        QTRY_COMPARE_WITH_TIMEOUT(backend.state(), PlaybackBackend::State::Playing, 3000);
        QVERIFY(!backend.m_softPaused);
        backend.stop();
    }

    // A resume at position zero arms a preroll that holds no position. The deadline
    // abandons that preroll without a restore error, and the late preroll does not
    // request playback behind the observed state.
    void zeroPositionPrerollDeadlineIsNotARestoreFailure()
    {
        QTemporaryDir dir;
        const QString tone = dir.filePath(QStringLiteral("zero-deadline.wav"));
        QVERIFY(writeToneWav(tone, 440.0, 30'000));
        GStreamerPlaybackBackend backend;
        PlaybackProfile profile;
        profile.releaseSinkOnPause = true;
        backend.setProfile(profile);
        backend.play(QUrl::fromLocalFile(tone));
        QTRY_COMPARE_WITH_TIMEOUT(backend.state(), PlaybackBackend::State::Playing, 3000);
        QTRY_VERIFY_WITH_TIMEOUT(backend.position() >= 1500, 3000);
        backend.pause();
        backend.seek(0);
        QCOMPARE(backend.m_resumePositionMs, qint64{0});
        QSignalSpy errors(&backend, &PlaybackBackend::errorOccurred);
        backend.resume();
        QVERIFY(!backend.m_nativePositionRestore);
        QCOMPARE(backend.m_pendingSeekMs, qint64{0});
        QVERIFY(backend.m_waitingForTargetState);

        // The preroll completes, so its ASYNC_DONE is on the bus when the deadline passes.
        GstState current = GST_STATE_NULL;
        gst_element_get_state(backend.m_playbin, &current, nullptr, 3 * GST_SECOND);
        QCOMPARE(current, GST_STATE_PAUSED);
        backend.handleTargetTransitionTimeout();

        QCOMPARE(errors.count(), 0);
        QVERIFY(backend.state() != PlaybackBackend::State::Error);
        QCOMPARE(backend.m_pendingSeekMs, qint64{-1});
        backend.pollBus();
        QCOMPARE(errors.count(), 0);
        QVERIFY(backend.state() != PlaybackBackend::State::Playing);
        backend.stop();
    }

    // A pipeline error during a zero-position preroll is an ordinary pipeline error,
    // and no held position exists, so the stream is not soft-paused for a resume. The
    // preroll's completion arriving after that error neither requests PLAYING nor
    // replaces the Error; only an explicit Play or Resume starts the track again.
    void zeroPositionPrerollErrorIsReportedAsItsPipelineError()
    {
        QTemporaryDir dir;
        const QString tone = dir.filePath(QStringLiteral("zero-error.wav"));
        QVERIFY(writeToneWav(tone, 440.0, 30'000));
        GStreamerPlaybackBackend backend;
        PlaybackProfile profile;
        profile.releaseSinkOnPause = true;
        backend.setProfile(profile);
        backend.play(QUrl::fromLocalFile(tone));
        QTRY_COMPARE_WITH_TIMEOUT(backend.state(), PlaybackBackend::State::Playing, 3000);
        QTRY_VERIFY_WITH_TIMEOUT(backend.position() >= 1500, 3000);
        backend.pause();
        backend.seek(0);
        QSignalSpy errors(&backend, &PlaybackBackend::errorOccurred);
        backend.resume();
        QCOMPARE(backend.m_pendingSeekMs, qint64{0});

        // The real preroll completes, so its ASYNC_DONE waits on the playbin bus.
        GstState current = GST_STATE_NULL;
        gst_element_get_state(backend.m_playbin, &current, nullptr, 3 * GST_SECOND);
        QCOMPARE(current, GST_STATE_PAUSED);

        // Declines the in-place recovery, so the error reaches the report.
        backend.m_lastRecoveryUri = backend.m_playingUri;
        backend.m_lastRecoveryPositionMs = backend.m_positionMs;
        GError *error = g_error_new_literal(GST_CORE_ERROR, GST_CORE_ERROR_FAILED, "decode failure");
        GstMessage *message = gst_message_new_error(GST_OBJECT(backend.m_playbin), error, "probe");
        g_error_free(error);
        backend.handleMessage(message);
        gst_message_unref(message);

        QCOMPARE(errors.count(), 1);
        QCOMPARE(errors.first().first().toString(), QStringLiteral("decode failure"));
        QCOMPARE(backend.state(), PlaybackBackend::State::Error);
        QVERIFY(!backend.m_softPaused);
        QVERIFY(!backend.m_nativePositionRestore);

        // Draining the bus delivers the playbin ASYNC_DONE after the error. Nothing
        // may then move the pipeline to PLAYING.
        GstMessage *done = gst_message_new_async_done(GST_OBJECT(backend.m_playbin), GST_CLOCK_TIME_NONE);
        gst_element_post_message(backend.m_playbin, done);
        backend.pollBus();
        GstState pending = GST_STATE_VOID_PENDING;
        gst_element_get_state(backend.m_playbin, &current, &pending, 3 * GST_SECOND);
        QVERIFY2(current != GST_STATE_PLAYING && pending != GST_STATE_PLAYING,
                 "the abandoned zero-position preroll requested PLAYING after its error");

        // A later PLAYING transition report must not replace the terminal Error.
        GstMessage *started = gst_message_new_state_changed(GST_OBJECT(backend.m_playbin),
                                                            GST_STATE_PAUSED,
                                                            GST_STATE_PLAYING,
                                                            GST_STATE_VOID_PENDING);
        gst_element_post_message(backend.m_playbin, started);
        backend.pollBus();
        QCOMPARE(errors.count(), 1);
        QCOMPARE(backend.state(), PlaybackBackend::State::Error);
        QCOMPARE(backend.m_targetState, PlaybackBackend::State::Error);
        QCOMPARE(backend.m_pendingSeekMs, qint64{-1});

        // An explicit Play starts the track from its beginning, without another error.
        backend.play(QUrl::fromLocalFile(tone));
        QTRY_COMPARE_WITH_TIMEOUT(backend.state(), PlaybackBackend::State::Playing, 3000);
        QCOMPARE(errors.count(), 1);
        backend.stop();
    }

    // A restore armed at a positive position and retargeted to zero still seeks to
    // zero: the retarget is the newest owed position, and the restore completes only
    // after that seek is accepted and flushed.
    void nativeRestoreRetargetedToZeroSeeksToZero()
    {
        QTemporaryDir dir;
        const QString tone = dir.filePath(QStringLiteral("retarget-zero.wav"));
        QVERIFY(writeToneWav(tone, 440.0, 30'000));
        GStreamerPlaybackBackend backend;
        PlaybackProfile profile;
        profile.releaseSinkOnPause = true;
        backend.setProfile(profile);
        backend.play(QUrl::fromLocalFile(tone));
        QTRY_COMPARE_WITH_TIMEOUT(backend.state(), PlaybackBackend::State::Playing, 3000);
        QTRY_VERIFY_WITH_TIMEOUT(backend.position() >= 1500, 3000);
        backend.pause();
        backend.m_sinkFactory = QStringLiteral("pipewiresink");
        QSignalSpy errors(&backend, &PlaybackBackend::errorOccurred);
        backend.resume();
        QVERIFY(backend.m_nativePositionRestore);
        backend.seek(0);
        QCOMPARE(backend.m_pendingSeekMs, qint64{0});

        QTRY_VERIFY_WITH_TIMEOUT(!backend.m_nativePositionRestore, 5000);
        QCOMPARE(backend.m_lastSeekMs, qint64{0});
        QCOMPARE(errors.count(), 0);
        QTRY_COMPARE_WITH_TIMEOUT(backend.state(), PlaybackBackend::State::Playing, 3000);
        QVERIFY(backend.position() < 1000);
        backend.stop();
    }

    // What the native PipeWire transport is given, checked without needing
    // its plugin: the endpoint goes in target-object and endpoints come from
    // PipeWire's own device provider. Auto never claims a missing plugin.
    void transportsNameEndpointsTheirOwnWay()
    {
        QCOMPARE(QByteArray(GStreamerPlaybackBackend::streamTargetProperty(QStringLiteral("pipewiresink"))),
                 QByteArray("target-object"));
        QCOMPARE(QByteArray(GStreamerPlaybackBackend::streamTargetProperty(QStringLiteral("pulsesink"))),
                 QByteArray("device"));
        QVERIFY(GStreamerPlaybackBackend::streamTargetProperty(QStringLiteral("alsasink")) == nullptr);
        QCOMPARE(OutputEndpointMonitor::providerFor(QStringLiteral("pipewiresink")),
                 QStringLiteral("pipewiredeviceprovider"));
        QCOMPARE(OutputEndpointMonitor::providerFor(QStringLiteral("pulsesink")),
                 QStringLiteral("pulsedeviceprovider"));
        QVERIFY(OutputEndpointMonitor::providerFor(QStringLiteral("alsasink")).isEmpty());

        gst_init(nullptr, nullptr);
        GstElementFactory *native = gst_element_factory_find("pipewiresink");
        const QString autoFactory = GStreamerPlaybackBackend::sharedSinkFactory(QStringLiteral("auto"));
        if (native != nullptr) {
            gst_object_unref(native);
            QCOMPARE(autoFactory, QStringLiteral("pipewiresink"));
        } else {
            QVERIFY(GStreamerPlaybackBackend::sharedSinkFactory(QStringLiteral("pipewire")).isEmpty());
            QVERIFY(autoFactory != QStringLiteral("pipewiresink"));
        }
    }

    void outputStatusIsHonestAboutDestinations()
    {
        // The silent test sink cannot route to an endpoint: a configured one
        // is reported as unsupported, never as honored.
        GStreamerPlaybackBackend backend;
        PlaybackProfile profile;
        backend.setProfile(profile);
        QCOMPARE(backend.outputStatus().route, OutputStatus::Route::System);
        QCOMPARE(backend.outputStatus().transport, QStringLiteral("silent"));
        profile.sharedEndpoint = QStringLiteral("some_sink");
        profile.sharedEndpointLabel = QStringLiteral("Some sink");
        backend.setProfile(profile);
        QCOMPARE(backend.outputStatus().route, OutputStatus::Route::Unsupported);
        QCOMPARE(backend.outputStatus().preferredLabel, QStringLiteral("Some sink"));

        QtPlaybackBackend qtBackend;
        QVERIFY(!qtBackend.supportsSharedEndpoint());
        QSignalSpy info(&qtBackend, &PlaybackBackend::technicalInfoChanged);
        qtBackend.setProfile(profile);
        QCOMPARE(qtBackend.outputStatus().route, OutputStatus::Route::Unsupported);
        QVERIFY(info.last().first().toString().contains(QStringLiteral("cannot choose an output")));
        profile.sharedEndpoint.clear();
        qtBackend.setProfile(profile);
        QCOMPARE(qtBackend.outputStatus().route, OutputStatus::Route::System);
    }

    // A direct open asks which card is selected right now and waits while
    // it is absent, resuming only the intent the user left it with.
    void directOpenWaitsForItsCard()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString path = dir.filePath(QStringLiteral("direct.wav"));
        QVERIFY(writeToneWav(path, 440.0, 5000));

        GStreamerPlaybackBackend backend;
        PlaybackProfile profile;
        profile.mode = QStringLiteral("bit-perfect");
        profile.sink = QStringLiteral("alsa");
        profile.device = QStringLiteral("hw:2");
        profile.deviceId = QStringLiteral("alsa_card.a");
        backend.setProfile(profile);
        bool present = false;
        int checks = 0;
        backend.setDirectDeviceCheck([&](const QString &stableId, const QString &) {
            if (stableId != QStringLiteral("alsa_card.a")) {
                return PlaybackBackend::DirectDevice{};
            }
            ++checks;
            PlaybackBackend::DirectDevice device;
            device.available = present;
            device.hwPath = present ? QStringLiteral("hw:3") : QString();
            device.label = QStringLiteral("Card A");
            return device;
        });

        backend.play(QUrl::fromLocalFile(path));
        QCOMPARE(backend.state(), PlaybackBackend::State::Buffering);
        QCOMPARE(backend.outputStatus().route, OutputStatus::Route::Waiting);
        QCOMPARE(backend.outputStatus().preferredLabel, QStringLiteral("Card A"));
        backend.retryDirectDevice();
        QCOMPARE(backend.state(), PlaybackBackend::State::Buffering);

        present = true;
        backend.retryDirectDevice();
        QTRY_COMPARE_WITH_TIMEOUT(backend.state(), PlaybackBackend::State::Playing, 5000);
        QCOMPARE(backend.outputStatus().route, OutputStatus::Route::Direct);

        // Bit-perfect pauses release the card, so a resume checks it again.
        backend.pause();
        present = false;
        const int before = checks;
        backend.resume();
        QVERIFY(checks > before);
        QCOMPARE(backend.state(), PlaybackBackend::State::Buffering);
        backend.pause();
        QCOMPARE(backend.state(), PlaybackBackend::State::Paused);
        present = true;
        backend.retryDirectDevice();
        QCOMPARE(backend.state(), PlaybackBackend::State::Paused);
        backend.resume();
        QTRY_COMPARE_WITH_TIMEOUT(backend.state(), PlaybackBackend::State::Playing, 5000);
        backend.stop();
    }

    void exclusiveSourceReplacement_data()
    {
        QTest::addColumn<bool>("native");
        QTest::addColumn<bool>("available");
        QTest::newRow("direct") << false << true;
        QTest::newRow("native") << true << true;
        QTest::newRow("missing") << true << false;
    }

    void exclusiveSourceReplacement()
    {
        QFETCH(bool, native);
        QFETCH(bool, available);
        QTemporaryDir dir;
        const auto path = dir.filePath(QStringLiteral("tone.wav"));
        QVERIFY(writeToneWav(path, 440, 8000));
        const auto url = QUrl::fromLocalFile(path);
        GStreamerPlaybackBackend backend;
        PlaybackProfile profile;
        profile.mode = QStringLiteral("bit-perfect");
        backend.setProfile(profile);
        backend.play(url);
        QTRY_COMPARE(backend.state(), PlaybackBackend::State::Playing);
        if (native) {
            backend.setOutputMode(PlaybackBackend::OutputMode::NativeDsd);
            backend.setDirectDeviceCheck([available](const QString &, const QString &) {
                PlaybackBackend::DirectDevice device;
                device.available = available;
                return device;
            });
        }
        QElapsedTimer timer;
        timer.start();
        if (native) backend.loadPaused(QUrl::fromLocalFile(dir.filePath(QStringLiteral("missing.dsf"))));
        else backend.play(url);
        QVERIFY2(timer.elapsed() < 700, "source replacement blocked the runtime thread");
        if (!native) {
            QTRY_COMPARE(backend.state(), PlaybackBackend::State::Playing);
            QTRY_VERIFY(backend.position() > 0);
        } else if (available) {
            QTRY_COMPARE(backend.state(), PlaybackBackend::State::Error);
        } else {
            QCOMPARE(backend.state(), PlaybackBackend::State::Paused);
            QTRY_COMPARE(backend.outputStatus().route, OutputStatus::Route::Waiting);
        }
    }

    void nativeDsdStartWaitsForItsCard()
    {
        GStreamerPlaybackBackend backend;
        PlaybackProfile profile;
        profile.deviceId = QStringLiteral("alsa_card.a");
        backend.setProfile(profile);
        backend.setDirectDeviceCheck([](const QString &, const QString &) {
            return PlaybackBackend::DirectDevice{};
        });
        backend.setOutputMode(PlaybackBackend::OutputMode::NativeDsd, QStringLiteral("hw:2"));
        backend.play(QUrl::fromLocalFile(QStringLiteral("/nonexistent/track.dsf")));
        QCOMPARE(backend.state(), PlaybackBackend::State::Buffering);
        QVERIFY(backend.hasSource());
        QCOMPARE(backend.outputStatus().route, OutputStatus::Route::Waiting);
        backend.resume();
        QCOMPARE(backend.state(), PlaybackBackend::State::Buffering);
        backend.stop();
        QCOMPARE(backend.state(), PlaybackBackend::State::Stopped);
        QVERIFY(!backend.hasSource());
    }

    void shortSuccessorCannotCancelPendingHandoff()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString firstPath = dir.filePath(QStringLiteral("short-one.wav"));
        const QString secondPath = dir.filePath(QStringLiteral("short-two.wav"));
        QVERIFY(writeToneWav(firstPath, 440.0, 1200));
        QVERIFY(writeToneWav(secondPath, 660.0, 1200));

        GStreamerPlaybackBackend backend;
        QSignalSpy advanced(&backend, &PlaybackBackend::preparedTrackStarted);
        QSignalSpy finished(&backend, &PlaybackBackend::finished);
        QSignalSpy errors(&backend, &PlaybackBackend::errorOccurred);
        QElapsedTimer elapsed;
        qint64 advanceAtMs = -1;
        qint64 positionAtAdvance = -1;
        connect(&backend, &PlaybackBackend::preparedTrackStarted, this, [&]() {
            advanceAtMs = elapsed.elapsed();
            positionAtAdvance = backend.position();
        });
        elapsed.start();
        backend.play(QUrl::fromLocalFile(firstPath));
        backend.prepareNext(QUrl::fromLocalFile(secondPath));

        QTRY_COMPARE_WITH_TIMEOUT(advanced.count(), 1, 5000);
        QVERIFY2(advanceAtMs >= 800,
                 qPrintable(QStringLiteral("handoff committed %1 ms after play, before the successor was audible")
                                .arg(advanceAtMs)));
        QCOMPARE(positionAtAdvance, 0);
        QTRY_COMPARE_WITH_TIMEOUT(finished.count(), 1, 5000);
        QCOMPARE(errors.count(), 0);
    }

    void lateStopSuppressionCancelsConsumedSuccessor()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString firstPath = dir.filePath(QStringLiteral("late-one.wav"));
        const QString secondPath = dir.filePath(QStringLiteral("late-two.wav"));
        QVERIFY(writeToneWav(firstPath, 440.0, 1800));
        QVERIFY(writeToneWav(secondPath, 660.0, 5000));

        auto *backend = new GStreamerPlaybackBackend;
        PlayerCore player(backend);
        Track first;
        first.path = firstPath;
        player.resetQueue({first});
        QSignalSpy errors(backend, &PlaybackBackend::errorOccurred);
        bool suppressionArmed = false;
        connect(backend, &PlaybackBackend::aboutToNeedNext, this, [&]() {
            if (!suppressionArmed) {
                suppressionArmed = true;
                backend->stabilizeGaplessHandoff();
                backend->setGaplessStopPending(true);
            }
        });
        QStringList finishedTracks;
        connect(&player, &PlayerCore::trackFinished, this,
                [&](const Track &track) { finishedTracks.push_back(track.path); });

        player.playAt(0);
        backend->prepareNext(QUrl::fromLocalFile(secondPath));

        QTRY_VERIFY_WITH_TIMEOUT(suppressionArmed, 5000);
        QTRY_VERIFY_WITH_TIMEOUT(!finishedTracks.isEmpty(), 8000);
        QCOMPARE(finishedTracks, QStringList({firstPath}));
        QCOMPARE(player.currentTrack().path, firstPath);
        QCOMPARE(backend->state(), PlaybackBackend::State::Stopped);
        QCOMPARE(errors.count(), 0);
    }

    void gaplessHandoffsCommitEverySuccessorAtZero()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());

        QVector<QUrl> urls;
        for (const auto [name, frequency] : {
                 std::pair{QStringLiteral("one.wav"), 440.0},
                 std::pair{QStringLiteral("two.wav"), 660.0},
                 std::pair{QStringLiteral("three.wav"), 880.0},
            }) {
            const QString path = dir.filePath(name);
            QVERIFY(writeToneWav(path, frequency, 2500));
            urls.push_back(QUrl::fromLocalFile(path));
        }

        GStreamerPlaybackBackend backend;
        QSignalSpy errors(&backend, &PlaybackBackend::errorOccurred);
        QSignalSpy finished(&backend, &PlaybackBackend::finished);
        QVector<qint64> positionsAtAdvance;
        int current = 0;
        connect(&backend, &PlaybackBackend::preparedTrackStarted, this, [&]() {
            ++current;
            positionsAtAdvance.push_back(backend.position());
            if (current + 1 < urls.size()) {
                backend.prepareNext(urls.at(current + 1));
            } else {
                backend.prepareNext({});
            }
        });

        backend.play(urls.at(0));
        backend.prepareNext(urls.at(1));

        QTRY_COMPARE_WITH_TIMEOUT(current, 2, 8000);
        QTRY_COMPARE_WITH_TIMEOUT(finished.count(), 1, 8000);
        QCOMPARE(errors.count(), 0);
        QCOMPARE(positionsAtAdvance, QVector<qint64>({0, 0}));
        QCOMPARE(backend.state(), PlaybackBackend::State::Stopped);
    }

    void pipelineRebuildInvalidatesArmedHandoff()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString firstPath = dir.filePath(QStringLiteral("rebuild-one.wav"));
        const QString secondPath = dir.filePath(QStringLiteral("rebuild-two.wav"));
        QVERIFY(writeToneWav(firstPath, 440.0, 2500));
        QVERIFY(writeToneWav(secondPath, 660.0, 2500));

        GStreamerPlaybackBackend backend;
        QSignalSpy needNext(&backend, &PlaybackBackend::aboutToNeedNext);
        QSignalSpy advanced(&backend, &PlaybackBackend::preparedTrackStarted);
        backend.play(QUrl::fromLocalFile(firstPath));
        backend.prepareNext(QUrl::fromLocalFile(secondPath));
        QTRY_VERIFY_WITH_TIMEOUT(needNext.count() >= 1, 3000);
        QTRY_VERIFY_WITH_TIMEOUT(backend.position() > 0, 1000);

        PlaybackProfile changed;
        changed.softwareVolume = false;
        backend.setProfile(changed);
        QVERIFY(!backend.hasSource());
        QCOMPARE(backend.position(), 0);
        QTest::qWait(2800);
        QCOMPARE(advanced.count(), 0);
    }

    void pauseDuringArmedHandoffResumesTheAudibleTrack()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString firstPath = dir.filePath(QStringLiteral("pause-one.wav"));
        const QString secondPath = dir.filePath(QStringLiteral("pause-two.wav"));
        QVERIFY(writeToneWav(firstPath, 440.0, 2500));
        QVERIFY(writeToneWav(secondPath, 660.0, 2500));

        GStreamerPlaybackBackend backend;
        QSignalSpy needNext(&backend, &PlaybackBackend::aboutToNeedNext);
        QSignalSpy advanced(&backend, &PlaybackBackend::preparedTrackStarted);
        qint64 positionAtAdvance = -1;
        connect(&backend, &PlaybackBackend::preparedTrackStarted, this, [&]() {
            positionAtAdvance = backend.position();
        });
        backend.play(QUrl::fromLocalFile(firstPath));
        backend.prepareNext(QUrl::fromLocalFile(secondPath));
        QTRY_VERIFY_WITH_TIMEOUT(needNext.count() >= 1, 3000);

        backend.pause();
        QTRY_COMPARE_WITH_TIMEOUT(backend.state(), PlaybackBackend::State::Paused, 3000);
        QTest::qWait(2800);
        QCOMPARE(advanced.count(), 0);

        backend.resume();
        QTRY_COMPARE_WITH_TIMEOUT(advanced.count(), 1, 5000);
        QCOMPARE(positionAtAdvance, 0);
    }

    void playerCorePresentsEveryTrackOnceInAudibleOrder()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());

        QVector<Track> tracks;
        // Keep the middle tone above GStreamer playbin's ~2 s decode buffer so
        // its about-to-finish handoff fires after it becomes audible, while
        // keeping the opening and closing tones short.
        for (const auto [name, frequency, durationMs] : {
                 std::tuple{QStringLiteral("queue-one.wav"), 440.0, 300},
                 std::tuple{QStringLiteral("queue-two.wav"), 660.0, 2200},
                 std::tuple{QStringLiteral("queue-three.wav"), 880.0, 300},
             }) {
            Track track;
            track.path = dir.filePath(name);
            track.title = name;
            QVERIFY(writeToneWav(track.path, frequency, durationMs));
            tracks.push_back(track);
        }

        auto *backend = new GStreamerPlaybackBackend;
        PlayerCore player(backend);
        player.resetQueue(tracks);
        QStringList presented;
        QVector<qint64> positionsAtPresentation;
        QStringList finished;
        connect(&player, &PlayerCore::currentTrackChanged, this,
                [&](const Track &track, bool) {
                    presented.push_back(track.path);
                    positionsAtPresentation.push_back(backend->position());
                });
        connect(&player, &PlayerCore::trackFinished, this,
                [&](const Track &track) { finished.push_back(track.path); });

        player.playAt(0);

        QTRY_COMPARE_WITH_TIMEOUT(player.queueIndex(), 2, 8000);
        QTRY_COMPARE_WITH_TIMEOUT(backend->state(), PlaybackBackend::State::Stopped, 5000);
        QCOMPARE(presented, QStringList({tracks.at(0).path, tracks.at(1).path, tracks.at(2).path}));
        QCOMPARE(positionsAtPresentation, QVector<qint64>({0, 0, 0}));
        QCOMPARE(finished, QStringList({tracks.at(0).path, tracks.at(1).path, tracks.at(2).path}));
    }

    void playNextDuringArmedHandoffChangesTheAudibleSuccessor()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());

        const auto makeTrack = [&](const QString &name, double frequency) {
            Track track;
            track.path = dir.filePath(name);
            track.title = name;
            if (!writeToneWav(track.path, frequency, 2500)) {
                track.path.clear();
            }
            return track;
        };
        const Track first = makeTrack(QStringLiteral("mutate-one.wav"), 440.0);
        const Track originalNext = makeTrack(QStringLiteral("mutate-two.wav"), 660.0);
        const Track last = makeTrack(QStringLiteral("mutate-three.wav"), 880.0);
        const Track playNext = makeTrack(QStringLiteral("mutate-inserted.wav"), 550.0);
        QVERIFY(!first.path.isEmpty());
        QVERIFY(!originalNext.path.isEmpty());
        QVERIFY(!last.path.isEmpty());
        QVERIFY(!playNext.path.isEmpty());

        auto *backend = new GStreamerPlaybackBackend;
        PlayerCore player(backend);
        player.resetQueue({first, originalNext, last});
        QSignalSpy needNext(backend, &PlaybackBackend::aboutToNeedNext);
        QStringList presented;
        connect(&player, &PlayerCore::currentTrackChanged, this,
                [&](const Track &track, bool) { presented.push_back(track.path); });
        player.playAt(0);
        QTRY_VERIFY_WITH_TIMEOUT(needNext.count() >= 1, 3000);

        player.playTracksNext({playNext});

        QTRY_COMPARE_WITH_TIMEOUT(presented.size(), 4, 14000);
        QTRY_COMPARE_WITH_TIMEOUT(backend->state(), PlaybackBackend::State::Stopped, 5000);
        QCOMPARE(presented,
                 QStringList({first.path, playNext.path, originalNext.path, last.path}));
    }

    void hostStreamFetcherContract()
    {
        const QByteArray previousFetcher = qgetenv("MUZAITEN_STREAM_FETCHER");
        qputenv("MUZAITEN_STREAM_FETCHER", "host");
        const auto restoreFetcher = qScopeGuard([previousFetcher] {
            if (previousFetcher.isNull()) qunsetenv("MUZAITEN_STREAM_FETCHER");
            else qputenv("MUZAITEN_STREAM_FETCHER", previousFetcher);
        });
        const bool previousCollecting = PlaybackTiming::collecting;
        PlaybackTiming::collecting = true;
        const auto restoreCollecting = qScopeGuard([previousCollecting] {
            PlaybackTiming::collecting = previousCollecting;
        });

        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString shortPath = dir.filePath(QStringLiteral("short.wav"));
        const QString longPath = dir.filePath(QStringLiteral("long.wav"));
        QVERIFY(writeToneWav(shortPath, 440.0, 1000));
        QVERIFY(writeToneWav(longPath, 550.0, 20000));
        QFile shortFile(shortPath), longFile(longPath);
        QVERIFY(shortFile.open(QIODevice::ReadOnly));
        QVERIFY(longFile.open(QIODevice::ReadOnly));
        const QByteArray shortWav = shortFile.readAll();
        const QByteArray longWav = longFile.readAll();

        // 1. Basic host-fetcher playback and timing stages.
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
                                  + QByteArray::number(shortWav.size()) + "\r\nConnection: close\r\n\r\n" + shortWav);
                    socket->disconnectFromHost();
                });
            });

            GStreamerPlaybackBackend backend;
            backend.setServiceSourceCheck([](const QUrl &) { return true; });
            const QUrl url(QStringLiteral("http://127.0.0.1:%1/short").arg(server.serverPort()));
            const auto attempt = PlaybackTiming::request();
            backend.setTimingAttempt(attempt);
            backend.setSourceIdentity(MediaRef{QStringLiteral("example.host"), QStringLiteral("short")}.toUri(), url);
            QSignalSpy finished(&backend, &PlaybackBackend::finished);
            backend.play(url);
            QTRY_COMPARE_WITH_TIMEOUT(finished.size(), 1, 5000);

            const auto hasOkStage = [attempt](QStringView stage) {
                const auto plays = TimingHistory::instance().playback(
                    QString::fromLatin1(PlaybackTiming::attemptToken(attempt)), false)
                    .value(QStringLiteral("plays")).toArray();
                if (plays.isEmpty()) return false;
                for (const auto &row : plays.first().toObject().value(QStringLiteral("rows")).toArray()) {
                    const auto obj = row.toObject();
                    if (obj.value(QStringLiteral("stage")).toString() == stage
                        && obj.value(QStringLiteral("ok")).toBool()) {
                        return true;
                    }
                }
                return false;
            };
            QVERIFY(hasOkStage(u"fetcher-open"));
            QVERIFY(hasOkStage(u"source-headers"));
            QVERIFY(hasOkStage(u"fetcher-first-byte"));
            QVERIFY(hasOkStage(u"source-first-buffer"));
            QVERIFY(hasOkStage(u"fetcher-low-watermark"));
            QVERIFY(hasOkStage(u"preroll"));
            QVERIFY(hasOkStage(u"first-audio-rendered"));
        }

        // 2. Sequential handle: seek beyond buffer never sends Range and re-resolves.
        {
            QTcpServer server;
            QVERIFY(server.listen(QHostAddress::LocalHost));
            QList<QByteArray> requests;
            QList<QTcpSocket *> heldSockets;
            connect(&server, &QTcpServer::newConnection, &server, [&] {
                auto *socket = server.nextPendingConnection();
                connect(socket, &QTcpSocket::disconnected, socket, &QObject::deleteLater);
                connect(socket, &QTcpSocket::readyRead, socket, [&, socket] {
                    if (!socket->peek(4096).contains("\r\n\r\n")) return;
                    const QByteArray req = socket->readAll();
                    requests.append(req);
                    if (req.contains("/seq-1")) {
                        socket->write("HTTP/1.1 200 OK\r\nContent-Type: audio/wav\r\nContent-Length: "
                                      + QByteArray::number(longWav.size()) + "\r\nConnection: close\r\n\r\n"
                                      + longWav.first(24044));
                        socket->flush();
                        heldSockets.append(socket);
                    } else {
                        socket->write("HTTP/1.1 200 OK\r\nContent-Type: audio/wav\r\nContent-Length: "
                                      + QByteArray::number(longWav.size()) + "\r\nConnection: close\r\n\r\n"
                                      + longWav);
                        socket->disconnectFromHost();
                    }
                });
            });

            struct SeqResolver final : MediaResolver {
                quint16 port = 0;
                int resolutions = 0;
                QStringList releasedLeases;
                Async::RequestId resolve(const Track &track, ResolvePurpose purpose, Done done) override
                {
                    const auto id = static_cast<Async::RequestId>(++resolutions);
                    PlayableSource source;
                    source.url = QUrl(QStringLiteral("http://127.0.0.1:%1/%2")
                                          .arg(port)
                                          .arg(purpose == ResolvePurpose::Revalidate ? QStringLiteral("seq-2")
                                                                                     : QStringLiteral("seq-1")));
                    source.deliveryKind = QStringLiteral("loopback-gateway");
                    source.extensionId = QStringLiteral("example.seq");
                    source.expiresAtMs = QDateTime::currentMSecsSinceEpoch() + 60000;
                    source.representation.mode = StreamRepresentation::Mode::Sequential;
                    source.lease = {source.extensionId, QStringLiteral("lease-%1").arg(id),
                                    track.queueOccurrenceId, {}, 0, 1, source.expiresAtMs};
                    done({id, 0, Async::Status::Ok, source, {}});
                    return id;
                }
                void cancel(Async::RequestId) override {}
                void releaseLease(const MediaLease &lease) override { releasedLeases.append(lease.leaseId); }
            } resolver;
            resolver.port = server.serverPort();

            auto *backend = new GStreamerPlaybackBackend;
            PlayerCore player(backend);
            player.setMediaResolver(&resolver);
            Track track;
            track.path = MediaRef{QStringLiteral("example.seq"), QStringLiteral("track")}.toUri();
            player.resetQueue({track});
            player.playAt(0);
            QTRY_VERIFY_WITH_TIMEOUT(backend->position() >= 200, 4000);
            player.seekTo(12000);
            QTRY_COMPARE_WITH_TIMEOUT(resolver.resolutions, 2, 4000);
            QTRY_VERIFY_WITH_TIMEOUT(backend->position() >= 12100, 5000);
            QVERIFY(resolver.releasedLeases.contains(QStringLiteral("lease-1")));
            for (const QByteArray &req : requests) {
                QVERIFY(!req.toLower().contains("\nrange:"));
            }
            player.stop();
        }

        // 3. Ranged handle: validator mismatch on Range continuation is refused and triggers re-resolve.
        {
            QTcpServer server;
            QVERIFY(server.listen(QHostAddress::LocalHost));
            int rangeRequestsV1 = 0;
            int rangeRequestsV2 = 0;
            connect(&server, &QTcpServer::newConnection, &server, [&] {
                auto *socket = server.nextPendingConnection();
                connect(socket, &QTcpSocket::disconnected, socket, &QObject::deleteLater);
                connect(socket, &QTcpSocket::readyRead, socket, [&, socket] {
                    if (!socket->peek(4096).contains("\r\n\r\n")) return;
                    const QByteArray req = socket->readAll();
                    static const QRegularExpression rangeRe(
                        QStringLiteral("^Range: bytes=(\\d+)-(\\d*)"),
                        QRegularExpression::CaseInsensitiveOption | QRegularExpression::MultilineOption);
                    const auto match = rangeRe.match(QString::fromLatin1(req));
                    const bool isV1 = req.contains("/ranged-v1");
                    const qint64 total = longWav.size();
                    if (match.hasMatch()) {
                        const qint64 first = match.captured(1).toLongLong();
                        const qint64 last = match.capturedLength(2) > 0
                            ? std::min<qint64>(total - 1, match.captured(2).toLongLong())
                            : total - 1;
                        if (isV1) {
                            ++rangeRequestsV1;
                            const QByteArray corrupt(static_cast<qsizetype>(last - first + 1), '\xff');
                            socket->write("HTTP/1.1 206 Partial Content\r\nContent-Type: audio/wav\r\n"
                                          "ETag: \"wrong-v2\"\r\nContent-Range: bytes "
                                          + QByteArray::number(first) + "-" + QByteArray::number(last) + "/"
                                          + QByteArray::number(total) + "\r\nContent-Length: "
                                          + QByteArray::number(corrupt.size()) + "\r\nConnection: close\r\n\r\n"
                                          + corrupt);
                        } else {
                            ++rangeRequestsV2;
                            const QByteArray slice = longWav.mid(static_cast<qsizetype>(first),
                                                                 static_cast<qsizetype>(last - first + 1));
                            socket->write("HTTP/1.1 206 Partial Content\r\nContent-Type: audio/wav\r\n"
                                          "ETag: \"v2\"\r\nContent-Range: bytes "
                                          + QByteArray::number(first) + "-" + QByteArray::number(last) + "/"
                                          + QByteArray::number(total) + "\r\nContent-Length: "
                                          + QByteArray::number(slice.size()) + "\r\nConnection: close\r\n\r\n"
                                          + slice);
                        }
                        socket->disconnectFromHost();
                    } else if (isV1) {
                        socket->write("HTTP/1.1 200 OK\r\nContent-Type: audio/wav\r\nAccept-Ranges: bytes\r\n"
                                      "ETag: \"v1\"\r\nContent-Length: " + QByteArray::number(total)
                                      + "\r\nConnection: close\r\n\r\n" + longWav.first(24044));
                        socket->flush();
                    } else {
                        socket->write("HTTP/1.1 200 OK\r\nContent-Type: audio/wav\r\nAccept-Ranges: bytes\r\n"
                                      "ETag: \"v2\"\r\nContent-Length: " + QByteArray::number(total)
                                      + "\r\nConnection: close\r\n\r\n" + longWav.first(24044));
                        socket->flush();
                    }
                });
            });

            struct RangedResolver final : MediaResolver {
                quint16 port = 0;
                qint64 total = 0;
                int resolutions = 0;
                Async::RequestId resolve(const Track &track, ResolvePurpose purpose, Done done) override
                {
                    const auto id = static_cast<Async::RequestId>(++resolutions);
                    const bool revalidated = purpose == ResolvePurpose::Revalidate;
                    PlayableSource source;
                    source.url = QUrl(QStringLiteral("http://127.0.0.1:%1/%2")
                                          .arg(port)
                                          .arg(revalidated ? QStringLiteral("ranged-v2")
                                                           : QStringLiteral("ranged-v1")));
                    source.deliveryKind = QStringLiteral("loopback-gateway");
                    source.extensionId = QStringLiteral("example.ranged");
                    source.expiresAtMs = QDateTime::currentMSecsSinceEpoch() + 60000;
                    source.representation.mode = StreamRepresentation::Mode::Ranged;
                    source.representation.contentLength = total;
                    source.representation.etag = revalidated ? QStringLiteral("\"v2\"") : QStringLiteral("\"v1\"");
                    source.lease = {source.extensionId, QStringLiteral("lease-%1").arg(id),
                                    track.queueOccurrenceId, {}, 0, 1, source.expiresAtMs};
                    done({id, 0, Async::Status::Ok, source, {}});
                    return id;
                }
                void cancel(Async::RequestId) override {}
            } resolver;
            resolver.port = server.serverPort();
            resolver.total = longWav.size();

            auto *backend = new GStreamerPlaybackBackend;
            PlayerCore player(backend);
            player.setMediaResolver(&resolver);
            Track track;
            track.path = MediaRef{QStringLiteral("example.ranged"), QStringLiteral("track")}.toUri();
            player.resetQueue({track});
            player.playAt(0);
            QTRY_VERIFY_WITH_TIMEOUT(backend->position() >= 200, 4000);
            player.seekTo(12000);
            QTRY_COMPARE_WITH_TIMEOUT(resolver.resolutions, 2, 5000);
            QTRY_VERIFY_WITH_TIMEOUT(backend->position() >= 12100, 5000);
            QVERIFY(rangeRequestsV1 >= 1);
            QVERIFY(rangeRequestsV2 >= 1);
            player.stop();
        }
    }

    void retiringPrerollingPipelineDoesNotDeadlock()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString wavPath = dir.filePath(QStringLiteral("preroll-retire.wav"));
        QVERIFY(writeToneWav(wavPath, 440.0, 2000));
        const QUrl wavUrl = QUrl::fromLocalFile(wavPath);

        // Warm GStreamer plugin registry initialization before timing teardown cycles.
        {
            GStreamerPlaybackBackend warmup;
            Q_UNUSED(warmup);
        }

        // Rapidly start paused prerolls and immediately destroy the backend
        // (retirePipeline -> GST_STATE_NULL + waitForDone) while the pipeline
        // is mid-transition from READY to PAUSED.
        for (int i = 0; i < 30; ++i) {
            QElapsedTimer elapsed;
            elapsed.start();
            {
                GStreamerPlaybackBackend backend;
                backend.loadPaused(wavUrl);
                if (i % 6 > 0) {
                    QTest::qWait(i % 6);
                }
            }
            QVERIFY2(elapsed.elapsed() < 2000,
                     qPrintable(QStringLiteral("Iteration %1 stalled during preroll teardown (%2 ms)")
                                    .arg(i).arg(elapsed.elapsed())));
        }
    }

    void immediatePauseOnAboutToNeedNextDoesNotDeadlock()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString firstPath = dir.filePath(QStringLiteral("immed-one.wav"));
        const QString secondPath = dir.filePath(QStringLiteral("immed-two.wav"));
        QVERIFY(writeToneWav(firstPath, 440.0, 2200));
        QVERIFY(writeToneWav(secondPath, 660.0, 2200));

        for (const bool releaseOnPause : {true, false}) {
            for (int iter = 0; iter < 4; ++iter) {
                GStreamerPlaybackBackend backend;
                PlaybackProfile profile;
                profile.releaseSinkOnPause = releaseOnPause;
                backend.setProfile(profile);

                bool pausedOnSignal = false;
                QSignalSpy advanced(&backend, &PlaybackBackend::preparedTrackStarted);
                qint64 positionAtAdvance = -1;
                connect(&backend, &PlaybackBackend::preparedTrackStarted, this, [&]() {
                    positionAtAdvance = backend.position();
                });
                connect(&backend, &PlaybackBackend::aboutToNeedNext, this, [&]() {
                    if (pausedOnSignal) return;
                    pausedOnSignal = true;
                    backend.pause();
                });

                backend.play(QUrl::fromLocalFile(firstPath));
                backend.prepareNext(QUrl::fromLocalFile(secondPath));
                QTRY_VERIFY_WITH_TIMEOUT(pausedOnSignal, 4000);
                QTRY_COMPARE_WITH_TIMEOUT(backend.state(), PlaybackBackend::State::Paused, 4000);
                QTest::qWait(300);
                QCOMPARE(advanced.count(), 0);

                backend.resume();
                QTRY_COMPARE_WITH_TIMEOUT(advanced.count(), 1, 5000);
                QCOMPARE(positionAtAdvance, 0);
            }
        }
    }

    void nonServiceGaplessBoundaryNeverEmitsSpuriousSeek()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());

        const QString extWavPath = dir.filePath(QStringLiteral("ext-first.wav"));
        const QString localFirstPath = dir.filePath(QStringLiteral("local-first.wav"));
        const QString localSecondPath = dir.filePath(QStringLiteral("local-second.wav"));
        const QString seekFirstPath = dir.filePath(QStringLiteral("seek-first.wav"));
        const QString seekSecondPath = dir.filePath(QStringLiteral("seek-second.wav"));
        QVERIFY(writeToneWav(extWavPath, 440.0, 2600));
        QVERIFY(writeToneWav(localFirstPath, 440.0, 2600));
        QVERIFY(writeToneWav(localSecondPath, 660.0, 1500));
        QVERIFY(writeToneWav(seekFirstPath, 440.0, 3200));
        QVERIFY(writeToneWav(seekSecondPath, 660.0, 2600));

        QFile extWavFile(extWavPath);
        QVERIFY(extWavFile.open(QIODevice::ReadOnly));
        const QByteArray extWav = extWavFile.readAll();

        const auto eventsFor = [](const QVector<PlaybackSessionEvent> &all, const QString &trackPath) {
            QVector<PlaybackSessionEvent> filtered;
            for (const auto &ev : all) {
                if (ev.trackPath == trackPath) filtered.push_back(ev);
            }
            return filtered;
        };
        const auto countKind = [](const QVector<PlaybackSessionEvent> &evs, PlaybackSessionEvent::Kind kind) {
            int count = 0;
            for (const auto &ev : evs) {
                if (ev.kind == kind) ++count;
            }
            return count;
        };

        // 1. Extension-to-local gapless pair through the sink-pad probe path:
        //    outgoing sees started, zero seeked, then ended(natural) at its real tail.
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
                                  + QByteArray::number(extWav.size()) + "\r\nConnection: close\r\n\r\n" + extWav);
                    socket->disconnectFromHost();
                });
            });

            struct LoopbackResolver final : MediaResolver {
                quint16 port = 0;
                int resolutions = 0;
                Async::RequestId resolve(const Track &track, ResolvePurpose, Done done) override
                {
                    const auto id = static_cast<Async::RequestId>(++resolutions);
                    PlayableSource source;
                    source.url = QUrl(QStringLiteral("http://127.0.0.1:%1/ext-first").arg(port));
                    source.deliveryKind = QStringLiteral("loopback-gateway");
                    source.extensionId = QStringLiteral("example.gapless");
                    source.expiresAtMs = QDateTime::currentMSecsSinceEpoch() + 60000;
                    source.representation.mode = StreamRepresentation::Mode::Sequential;
                    source.lease = {source.extensionId, QStringLiteral("lease-%1").arg(id),
                                    track.queueOccurrenceId, {}, 0, 1, source.expiresAtMs};
                    done({id, 0, Async::Status::Ok, source, {}});
                    return id;
                }
                void cancel(Async::RequestId) override {}
            } resolver;
            resolver.port = server.serverPort();

            auto *backend = new GStreamerPlaybackBackend;
            PlayerCore player(backend);
            player.setMediaResolver(&resolver);
            QVector<PlaybackSessionEvent> events;
            connect(&player, &PlayerCore::playbackSessionEvent, this,
                    [&](const PlaybackSessionEvent &ev) { events.push_back(ev); });
            QSignalSpy advanced(backend, &PlaybackBackend::preparedTrackStarted);
            QSignalSpy errors(backend, &PlaybackBackend::errorOccurred);
            qint64 positionAtAdvance = -1;
            connect(backend, &PlaybackBackend::preparedTrackStarted, this,
                    [&]() { positionAtAdvance = backend->position(); });

            Track first;
            first.path = MediaRef{QStringLiteral("example.gapless"), QStringLiteral("first")}.toUri();
            first.title = QStringLiteral("ext-first");
            Track second;
            second.path = localSecondPath;
            second.title = QStringLiteral("local-second");
            player.resetQueue({first, second});
            player.playAt(0);

            QTRY_VERIFY_WITH_TIMEOUT(backend->state() == PlaybackBackend::State::Playing
                                         && backend->position() >= 200,
                                     5000);
            QVERIFY(backend->m_audioSinkProbeId != 0);
            QTRY_COMPARE_WITH_TIMEOUT(advanced.count(), 1, 6000);
            QTRY_COMPARE_WITH_TIMEOUT(backend->state(), PlaybackBackend::State::Stopped, 5000);
            QCOMPARE(errors.count(), 0);
            QCOMPARE(positionAtAdvance, 0);

            const auto outgoing = eventsFor(events, first.path);
            QVERIFY2(outgoing.size() >= 2, "outgoing extension session must emit started and ended");
            QCOMPARE(outgoing.first().kind, PlaybackSessionEvent::Kind::Started);
            QCOMPARE(countKind(outgoing, PlaybackSessionEvent::Kind::Seeked), 0);
            QCOMPARE(outgoing.last().kind, PlaybackSessionEvent::Kind::Ended);
            QCOMPARE(outgoing.last().endReason, PlaybackSessionEvent::EndReason::Natural);
            QVERIFY2(outgoing.last().positionMs > 0, "outgoing ended(natural) must keep its tail position");

            const auto successor = eventsFor(events, second.path);
            QVERIFY2(successor.size() >= 2, "successor local session must emit started and ended");
            QCOMPARE(successor.first().kind, PlaybackSessionEvent::Kind::Started);
            QCOMPARE(successor.first().gaplessFrom, outgoing.first().sessionId);
            QCOMPARE(countKind(successor, PlaybackSessionEvent::Kind::Seeked), 0);
            QCOMPARE(successor.last().kind, PlaybackSessionEvent::Kind::Ended);
            QCOMPARE(successor.last().endReason, PlaybackSessionEvent::EndReason::Natural);
        }

        // 2. Local-to-local gapless pair through the no-sink-probe fallback path
        //    (m_audioSinkProbeId == 0): pollPosition detects the boundary without
        //    emitting a spurious seeked to either session.
        {
            auto *backend = new GStreamerPlaybackBackend;
            PlayerCore player(backend);
            QVector<PlaybackSessionEvent> events;
            connect(&player, &PlayerCore::playbackSessionEvent, this,
                    [&](const PlaybackSessionEvent &ev) { events.push_back(ev); });
            QSignalSpy advanced(backend, &PlaybackBackend::preparedTrackStarted);
            QSignalSpy errors(backend, &PlaybackBackend::errorOccurred);
            qint64 positionAtAdvance = -1;
            connect(backend, &PlaybackBackend::preparedTrackStarted, this,
                    [&]() { positionAtAdvance = backend->position(); });

            Track first;
            first.path = localFirstPath;
            first.title = QStringLiteral("local-first");
            Track second;
            second.path = localSecondPath;
            second.title = QStringLiteral("local-second");
            player.resetQueue({first, second});
            player.playAt(0);

            QTRY_VERIFY_WITH_TIMEOUT(backend->state() == PlaybackBackend::State::Playing
                                         && backend->position() >= 200,
                                     5000);
            backend->removeAudioSinkProbe();
            QCOMPARE(backend->m_audioSinkProbeId, 0UL);
            QVERIFY(!backend->m_gaplessStartQueued);

            QTRY_COMPARE_WITH_TIMEOUT(advanced.count(), 1, 6000);
            QTRY_COMPARE_WITH_TIMEOUT(backend->state(), PlaybackBackend::State::Stopped, 5000);
            QCOMPARE(errors.count(), 0);
            QCOMPARE(positionAtAdvance, 0);

            const auto outgoing = eventsFor(events, first.path);
            QVERIFY2(outgoing.size() >= 2, "outgoing fallback session must emit started and ended");
            QCOMPARE(outgoing.first().kind, PlaybackSessionEvent::Kind::Started);
            QCOMPARE(countKind(outgoing, PlaybackSessionEvent::Kind::Seeked), 0);
            QCOMPARE(outgoing.last().kind, PlaybackSessionEvent::Kind::Ended);
            QCOMPARE(outgoing.last().endReason, PlaybackSessionEvent::EndReason::Natural);
            QVERIFY2(outgoing.last().positionMs > 0, "outgoing ended(natural) must keep its tail position");

            const auto successor = eventsFor(events, second.path);
            QVERIFY2(successor.size() >= 2, "successor fallback session must emit started and ended");
            QCOMPARE(successor.first().kind, PlaybackSessionEvent::Kind::Started);
            QCOMPARE(successor.first().gaplessFrom, outgoing.first().sessionId);
            QCOMPARE(countKind(successor, PlaybackSessionEvent::Kind::Seeked), 0);
            QCOMPARE(successor.last().kind, PlaybackSessionEvent::Kind::Ended);
            QCOMPARE(successor.last().endReason, PlaybackSessionEvent::EndReason::Natural);
        }

        // 3. Genuine user seeks within 2 s of a gapless boundary (before the
        //    boundary while the handoff is armed, and on the successor right
        //    after the boundary) still report seeked without extra spurious seeks.
        {
            auto *backend = new GStreamerPlaybackBackend;
            PlayerCore player(backend);
            QVector<PlaybackSessionEvent> events;
            connect(&player, &PlayerCore::playbackSessionEvent, this,
                    [&](const PlaybackSessionEvent &ev) { events.push_back(ev); });
            QSignalSpy needNext(backend, &PlaybackBackend::aboutToNeedNext);
            QSignalSpy advanced(backend, &PlaybackBackend::preparedTrackStarted);
            QSignalSpy errors(backend, &PlaybackBackend::errorOccurred);

            Track first;
            first.path = seekFirstPath;
            first.title = QStringLiteral("seek-first");
            Track second;
            second.path = seekSecondPath;
            second.title = QStringLiteral("seek-second");
            player.resetQueue({first, second});
            player.playAt(0);

            // Wait until about-to-finish has armed the handoff and we are within
            // 2 s of the 3200 ms boundary, then seek backward on the outgoing track.
            QTRY_VERIFY_WITH_TIMEOUT(needNext.count() >= 1 && backend->position() >= 1400, 5000);
            player.seekTo(1000);

            QTRY_COMPARE_WITH_TIMEOUT(advanced.count(), 1, 7000);

            // Within 2 s after the boundary, perform a real user seek on the successor.
            QTRY_VERIFY_WITH_TIMEOUT(backend->position() >= 200 && backend->position() < 1800, 3000);
            player.seekTo(1800);

            QTRY_COMPARE_WITH_TIMEOUT(backend->state(), PlaybackBackend::State::Stopped, 5000);
            QCOMPARE(errors.count(), 0);

            const auto outgoing = eventsFor(events, first.path);
            QVERIFY(outgoing.size() >= 3);
            QCOMPARE(outgoing.first().kind, PlaybackSessionEvent::Kind::Started);
            QCOMPARE(countKind(outgoing, PlaybackSessionEvent::Kind::Seeked), 1);
            QCOMPARE(outgoing.last().kind, PlaybackSessionEvent::Kind::Ended);
            QCOMPARE(outgoing.last().endReason, PlaybackSessionEvent::EndReason::Natural);

            const auto successor = eventsFor(events, second.path);
            QVERIFY(successor.size() >= 3);
            QCOMPARE(successor.first().kind, PlaybackSessionEvent::Kind::Started);
            QCOMPARE(successor.first().gaplessFrom, outgoing.first().sessionId);
            QCOMPARE(countKind(successor, PlaybackSessionEvent::Kind::Seeked), 1);
            QCOMPARE(successor.last().kind, PlaybackSessionEvent::Kind::Ended);
            QCOMPARE(successor.last().endReason, PlaybackSessionEvent::EndReason::Natural);
        }
    }

    void profileFlagsControlSoftVolumeAndReplayGain()
    {
        GStreamerPlaybackBackend backend;

        // Default shared profile has software volume enabled and ReplayGain disabled.
        PlaybackProfile shared;
        shared.mode = QStringLiteral("shared");
        shared.softwareVolume = true;
        shared.replayGain = false;
        backend.setProfile(shared);
        QVERIFY(backend.playbinSoftVolumeEnabled());
        QVERIFY(!backend.playbinReplayGainActive());

        // Disabling software volume clears GST_PLAY_FLAG_SOFT_VOLUME on playbin.
        PlaybackProfile noSoftVol = shared;
        noSoftVol.softwareVolume = false;
        backend.setProfile(noSoftVol);
        QVERIFY(!backend.playbinSoftVolumeEnabled());
        QVERIFY(!backend.playbinReplayGainActive());

        // Enabling ReplayGain in shared mode wires rgvolume when available.
        PlaybackProfile withRg = shared;
        withRg.replayGain = true;
        backend.setProfile(withRg);
        QVERIFY(backend.playbinSoftVolumeEnabled());
        GstElementFactory *rgFactory = gst_element_factory_find("rgvolume");
        const bool hasRgPlugin = (rgFactory != nullptr);
        if (rgFactory != nullptr) gst_object_unref(rgFactory);
        QCOMPARE(backend.playbinReplayGainActive(), hasRgPlugin);

        // Bit-perfect mode clears GST_PLAY_FLAG_SOFT_VOLUME and never attaches rgvolume.
        PlaybackProfile bitPerfect = withRg;
        bitPerfect.mode = QStringLiteral("bit-perfect");
        backend.setProfile(bitPerfect);
        QVERIFY(!backend.playbinSoftVolumeEnabled());
        QVERIFY(!backend.playbinReplayGainActive());
    }

    void localRestoreSeekRoutesThroughIssueSeekAndCoalescesScrubs()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString wavPath = dir.filePath(QStringLiteral("restore-scrub.wav"));
        QVERIFY(writeToneWav(wavPath, 440.0, 5000));

        GStreamerPlaybackBackend backend;
        PlaybackProfile profile;
        profile.mode = QStringLiteral("shared");
        profile.releaseSinkOnPause = true;
        backend.setProfile(profile);

        QSignalSpy errors(&backend, &PlaybackBackend::errorOccurred);
        backend.play(QUrl::fromLocalFile(wavPath));
        QTRY_VERIFY_WITH_TIMEOUT(backend.state() == PlaybackBackend::State::Playing
                                     && backend.position() >= 250,
                                 5000);

        // Soft-pause releases the sink and remembers the resume position.
        backend.pause();
        QTRY_COMPARE_WITH_TIMEOUT(backend.state(), PlaybackBackend::State::Paused, 3000);
        backend.seek(1200);
        QCOMPARE(backend.position(), 1200);

        // Resume triggers a local position restore; immediately scrubbing while the
        // restore seek is pending/in-flight must coalesce cleanly without error.
        backend.resume();
        backend.seek(2400);
        backend.seek(3100);
        QTRY_VERIFY_WITH_TIMEOUT(backend.state() == PlaybackBackend::State::Playing
                                     && backend.position() >= 2900
                                     && backend.position() <= 4500,
                                 5000);
        QCOMPARE(errors.count(), 0);
        backend.stop();
    }
};

QTEST_GUILESS_MAIN(GStreamerPlaybackTest)
#include "test_gstreamer_playback.moc"

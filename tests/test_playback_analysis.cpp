#include "playback/GStreamerInit.h"
#include "playback/GStreamerPlaybackBackend.h"
#include "playback/GstPlaybackAnalysis.h"

#include <QDataStream>
#include <QElapsedTimer>
#include <QFile>
#include <QScopeGuard>
#include "NativeSignalSpy.h"
#include <QSignalSpy>
#include "NativeTestSockets.h"
#include <QTemporaryDir>
#include <QtTest/QtTest>

#include <gst/audio/audio.h>
#include <gst/gst.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <initializer_list>
#include <numbers>

namespace {

using Analysis = PlaybackBackend::AudioAnalysis;
using State = PlaybackBackend::State;

// Opposite-polarity channels have zero mono sum and nonzero energy.
QByteArray wav(std::initializer_list<int> tones, int rate = 48000)
{
    constexpr quint16 channels = 2;
    constexpr quint16 bytes = channels * sizeof(qint16);
    const quint32 size = static_cast<quint32>(tones.size()) * rate * bytes;
    QByteArray data;
    QDataStream out(&data, QIODevice::WriteOnly);
    out.setByteOrder(QDataStream::LittleEndian);
    out.writeRawData("RIFF", 4);
    out << quint32{36 + size};
    out.writeRawData("WAVEfmt ", 8);
    out << quint32{16} << quint16{1} << channels << quint32(rate) << quint32(rate * bytes);
    out << bytes << quint16{16};
    out.writeRawData("data", 4);
    out << size;
    for (int hz : tones) {
        for (int i = 0; i < rate; ++i) {
            const auto sample = qint16(16384 * std::sin(2 * std::numbers::pi * hz * i / rate));
            out << sample << qint16(-sample);
        }
    }
    return data;
}

QString store(const QTemporaryDir &dir, const QString &name, const QByteArray &wav)
{
    QFile file(dir.filePath(name));
    if (!file.open(QIODevice::WriteOnly) || file.write(wav) != wav.size()) return {};
    return QString::fromUtf8(QUrl::fromLocalFile(file.fileName()).toEncoded());
}

Analysis nextFrame(PlaybackBackend &backend)
{
    QElapsedTimer wait;
    wait.start();
    while (wait.elapsed() < 3000) {
        const auto frame = backend.audioAnalysis();
        if (frame.available) return frame;
        QTest::qWait(10);
    }
    return {};
}

int strongest(const Analysis &frame)
{
    return static_cast<int>(std::max_element(frame.bands.begin(), frame.bands.end()) - frame.bands.begin());
}

bool empty(const Analysis &frame)
{
    return !frame.available && !frame.sequence && !frame.peak && !frame.level
        && std::ranges::all_of(frame.bands, [](float x) { return x == 0; });
}

} // namespace

class PlaybackAnalysisTest final : public QObject {
    Q_OBJECT

private slots:
    void initTestCase()
    {
        qputenv("MUZAITEN_DEMO_SILENT_AUDIO", "1");
    }

    void playbackTransitions()
    {
        QTemporaryDir dir;
        const auto url = store(dir, QStringLiteral("changes.wav"), wav({200, 200, 3000, 3000, 0, 0}));
        QVERIFY(!url.isEmpty());
        GStreamerPlaybackBackend backend(GStreamerPlaybackBackend::InitPolicy::Lazy);
        QVERIFY(empty(backend.audioAnalysis()));
        QVERIFY(!backend.isOutputInitialized());
        backend.play(url.toStdString());
        QTRY_COMPARE(backend.state(), State::Playing);
        QVERIFY(empty(backend.audioAnalysis()));
        const auto bass = nextFrame(backend);
        QVERIFY(bass.available && bass.sequence > 0);
        QVERIFY(strongest(bass) >= 7 && strongest(bass) <= 9);
        QVERIFY(bass.bands[strongest(bass)] > 0.8F);
        QVERIFY(std::ranges::all_of(bass.bands, [](float x) { return x >= 0 && x <= 1; }));
        QVERIFY(std::abs(bass.level - 0.354F) < 0.02F);
        QVERIFY(std::abs(bass.peak - 0.5F) < 0.01F);

        backend.pause();
        QVERIFY(empty(backend.audioAnalysis()));
        QTRY_COMPARE(backend.state(), State::Paused);
        QVERIFY(empty(backend.audioAnalysis()));
        backend.resume();
        QTRY_COMPARE(backend.state(), State::Playing);
        QVERIFY(nextFrame(backend).available);

        backend.seek(2400);
        QVERIFY(empty(backend.audioAnalysis()));
        const auto high = nextFrame(backend);
        QVERIFY(high.available && strongest(high) >= 22 && strongest(high) <= 24);
        backend.seek(4500);
        const auto silent = nextFrame(backend);
        QVERIFY(silent.available && silent.sequence > high.sequence);
        QCOMPARE(silent.peak, 0.0F);
        QCOMPARE(silent.level, 0.0F);
        QVERIFY(std::ranges::all_of(silent.bands, [](float x) { return x == 0; }));
        backend.seek(0);
        const auto restart = nextFrame(backend);
        QVERIFY(restart.available && strongest(restart) == strongest(bass));

        QTest::qWait(1100);
        QVERIFY(empty(backend.audioAnalysis()));
        QVERIFY(nextFrame(backend).available);
        backend.stop();
        QVERIFY(empty(backend.audioAnalysis()));
    }

    void gaplessChangesSpectrum()
    {
        QTemporaryDir dir;
        const auto first = store(dir, QStringLiteral("first.wav"), wav({200, 200}));
        const auto next = store(dir, QStringLiteral("next.wav"), wav({3000, 3000}, 44100));
        QVERIFY(!first.isEmpty() && !next.isEmpty());
        GStreamerPlaybackBackend backend;
        muzaiten::test::NativeSignalSpy started(backend.preparedTrackStarted);
        backend.play(first.toStdString());
        backend.prepareNext(next.toStdString());
        const auto bass = nextFrame(backend);
        QVERIFY(bass.available && strongest(bass) < 10);
        QElapsedTimer wait;
        wait.start();
        while (started.isEmpty() && wait.elapsed() < 5000) {
            backend.audioAnalysis();
            QTest::qWait(20);
        }
        QCOMPARE(started.count(), 1);
        const auto high = nextFrame(backend);
        QVERIFY(high.available && strongest(high) > 20);
    }

    void scheduledFramesAndExpiry()
    {
        GStreamerInit::ensureInitialized();
        auto *sink = gst_element_factory_make("fakesink", nullptr);
        QVERIFY(sink);
        auto *clock = gst_system_clock_obtain();
        auto *pad = gst_element_get_static_pad(sink, "sink");
        const auto release = qScopeGuard([&] {
            gst_pad_set_active(pad, FALSE);
            gst_object_unref(pad);
            gst_object_unref(clock);
            gst_object_unref(sink);
        });
        QVERIFY(gst_element_set_clock(sink, clock));
        gst_element_set_base_time(sink, gst_clock_get_time(clock) - GST_SECOND);
        QVERIFY(gst_pad_set_active(pad, TRUE));

        GstPlaybackAnalysis analysis;
        GstAudioInfo format{};
        gst_audio_info_set_format(&format, GST_AUDIO_FORMAT_F32, 96000, 1, nullptr);
        const auto setFormat = [&] {
            auto *caps = gst_audio_info_to_caps(&format);
            auto *event = gst_event_new_caps(caps);
            const auto result = gst_pad_store_sticky_event(pad, event);
            analysis.event(event);
            gst_event_unref(event);
            gst_caps_unref(caps);
            return result;
        };
        QCOMPARE(setFormat(), GST_FLOW_OK);
        GstSegment segment{};
        gst_segment_init(&segment, GST_FORMAT_TIME);
        std::array<float, 14400> samples{}; // 150 ms of 96 kHz mono.
        for (int i = 0; i < int(samples.size()); ++i)
            samples[i] = static_cast<float>(std::sin(2 * std::numbers::pi * 1900 * i / 96000));
        auto *buffer = gst_buffer_new_wrapped_full(GST_MEMORY_FLAG_READONLY, samples.data(),
            sizeof(samples), 0, sizeof(samples), nullptr, nullptr);
        const auto drop = qScopeGuard([&] { gst_buffer_unref(buffer); });
        GST_BUFFER_PTS(buffer) = gst_element_get_current_running_time(sink) - 150 * GST_MSECOND;
        analysis.observe(pad, segment, buffer);
        QVERIFY(empty(analysis.poll()));
        analysis.observe(pad, segment, buffer);
        const auto frame = analysis.poll();
        QVERIFY(frame.available && frame.sequence >= 3 && frame.sequence <= 5);
        QCOMPARE(strongest(frame), 20);
        QVERIFY(std::abs(frame.level - 0.707F) < 0.02F);
        QTest::qWait(260);
        QVERIFY(empty(analysis.poll()));
        samples.fill(0);
        GST_BUFFER_PTS(buffer) = gst_element_get_current_running_time(sink) - 50 * GST_MSECOND;
        analysis.observe(pad, segment, buffer);
        const auto recovered = analysis.poll();
        QVERIFY(recovered.available && recovered.peak == 0);
        QVERIFY(std::ranges::all_of(recovered.bands, [](float x) { return x == 0; }));

        QCOMPARE(setFormat(), GST_FLOW_OK);
        GST_BUFFER_PTS(buffer) = gst_element_get_current_running_time(sink) + 120 * GST_MSECOND;
        analysis.observe(pad, segment, buffer);
        QVERIFY(empty(analysis.poll()));
        QTRY_VERIFY_WITH_TIMEOUT(analysis.poll().available, 1000);
        format.layout = GST_AUDIO_LAYOUT_NON_INTERLEAVED;
        QCOMPARE(setFormat(), GST_FLOW_OK);
        GST_BUFFER_PTS(buffer) = gst_element_get_current_running_time(sink) - 150 * GST_MSECOND;
        analysis.observe(pad, segment, buffer);
        QVERIFY(empty(analysis.poll()));
    }

    void serviceStream_data()
    {
        QTest::addColumn<bool>("host");
        QTest::newRow("host") << true;
        QTest::newRow("gstreamer") << false;
    }

    void serviceStream()
    {
        QFETCH(bool, host);
        const auto data = wav({1000, 1000, 1000}, 16000);
        muzaiten::test::NativeTestTcpServer server;
        QVERIFY(server.listen());
        server.onNewConnection([&] {
            auto *socket = server.nextPendingConnection();
            socket->onReadyRead([&, socket] {
                if (!socket->peek(socket->bytesAvailable()).contains("\r\n\r\n")) return;
                socket->readAll();
                socket->write("HTTP/1.1 200 OK\r\nContent-Type: audio/wav\r\nContent-Length: "
                              + QByteArray::number(data.size()) + "\r\nConnection: close\r\n\r\n" + data);
                socket->disconnectFromHost();
            });
        });
        const QString url = QStringLiteral("http://127.0.0.1:%1/audio.wav").arg(server.serverPort());
        GStreamerPlaybackBackend backend;
        backend.setStreamFetcherModeOverride(host ? StreamFetcherMode::Host : StreamFetcherMode::GStreamer);
        backend.setServiceSourceCheck([](const std::string &) { return true; });
        backend.setSourceIdentity("muzaiten-ext:test/tone", url.toStdString());
        backend.play(url.toStdString());
        const auto frame = nextFrame(backend);
        QVERIFY(frame.available && strongest(frame) >= 16 && strongest(frame) <= 18);
        QCOMPARE(backend.activeHostStreamStats().has_value(), host);
    }
};

QTEST_GUILESS_MAIN(PlaybackAnalysisTest)
#include "test_playback_analysis.moc"

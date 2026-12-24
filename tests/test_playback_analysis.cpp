#include "native/Fs.h"
#include "native_test/NativeSockets.h"
#include "native_test/NativeTest.h"
#include "native_test/NativeTestSupport.h"
#include "playback/GStreamerInit.h"
#include "playback/GStreamerPlaybackBackend.h"
#include "playback/GstPlaybackAnalysis.h"

#include <gst/audio/audio.h>
#include <gst/gst.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <initializer_list>
#include <memory>
#include <numbers>
#include <string>
#include <string_view>
#include <vector>

namespace {

using Analysis = PlaybackBackend::AudioAnalysis;
using State = PlaybackBackend::State;

void appendLe16(std::string &out, std::uint16_t v)
{
    out.push_back(static_cast<char>(v & 0xffu));
    out.push_back(static_cast<char>((v >> 8u) & 0xffu));
}

void appendLe32(std::string &out, std::uint32_t v)
{
    out.push_back(static_cast<char>(v & 0xffu));
    out.push_back(static_cast<char>((v >> 8u) & 0xffu));
    out.push_back(static_cast<char>((v >> 16u) & 0xffu));
    out.push_back(static_cast<char>((v >> 24u) & 0xffu));
}

// Opposite-polarity channels have zero mono sum and nonzero energy.
std::string wav(std::initializer_list<int> tones, int rate = 48000)
{
    constexpr std::uint16_t channels = 2;
    constexpr std::uint16_t bytes = channels * sizeof(std::int16_t);
    const auto size = static_cast<std::uint32_t>(tones.size() * static_cast<std::size_t>(rate) * bytes);
    std::string data;
    data.reserve(44 + size);
    data.append("RIFF", 4);
    appendLe32(data, 36 + size);
    data.append("WAVEfmt ", 8);
    appendLe32(data, 16);
    appendLe16(data, 1);
    appendLe16(data, channels);
    appendLe32(data, static_cast<std::uint32_t>(rate));
    appendLe32(data, static_cast<std::uint32_t>(rate) * bytes);
    appendLe16(data, bytes);
    appendLe16(data, 16);
    data.append("data", 4);
    appendLe32(data, size);
    for (int hz : tones) {
        for (int i = 0; i < rate; ++i) {
            const auto sample = static_cast<std::int16_t>(
                16384 * std::sin(2 * std::numbers::pi * hz * i / rate));
            const auto neg = static_cast<std::int16_t>(-sample);
            appendLe16(data, static_cast<std::uint16_t>(sample));
            appendLe16(data, static_cast<std::uint16_t>(neg));
        }
    }
    return data;
}

std::string store(const nt::TempDir &dir, std::string_view name, std::string_view bytes)
{
    if (!dir.writeFile(name, bytes)) {
        return {};
    }
    return muzaiten::native::fileUrlFromLocalPath(dir.filePathString(name));
}

Analysis nextFrame(PlaybackBackend &backend)
{
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(3000);
    while (std::chrono::steady_clock::now() < deadline) {
        const auto frame = backend.audioAnalysis();
        if (frame.available) {
            return frame;
        }
        NT_WAIT(10);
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

class PlaybackAnalysisTest final {
public:
    NT_SUITE(PlaybackAnalysisTest)
        NT_CASE(playbackTransitions)
        NT_CASE(gaplessChangesSpectrum)
        NT_CASE(scheduledFramesAndExpiry)
        NT_DATA_CASE(serviceStream)
    NT_END_SUITE()

    void initTestCase()
    {
        ::setenv("MUZAITEN_DEMO_SILENT_AUDIO", "1", 1);
    }

    void playbackTransitions()
    {
        nt::TempDir dir;
        const auto url = store(dir, "changes.wav", wav({200, 200, 3000, 3000, 0, 0}));
        NT_VERIFY(!url.empty());
        GStreamerPlaybackBackend backend(GStreamerPlaybackBackend::InitPolicy::Lazy);
        NT_VERIFY(empty(backend.audioAnalysis()));
        NT_VERIFY(!backend.isOutputInitialized());
        backend.play(url);
        NT_TRY_COMPARE(backend.state(), State::Playing);
        NT_VERIFY(empty(backend.audioAnalysis()));
        const auto bass = nextFrame(backend);
        NT_VERIFY(bass.available && bass.sequence > 0);
        NT_VERIFY(strongest(bass) >= 7 && strongest(bass) <= 9);
        NT_VERIFY(bass.bands[static_cast<std::size_t>(strongest(bass))] > 0.8F);
        NT_VERIFY(std::ranges::all_of(bass.bands, [](float x) { return x >= 0 && x <= 1; }));
        NT_VERIFY(std::abs(bass.level - 0.354F) < 0.02F);
        NT_VERIFY(std::abs(bass.peak - 0.5F) < 0.01F);

        backend.pause();
        NT_VERIFY(empty(backend.audioAnalysis()));
        NT_TRY_COMPARE(backend.state(), State::Paused);
        NT_VERIFY(empty(backend.audioAnalysis()));
        backend.resume();
        NT_TRY_COMPARE(backend.state(), State::Playing);
        NT_VERIFY(nextFrame(backend).available);

        backend.seek(2400);
        NT_VERIFY(empty(backend.audioAnalysis()));
        const auto high = nextFrame(backend);
        NT_VERIFY(high.available && strongest(high) >= 22 && strongest(high) <= 24);
        backend.seek(4500);
        const auto silent = nextFrame(backend);
        NT_VERIFY(silent.available && silent.sequence > high.sequence);
        NT_COMPARE(silent.peak, 0.0F);
        NT_COMPARE(silent.level, 0.0F);
        NT_VERIFY(std::ranges::all_of(silent.bands, [](float x) { return x == 0; }));
        backend.seek(0);
        const auto restart = nextFrame(backend);
        NT_VERIFY(restart.available && strongest(restart) == strongest(bass));

        NT_WAIT(1100);
        NT_VERIFY(empty(backend.audioAnalysis()));
        NT_VERIFY(nextFrame(backend).available);
        backend.stop();
        NT_VERIFY(empty(backend.audioAnalysis()));
    }

    void gaplessChangesSpectrum()
    {
        nt::TempDir dir;
        const auto first = store(dir, "first.wav", wav({200, 200}));
        const auto next = store(dir, "next.wav", wav({3000, 3000}, 44100));
        NT_VERIFY(!first.empty() && !next.empty());
        GStreamerPlaybackBackend backend;
        nt::SignalSpy started(backend.preparedTrackStarted);
        backend.play(first);
        backend.prepareNext(next);
        const auto bass = nextFrame(backend);
        NT_VERIFY(bass.available && strongest(bass) < 10);
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(5000);
        while (started.empty() && std::chrono::steady_clock::now() < deadline) {
            (void)backend.audioAnalysis();
            NT_WAIT(20);
        }
        NT_COMPARE(started.count(), std::size_t{1});
        const auto high = nextFrame(backend);
        NT_VERIFY(high.available && strongest(high) > 20);
    }

    void scheduledFramesAndExpiry()
    {
        GStreamerInit::ensureInitialized();
        auto *sink = gst_element_factory_make("fakesink", nullptr);
        NT_VERIFY(sink != nullptr);
        auto *clock = gst_system_clock_obtain();
        auto *pad = gst_element_get_static_pad(sink, "sink");
        const auto release = nt::makeScopeGuard([&] {
            gst_pad_set_active(pad, FALSE);
            gst_object_unref(pad);
            gst_object_unref(clock);
            gst_object_unref(sink);
        });
        NT_VERIFY(gst_element_set_clock(sink, clock));
        gst_element_set_base_time(sink, gst_clock_get_time(clock) - GST_SECOND);
        NT_VERIFY(gst_pad_set_active(pad, TRUE));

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
        NT_COMPARE(setFormat(), GST_FLOW_OK);
        GstSegment segment{};
        gst_segment_init(&segment, GST_FORMAT_TIME);
        std::array<float, 14400> samples{}; // 150 ms of 96 kHz mono.
        for (std::size_t i = 0; i < samples.size(); ++i) {
            samples[i] = static_cast<float>(
                std::sin(2 * std::numbers::pi * 1900 * static_cast<double>(i) / 96000));
        }
        auto *buffer = gst_buffer_new_wrapped_full(GST_MEMORY_FLAG_READONLY, samples.data(),
            sizeof(samples), 0, sizeof(samples), nullptr, nullptr);
        const auto drop = nt::makeScopeGuard([&] { gst_buffer_unref(buffer); });
        GST_BUFFER_PTS(buffer) = gst_element_get_current_running_time(sink) - 150 * GST_MSECOND;
        analysis.observe(pad, segment, buffer);
        NT_VERIFY(empty(analysis.poll()));
        analysis.observe(pad, segment, buffer);
        const auto frame = analysis.poll();
        NT_VERIFY(frame.available && frame.sequence >= 3 && frame.sequence <= 5);
        NT_COMPARE(strongest(frame), 20);
        NT_VERIFY(std::abs(frame.level - 0.707F) < 0.02F);
        NT_WAIT(260);
        NT_VERIFY(empty(analysis.poll()));
        samples.fill(0);
        GST_BUFFER_PTS(buffer) = gst_element_get_current_running_time(sink) - 50 * GST_MSECOND;
        analysis.observe(pad, segment, buffer);
        const auto recovered = analysis.poll();
        NT_VERIFY(recovered.available && recovered.peak == 0);
        NT_VERIFY(std::ranges::all_of(recovered.bands, [](float x) { return x == 0; }));

        NT_COMPARE(setFormat(), GST_FLOW_OK);
        GST_BUFFER_PTS(buffer) = gst_element_get_current_running_time(sink) + 120 * GST_MSECOND;
        analysis.observe(pad, segment, buffer);
        NT_VERIFY(empty(analysis.poll()));
        NT_TRY_VERIFY_WITH_TIMEOUT(analysis.poll().available, 1000);
        format.layout = GST_AUDIO_LAYOUT_NON_INTERLEAVED;
        NT_COMPARE(setFormat(), GST_FLOW_OK);
        GST_BUFFER_PTS(buffer) = gst_element_get_current_running_time(sink) - 150 * GST_MSECOND;
        analysis.observe(pad, segment, buffer);
        NT_VERIFY(empty(analysis.poll()));
    }

    void serviceStream_data()
    {
        nt::addRow("host", true);
        nt::addRow("gstreamer", false);
    }

    void serviceStream()
    {
        const bool host = nt::fetch<bool>();
        const auto data = wav({1000, 1000, 1000}, 16000);
        nt::TestTcpServer server;
        NT_VERIFY(server.listen());
        std::vector<std::unique_ptr<nt::TestSocket>> peers;
        server.onNewConnection([&] {
            auto peer = server.nextPendingConnection();
            if (!peer) {
                return;
            }
            nt::TestSocket *socket = peer.get();
            peers.push_back(std::move(peer));
            socket->onReadyRead([&, socket] {
                if (socket->peek(socket->bytesAvailable()).find("\r\n\r\n") == std::string::npos) {
                    return;
                }
                (void)socket->readAll();
                std::string response = "HTTP/1.1 200 OK\r\nContent-Type: audio/wav\r\nContent-Length: "
                    + std::to_string(data.size()) + "\r\nConnection: close\r\n\r\n";
                response += data;
                socket->write(response);
                socket->disconnectFromHost();
            });
        });
        const std::string url = "http://127.0.0.1:" + std::to_string(server.serverPort()) + "/audio.wav";
        GStreamerPlaybackBackend backend;
        backend.setStreamFetcherModeOverride(host ? StreamFetcherMode::Host : StreamFetcherMode::GStreamer);
        backend.setServiceSourceCheck([](const std::string &) { return true; });
        backend.setSourceIdentity("muzaiten-ext:test/tone", url);
        backend.play(url);
        const auto frame = nextFrame(backend);
        NT_VERIFY(frame.available && strongest(frame) >= 16 && strongest(frame) <= 18);
        NT_COMPARE(backend.activeHostStreamStats().has_value(), host);
    }
};

NT_MAIN(PlaybackAnalysisTest)

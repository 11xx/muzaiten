#include "native/Fs.h"
#include "native_test/NativePrivateAudioGraph.h"
#include "native_test/NativeTest.h"
#include "native_test/NativeTestSupport.h"

#include <gst/gst.h>

#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>

#define private public
#include "playback/GStreamerPlaybackBackend.h"
#undef private
#include "playback/OutputEndpointMonitor.h"
#include "playback/PipeWireStreamWatch.h"

namespace {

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

bool writeToneWav(const std::filesystem::path &path, std::uint32_t sampleRate, int durationMs)
{
    constexpr std::uint16_t channels = 1;
    constexpr std::uint16_t bitsPerSample = 16;
    const std::uint32_t sampleCount = sampleRate * static_cast<std::uint32_t>(durationMs) / 1000;
    const std::uint32_t dataBytes = sampleCount * channels * (bitsPerSample / 8);

    std::string buf;
    buf.reserve(44 + dataBytes);
    buf.append("RIFF", 4);
    appendLe32(buf, 36 + dataBytes);
    buf.append("WAVEfmt ", 8);
    appendLe32(buf, 16);
    appendLe16(buf, 1);
    appendLe16(buf, channels);
    appendLe32(buf, sampleRate);
    appendLe32(buf, sampleRate * channels * (bitsPerSample / 8));
    appendLe16(buf, static_cast<std::uint16_t>(channels * (bitsPerSample / 8)));
    appendLe16(buf, bitsPerSample);
    buf.append("data", 4);
    appendLe32(buf, dataBytes);
    constexpr double tau = 6.2831853071795864769;
    for (std::uint32_t sample = 0; sample < sampleCount; ++sample) {
        const double phase = tau * 440.0 * static_cast<double>(sample) / static_cast<double>(sampleRate);
        const auto s = static_cast<std::int16_t>(std::sin(phase) * 12000.0);
        appendLe16(buf, static_cast<std::uint16_t>(s));
    }
    return nt::writeFile(path, buf);
}

PlaybackProfile pulseProfile()
{
    PlaybackProfile profile;
    profile.sink = "pulse";
    profile.sharedSink = profile.sink;
    return profile;
}

// A profile on the named transport ("pulse" or "pipewire").
PlaybackProfile transportProfile(const std::string &transport)
{
    PlaybackProfile profile;
    profile.sink = transport;
    profile.sharedSink = profile.sink;
    return profile;
}

bool sinkInstalled(const char *factoryName)
{
    GstElementFactory *factory = gst_element_factory_find(factoryName);
    if (factory == nullptr) {
        return false;
    }
    gst_object_unref(factory);
    return true;
}

std::string takeModule(std::unordered_map<std::string, std::string> &modules, const std::string &key)
{
    const auto it = modules.find(key);
    if (it == modules.end()) {
        return {};
    }
    std::string val = std::move(it->second);
    modules.erase(it);
    return val;
}

// The native transport needs GStreamer's PipeWire plugin, which may be absent.
#define SKIP_UNLESS_TRANSPORT(transport)                                                        \
    if ((transport) == "pipewire" && !sinkInstalled("pipewiresink")) {                          \
        NT_SKIP("GStreamer's PipeWire plugin (pipewiresink) is not installed");                 \
    }

} // namespace

// Exercises the real GStreamer backend and pulsesink against a private
// PipeWire graph, asserting where streams are actually linked.
class SharedOutputRoutingTest final {
public:
    NT_SUITE(SharedOutputRoutingTest)
        NT_CASE(requestedTargetDistinguishesAbsentStreamFromUntargetedStream)
        NT_CASE(appOpenedStreamDoesNotInheritFallback)
        NT_CASE(formatReopenDoesNotInheritFallback)
        NT_DATA_CASE(formatChangeKeepsThePitch)
        NT_DATA_CASE(mixerMoveSurvivesReopen)
        NT_CASE(preferredEndpointHoldsThroughDeviceChurn)
        NT_DATA_CASE(missingPreferredEndpointWaits)
        NT_DATA_CASE(fallbackPlaysUntilPreferredReturns)
        NT_DATA_CASE(endpointLostDuringStartup)
        NT_DATA_CASE(mixerMoveOffPreferredIsAdopted)
        NT_DATA_CASE(mixerMoveHoldsAtImmediateReopen)
        NT_CASE(mixerMoveHoldsAtImmediateFormatChange)
        NT_DATA_CASE(forcedFallbackAtImmediateReopenIsNotAdopted)
        NT_DATA_CASE(pausedSongCanBeLeft)
        NT_CASE(stoppingWhileTheStreamStartsDoesNotHang)
        NT_CASE(nativeStreamWatchFollowsLinks)
        NT_DATA_CASE(nativeStreamWatchDropsEndedRuns)
        NT_CASE(endpointMonitorDropsEventsOfEndedRuns)
        NT_DATA_CASE(outputChangeDropsQueuedObservations)
        NT_DATA_CASE(lostSystemOutputIsReported)
        NT_DATA_CASE(movedSystemOutputIsNotLost)
        NT_DATA_CASE(changedDeviceProfileIsNotLost)
    NT_END_SUITE()

    void initTestCase()
    {
        ::unsetenv("MUZAITEN_DEMO_SILENT_AUDIO");
        m_graph = std::make_unique<nt::PrivateAudioGraph>();
        std::string reason;
        if (!m_graph->start(&reason)) {
            m_graph.reset();
            NT_SKIP(reason);
        }
        gst_init(nullptr, nullptr);
        GstElementFactory *pulse = gst_element_factory_find("pulsesink");
        if (pulse == nullptr) {
            m_graph.reset();
            NT_SKIP("GStreamer pulsesink is not installed");
        }
        gst_object_unref(pulse);
        NT_VERIFY(m_dir.isValid());
        NT_VERIFY(writeToneWav(path("long-a"), 8000, 30'000));
        NT_VERIFY(writeToneWav(path("long-b"), 8000, 30'000));
        NT_VERIFY(writeToneWav(path("short-8k"), 8000, 3'000));
        NT_VERIFY(writeToneWav(path("long-16k"), 16000, 30'000));
    }

    void cleanupTestCase()
    {
        m_graph.reset();
    }

    void init()
    {
        // WirePlumber remembers this application's last chosen sink by name;
        // fresh names keep one test's mixer move out of the next test.
        ++m_round;
        m_main = "muz_main_" + std::to_string(m_round);
        m_other = "muz_other_" + std::to_string(m_round);
        m_modules.clear();
        m_modules[m_main] = m_graph->addSink(m_main);
        m_modules[m_other] = m_graph->addSink(m_other);
        NT_VERIFY(m_graph->setDefaultSink(m_main));
    }

    void cleanup()
    {
        for (const auto &[k, module] : m_modules) {
            (void)k;
            m_graph->removeModule(module);
        }
        NT_VERIFY(nt::PrivateAudioGraph::waitFor([&] { return m_graph->streams().empty(); }));
    }

    // Observing no playback stream must be distinguishable from observing an
    // untargeted playback stream.
    void requestedTargetDistinguishesAbsentStreamFromUntargetedStream()
    {
        NT_VERIFY(m_graph->streams().empty());
        NT_VERIFY(!m_graph->requestedTarget(150).has_value());

        GStreamerPlaybackBackend backend;
        backend.setProfile(pulseProfile());
        backend.play(url("long-a"));
        NT_COMPARE(awaitRoute(m_main), m_main);
        NT_TRY_COMPARE_WITH_TIMEOUT(backend.state(), PlaybackBackend::State::Playing, 8000);

        const auto target = m_graph->requestedTarget();
        NT_VERIFY2(target.has_value(), "expected an active playback stream");
        NT_COMPARE(*target, std::string());
        backend.stop();
    }

    // A stream the session manager moved to a fallback while its sink was
    // missing must not carry that fallback into the next stream the app opens:
    // once the sink returns, playback goes back to it.
    void appOpenedStreamDoesNotInheritFallback()
    {
        GStreamerPlaybackBackend backend;
        backend.setProfile(pulseProfile());
        nt::SignalSpy errors(backend.errorOccurred);
        backend.play(url("long-a"));
        NT_COMPARE(awaitRoute(m_main), m_main);
        NT_TRY_COMPARE_WITH_TIMEOUT(backend.state(), PlaybackBackend::State::Playing, 8000);

        m_graph->removeModule(takeModule(m_modules, m_main));
        NT_COMPARE(awaitRoute(m_other), m_other);

        const int fallbackStream = m_graph->streamIndex();
        backend.play(url("long-b"));
        NT_VERIFY(nt::waitFor([&] {
            const int index = m_graph->streamIndex();
            return index >= 0 && index != fallbackStream;
        }, 8000));
        const auto target = m_graph->requestedTarget();
        NT_VERIFY2(target.has_value(), "expected an active playback stream");
        NT_COMPARE(*target, std::string());

        m_modules[m_main] = m_graph->addSink(m_main);
        NT_COMPARE(awaitRoute(m_main), m_main);
        NT_VERIFY(m_graph->carriesAudio(m_main));
        NT_COMPARE(errors.count(), std::size_t{0});
        backend.stop();
    }

    // The same for a stream the sink reopens by itself when the next gapless
    // track has a different sample rate.
    void formatReopenDoesNotInheritFallback()
    {
        GStreamerPlaybackBackend backend;
        backend.setProfile(pulseProfile());
        nt::SignalSpy errors(backend.errorOccurred);
        nt::SignalSpy advanced(backend.preparedTrackStarted);
        backend.play(url("short-8k"));
        backend.prepareNext(url("long-16k"));
        NT_COMPARE(awaitRoute(m_main), m_main);
        NT_TRY_COMPARE_WITH_TIMEOUT(backend.state(), PlaybackBackend::State::Playing, 8000);

        m_graph->removeModule(takeModule(m_modules, m_main));
        NT_COMPARE(awaitRoute(m_other), m_other);

        const int fallbackStream = m_graph->streamIndex();
        NT_TRY_COMPARE_WITH_TIMEOUT(advanced.count(), std::size_t{1}, 10000);
        NT_VERIFY(nt::waitFor([&] {
            const int index = m_graph->streamIndex();
            return index >= 0 && index != fallbackStream;
        }, 8000));
        const auto target = m_graph->requestedTarget();
        NT_VERIFY2(target.has_value(), "expected an active playback stream");
        NT_COMPARE(*target, std::string());

        m_modules[m_main] = m_graph->addSink(m_main);
        NT_COMPARE(awaitRoute(m_main), m_main);
        NT_COMPARE(errors.count(), std::size_t{0});
        backend.stop();
    }

    void formatChangeKeepsThePitch_data()
    {
        nt::addRow("pulse", std::string("pulse"));
        nt::addRow("native", std::string("pipewire"));
    }

    // Two songs with the same tone at different sample rates, joined without a
    // gap: the second one is heard at its own speed.
    void formatChangeKeepsThePitch()
    {
        const auto &transport = nt::fetch<std::string>();
        SKIP_UNLESS_TRANSPORT(transport);
        GStreamerPlaybackBackend backend;
        backend.setProfile(transportProfile(transport));
        nt::SignalSpy errors(backend.errorOccurred);
        nt::SignalSpy advanced(backend.preparedTrackStarted);
        backend.play(url("short-8k"));
        backend.prepareNext(url("long-16k"));
        NT_COMPARE(awaitRoute(m_main), m_main);
        NT_TRY_COMPARE_WITH_TIMEOUT(advanced.count(), std::size_t{1}, 10000);
        NT_WAIT(1500);
        NT_COMPARE(awaitRoute(m_main), m_main);
        const double pitch = m_graph->pitch(m_main);
        // The wrong format halves it.
        NT_VERIFY2(pitch > 420.0 && pitch < 460.0, std::to_string(pitch));
        NT_COMPARE(errors.count(), std::size_t{0});
        backend.stop();
    }

    void mixerMoveSurvivesReopen_data()
    {
        nt::addRow("wiremix metadata move", true);
        nt::addRow("pulse protocol move", false);
    }

    // A deliberate mixer move is the session manager's remembered choice for
    // this application. The next stream the app opens must land there, even
    // when the sink element still remembers the earlier sink: the element's
    // memory can miss a move, and it must not decide the route.
    void mixerMoveSurvivesReopen()
    {
        const bool wiremix = nt::fetch<bool>();
        PlaybackProfile profile = pulseProfile();
        profile.releaseSinkOnPause = true;
        profile.sharedReleaseSinkOnPause = true;
        GStreamerPlaybackBackend backend;
        backend.setProfile(profile);
        nt::SignalSpy errors(backend.errorOccurred);
        backend.play(url("long-a"));
        NT_COMPARE(awaitRoute(m_main), m_main);
        NT_TRY_COMPARE_WITH_TIMEOUT(backend.state(), PlaybackBackend::State::Playing, 8000);

        NT_VERIFY(wiremix ? m_graph->mixerMove(m_other) : m_graph->pulseMove(m_other));

        backend.pause();
        NT_VERIFY(nt::waitFor([&] { return m_graph->streams().empty(); }, 8000));
        // No stream exists while soft-paused, so this only rewrites what the
        // element remembers; it moves nothing.
        g_object_set(G_OBJECT(backend.m_audioSink), "device", m_main.c_str(), nullptr);

        backend.resume();
        NT_TRY_COMPARE_WITH_TIMEOUT(backend.state(), PlaybackBackend::State::Playing, 8000);
        NT_COMPARE(awaitRoute(m_other), m_other);
        const auto target = m_graph->requestedTarget();
        NT_VERIFY2(target.has_value(), "expected an active playback stream");
        NT_COMPARE(*target, std::string());
        NT_VERIFY(m_graph->carriesAudio(m_other));
        NT_COMPARE(errors.count(), std::size_t{0});
        backend.stop();
    }

    // A preferred endpoint, here a virtual sink, is requested by every
    // stream, whatever happens to the default output and to other devices.
    void preferredEndpointHoldsThroughDeviceChurn()
    {
        const std::string virtualSink = "muz_virtual_" + std::to_string(m_round);
        m_modules[virtualSink] = m_graph->addSink(virtualSink, "Virtual mix");
        PlaybackProfile profile = pulseProfile();
        profile.sharedEndpoint = virtualSink;
        GStreamerPlaybackBackend backend;
        backend.setProfile(profile);
        nt::SignalSpy errors(backend.errorOccurred);
        nt::SignalSpy adopted(backend.sharedEndpointChosenExternally);
        nt::SignalSpy advanced(backend.preparedTrackStarted);
        backend.play(url("short-8k"));
        backend.prepareNext(url("long-16k"));
        NT_COMPARE(awaitRoute(virtualSink), virtualSink);
        NT_TRY_COMPARE_WITH_TIMEOUT(backend.state(), PlaybackBackend::State::Playing, 8000);
        const auto initialTarget = m_graph->requestedTarget();
        NT_VERIFY2(initialTarget.has_value(), "expected an active playback stream");
        NT_COMPARE(*initialTarget, virtualSink);
        NT_COMPARE(backend.outputStatus().route, OutputStatus::Route::Preferred);
        NT_COMPARE(backend.outputStatus().preferredLabel, std::string("Virtual mix"));
        NT_VERIFY(m_graph->carriesAudio(virtualSink));

        // A new device becomes the default, and a capture-only one appears.
        const std::string newcomer = "muz_new_" + std::to_string(m_round);
        m_modules[newcomer] = m_graph->addSink(newcomer);
        NT_VERIFY(m_graph->setDefaultSink(newcomer));
        m_modules["source"] = m_graph->run({
            "pactl", "load-module", "module-null-source",
            "source_name=muz_capture_" + std::to_string(m_round),
        });

        // The next track has another sample rate, so the sink reopens.
        const int firstStream = m_graph->streamIndex();
        NT_TRY_COMPARE_WITH_TIMEOUT(advanced.count(), std::size_t{1}, 10000);
        NT_VERIFY(nt::waitFor([&] {
            const int index = m_graph->streamIndex();
            return index >= 0 && index != firstStream;
        }, 8000));
        NT_COMPARE(awaitRoute(virtualSink), virtualSink);
        const auto reopenedTarget = m_graph->requestedTarget();
        NT_VERIFY2(reopenedTarget.has_value(), "expected an active playback stream");
        NT_COMPARE(*reopenedTarget, virtualSink);
        NT_COMPARE(adopted.count(), std::size_t{0});
        NT_COMPARE(errors.count(), std::size_t{0});
        backend.stop();
    }

    // Playback waits for a missing preferred endpoint: it never opens
    // elsewhere, keeps its position, and resumes only if it was meant to play.
    void missingPreferredEndpointWaits_data()
    {
        nt::addRow("pulse", std::string("pulse"));
        nt::addRow("native", std::string("pipewire"));
    }

    void missingPreferredEndpointWaits()
    {
        const auto &transport = nt::fetch<std::string>();
        SKIP_UNLESS_TRANSPORT(transport);
        const std::string late = "muz_late_" + std::to_string(m_round);
        PlaybackProfile profile = transportProfile(transport);
        profile.sharedEndpoint = late;
        profile.sharedEndpointLabel = "Late device";
        GStreamerPlaybackBackend backend;
        backend.setProfile(profile);
        nt::SignalSpy errors(backend.errorOccurred);

        backend.play(url("long-a"));
        NT_COMPARE(backend.state(), PlaybackBackend::State::Buffering);
        NT_COMPARE(backend.outputStatus().route, OutputStatus::Route::Waiting);
        NT_COMPARE(backend.outputStatus().preferredLabel, std::string("Late device"));
        NT_WAIT(500);
        NT_VERIFY(m_graph->streams().empty());
        // Another track picked while waiting replaces the held one.
        backend.play(url("long-b"));
        NT_COMPARE(backend.state(), PlaybackBackend::State::Buffering);
        NT_VERIFY(m_graph->streams().empty());

        m_modules[late] = m_graph->addSink(late);
        NT_TRY_COMPARE_WITH_TIMEOUT(backend.state(), PlaybackBackend::State::Playing, 8000);
        NT_VERIFY(backend.m_playingUri.ends_with("long-b.wav"));
        NT_COMPARE(awaitRoute(late), late);
        NT_TRY_VERIFY_WITH_TIMEOUT(backend.position() >= 1500, 8000);

        m_graph->removeModule(takeModule(m_modules, late));
        NT_TRY_COMPARE_WITH_TIMEOUT(backend.state(), PlaybackBackend::State::Buffering, 8000);
        NT_VERIFY(nt::waitFor([&] { return m_graph->streams().empty(); }, 8000));
        NT_VERIFY(backend.outputStatus().currentEndpoint.empty());
        const std::int64_t held = backend.position();
        NT_VERIFY2(held >= 1500, std::to_string(held));

        // Paused while waiting: the endpoint's return must not start playback.
        backend.pause();
        NT_COMPARE(backend.state(), PlaybackBackend::State::Paused);
        m_modules[late] = m_graph->addSink(late);
        NT_WAIT(1000);
        NT_COMPARE(backend.state(), PlaybackBackend::State::Paused);
        NT_VERIFY(m_graph->streams().empty());

        backend.resume();
        NT_TRY_COMPARE_WITH_TIMEOUT(backend.state(), PlaybackBackend::State::Playing, 8000);
        NT_COMPARE(awaitRoute(late), late);
        NT_VERIFY2(backend.position() >= held - 250, std::to_string(backend.position()));
        NT_COMPARE(backend.outputStatus().preferredEndpoint, late);
        NT_COMPARE(errors.count(), std::size_t{0});
        backend.stop();
    }

    // With fallback chosen, the system route plays while the preferred
    // endpoint is missing, and the stream returns when it comes back. The
    // fallback is never recorded as the preference.
    void fallbackPlaysUntilPreferredReturns_data()
    {
        nt::addRow("pulse", std::string("pulse"));
        nt::addRow("native", std::string("pipewire"));
    }

    void fallbackPlaysUntilPreferredReturns()
    {
        const auto &transport = nt::fetch<std::string>();
        SKIP_UNLESS_TRANSPORT(transport);
        const std::string preferred = "muz_pref_" + std::to_string(m_round);
        m_modules[preferred] = m_graph->addSink(preferred);
        PlaybackProfile profile = transportProfile(transport);
        profile.sharedEndpoint = preferred;
        profile.sharedEndpointFallback = true;
        GStreamerPlaybackBackend backend;
        backend.setProfile(profile);
        nt::SignalSpy adopted(backend.sharedEndpointChosenExternally);
        nt::SignalSpy errors(backend.errorOccurred);
        backend.play(url("long-a"));
        NT_COMPARE(awaitRoute(preferred), preferred);
        NT_TRY_COMPARE_WITH_TIMEOUT(backend.state(), PlaybackBackend::State::Playing, 8000);
        NT_TRY_COMPARE_WITH_TIMEOUT(backend.outputStatus().currentEndpoint, preferred, 8000);

        m_graph->removeModule(takeModule(m_modules, preferred));
        NT_COMPARE(awaitRoute(m_main), m_main);
        NT_TRY_COMPARE_WITH_TIMEOUT(backend.outputStatus().currentEndpoint, m_main, 8000);
        NT_TRY_COMPARE_WITH_TIMEOUT(backend.outputStatus().route, OutputStatus::Route::Fallback, 8000);
        NT_COMPARE(backend.state(), PlaybackBackend::State::Playing);
        NT_WAIT(1500);

        m_modules[preferred] = m_graph->addSink(preferred);
        NT_COMPARE(awaitRoute(preferred), preferred);
        NT_TRY_COMPARE_WITH_TIMEOUT(backend.outputStatus().route, OutputStatus::Route::Preferred, 8000);
        NT_WAIT(1500);
        NT_COMPARE(adopted.count(), std::size_t{0});
        NT_COMPARE(backend.outputStatus().preferredEndpoint, preferred);
        NT_COMPARE(errors.count(), std::size_t{0});
        backend.stop();
    }

    void endpointLostDuringStartup_data()
    {
        nt::addRow("fallback, pulse", true, std::string("pulse"));
        nt::addRow("wait, pulse", false, std::string("pulse"));
        nt::addRow("fallback, native", true, std::string("pipewire"));
        nt::addRow("wait, native", false, std::string("pipewire"));
    }

    // The preferred endpoint vanishing while the stream is still starting
    // must neither wedge the transport nor lose the intent to play.
    void endpointLostDuringStartup()
    {
        const auto &[fallback, transport] = nt::fetch<bool, std::string>();
        SKIP_UNLESS_TRANSPORT(transport);
        const std::string preferred = "muz_pref_" + std::to_string(m_round);
        m_modules[preferred] = m_graph->addSink(preferred);
        PlaybackProfile profile = transportProfile(transport);
        profile.sharedEndpoint = preferred;
        profile.sharedEndpointFallback = fallback;
        GStreamerPlaybackBackend backend;
        backend.setProfile(profile);
        backend.play(url("long-a"));
        m_graph->removeModule(takeModule(m_modules, preferred));
        if (fallback) {
            NT_TRY_COMPARE_WITH_TIMEOUT(backend.state(), PlaybackBackend::State::Playing, 10000);
            NT_COMPARE(awaitRoute(m_main), m_main);
        } else {
            NT_TRY_COMPARE_WITH_TIMEOUT(backend.state(), PlaybackBackend::State::Buffering, 10000);
            NT_VERIFY(nt::waitFor([&] { return m_graph->streams().empty(); }, 8000));
        }
        m_modules[preferred] = m_graph->addSink(preferred);
        NT_TRY_COMPARE_WITH_TIMEOUT(backend.state(), PlaybackBackend::State::Playing, 10000);
        NT_COMPARE(awaitRoute(preferred), preferred);
        backend.stop();
    }

    void mixerMoveOffPreferredIsAdopted_data()
    {
        nt::addRow("wiremix metadata move", true);
        nt::addRow("pulse protocol move", false);
    }

    // Moving the stream off an available preferred endpoint in a mixer is a
    // choice made outside the app; it becomes the preference.
    void mixerMoveOffPreferredIsAdopted()
    {
        const bool wiremix = nt::fetch<bool>();
        const std::string preferred = "muz_pref_" + std::to_string(m_round);
        m_modules[preferred] = m_graph->addSink(preferred);
        PlaybackProfile profile = pulseProfile();
        profile.sharedEndpoint = preferred;
        profile.releaseSinkOnPause = true;
        GStreamerPlaybackBackend backend;
        backend.setProfile(profile);
        nt::SignalSpy adopted(backend.sharedEndpointChosenExternally);
        backend.play(url("long-a"));
        NT_COMPARE(awaitRoute(preferred), preferred);
        NT_TRY_COMPARE_WITH_TIMEOUT(backend.state(), PlaybackBackend::State::Playing, 8000);

        NT_VERIFY(wiremix ? m_graph->mixerMove(m_other) : m_graph->pulseMove(m_other));
        NT_TRY_COMPARE_WITH_TIMEOUT(adopted.count(), std::size_t{1}, 8000);
        NT_COMPARE(adopted.arg<0>(0), m_other);
        NT_COMPARE(backend.outputStatus().preferredEndpoint, m_other);

        backend.pause();
        NT_VERIFY(nt::waitFor([&] { return m_graph->streams().empty(); }, 8000));
        backend.resume();
        NT_COMPARE(awaitRoute(m_other), m_other);
        const auto target = m_graph->requestedTarget();
        NT_VERIFY2(target.has_value(), "expected an active playback stream");
        NT_COMPARE(*target, m_other);
        backend.stop();
    }

    void mixerMoveHoldsAtImmediateReopen_data()
    {
        nt::addRow("wiremix move, pulse", true, std::string("pulse"));
        nt::addRow("pulse protocol move, pulse", false, std::string("pulse"));
        nt::addRow("wiremix move, native", true, std::string("pipewire"));
        nt::addRow("pulse protocol move, native", false, std::string("pipewire"));
    }

    // A mixer move off the preferred endpoint holds for a stream opened the
    // very next moment, before any confirmation could run, and then becomes
    // the preference.
    void mixerMoveHoldsAtImmediateReopen()
    {
        const auto &[wiremix, transport] = nt::fetch<bool, std::string>();
        SKIP_UNLESS_TRANSPORT(transport);
        const std::string preferred = "muz_pref_" + std::to_string(m_round);
        m_modules[preferred] = m_graph->addSink(preferred);
        PlaybackProfile profile = transportProfile(transport);
        profile.sharedEndpoint = preferred;
        GStreamerPlaybackBackend backend;
        backend.setProfile(profile);
        nt::SignalSpy adopted(backend.sharedEndpointChosenExternally);
        backend.play(url("long-a"));
        NT_COMPARE(awaitRoute(preferred), preferred);
        NT_TRY_COMPARE_WITH_TIMEOUT(backend.state(), PlaybackBackend::State::Playing, 8000);

        // No event processing from the move until the next stream is open.
        NT_VERIFY(wiremix ? m_graph->mixerMove(m_other) : m_graph->pulseMove(m_other));
        const int movedStream = m_graph->streamIndex();
        backend.play(url("long-b"));
        NT_VERIFY(nt::PrivateAudioGraph::waitFor([&] {
            const int index = m_graph->streamIndex();
            return index >= 0 && index != movedStream;
        }));
        const auto target = m_graph->requestedTarget();
        NT_VERIFY2(target.has_value(), "expected an active playback stream");
        NT_COMPARE(*target, m_other);
        NT_VERIFY(nt::PrivateAudioGraph::waitFor([&] { return m_graph->route() == m_other; }));

        NT_TRY_COMPARE_WITH_TIMEOUT(adopted.count(), std::size_t{1}, 5000);
        NT_COMPARE(adopted.arg<0>(0), m_other);
        NT_COMPARE(m_graph->route(), m_other);
        backend.stop();
    }

    // The same when the move lands just before the next gapless track changes
    // the sample rate, so the sink reopens its stream by itself while the
    // owner thread is busy.
    void mixerMoveHoldsAtImmediateFormatChange()
    {
        const std::string preferred = "muz_pref_" + std::to_string(m_round);
        m_modules[preferred] = m_graph->addSink(preferred);
        PlaybackProfile profile = pulseProfile();
        profile.sharedEndpoint = preferred;
        GStreamerPlaybackBackend backend;
        backend.setProfile(profile);
        nt::SignalSpy adopted(backend.sharedEndpointChosenExternally);
        backend.play(url("short-8k"));
        backend.prepareNext(url("long-16k"));
        NT_COMPARE(awaitRoute(preferred), preferred);
        const auto routed = std::chrono::steady_clock::now();
        NT_TRY_VERIFY_WITH_TIMEOUT(
            std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - routed).count() >= 1500,
            8000);

        // From the move until the reopened stream is checked, the owner
        // thread runs nothing: only the sink-side reopen can keep the move.
        NT_VERIFY(m_graph->mixerMove(m_other));
        const int movedStream = m_graph->streamIndex();
        NT_VERIFY(nt::PrivateAudioGraph::waitFor([&] {
            const int index = m_graph->streamIndex();
            return index >= 0 && index != movedStream;
        }, 6000));
        const auto target = m_graph->requestedTarget();
        NT_VERIFY2(target.has_value(), "expected an active playback stream");
        NT_COMPARE(*target, m_other);
        NT_VERIFY(nt::PrivateAudioGraph::waitFor([&] { return m_graph->route() == m_other; }));

        NT_TRY_COMPARE_WITH_TIMEOUT(adopted.count(), std::size_t{1}, 5000);
        NT_COMPARE(backend.outputStatus().preferredEndpoint, m_other);
        backend.stop();
    }

    void forcedFallbackAtImmediateReopenIsNotAdopted_data()
    {
        nt::addRow("fallback, pulse", true, std::string("pulse"));
        nt::addRow("wait, pulse", false, std::string("pulse"));
        nt::addRow("fallback, native", true, std::string("pipewire"));
        nt::addRow("wait, native", false, std::string("pipewire"));
    }

    // The preferred endpoint vanishes and a stream opens before the endpoint
    // monitor has said so: the stream may briefly follow the fallback, but
    // the fallback never becomes the preference.
    void forcedFallbackAtImmediateReopenIsNotAdopted()
    {
        const auto &[fallback, transport] = nt::fetch<bool, std::string>();
        SKIP_UNLESS_TRANSPORT(transport);
        const std::string preferred = "muz_pref_" + std::to_string(m_round);
        m_modules[preferred] = m_graph->addSink(preferred);
        PlaybackProfile profile = transportProfile(transport);
        profile.sharedEndpoint = preferred;
        profile.sharedEndpointFallback = fallback;
        GStreamerPlaybackBackend backend;
        backend.setProfile(profile);
        nt::SignalSpy adopted(backend.sharedEndpointChosenExternally);
        backend.play(url("long-a"));
        NT_COMPARE(awaitRoute(preferred), preferred);
        NT_TRY_COMPARE_WITH_TIMEOUT(backend.state(), PlaybackBackend::State::Playing, 8000);

        m_graph->removeModule(takeModule(m_modules, preferred));
        NT_VERIFY(nt::PrivateAudioGraph::waitFor([&] { return m_graph->route() == m_main; }));
        backend.play(url("long-b"));

        if (fallback) {
            NT_TRY_COMPARE_WITH_TIMEOUT(backend.outputStatus().route, OutputStatus::Route::Fallback, 8000);
            NT_COMPARE(awaitRoute(m_main), m_main);
        } else {
            NT_TRY_COMPARE_WITH_TIMEOUT(backend.state(), PlaybackBackend::State::Buffering, 8000);
            NT_VERIFY(nt::waitFor([&] { return m_graph->streams().empty(); }, 8000));
        }
        NT_WAIT(2000);
        NT_COMPARE(adopted.count(), std::size_t{0});
        NT_COMPARE(backend.outputStatus().preferredEndpoint, preferred);

        m_modules[preferred] = m_graph->addSink(preferred);
        NT_COMPARE(awaitRoute(preferred, 12000), preferred);
        NT_COMPARE(adopted.count(), std::size_t{0});
        backend.stop();
    }

    void pausedSongCanBeLeft_data()
    {
        for (const auto *transport : {"auto", "pipewire", "pulse"}) {
            nt::addRow(std::string("next, ") + transport, true, std::string(transport));
            nt::addRow(std::string("stop, ") + transport, false, std::string(transport));
        }
    }

    // A song that was loaded paused has a stream that never carried audio.
    void pausedSongCanBeLeft()
    {
        const auto &[next, transport] = nt::fetch<bool, std::string>();
        SKIP_UNLESS_TRANSPORT(transport);
        GStreamerPlaybackBackend backend;
        backend.setProfile(transportProfile(transport));
        nt::SignalSpy errors(backend.errorOccurred);
        backend.loadPaused(url("long-a"));
        NT_TRY_COMPARE_WITH_TIMEOUT(backend.state(), PlaybackBackend::State::Paused, 8000);
        NT_WAIT(500);
        if (next) {
            backend.play(url("long-b"));
            NT_TRY_VERIFY_WITH_TIMEOUT(backend.state() == PlaybackBackend::State::Playing
                                           && backend.position() > 300, 8000);
        }
        backend.stop();
        NT_VERIFY(nt::waitFor([&] { return m_graph->streams().empty(); }, 8000));
        NT_COMPARE(errors.count(), std::size_t{0});
    }

    // PipeWire can link the stream at any moment between its connection and
    // its end, so the stop moves through the first 60 milliseconds.
    void stoppingWhileTheStreamStartsDoesNotHang()
    {
        SKIP_UNLESS_TRANSPORT(std::string("pipewire"));
        for (int delay = 0; delay < 120; ++delay) {
            GStreamerPlaybackBackend backend;
            backend.setProfile(transportProfile("pipewire"));
            if (delay % 2 == 0) backend.play(url("long-a"));
            else backend.loadPaused(url("long-a"));
            NT_WAIT(delay / 2);
            backend.stop();
        }
    }

    // The stream watch follows a native PipeWire stream, found by its node
    // name, through a mixer move and its end.
    void nativeStreamWatchFollowsLinks()
    {
        if (!PipeWireStreamWatch::supported()) {
            NT_SKIP("built without PipeWire support");
        }
        if (!nt::findExecutable("pw-cat").has_value()) {
            NT_SKIP("pw-cat is not installed");
        }
        const std::string name = "muz-watch-" + std::to_string(m_round);
        PipeWireStreamWatch watch;
        nt::SignalSpy changed(watch.linkedSinkChanged);
        NT_VERIFY(watch.start(name));
        nt::AsyncProcess player;
        NT_VERIFY(player.start("pw-cat",
            {"--playback", "--target", m_main, "-P", "{ node.name = \"" + name + "\" }", path("long-a").string()}));
        NT_VERIFY(player.waitForStarted(3000));
        NT_TRY_COMPARE_WITH_TIMEOUT(watch.linkedSink(), m_main, 8000);
        NT_VERIFY(m_graph->mixerMove(m_other));
        NT_TRY_COMPARE_WITH_TIMEOUT(watch.linkedSink(), m_other, 8000);
        NT_TRY_VERIFY_WITH_TIMEOUT(!changed.empty() && std::get<0>(changed.last()) == m_other, 3000);
        player.kill();
        (void)player.waitForFinished(3000);
        NT_TRY_COMPARE_WITH_TIMEOUT(watch.linkedSink(), std::string(), 8000);
        watch.stop();
    }

    void nativeStreamWatchDropsEndedRuns_data()
    {
        nt::addRow("stopped", false);
        nt::addRow("replaced by another run", true);
    }

    // A report the watch queued before it was stopped, or before a new run
    // replaced it, is never delivered.
    void nativeStreamWatchDropsEndedRuns()
    {
        const bool replaced = nt::fetch<bool>();
        if (!PipeWireStreamWatch::supported()) {
            NT_SKIP("built without PipeWire support");
        }
        if (!nt::findExecutable("pw-cat").has_value()) {
            NT_SKIP("pw-cat is not installed");
        }
        const std::string name = "muz-watch-" + std::to_string(m_round);
        PipeWireStreamWatch watch;
        nt::SignalSpy changed(watch.linkedSinkChanged);
        NT_VERIFY(watch.start(name));
        nt::AsyncProcess player;
        NT_VERIFY(player.start("pw-cat",
            {"--playback", "--target", m_main, "-P", "{ node.name = \"" + name + "\" }", path("long-a").string()}));
        NT_VERIFY(player.waitForStarted(3000));
        // The route is known to the watch, and its report is still queued.
        NT_VERIFY(nt::PrivateAudioGraph::waitFor([&] { return watch.linkedSink() == m_main; }));
        if (replaced) {
            NT_VERIFY(watch.start(name + "-other"));
        } else {
            watch.stop();
        }
        NT_WAIT(500);
        for (const auto &report : changed) {
            NT_VERIFY2(std::get<0>(report) != m_main, "a report from an ended run was delivered");
        }
        player.kill();
        (void)player.waitForFinished(3000);
        watch.stop();
    }

    // A device removal the provider reported just before the monitor was
    // restarted belongs to the old run: it must not remove the endpoint from
    // the new run's list, which has it.
    void endpointMonitorDropsEventsOfEndedRuns()
    {
        OutputEndpointMonitor monitor;
        NT_VERIFY(monitor.start("pulsesink"));
        NT_VERIFY(monitor.contains(m_other));
        nt::SignalSpy removed(monitor.endpointRemoved);

        m_graph->removeModule(takeModule(m_modules, m_other));
        // The provider reports the removal on its own thread; it is queued here.
        std::this_thread::sleep_for(std::chrono::milliseconds(800));
        monitor.stop();
        m_modules[m_other] = m_graph->addSink(m_other);
        NT_VERIFY(monitor.start("pulsesink"));
        NT_VERIFY(monitor.contains(m_other));

        NT_WAIT(500);
        NT_VERIFY(monitor.contains(m_other));
        NT_COMPARE(removed.count(), std::size_t{0});
        monitor.stop();
    }

    void lostSystemOutputIsReported_data()
    {
        nt::addRow("pulse", std::string("pulse"));
        nt::addRow("native", std::string("pipewire"));
    }

    void lostSystemOutputIsReported()
    {
        const auto &transport = nt::fetch<std::string>();
        SKIP_UNLESS_TRANSPORT(transport);
        GStreamerPlaybackBackend backend;
        backend.setProfile(transportProfile(transport));
        nt::SignalSpy lost(backend.systemOutputLost);
        backend.play(url("long-a"));
        NT_COMPARE(awaitRoute(m_main), m_main);
        NT_TRY_VERIFY_WITH_TIMEOUT(backend.position() >= 1000, 8000);
        NT_COMPARE(lost.count(), std::size_t{0});

        m_graph->removeModule(takeModule(m_modules, m_main));
        NT_TRY_COMPARE_WITH_TIMEOUT(lost.count(), std::size_t{1}, 8000);
        NT_COMPARE(awaitRoute(m_other), m_other);

        // Its return is no loss, and neither is losing an output while paused.
        m_modules[m_main] = m_graph->addSink(m_main);
        NT_WAIT(1000);
        NT_COMPARE(lost.count(), std::size_t{1});
        backend.pause();
        NT_COMPARE(backend.state(), PlaybackBackend::State::Paused);
        m_graph->removeModule(takeModule(m_modules, m_main));
        NT_WAIT(1000);
        backend.resume();
        NT_COMPARE(awaitRoute(m_other), m_other);
        NT_WAIT(1000);
        NT_COMPARE(lost.count(), std::size_t{1});
        backend.stop();
    }

    // A stream that somebody moved goes on, also when the output it came from
    // is switched off afterwards.
    void movedSystemOutputIsNotLost_data()
    {
        nt::addRow("pulse", std::string("pulse"));
        nt::addRow("native", std::string("pipewire"));
    }

    void movedSystemOutputIsNotLost()
    {
        const auto &transport = nt::fetch<std::string>();
        SKIP_UNLESS_TRANSPORT(transport);
        GStreamerPlaybackBackend backend;
        backend.setProfile(transportProfile(transport));
        nt::SignalSpy lost(backend.systemOutputLost);
        backend.play(url("long-a"));
        NT_COMPARE(awaitRoute(m_main), m_main);
        NT_TRY_VERIFY_WITH_TIMEOUT(backend.position() >= 1000, 8000);

        NT_VERIFY(m_graph->mixerMove(m_other));
        NT_WAIT(1000);
        m_graph->removeModule(takeModule(m_modules, m_main));
        NT_WAIT(1000);
        NT_COMPARE(lost.count(), std::size_t{0});
        NT_COMPARE(backend.state(), PlaybackBackend::State::Playing);
        backend.stop();
    }

    // Another profile of a device removes one sink and adds another. That is a
    // choice, and the device is still there.
    void changedDeviceProfileIsNotLost_data()
    {
        nt::addRow("pulse", std::string("pulse"));
        nt::addRow("native", std::string("pipewire"));
    }

    void changedDeviceProfileIsNotLost()
    {
        const auto &transport = nt::fetch<std::string>();
        SKIP_UNLESS_TRANSPORT(transport);
        const std::string device = "muz_card_" + std::to_string(m_round);
        const std::string analog = device + ".analog";
        const std::string digital = device + ".digital";
        constexpr int deviceId = 424242;
        m_modules[analog] = m_graph->addSink(analog, {}, deviceId);
        NT_VERIFY(m_graph->setDefaultSink(analog));
        GStreamerPlaybackBackend backend;
        backend.setProfile(transportProfile(transport));
        nt::SignalSpy lost(backend.systemOutputLost);
        backend.play(url("long-a"));
        NT_COMPARE(awaitRoute(analog), analog);
        NT_TRY_VERIFY_WITH_TIMEOUT(backend.position() >= 1000, 8000);

        m_modules[digital] = m_graph->addSink(digital, {}, deviceId);
        m_graph->removeModule(takeModule(m_modules, analog));
        NT_VERIFY(nt::waitFor([&] { const auto route = m_graph->route(); return !route.empty() && route != analog; }, 8000));
        NT_WAIT(1000);
        NT_COMPARE(lost.count(), std::size_t{0});
        NT_COMPARE(backend.state(), PlaybackBackend::State::Playing);
        backend.stop();
    }

    void outputChangeDropsQueuedObservations_data()
    {
        nt::addRow("pulse", std::string("pulse"));
        nt::addRow("native", std::string("pipewire"));
    }

    // A mixer move is seen but not yet delivered when the user picks another
    // output. The old observation must not come back as a move to adopt over
    // the newer choice.
    void outputChangeDropsQueuedObservations()
    {
        const auto &transport = nt::fetch<std::string>();
        SKIP_UNLESS_TRANSPORT(transport);
        const std::string preferred = "muz_pref_" + std::to_string(m_round);
        const std::string chosen = "muz_chosen_" + std::to_string(m_round);
        m_modules[preferred] = m_graph->addSink(preferred);
        m_modules[chosen] = m_graph->addSink(chosen);
        PlaybackProfile profile = transportProfile(transport);
        profile.sharedEndpoint = preferred;
        GStreamerPlaybackBackend backend;
        backend.setProfile(profile);
        nt::SignalSpy adopted(backend.sharedEndpointChosenExternally);
        backend.play(url("long-a"));
        NT_COMPARE(awaitRoute(preferred), preferred);
        NT_TRY_COMPARE_WITH_TIMEOUT(backend.state(), PlaybackBackend::State::Playing, 8000);

        // No event processing from the move until the new output is chosen.
        NT_VERIFY(m_graph->mixerMove(m_other));
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        profile.sharedEndpoint = chosen;
        backend.setProfile(profile);

        // As after an output change in the app, events run before the track
        // is reopened on the new output.
        NT_WAIT(1500);
        NT_COMPARE(adopted.count(), std::size_t{0});
        NT_COMPARE(backend.outputStatus().preferredEndpoint, chosen);
        backend.play(url("long-b"));
        NT_COMPARE(awaitRoute(chosen), chosen);
        const auto target = m_graph->requestedTarget();
        NT_VERIFY2(target.has_value(), "expected an active playback stream");
        NT_COMPARE(*target, chosen);
        NT_WAIT(1500);
        NT_COMPARE(adopted.count(), std::size_t{0});
        NT_COMPARE(m_graph->route(), chosen);
        backend.stop();
    }

private:
    // The route of the only playback stream once it is |sink|, or the last
    // route seen when |ms| pass first. The sink element opens short-lived
    // streams of its own (a format probe before each stream, a reopen at a
    // sample-rate change), so two graph reads in a row can differ. The verdict
    // comes from a single read: NT_TRY_* reads again to confirm a match and to
    // report a miss, and that read can land between two such streams.
    std::string awaitRoute(const std::string &sink, int ms = 8000) const
    {
        std::string seen;
        return nt::waitFor([&] {
            seen = m_graph->route();
            return seen == sink;
        }, ms) ? sink : seen;
    }

    std::filesystem::path path(const char *name) const
    {
        return m_dir.filePath(std::string(name) + ".wav");
    }

    std::string url(const char *name) const
    {
        return muzaiten::native::fileUrlFromLocalPath(path(name).string());
    }

    std::unique_ptr<nt::PrivateAudioGraph> m_graph;
    nt::TempDir m_dir;
    std::unordered_map<std::string, std::string> m_modules;
    std::string m_main;
    std::string m_other;
    int m_round = 0;
};

NT_MAIN(SharedOutputRoutingTest)

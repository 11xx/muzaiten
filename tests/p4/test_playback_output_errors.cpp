#include "harness/ContractFakeBackend.h"
#include "native/Fs.h"
#include "native_test/NativeAudioDeviceFixtures.h"
#include "native_test/NativeTest.h"
#include "native_test/NativeTestSupport.h"
#include "runtime/OutputController.h"

#define private public
#include "playback/GStreamerPlaybackBackend.h"
#undef private

#include <gst/gst.h>

#include <string>

namespace {

PlaybackProfile directProfile()
{
    PlaybackProfile profile;
    profile.mode = "bit-perfect";
    profile.device = "hw:3";
    profile.deviceId = "alsa_card.dac";
    return profile;
}

constexpr auto busy = "Could not open the audio output. Another application is using it.";
constexpr auto remote = "https://user:secret@example.invalid/audio?token=private";
constexpr auto local = "file:///music/track.flac";

struct Failure {
    const char *uri;
    bool sink;
    GQuark domain;
    int code;
    const char *message;
    const char *expectedText;
    const char *expectedCode;
    bool offer;
    bool restore = false;
};

} // namespace

class PlaybackOutputErrors final {
public:
    NT_SUITE(PlaybackOutputErrors)
        NT_DATA_CASE(pipelineFailure)
        NT_DATA_CASE(outputFailureOrder)
        NT_CASE(takeoverRequiresHeldDirectOutput)
        NT_CASE(lostSystemOutputPauses)
    NT_END_SUITE()

    void pipelineFailure_data()
    {
        nt::addRow("busy-local", Failure{local, true, GST_RESOURCE_ERROR, GST_RESOURCE_ERROR_BUSY,
            "Device is being used by another application.", busy, "playback_error", true});
        nt::addRow("busy-remote", Failure{remote, true, GST_RESOURCE_ERROR, GST_RESOURCE_ERROR_BUSY,
            "Occupied ?token=private", busy, "playback_error", true});
        nt::addRow("busy-restore", Failure{local, true, GST_RESOURCE_ERROR, GST_RESOURCE_ERROR_BUSY,
            "Occupied", busy, "playback_error", true, true});
        nt::addRow("open-write", Failure{local, true, GST_RESOURCE_ERROR, GST_RESOURCE_ERROR_OPEN_WRITE,
            "Failed to open audio device", "Could not open the audio output.", "playback_error", true});
        nt::addRow("sink-stream", Failure{remote, true, GST_STREAM_ERROR, GST_STREAM_ERROR_FAILED,
            "Internal data stream error. ?token=private", "Audio output failed.", "decode_error", true});
        nt::addRow("unreadable", Failure{local, false, GST_RESOURCE_ERROR, GST_RESOURCE_ERROR_OPEN_READ,
            "Failed to open file", "Failed to open file", "source_open_failed", false});
        nt::addRow("corrupt", Failure{local, false, GST_STREAM_ERROR, GST_STREAM_ERROR_DECODE,
            "Internal data stream error", "Internal data stream error", "decode_error", false});
        nt::addRow("busy-source", Failure{local, false, GST_RESOURCE_ERROR, GST_RESOURCE_ERROR_BUSY,
            "Resource busy", "Resource busy", "playback_error", false});
        nt::addRow("private-source", Failure{remote, false, GST_RESOURCE_ERROR, GST_RESOURCE_ERROR_OPEN_READ,
            "Failed to open https://user:secret@example.invalid/audio?token=private ?token=private",
            "Stream playback failed", "source_open_failed", false});
    }

    void pipelineFailure()
    {
        const auto &failure = nt::fetch<Failure>();
        nt::FakeAudioGraph graph;
        graph.cards = {{42, 3, "alsa_card.dac", "DAC"}};
        auto *backend = new GStreamerPlaybackBackend;
        PlayerCore player(backend);
        OutputController output(&player, backend, nullptr);
        output.initializeProfile(directProfile());
        NT_COMPARE(backend->m_sinkFactory, std::string("fakesink"));
        // Repeated failure at the same position exhausts the in-place retry.
        backend->m_currentUri = backend->m_lastRecoveryUri = failure.uri;
        backend->m_lastRecoveryPositionMs = 0;
        if (failure.restore) backend->m_pendingSeekMs = backend->m_lastRecoveryPositionMs = 5000;
        auto *source = failure.sink ? backend->m_audioSink : backend->m_playbin;
        GError *error = g_error_new_literal(failure.domain, failure.code, failure.message);
        GstMessage *message = gst_message_new_error(GST_OBJECT(source), error, remote);
        g_error_free(error);
        backend->handleMessage(message);
        gst_message_unref(message);

        NT_COMPARE(player.playbackErrorCode(), std::string(failure.expectedCode));
        NT_COMPARE(player.playbackErrorMessage(), std::string(failure.expectedText));
        NT_COMPARE(backend->lastErrorMessage(), std::string(failure.expectedText));
        NT_COMPARE(output.takeoverAvailable(), failure.offer);
        NT_VERIFY(graph.profileSwitches.empty());
    }

    enum class Order { SinkFirst, SourceFirst, NewLoad };

    void outputFailureOrder_data()
    {
        nt::addRow("sink-then-source", Order::SinkFirst, false);
        nt::addRow("source-then-sink", Order::SourceFirst, false);
        nt::addRow("source-then-sink-restore", Order::SourceFirst, true);
        nt::addRow("sink-then-corrupt-load", Order::NewLoad, false);
    }

    void outputFailureOrder()
    {
        const auto [order, restore] = nt::fetch<Order, bool>();
        nt::FakeAudioGraph graph;
        graph.cards = {{42, 3, "alsa_card.dac", "DAC"}};
        auto *backend = new GStreamerPlaybackBackend;
        PlayerCore player(backend);
        OutputController output(&player, backend, nullptr);
        output.initializeProfile(directProfile());
        NT_COMPARE(backend->m_sinkFactory, std::string("fakesink"));
        backend->m_currentUri = backend->m_lastRecoveryUri = local;
        backend->m_lastRecoveryPositionMs = 0;
        if (restore) backend->m_pendingSeekMs = backend->m_lastRecoveryPositionMs = 5000;
        nt::SignalSpy errors(backend->errorOccurred);
        const auto post = [&](bool sink) {
            auto *element = sink ? backend->m_audioSink : backend->m_playbin;
            GError *error = sink
                ? g_error_new_literal(GST_RESOURCE_ERROR, GST_RESOURCE_ERROR_BUSY, "Occupied")
                : g_error_new_literal(GST_STREAM_ERROR, GST_STREAM_ERROR_FAILED, "Internal data stream error");
            auto *message = gst_message_new_error(GST_OBJECT(element), error, nullptr);
            g_error_free(error);
            NT_VERIFY(gst_element_post_message(backend->m_playbin, message));
        };
        if (order == Order::SourceFirst) post(false);
        post(true);
        if (order == Order::SinkFirst) post(false);
        backend->pollBus();
        NT_COMPARE(player.playbackErrorMessage(), std::string(busy));
        NT_COMPARE(player.playbackErrorCode(), std::string("playback_error"));
        NT_COMPARE(backend->lastErrorMessage(), std::string(busy));
        NT_COMPARE(backend->lastErrorCode(), std::string("playback_error"));
        NT_VERIFY(output.takeoverAvailable());
        NT_COMPARE(errors.count(), order == Order::SourceFirst ? 2u : 1u);

        if (order == Order::NewLoad) {
            nt::TempDir dir;
            const auto path = dir.filePathString("corrupt.flac");
            NT_VERIFY(nt::writeFile(path, "invalid audio"));
            backend->play(muzaiten::native::fileUrlFromLocalPath(path));
            NT_TRY_COMPARE(player.playbackErrorCode(), std::string("decode_error"));
            NT_VERIFY(!player.playbackErrorMessage().empty());
            NT_VERIFY(player.playbackErrorMessage() != busy);
            NT_VERIFY(!output.takeoverAvailable());
        }
    }

    // A lost system output pauses like a press of Pause: the place is kept, one
    // notice says why, and only Play starts the music again.
    void lostSystemOutputPauses()
    {
        auto *backend = new muzaiten::p4::ContractFakeBackend;
        PlayerCore player(backend);
        OutputController output(&player, backend, nullptr);
        nt::SignalSpy notices(output.notice);
        backend->play(local);
        NT_COMPARE(backend->state(), PlaybackBackend::State::Playing);

        backend->systemOutputLost();
        NT_COMPARE(backend->state(), PlaybackBackend::State::Paused);
        NT_COMPARE(notices.count(), std::size_t{1});
        NT_VERIFY(!std::get<0>(notices.last()).empty());

        player.play();
        NT_COMPARE(backend->state(), PlaybackBackend::State::Playing);
        NT_COMPARE(notices.count(), std::size_t{1});
    }

    void takeoverRequiresHeldDirectOutput()
    {
        nt::FakeAudioGraph graph;
        graph.cards = {{42, 3, "alsa_card.dac", "DAC"}};
        auto *backend = new muzaiten::p4::ContractFakeBackend;
        PlayerCore player(backend);
        OutputController output(&player, backend, nullptr);
        auto profile = directProfile();
        output.initializeProfile(profile);
        backend->errorOccurred(busy, PlaybackBackend::OutputFailure::Busy);
        NT_VERIFY(output.takeoverAvailable());
        backend->errorOccurred("Failed to open file", PlaybackBackend::OutputFailure::None);
        NT_VERIFY(!output.takeoverAvailable());

        profile.mode = "shared";
        output.initializeProfile(profile);
        backend->errorOccurred(busy, PlaybackBackend::OutputFailure::Busy);
        NT_VERIFY(!output.takeoverAvailable());
        profile.mode = "bit-perfect";
        profile.device.clear();
        output.initializeProfile(profile);
        backend->errorOccurred(busy, PlaybackBackend::OutputFailure::Busy);
        NT_VERIFY(!output.takeoverAvailable());
        graph.cards.front().heldByPipeWire = false;
        AudioDeviceControl::invalidateSnapshot();
        output.initializeProfile(directProfile());
        backend->errorOccurred(busy, PlaybackBackend::OutputFailure::Busy);
        NT_VERIFY(!output.takeoverAvailable());
    }
};

NT_MAIN(PlaybackOutputErrors)

#include "native/Fs.h"
#include "native_test/NativeAudioDeviceFixtures.h"
#include "native_test/NativeTest.h"
#include "native_test/NativeTestSupport.h"
#include "runtime/OutputController.h"

#define private public
#include "playback/GStreamerPlaybackBackend.h"
#undef private

#include <cstdint>
#include <string>

namespace {

bool writeSilence(const std::string &path, int seconds)
{
    constexpr std::uint32_t rate = 8000;
    const std::uint32_t bytes = rate * 2 * static_cast<std::uint32_t>(seconds);
    std::string wav;
    const auto put = [&wav](std::uint32_t value, int width) {
        for (int i = 0; i < width; ++i) wav.push_back(static_cast<char>((value >> (8 * i)) & 0xFFu));
    };
    wav += "RIFF";
    put(36 + bytes, 4);
    wav += "WAVEfmt ";
    put(16, 4);
    put(1, 2);
    put(1, 2);
    put(rate, 4);
    put(rate * 2, 4);
    put(2, 2);
    put(16, 2);
    wav += "data";
    put(bytes, 4);
    wav.append(bytes, '\0');
    return nt::writeFile(path, wav);
}

} // namespace

class OutputSettings final {
public:
    NT_SUITE(OutputSettings)
        NT_DATA_CASE(settingsRestartOnlyWhatTheyChange)
    NT_END_SUITE()

    void settingsRestartOnlyWhatTheyChange_data()
    {
        nt::addRow("read-ahead-playing", false, true);
        nt::addRow("read-ahead-paused", false, false);
        nt::addRow("replaygain-playing", true, true);
        nt::addRow("replaygain-paused", true, false);
    }

    void settingsRestartOnlyWhatTheyChange()
    {
        const auto [affectsOutput, playing] = nt::fetch<bool, bool>();
        nt::FakeAudioGraph graph;
        nt::TempDir dir;
        const auto path = dir.filePathString("tone.wav");
        NT_VERIFY(writeSilence(path, 30));
        auto *backend = new GStreamerPlaybackBackend;
        PlayerCore player(backend);
        OutputController output(&player, backend, nullptr);
        PlaybackProfile profile;
        profile.releaseSinkOnPause = false;
        output.initializeProfile(profile);
        Track track;
        track.path = path;
        player.resetQueue({track});
        player.playAt(0);
        NT_TRY_VERIFY(backend->state() == PlaybackBackend::State::Playing && backend->position() > 500);
        if (!playing) {
            player.pause();
            NT_TRY_COMPARE(backend->state(), PlaybackBackend::State::Paused);
        }
        const auto state = backend->state();
        const auto position = backend->position();
        const auto requests = backend->transportRequests();
        nt::SignalSpy resumed(output.playbackResumed);

        if (affectsOutput) profile.replayGain = true;
        else profile.readAheadMb = 8;
        output.applyProfile(profile);

        NT_COMPARE(backend->m_profile.readAheadMb, profile.readAheadMb);
        NT_COMPARE(backend->m_profile.replayGain, profile.replayGain);
        if (affectsOutput) {
            NT_VERIFY(backend->transportRequests() != requests);
            NT_TRY_COMPARE(resumed.count(), std::size_t{1});
        } else {
            NT_COMPARE(backend->transportRequests(), requests);
            NT_COMPARE(backend->state(), state);
            NT_VERIFY(backend->m_readAheadFd >= 0);
        }
        NT_TRY_COMPARE(backend->state(), state);
        if (!affectsOutput) NT_TRY_VERIFY(backend->position() >= position + (playing ? 300 : 0));
    }
};

NT_MAIN(OutputSettings)

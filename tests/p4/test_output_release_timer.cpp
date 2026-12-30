#include "harness/ContractFakeBackend.h"
#include "native_test/NativeAudioDeviceFixtures.h"
#include "native_test/NativeTest.h"
#include "native_test/NativeTestSupport.h"
#include "runtime/OutputController.h"

namespace {

enum class After { Nothing, TurnOff, TurnOn, StartBuffering };

} // namespace

class OutputReleaseTimer final {
public:
    NT_SUITE(OutputReleaseTimer)
        NT_DATA_CASE(countdownFollowsTheChoiceAndThePlayer)
    NT_END_SUITE()

    void countdownFollowsTheChoiceAndThePlayer_data()
    {
        nt::addRow("stays-paused", After::Nothing, true);
        nt::addRow("turned-off", After::TurnOff, false);
        nt::addRow("turned-on", After::TurnOn, true);
        nt::addRow("next-song-loading", After::StartBuffering, false);
    }

    void countdownFollowsTheChoiceAndThePlayer()
    {
        const auto [after, released] = nt::fetch<After, bool>();
        nt::FakeAudioGraph graph;
        graph.cards = {{42, 3, "alsa_card.dac", "DAC"}};
        graph.cards.front().heldByPipeWire = false;
        auto *backend = new muzaiten::p4::ContractFakeBackend;
        PlayerCore player(backend);
        OutputController output(&player, backend, nullptr);
        PlaybackProfile profile;
        profile.mode = "bit-perfect";
        profile.sink = "alsa";
        profile.device = "hw:3";
        profile.deviceId = "alsa_card.dac";
        profile.autoReleaseExclusiveDevice = after != After::TurnOn;
        profile.autoReleaseTimeoutSec = 1;
        output.initializeProfile(profile);
        backend->play("file:///music/track.flac");
        backend->pause();
        NT_COMPARE(backend->state(), PlaybackBackend::State::Paused);

        switch (after) {
        case After::Nothing:
            break;
        case After::TurnOff:
        case After::TurnOn:
            profile.autoReleaseExclusiveDevice = after == After::TurnOn;
            output.applyProfile(profile);
            break;
        case After::StartBuffering:
            backend->setBuffering(true);
            break;
        }
        (void)nt::waitFor([&] { return !graph.profileSwitches.empty(); }, 2000);

        NT_COMPARE(!graph.profileSwitches.empty(), released);
        NT_COMPARE(output.profile().mode, std::string(released ? "shared" : "bit-perfect"));
    }
};

NT_MAIN(OutputReleaseTimer)

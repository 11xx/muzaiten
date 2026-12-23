#pragma once

// PipeWire snapshots for direct-device tests, served through
// AudioDeviceControl's tooling seam: no pw-dump or wpctl runs, and a profile
// switch is only recorded, so no real card is ever touched.

#include "native/EventLoop.h"
#include "native/Json.h"
#include "playback/AudioDeviceControl.h"

#include <chrono>
#include <functional>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace nt {

struct FakeCard {
    int pwId = 0;
    int cardIndex = 0;
    std::string stableId;
    std::string description;
    bool heldByPipeWire = true; // current profile is the audio one, not "off"
    bool hasSink = true;
};

class FakeAudioGraph final {
public:
    FakeAudioGraph()
    {
        previous_ = AudioDeviceControl::setTooling({
            [] { return true; },
            [this]() -> std::optional<std::string> {
                if (readDelayMs > 0) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(readDelayMs));
                }
                ++dumps;
                return snapshot().dump();
            },
            [this](int pwId, int profileIndex, std::string *) {
                profileSwitches.emplace_back(pwId, profileIndex);
                return true;
            },
            [this](muzaiten::native::AliveToken context, std::function<void(std::optional<std::string>)> done) {
                if (readDelayMs < 0) {
                    ++dumps;
                    done(snapshot().dump());
                    return;
                }
                // The graph as it is when the delayed answer arrives.
                auto &loop = muzaiten::native::EventLoop::requireCurrent();
                loop.scheduleAfter(std::chrono::milliseconds(readDelayMs),
                    [this, context = std::move(context), done = std::move(done)]() {
                        if (context.valid() && !context.alive()) {
                            return;
                        }
                        ++dumps;
                        done(snapshot().dump());
                    });
            },
        });
    }

    ~FakeAudioGraph()
    {
        AudioDeviceControl::setTooling(previous_);
    }

    FakeAudioGraph(const FakeAudioGraph &) = delete;
    FakeAudioGraph &operator=(const FakeAudioGraph &) = delete;

    [[nodiscard]] muzaiten::native::Json snapshot() const
    {
        using muzaiten::native::Json;
        Json objects = Json::array();
        for (const FakeCard &card : cards) {
            const std::string hw = "hw:" + std::to_string(card.cardIndex);
            const Json props = Json::object({
                {"device.api", "alsa"},
                {"api.alsa.path", hw},
                {"api.alsa.card", std::to_string(card.cardIndex)},
                {"device.name", card.stableId},
                {"device.description", card.description},
            });
            const Json profiles = Json::array({
                Json::object({
                    {"index", 0},
                    {"name", "off"},
                    {"available", "yes"},
                    {"priority", 0},
                }),
                Json::object({
                    {"index", 1},
                    {"name", "output:analog-stereo"},
                    {"available", "yes"},
                    {"priority", 100},
                }),
            });
            const int current = card.heldByPipeWire ? 1 : 0;
            const Json params = Json::object({
                {"Profile", Json::array({
                    Json::object({
                        {"index", current},
                        {"name", current == 0 ? "off" : "output:analog-stereo"},
                    }),
                })},
                {"EnumProfile", profiles},
            });
            objects.push_back(Json::object({
                {"id", card.pwId},
                {"type", "PipeWire:Interface:Device"},
                {"info", Json::object({
                    {"props", props},
                    {"params", params},
                })},
            }));
            if (card.hasSink) {
                objects.push_back(Json::object({
                    {"id", card.pwId + 1000},
                    {"type", "PipeWire:Interface:Node"},
                    {"info", Json::object({
                        {"props", Json::object({
                            {"media.class", "Audio/Sink"},
                            {"device.id", std::to_string(card.pwId)},
                            {"node.name", "alsa_output." + card.stableId},
                        })},
                    })},
                }));
            }
        }
        return objects;
    }

    std::vector<FakeCard> cards;
    std::vector<std::pair<int, int>> profileSwitches; // {PipeWire id, profile index}
    int dumps = 0;
    // How long PipeWire takes to answer: a blocking read waits this many
    // milliseconds and a non-blocking one answers that much later. Negative
    // answers at once.
    int readDelayMs = -1;

    // The tooling this fixture stands in for: the system's, outside other fixtures.
    [[nodiscard]] const AudioDeviceControl::Tooling &replaced() const noexcept { return previous_; }

private:
    AudioDeviceControl::Tooling previous_;
};

} // namespace nt

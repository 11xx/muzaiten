#pragma once

#include "native/EventLoop.h"
#include "native/JsonFwd.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

// Manual "takeover" of a sound card from the system audio server so a
// bit-perfect / direct ALSA stream can open it exclusively.
//
// Background: when PipeWire holds an ALSA card, opening the same `hw:N` device
// directly for bit-perfect output fails with an "internal data stream error":
// the kernel device is busy. The fix mirrors the long-standing `wptoggle`
// script: switch the card's PipeWire *profile* to "Off", which unbinds it from
// the graph and frees the device. PipeWire/WirePlumber remembers the card and
// re-routes automatically once a normal profile is restored, so we only need to
// implement the takeover (Off) and release (restore) halves here.
//
// PipeWire-only for now (via `pw-dump` + `wpctl`); PulseAudio / ALSA-direct
// behaviour can be added behind the same interface later.
namespace AudioDeviceControl {

struct DeviceState {
    int pwId = -1;                  // PipeWire global object id (for `wpctl set-profile`)
    int cardIndex = -1;             // ALSA card number (the N in hw:N)
    std::string hwPath;             // "hw:N", volatile, drifts across reboots
    std::string stableId;           // PipeWire `device.name`, stable across reboots
    std::string description;        // human label, e.g. "FiiO K5 Pro"
    int currentProfileIndex = -1;
    std::string currentProfileName; // "off" once released
    int offProfileIndex = -1;       // index of the "Off" profile (usually 0)
    int bestAudioProfileIndex = -1; // highest-priority available non-off profile

    // True while PipeWire still owns the card: a direct hw: stream will be
    // refused until it is taken over. Unknown ("off" profile not found) reads as
    // not-held so we never nag about a card we can't actually free.
    bool heldByPipeWire() const
    {
        return offProfileIndex >= 0 && currentProfileIndex != offProfileIndex;
    }
};

// How this namespace reaches PipeWire: a graph snapshot (pw-dump JSON) and a
// card profile switch (wpctl set-profile). Replaceable so tests run against
// fixtures and never switch a real card. dumpAsync answers once through its
// callback without blocking, unless the context object is destroyed first;
// tooling without it reads the graph with dump and answers at once.
struct Tooling {
    std::function<bool()> available;
    std::function<std::optional<std::string>()> dump;
    std::function<bool(int pwId, int profileIndex, std::string *error)> setProfile;
    std::function<void(muzaiten::native::AliveToken guard, std::function<void(std::optional<std::string>)> done)> dumpAsync = {};
};
// Install |tooling|; returns what it replaces.
Tooling setTooling(Tooling tooling);

// Whether the PipeWire tooling (pw-dump + wpctl) is present on this system.
bool toolingAvailable();

// One reading of PipeWire's graph, so several questions share one query.
// Empty when the graph could not be read.
struct Snapshot {
    Snapshot() = default;
    explicit Snapshot(muzaiten::native::Json objects);
    bool empty() const noexcept;
    std::shared_ptr<const muzaiten::native::Json> objects;
};

// Reuses a short-lived graph snapshot, including empty answers. A cache miss
// may block and belongs on the runtime thread.
Snapshot snapshot();
// Device-node, registry and profile changes invalidate both graph and resolver caches.
void invalidateSnapshot();
std::uint64_t snapshotRevision();
// Reads the graph without blocking the caller's thread and passes it to
// |done|, unless |guard| (when non-empty) expires first.
void readSnapshot(muzaiten::native::AliveToken guard, std::function<void(const Snapshot &)> done);

// Snapshot of every ALSA card PipeWire currently knows about.
std::vector<DeviceState> enumerate();
std::vector<DeviceState> enumerate(const Snapshot &graph);

// Look up the card backing a "hw:N" device string (as stored in a bit-perfect
// PlaybackProfile). Returns nullopt if no PipeWire card maps to it.
std::optional<DeviceState> findByHwPath(std::string_view hwPath);

// Look up a card by its stable id (PipeWire `device.name`). Used to recover the
// current hw:N for a remembered device after the index has drifted.
std::optional<DeviceState> findByStableId(std::string_view stableId);

// The card a direct selection refers to right now. A selection with a stable
// id names only the card that currently carries that id, wherever it is
// numbered; its saved hw path is a cache and never authority, since another
// card can take over that number. A selection without one (typed by hand, or
// saved before ids were recorded) is looked up by its hw path.
std::optional<DeviceState> findSelected(std::string_view stableId, std::string_view hwPath);
std::optional<DeviceState> findSelected(const Snapshot &graph, std::string_view stableId, std::string_view hwPath);

// What a direct profile may open now.
struct DirectTarget {
    enum class Status {
        Resolved,     // the stable id's card, at hwPath
        Manual,       // no stable id: hwPath is the saved device string itself
        Unavailable   // the stable id names no present card (or cannot be checked)
    };
    Status status = Status::Unavailable;
    std::string hwPath;
    std::string description;
};
DirectTarget resolveDirect(std::string_view stableId, std::string_view savedDevice);

// Release `dev` from PipeWire (switch to the Off profile) so a direct ALSA
// stream can open it. `error` is filled on failure.
bool takeOver(const DeviceState &dev, std::string *error = nullptr);

// Hand `dev` back to PipeWire. Restores `restoreProfileIndex` when >= 0 (e.g.
// the profile that was active before takeover); otherwise the card's best
// available audio profile.
bool release(const DeviceState &dev, int restoreProfileIndex = -1, std::string *error = nullptr);

// Return the PipeWire node.name for the card's Audio/Sink, or an empty string
// until that node exists. The name is also the PipeWire Pulse-server sink name,
// so a shared GStreamer sink can target this physical card explicitly instead
// of racing the current default sink after release().
std::string sinkNodeName(std::string_view hwPath);

// PipeWire global id of the card's current Audio/Sink, or -1 while no such
// node exists. A restored profile creates a new node id, so callers can tell a
// stale pre-release node from the sink that replaced it.
int sinkNodeId(std::string_view hwPath);
int sinkNodeId(const Snapshot &graph, std::string_view hwPath);

// Whether PipeWire has (re)created an Audio/Sink node for the card behind
// "hw:N". After release() the profile flips instantly but PipeWire needs a
// couple of seconds to rebuild the sink node and re-link any loopbacks, so
// this is the real "the card is usable again" signal to wait on before routing
// shared playback back to it. False if the card/tooling is absent.
bool sinkNodeReady(std::string_view hwPath);
bool sinkNodeReady(const Snapshot &graph, std::string_view hwPath);

} // namespace AudioDeviceControl

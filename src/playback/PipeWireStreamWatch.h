#pragma once

#include "native/EventLoop.h"
#include "native/Signal.h"

#include <cstdint>
#include <memory>
#include <string>
#include <string_view>

// Follows where one native PipeWire playback stream is linked: the sink its
// node feeds, as the graph's own link events report it, so a move made in a
// mixer is seen the moment it happens. It knows nothing else about the graph
// beyond sink names. Optional: without PipeWire support in the build, or
// without a reachable daemon, start() fails and nothing is reported.
class PipeWireStreamWatch final {
public:
    explicit PipeWireStreamWatch(muzaiten::native::EventLoop *loop = nullptr);
    ~PipeWireStreamWatch();

    PipeWireStreamWatch(const PipeWireStreamWatch &) = delete;
    PipeWireStreamWatch &operator=(const PipeWireStreamWatch &) = delete;

    [[nodiscard]] muzaiten::native::AliveToken aliveToken() const noexcept { return m_alive.token(); }

    // Whether the build can follow native streams at all.
    static bool supported();

    // Follow the stream whose node is named |nodeName|, across reconnects
    // under the same name. Returns false when PipeWire cannot be reached.
    bool start(std::string_view nodeName);
    void stop();
    bool running() const;

    // The sink the stream is linked to now, or empty (not linked, or moving).
    std::string linkedSink() const;
    // Move the live stream to |sinkName| the way a mixer does, through the
    // default metadata, without reopening it. False when the stream or the
    // sink is not known.
    bool moveTo(std::string_view sinkName);

    // Whether the sink that carried the stream is gone for good: its device
    // has left too, or it never had one, and other sinks remain for the stream.
    // A sink that only made way for another one of its device is not lost.
    bool linkedSinkLost() const;

    muzaiten::native::Signal<const std::string &> linkedSinkChanged;
    // The sink that carried the stream left the graph. Its device leaves in the
    // same moment but in no fixed order, so ask linkedSinkLost() a little later.
    muzaiten::native::Signal<> linkedSinkRemoved;

private:
    struct Impl;
    muzaiten::native::EventLoop *m_loop = nullptr;
    muzaiten::native::AliveGuard m_alive;
    std::unique_ptr<Impl> d;
    // The current run, bumped by every start() and stop(). A report queued by
    // a run that has since ended is dropped on delivery, so a stopped or
    // replaced run never speaks for the current one.
    std::uint64_t m_run = 0;
};

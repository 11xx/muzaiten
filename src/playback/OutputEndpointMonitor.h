#pragma once

#include "native/EventLoop.h"
#include "native/Signal.h"
#include "playback/PlaybackBackend.h"

#include <cstdint>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

using GstDeviceProvider = struct _GstDeviceProvider;

// The playback endpoints of a shared transport, kept current from the sound
// server's own device events. It watches sinks only, through the GStreamer
// device provider matching the transport, so the names it reports are the ones
// that transport's sink accepts as a target, virtual sinks included.
class OutputEndpointMonitor final {
public:
    explicit OutputEndpointMonitor(muzaiten::native::EventLoop *loop = nullptr);
    ~OutputEndpointMonitor();

    OutputEndpointMonitor(const OutputEndpointMonitor &) = delete;
    OutputEndpointMonitor &operator=(const OutputEndpointMonitor &) = delete;

    [[nodiscard]] muzaiten::native::AliveToken aliveToken() const noexcept { return m_alive.token(); }

    // The device provider serving a sink factory ("pulsesink" or
    // "pipewiresink"), or empty for sinks without addressable endpoints.
    static std::string providerFor(std::string_view sinkFactory);
    // One-off listing without keeping a connection to the server.
    static std::vector<OutputEndpoint> probe(std::string_view sinkFactory);

    // Start watching for |sinkFactory|; the endpoint list is complete when
    // this returns. Returns false when no provider serves that factory.
    bool start(std::string_view sinkFactory);
    void stop();
    bool running() const { return m_provider != nullptr; }

    bool contains(std::string_view name) const { return m_endpoints.contains(std::string(name)); }
    std::string label(std::string_view name) const
    {
        const auto it = m_endpoints.find(std::string(name));
        return it != m_endpoints.end() ? it->second : std::string{};
    }
    std::vector<OutputEndpoint> endpoints() const;

    muzaiten::native::Signal<const std::string &> endpointAdded;
    muzaiten::native::Signal<const std::string &> endpointRemoved;

private:
    void add(const std::string &name, const std::string &label);
    void remove(const std::string &name);

    muzaiten::native::EventLoop *m_loop = nullptr;
    muzaiten::native::AliveGuard m_alive;
    GstDeviceProvider *m_provider = nullptr;
    std::unordered_map<std::string, std::string> m_endpoints;
    // The current run, bumped by every start() and stop(). A device event
    // queued by a provider run that has since ended is dropped on delivery,
    // so it cannot change a newer run's list.
    std::uint64_t m_run = 0;
};

#pragma once

#include <cstdint>
#include <functional>
#include <memory>

using GstElement = struct _GstElement;
using GstBus = struct _GstBus;
using GstPad = struct _GstPad;

// Per-open observers retain their attempt across GStreamer streaming callbacks.
class GstPlaybackTiming {
    struct Observation;

public:
    // Thread-safe handle that outlives GstPlaybackTiming safely; calls after
    // GstPlaybackTiming destruction become no-ops once closed.
    class Handle {
    public:
        Handle() = default;
        explicit operator bool() const { return static_cast<bool>(m_observation); }
        void markSourceHeaders(bool ok = true, const char *reason = nullptr) const;
        void markSourceFirstBuffer(bool ok = true) const;
        void markStage(const char *stage, bool ok = true, const char *reason = nullptr) const;

    private:
        friend class GstPlaybackTiming;
        explicit Handle(std::shared_ptr<Observation> obs) : m_observation(std::move(obs)) {}
        std::shared_ptr<Observation> m_observation;
    };

    GstPlaybackTiming(std::uint64_t attempt, GstElement *pipeline, GstElement *sink, bool network,
                      std::function<void(std::uint64_t)> rendered = {});
    ~GstPlaybackTiming();
    GstPlaybackTiming(const GstPlaybackTiming &) = delete;
    GstPlaybackTiming &operator=(const GstPlaybackTiming &) = delete;

    static void afterRendered(GstPad *pad, std::function<void()> rendered);
    Handle handle() const { return Handle(m_observation); }
    void markSourceHeaders(bool ok = true, const char *reason = nullptr);
    void markSourceFirstBuffer(bool ok = true);
    void setPlayingRequested(bool playing);
    void markStage(const char *stage, bool ok = true, const char *reason = nullptr);
    void close(const char *reason = nullptr);

private:
    std::shared_ptr<Observation> m_observation;
    GstBus *m_bus;
    GstPad *m_sinkPad;
    unsigned long m_sinkProbe = 0;
    unsigned long m_message = 0;
    unsigned long m_sourceSetup = 0;
};

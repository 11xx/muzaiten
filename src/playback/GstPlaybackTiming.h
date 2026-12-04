#pragma once

#include <QtGlobal>
#include <memory>

using GstElement = struct _GstElement;
using GstBus = struct _GstBus;
using GstPad = struct _GstPad;

// Per-open observers retain their attempt across GStreamer streaming callbacks.
class GstPlaybackTiming {
public:
    GstPlaybackTiming(quint64 attempt, GstElement *pipeline, GstElement *sink, bool network);
    ~GstPlaybackTiming();
    GstPlaybackTiming(const GstPlaybackTiming &) = delete;
    GstPlaybackTiming &operator=(const GstPlaybackTiming &) = delete;

private:
    struct Observation;
    std::shared_ptr<Observation> m_observation;
    GstBus *m_bus;
    GstPad *m_sinkPad;
    unsigned long m_sinkProbe = 0;
    unsigned long m_message = 0;
    unsigned long m_sourceSetup = 0;
};

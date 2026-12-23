#pragma once

#include "playback/PlaybackBackend.h"

#include <atomic>
#include <cstdint>
#include <memory>

using GstBuffer = struct _GstBuffer;
using GstEvent = struct _GstEvent;
using GstPad = struct _GstPad;
using GstSegment = struct _GstSegment;

// Each playback graph has one serialized sink pad and one runtime reader.
// Both threads can invalidate a generation without waiting for the other.
class GstPlaybackAnalysis final {
public:
    GstPlaybackAnalysis();
    ~GstPlaybackAnalysis();

    // Runtime thread.
    PlaybackBackend::AudioAnalysis poll();
    void suspend();

    // Serialized sink pad.
    void event(GstEvent *event);
    void observe(GstPad *pad, const GstSegment &segment, GstBuffer *buffer);

private:
    struct Analyzer;
    std::unique_ptr<Analyzer> m_analyzer;
    std::atomic<std::int64_t> m_until{0};
    std::atomic<std::uint64_t> m_generation{1};
};

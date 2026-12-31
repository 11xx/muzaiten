#pragma once

using GstElement = struct _GstElement;

// Makes GStreamer's pipewiresink with its buffer pool ready before its stream
// connects, and until the stream is closed. PipeWire's thread waits for that
// pool, with the lock that every other PipeWire call needs, but the plain sink
// activates it only when it renders for the first time. A paused song never gets
// there, one that is stopped while it starts may not, and a stream that is
// linked very fast makes its own start wait for ever.
// Its open stream takes the format it was opened with and no other.
// Returns null when the plugin is not installed.
GstElement *makePipeWireSink();

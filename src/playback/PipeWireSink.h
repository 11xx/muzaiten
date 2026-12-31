#pragma once

using GstElement = struct _GstElement;

// Makes GStreamer's pipewiresink with its buffer pool active whenever its
// stream can be linked. PipeWire's thread waits for that pool, with the lock
// that every other PipeWire call needs, but the plain sink activates it only
// when it renders for the first time. A paused song never gets there, and
// neither does one that is stopped while it starts.
// Returns null when the plugin is not installed.
GstElement *makePipeWireSink();

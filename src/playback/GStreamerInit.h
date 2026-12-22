#pragma once

#include "native/EventLoop.h"

#include <functional>

// GStreamer's first initialization can rebuild the plugin registry, which
// takes seconds on a cold cache. The desktop runtime starts it on a detached
// thread and builds its services once it has finished, so work queued to the
// runtime in the meantime, such as a quit, is not held behind the scan.
namespace GStreamerInit {

// Starts initialization once per process. Later calls do nothing.
void begin();

// Initializes GStreamer synchronously if not yet ready, or joins an in-flight
// begin() call. Safe to call repeatedly from any thread.
void ensureInitialized();

bool isReady();

// Starts initialization if needed. Called on `loop`'s thread, it calls `ready`
// at once when GStreamer is initialized, otherwise posts it onto `loop` once
// ready while `guard` is alive.
void whenReady(muzaiten::native::EventLoop &loop, muzaiten::native::AliveToken guard, std::function<void()> ready);

} // namespace GStreamerInit

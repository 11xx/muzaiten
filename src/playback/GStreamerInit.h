#pragma once

#include <functional>

class QObject;

// GStreamer's first initialization can rebuild the plugin registry, which
// takes seconds on a cold cache. The desktop runtime starts it on a detached
// thread and builds its services once it has finished, so work queued to the
// runtime in the meantime, such as a quit, is not held behind the scan.
namespace GStreamerInit {

// Starts initialization once per process. Later calls do nothing.
void begin();

bool isReady();

// Starts initialization if needed. Called on the thread of `context`, it
// calls `ready` at once when GStreamer is initialized, otherwise later on that
// thread. Nothing is called once `context` has been destroyed.
void whenReady(QObject *context, std::function<void()> ready);

} // namespace GStreamerInit

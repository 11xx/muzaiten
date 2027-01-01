#pragma once

#include <chrono>

// A GStreamer source for local files that never waits for storage on the thread
// that changes the pipeline's state.
//
// GStreamer's own filesrc opens the file while the pipeline starts, and a read
// it has begun cannot be interrupted. A disk that has to spin up, or a network
// share that is gone, then holds whoever starts, pauses, seeks or stops. This
// source opens and reads on a thread of its own. Starting it only starts that
// thread, and a flush ends the wait for a read at once. A system call that never
// returns costs that thread and nothing else.
typedef struct _GstElement GstElement;
typedef struct _GstObject GstObject;

namespace muzaiten::StorageSource {

// Makes playbin choose this source for file: addresses. Call it after
// GStreamer is initialised. Later calls do nothing.
void registerElement();

// Whether an element is this source.
bool isSource(const GstObject *object);

// How long the source has waited for storage to answer, or zero.
std::chrono::milliseconds waited(GstElement *source);

}

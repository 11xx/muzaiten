#include "playback/GStreamerInit.h"

#include "core/StartupTiming.h"

#include <QFuture>
#include <QFutureWatcher>
#include <QObject>
#include <QPromise>

#include <gst/gst.h>

#include <atomic>
#include <mutex>
#include <system_error>
#include <thread>

#include <pthread.h>

namespace GStreamerInit {
namespace {

struct State {
    std::once_flag once;
    std::atomic<bool> ready{false};
    QPromise<void> promise;
    QFuture<void> future;
};

// Never destroyed: process exit does not wait for a registry scan, so the
// initializing thread can outlive every event loop that waited for it.
State &state()
{
    static auto *instance = new State;
    return *instance;
}

void initialize(State &s)
{
    StartupTiming::mark("gst_init_start");
    gst_init(nullptr, nullptr);
    StartupTiming::mark("gst_init_done");
    s.ready.store(true, std::memory_order_release);
    s.promise.finish();
}

} // namespace

void begin()
{
    auto &s = state();
    std::call_once(s.once, [&s] {
        s.future = s.promise.future();
        s.promise.start();
        StartupTiming::mark("gst_init_thread_start");
        try {
            std::thread([&s] {
                pthread_setname_np(pthread_self(), "gst-init");
                initialize(s);
            }).detach();
        } catch (const std::system_error &) {
            initialize(s);
        }
    });
}

void ensureInitialized()
{
    auto &s = state();
    if (s.ready.load(std::memory_order_acquire)) {
        return;
    }
    std::call_once(s.once, [&s] {
        s.future = s.promise.future();
        s.promise.start();
        initialize(s);
    });
    if (!s.ready.load(std::memory_order_acquire)) {
        s.future.waitForFinished();
    }
}

bool isReady()
{
    return state().ready.load(std::memory_order_acquire);
}

void whenReady(QObject *context, std::function<void()> ready)
{
    begin();
    if (isReady()) {
        ready();
        return;
    }
    // The watcher belongs to the context, so its destruction disconnects
    // the pending notification.
    auto *watcher = new QFutureWatcher<void>(context);
    QObject::connect(watcher, &QFutureWatcherBase::finished, context, [watcher, ready = std::move(ready)] {
        watcher->deleteLater();
        ready();
    });
    watcher->setFuture(state().future);
}

} // namespace GStreamerInit

#include "playback/GStreamerInit.h"

#include "core/StartupTiming.h"

#include <gst/gst.h>

#include <atomic>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include <pthread.h>

namespace GStreamerInit {
namespace {

struct Waiter {
    muzaiten::native::EventLoop *loop = nullptr;
    muzaiten::native::AliveToken guard;
    std::function<void()> callback;
};

struct State {
    std::once_flag once;
    std::atomic<bool> ready{false};
    std::mutex mutex;
    std::condition_variable cv;
    std::vector<Waiter> waiters;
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
    std::vector<Waiter> pending;
    {
        std::scoped_lock lock(s.mutex);
        s.ready.store(true, std::memory_order_release);
        pending = std::move(s.waiters);
    }
    s.cv.notify_all();
    for (auto &waiter : pending) {
        if (waiter.loop != nullptr && waiter.guard.alive() && waiter.callback) {
            muzaiten::native::postGuarded(*waiter.loop, std::move(waiter.guard), std::move(waiter.callback));
        }
    }
}

} // namespace

void begin()
{
    auto &s = state();
    std::call_once(s.once, [&s] {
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
    std::call_once(s.once, [&s] { initialize(s); });
    if (!s.ready.load(std::memory_order_acquire)) {
        std::unique_lock lock(s.mutex);
        s.cv.wait(lock, [&s] { return s.ready.load(std::memory_order_acquire); });
    }
}

bool isReady()
{
    return state().ready.load(std::memory_order_acquire);
}

void whenReady(muzaiten::native::EventLoop &loop, muzaiten::native::AliveToken guard, std::function<void()> ready)
{
    begin();
    auto &s = state();
    if (s.ready.load(std::memory_order_acquire)) {
        if (guard.alive() && ready) ready();
        return;
    }
    if (!guard.alive()) {
        return;
    }
    {
        std::scoped_lock lock(s.mutex);
        if (!s.ready.load(std::memory_order_acquire)) {
            s.waiters.push_back(Waiter{&loop, std::move(guard), std::move(ready)});
            return;
        }
    }
    if (guard.alive() && ready) ready();
}

} // namespace GStreamerInit

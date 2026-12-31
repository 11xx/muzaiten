#include "playback/GStreamerInit.h"

#include "core/StartupTiming.h"
#include "native/Fs.h"
#include "playback/StorageSource.h"

#include <gst/gst.h>

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include <pthread.h>
#include <sys/utsname.h>

namespace GStreamerInit {
namespace {

// Restrict GStreamer's plugin scan to core, standard audio/streaming packages,
// PipeWire, and audio/delivery plugins from gst-plugins-bad and gst-plugins-rs.
// Skipping unrelated scanners (such as LV2/LADSPA studio suites, Vulkan, and
// video/camera plugins) keeps cold registry builds fast while preserving full
// audio format, DSD, ReplayGain, HTTP, and adaptive-rejection coverage.
constexpr const char *kAudioPluginWhitelist =
    "gstreamer:gst-plugins-base:gst-plugins-good:gst-plugins-ugly:gst-libav:"
    "pipewire:"
    "adpcmdec:aiff:audiobuffersplit:audiomixmatrix:bs2b:curl:dash:dtsdec:"
    "faad:fdkaac:fluidsynthmidi:gme:gsm:hls:id3tag:lc3:midi:modplug:"
    "mpegpsdemux:mpegtsdemux:musepack:openmpt:opusparse:sbc:smoothstreaming:"
    "sndfile:wildmidi:"
    "claxon:lewton";

std::filesystem::path privateRegistryDirectory()
{
    if (const char *stateRoot = std::getenv("MUZAITEN_STATE_ROOT");
        stateRoot != nullptr && stateRoot[0] != '\0') {
        return std::filesystem::path(stateRoot) / "cache" / "gstreamer-1.0";
    }
    if (const char *devState = std::getenv("MUZAITEN_DEV_STATE");
        devState != nullptr && devState[0] != '\0' && std::strcmp(devState, "0") != 0) {
        std::error_code ec;
        const auto cwd = std::filesystem::current_path(ec);
        if (!ec && !cwd.empty()) {
            return cwd / "dev-state" / "cache" / "gstreamer-1.0";
        }
    }
    const auto cacheHome = muzaiten::native::xdgCacheHome();
    if (cacheHome.empty()) {
        return {};
    }
    return cacheHome / "muzaiten" / "gstreamer-1.0";
}

void configurePluginEnvironment()
{
    // Respect any caller-provided whitelist (including an explicit empty value
    // that disables filtering).
    if (std::getenv("GST_PLUGIN_LOADING_WHITELIST") != nullptr) {
        return;
    }

    // Store the filtered registry in a muzaiten-private cache file so it never
    // overwrites the user's shared ~/.cache/gstreamer-1.0 registry.
    const char *existingRegistry = std::getenv("GST_REGISTRY_1_0");
    const char *legacyRegistry = std::getenv("GST_REGISTRY");
    if ((existingRegistry == nullptr || existingRegistry[0] == '\0')
        && (legacyRegistry == nullptr || legacyRegistry[0] == '\0')) {
        const auto registryDir = privateRegistryDirectory();
        if (!registryDir.empty()) {
            (void)muzaiten::native::ensureDir(registryDir, 0700);
            std::string filename = "registry.bin";
            struct utsname uts{};
            if (::uname(&uts) == 0 && uts.machine[0] != '\0') {
                filename = std::string("registry.") + uts.machine + ".bin";
            }
            const auto registryPath = registryDir / filename;
            ::setenv("GST_REGISTRY_1_0", registryPath.c_str(), 0);
        }
    }

    ::setenv("GST_PLUGIN_LOADING_WHITELIST", kAudioPluginWhitelist, 0);
}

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
    muzaiten::StorageSource::registerElement();
    StartupTiming::mark("gst_init_done");
    std::scoped_lock lock(s.mutex);
    s.ready.store(true, std::memory_order_release);
    s.cv.notify_all();
    for (auto &waiter : s.waiters) {
        if (waiter.loop != nullptr && waiter.guard.alive() && waiter.callback) {
            muzaiten::native::postGuarded(*waiter.loop, std::move(waiter.guard), std::move(waiter.callback));
        }
    }
    s.waiters.clear();
}

} // namespace

void cancelWait(muzaiten::native::AliveToken guard)
{
    auto &s = state();
    std::scoped_lock lock(s.mutex);
    std::erase_if(s.waiters, [&](const Waiter &w) { return w.guard.identity() == guard.identity(); });
}

void begin()
{
    auto &s = state();
    std::call_once(s.once, [&s] {
        configurePluginEnvironment();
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
        configurePluginEnvironment();
        initialize(s);
    });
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

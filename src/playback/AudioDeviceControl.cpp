#include "playback/AudioDeviceControl.h"

#include "core/ThreadGuard.h"
#include "native/Json.h"
#include "native/Process.h"
#include "native/ThreadPool.h"
#include "native/Utf8.h"

#include <atomic>
#include <charconv>
#include <chrono>
#include <cstdlib>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <sys/stat.h>
#include <unistd.h>

namespace AudioDeviceControl {

namespace {

constexpr int kProcessTimeoutMs = 3000;
constexpr auto kGraphLifetime = std::chrono::milliseconds(750);

struct GraphCache {
    std::mutex mutex;
    Snapshot graph;
    bool valid = false;
    std::uint64_t revision = 0;
    std::chrono::steady_clock::time_point expires;
};

GraphCache &graphCache()
{
    static GraphCache cache;
    return cache;
}

std::optional<Snapshot> cachedSnapshot()
{
    auto &cache = graphCache();
    const std::scoped_lock lock(cache.mutex);
    if (cache.valid && std::chrono::steady_clock::now() < cache.expires)
        return cache.graph;
    return std::nullopt;
}

void cacheSnapshot(const Snapshot &graph, std::uint64_t revision)
{
    auto &cache = graphCache();
    const std::scoped_lock lock(cache.mutex);
    if (cache.revision == revision) {
        cache.graph = graph;
        cache.valid = true;
        cache.expires = std::chrono::steady_clock::now() + kGraphLifetime;
    }
}

bool hasExecutableInPath(std::string_view executable)
{
    if (executable.empty()) {
        return false;
    }
    if (executable.find('/') != std::string_view::npos) {
        const std::string path(executable);
        struct stat st{};
        return ::stat(path.c_str(), &st) == 0 && !S_ISDIR(st.st_mode) && ::access(path.c_str(), X_OK) == 0;
    }
    const char *envPath = std::getenv("PATH");
    const std::string_view pathEnv = (envPath != nullptr && envPath[0] != '\0')
        ? std::string_view(envPath)
        : std::string_view("/usr/bin:/bin");
    std::size_t start = 0;
    while (start <= pathEnv.size()) {
        const std::size_t colon = pathEnv.find(':', start);
        const std::string_view dir = (colon == std::string_view::npos)
            ? pathEnv.substr(start)
            : pathEnv.substr(start, colon - start);
        std::string candidate;
        if (dir.empty()) {
            candidate = "./";
            candidate.append(executable);
        } else {
            candidate.assign(dir);
            if (candidate.back() != '/') {
                candidate.push_back('/');
            }
            candidate.append(executable);
        }
        struct stat st{};
        if (::stat(candidate.c_str(), &st) == 0 && !S_ISDIR(st.st_mode) && ::access(candidate.c_str(), X_OK) == 0) {
            return true;
        }
        if (colon == std::string_view::npos) {
            break;
        }
        start = colon + 1;
    }
    return false;
}

// pw-dump stores numeric props as JSON strings ("3"); accept either form.
int propToInt(const muzaiten::native::Json &value, int fallback = -1)
{
    if (value.is_number())
        return static_cast<int>(value.get<double>());
    if (value.is_string()) {
        const std::string &s = value.get_ref<const std::string &>();
        const std::string_view sv = muzaiten::native::trim(s);
        int n = 0;
        const auto res = std::from_chars(sv.data(), sv.data() + sv.size(), n);
        return (res.ec == std::errc{} && res.ptr == sv.data() + sv.size()) ? n : fallback;
    }
    return fallback;
}

// Run a short-lived helper and capture stdout. Returns false (with *error set)
// on missing binary, timeout, or non-zero exit.
bool run(std::string_view program, const std::vector<std::string> &args, std::string *out, std::string *error)
{
    MUZAITEN_ASSERT_NOT_GUI("AudioDeviceControl::run");
    const std::string progUtf8(program);
    if (!hasExecutableInPath(progUtf8)) {
        if (error != nullptr)
            *error = progUtf8 + " is not installed";
        return false;
    }

    muzaiten::native::ProcessSpec spec;
    spec.executable = progUtf8;
    spec.args = args;
    const auto result = muzaiten::native::runSync(spec, std::chrono::milliseconds(kProcessTimeoutMs));
    if (result.timedOut) {
        if (error != nullptr)
            *error = progUtf8 + " timed out";
        return false;
    }
    if (!result.ok()) {
        if (error != nullptr) {
            const std::string_view trimmed = muzaiten::native::trim(result.stderrData);
            *error = trimmed.empty() ? (progUtf8 + " failed") : std::string(trimmed);
        }
        return false;
    }
    if (out != nullptr) {
        *out = result.stdoutData;
    }
    return true;
}

const muzaiten::native::Json &emptyObject()
{
    static const muzaiten::native::Json obj = muzaiten::native::Json::object();
    return obj;
}

const muzaiten::native::Json &emptyArray()
{
    static const muzaiten::native::Json arr = muzaiten::native::Json::array();
    return arr;
}

const muzaiten::native::Json &fieldObject(const muzaiten::native::Json &obj, std::string_view key)
{
    const auto *v = muzaiten::native::getObject(obj, key);
    return v != nullptr ? *v : emptyObject();
}

const muzaiten::native::Json &fieldArray(const muzaiten::native::Json &obj, std::string_view key)
{
    const auto *v = muzaiten::native::getArray(obj, key);
    return v != nullptr ? *v : emptyArray();
}

// Parse one pw-dump Device object into a DeviceState. Returns nullopt for
// non-ALSA devices or entries without a hw: path.
std::optional<DeviceState> parseDevice(const muzaiten::native::Json &obj)
{
    using muzaiten::native::Json;
    if (!obj.is_object() || muzaiten::native::getString(obj, "type") != "PipeWire:Interface:Device")
        return std::nullopt;

    const Json &info = fieldObject(obj, "info");
    const Json &props = fieldObject(info, "props");
    if (muzaiten::native::getString(props, "device.api") != "alsa")
        return std::nullopt;

    const std::string hwPath = muzaiten::native::getString(props, "api.alsa.path");
    if (hwPath.empty())
        return std::nullopt;

    DeviceState dev;
    dev.pwId        = propToInt(muzaiten::native::getValue(obj, "id"));
    dev.cardIndex   = propToInt(muzaiten::native::getValue(props, "api.alsa.card"));
    dev.hwPath      = hwPath;
    dev.stableId    = muzaiten::native::getString(props, "device.name");
    dev.description = muzaiten::native::getString(props, "device.description");
    if (dev.description.empty())
        dev.description = muzaiten::native::getString(props, "device.nick");
    if (dev.description.empty())
        dev.description = hwPath;

    const Json &params = fieldObject(info, "params");

    // The active profile is reported as a single-element Profile array.
    const Json &profile = fieldArray(params, "Profile");
    if (!profile.empty() && profile.front().is_object()) {
        const Json &cur = profile.front();
        dev.currentProfileIndex = propToInt(muzaiten::native::getValue(cur, "index"));
        dev.currentProfileName  = muzaiten::native::getString(cur, "name");
    }

    // EnumProfile lists every selectable profile; pick out "off" and the
    // highest-priority available audio profile for restore.
    int bestPriority = -1;
    for (const Json &p : fieldArray(params, "EnumProfile")) {
        if (!p.is_object())
            continue;
        const int index = propToInt(muzaiten::native::getValue(p, "index"));
        const std::string name = muzaiten::native::getString(p, "name");
        if (name == "off") {
            dev.offProfileIndex = index;
            continue;
        }
        // "available" is the string "yes"/"no"/"unknown"; treat anything but a
        // hard "no" as a restore candidate.
        if (muzaiten::native::getString(p, "available") == "no")
            continue;
        const int priority = propToInt(muzaiten::native::getValue(p, "priority"), 0);
        if (priority > bestPriority) {
            bestPriority = priority;
            dev.bestAudioProfileIndex = index;
        }
    }

    return dev;
}

// pw-dump without waiting for it: the answer arrives through |done| once the
// process exits, fails or times out, unless |guard| (when non-empty) expires first.
void dumpWithoutBlocking(muzaiten::native::AliveToken guard, std::function<void(std::optional<std::string>)> done)
{
    if (!hasExecutableInPath("pw-dump")) {
        done(std::nullopt);
        return;
    }
    const bool hasGuard = !guard.isEmpty();
    auto *callerLoop = &muzaiten::native::EventLoop::requireCurrent();
    auto answer = std::make_shared<std::function<void(std::optional<std::string>)>>(std::move(done));

    muzaiten::native::ThreadPool::global().submitDetached([callerLoop, guard, hasGuard, answer]() {
        muzaiten::native::ProcessSpec spec;
        spec.executable = "pw-dump";
        const auto res = muzaiten::native::runSync(
            spec,
            std::chrono::milliseconds(kProcessTimeoutMs),
            {},
            16 * 1024 * 1024,
            [guard, hasGuard]() { return hasGuard && !guard.alive(); });

        std::optional<std::string> payload;
        if (res.ok() && (!hasGuard || guard.alive())) {
            payload = res.stdoutData;
        }

        if (hasGuard) {
            if (!guard.alive()) {
                return;
            }
            muzaiten::native::postGuarded(*callerLoop, guard,
                [answer, payload = std::move(payload)]() mutable {
                    const auto callback = std::exchange(*answer, {});
                    if (callback) {
                        callback(std::move(payload));
                    }
                });
        } else {
            callerLoop->post([answer, payload = std::move(payload)]() mutable {
                const auto callback = std::exchange(*answer, {});
                if (callback) {
                    callback(std::move(payload));
                }
            });
        }
    });
}

Tooling systemTooling()
{
    return {
        [] {
            return hasExecutableInPath("pw-dump") && hasExecutableInPath("wpctl");
        },
        []() -> std::optional<std::string> {
            std::string out;
            if (!run("pw-dump", {}, &out, nullptr))
                return std::nullopt;
            return out;
        },
        [](int pwId, int profileIndex, std::string *error) {
            return run("wpctl",
                       {"set-profile", std::to_string(pwId), std::to_string(profileIndex)},
                       nullptr, error);
        },
        dumpWithoutBlocking,
    };
}

std::mutex &toolingMutex()
{
    static std::mutex mutex;
    return mutex;
}

Tooling &toolingStorage()
{
    static Tooling current = systemTooling();
    return current;
}

Tooling currentTooling()
{
    const std::scoped_lock lock(toolingMutex());
    return toolingStorage();
}

Snapshot parseSnapshot(const std::optional<std::string> &out)
{
    if (!out)
        return {};
    auto parsed = muzaiten::native::parseJson(*out);
    return Snapshot((parsed && parsed->is_array()) ? std::move(*parsed) : muzaiten::native::Json::array());
}

bool setProfile(const DeviceState &dev, const std::function<int(const DeviceState &)> &selectProfile,
                std::string_view missingProfileError, std::string *error)
{
    if (dev.pwId < 0) {
        if (error != nullptr)
            *error = "Device or profile is unknown";
        return false;
    }
    // Cached graph ids are unsuitable authority for a hardware-changing action.
    invalidateSnapshot();
    const auto current = findSelected(snapshot(), dev.stableId, dev.hwPath);
    if (!current || (dev.stableId.empty() && current->pwId != dev.pwId)) {
        if (error != nullptr)
            *error = "The selected audio device is no longer available";
        return false;
    }
    const int profileIndex = selectProfile(*current);
    if (profileIndex < 0) {
        if (error != nullptr)
            *error = std::string(missingProfileError);
        return false;
    }
    const bool changed = currentTooling().setProfile(current->pwId, profileIndex, error);
    if (changed)
        invalidateSnapshot();
    return changed;
}

struct SinkNode {
    int id = -1;
    std::string name;
};

std::optional<SinkNode> findSinkNode(const Snapshot &graph, std::string_view hwPath)
{
    using muzaiten::native::Json;
    if (hwPath.empty() || !graph.objects || !graph.objects->is_array())
        return std::nullopt;
    const Json &arr = *graph.objects;

    int deviceId = -1;
    for (const Json &value : arr) {
        if (auto dev = parseDevice(value); dev && dev->hwPath == hwPath) {
            deviceId = dev->pwId;
            break;
        }
    }
    if (deviceId < 0)
        return std::nullopt;

    for (const Json &obj : arr) {
        if (!obj.is_object())
            continue;
        if (muzaiten::native::getString(obj, "type") != "PipeWire:Interface:Node")
            continue;
        const Json &props = fieldObject(fieldObject(obj, "info"), "props");
        if (muzaiten::native::getString(props, "media.class") == "Audio/Sink"
            && propToInt(muzaiten::native::getValue(props, "device.id"), -1) == deviceId) {
            return SinkNode{propToInt(muzaiten::native::getValue(obj, "id")),
                            muzaiten::native::getString(props, "node.name")};
        }
    }
    return std::nullopt;
}

} // namespace

Snapshot::Snapshot(muzaiten::native::Json parsedObjects)
    : objects(std::make_shared<const muzaiten::native::Json>(std::move(parsedObjects)))
{
}

bool Snapshot::empty() const noexcept
{
    return !objects || objects->empty();
}

Tooling setTooling(Tooling replacement)
{
    invalidateSnapshot();
    const std::scoped_lock lock(toolingMutex());
    return std::exchange(toolingStorage(), std::move(replacement));
}

bool toolingAvailable()
{
    return currentTooling().available();
}

void invalidateSnapshot()
{
    auto &cache = graphCache();
    const std::scoped_lock lock(cache.mutex);
    cache.valid = false;
    ++cache.revision;
}

std::uint64_t snapshotRevision()
{
    auto &cache = graphCache();
    const std::scoped_lock lock(cache.mutex);
    return cache.revision;
}

Snapshot snapshot()
{
    MUZAITEN_ASSERT_NOT_GUI("AudioDeviceControl::snapshot");
    const std::uint64_t revision = snapshotRevision();
    if (const auto graph = cachedSnapshot())
        return *graph;
    const Snapshot graph = parseSnapshot(currentTooling().dump());
    cacheSnapshot(graph, revision);
    return graph;
}

void readSnapshot(muzaiten::native::AliveToken guard, std::function<void(const Snapshot &)> done)
{
    const std::uint64_t revision = snapshotRevision();
    if (const auto graph = cachedSnapshot()) {
        auto &loop = muzaiten::native::EventLoop::requireCurrent();
        if (!guard.isEmpty()) {
            muzaiten::native::postGuarded(loop, guard, [graph = *graph, done = std::move(done)]() { done(graph); });
        } else {
            loop.post([graph = *graph, done = std::move(done)]() { done(graph); });
        }
        return;
    }
    const Tooling current = currentTooling();
    if (!current.dumpAsync) {
        done(snapshot());
        return;
    }
    const bool hasGuard = !guard.isEmpty();
    current.dumpAsync(guard, [guard, hasGuard, revision, done = std::move(done)](std::optional<std::string> out) {
        const Snapshot graph = parseSnapshot(out);
        cacheSnapshot(graph, revision);
        if (!hasGuard || guard.alive())
            done(graph);
    });
}

std::vector<DeviceState> enumerate(const Snapshot &graph)
{
    std::vector<DeviceState> devices;
    if (!graph.objects || !graph.objects->is_array())
        return devices;
    for (const muzaiten::native::Json &value : *graph.objects) {
        if (auto dev = parseDevice(value))
            devices.push_back(std::move(*dev));
    }
    return devices;
}

std::vector<DeviceState> enumerate()
{
    return enumerate(snapshot());
}

std::optional<DeviceState> findByHwPath(std::string_view hwPath)
{
    if (hwPath.empty())
        return std::nullopt;
    return findSelected(snapshot(), {}, hwPath);
}

std::optional<DeviceState> findByStableId(std::string_view stableId)
{
    if (stableId.empty())
        return std::nullopt;
    return findSelected(snapshot(), stableId, {});
}

std::optional<DeviceState> findSelected(std::string_view stableId, std::string_view hwPath)
{
    return stableId.empty() ? findByHwPath(hwPath) : findByStableId(stableId);
}

std::optional<DeviceState> findSelected(const Snapshot &graph, std::string_view stableId, std::string_view hwPath)
{
    if (stableId.empty() && hwPath.empty())
        return std::nullopt;
    for (const DeviceState &dev : enumerate(graph)) {
        if (stableId.empty() ? dev.hwPath == hwPath : dev.stableId == stableId)
            return dev;
    }
    return std::nullopt;
}

DirectTarget resolveDirect(std::string_view stableId, std::string_view savedDevice)
{
    DirectTarget target;
    if (stableId.empty()) {
        target.status = savedDevice.empty() ? DirectTarget::Status::Unavailable : DirectTarget::Status::Manual;
        target.hwPath = std::string(savedDevice);
        target.description = std::string(savedDevice);
        return target;
    }
    if (const auto dev = findByStableId(stableId); dev && !dev->hwPath.empty()) {
        target.status = DirectTarget::Status::Resolved;
        target.hwPath = dev->hwPath;
        target.description = dev->description;
    }
    return target;
}

bool takeOver(const DeviceState &dev, std::string *error)
{
    return setProfile(
        dev,
        [](const DeviceState &current) { return current.offProfileIndex; },
        "No off profile is available for " + dev.description,
        error);
}

bool release(const DeviceState &dev, int restoreProfileIndex, std::string *error)
{
    return setProfile(
        dev,
        [restoreProfileIndex](const DeviceState &current) {
            return restoreProfileIndex >= 0 ? restoreProfileIndex : current.bestAudioProfileIndex;
        },
        "No audio profile to restore for " + dev.description,
        error);
}

std::string sinkNodeName(std::string_view hwPath)
{
    if (hwPath.empty())
        return {};
    const auto sink = findSinkNode(snapshot(), hwPath);
    return sink ? sink->name : std::string{};
}

int sinkNodeId(std::string_view hwPath)
{
    return hwPath.empty() ? -1 : sinkNodeId(snapshot(), hwPath);
}

int sinkNodeId(const Snapshot &graph, std::string_view hwPath)
{
    const auto sink = findSinkNode(graph, hwPath);
    return sink ? sink->id : -1;
}

bool sinkNodeReady(std::string_view hwPath)
{
    return !hwPath.empty() && sinkNodeReady(snapshot(), hwPath);
}

bool sinkNodeReady(const Snapshot &graph, std::string_view hwPath)
{
    const auto sink = findSinkNode(graph, hwPath);
    return sink && !sink->name.empty();
}

} // namespace AudioDeviceControl

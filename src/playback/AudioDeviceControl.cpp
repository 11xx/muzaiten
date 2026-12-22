#include "playback/AudioDeviceControl.h"

#include "core/ThreadGuard.h"
#include "native/Process.h"
#include "native/ThreadPool.h"

#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonValue>
#include <QMetaObject>
#include <QPointer>
#include <QTimer>

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>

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
    quint64 revision = 0;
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

void cacheSnapshot(const Snapshot &graph, quint64 revision)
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
    size_t start = 0;
    while (start <= pathEnv.size()) {
        const size_t colon = pathEnv.find(':', start);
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
int propToInt(const QJsonValue &value, int fallback = -1)
{
    if (value.isDouble())
        return static_cast<int>(value.toDouble());
    if (value.isString()) {
        bool ok = false;
        const int n = value.toString().toInt(&ok);
        return ok ? n : fallback;
    }
    return fallback;
}

// Run a short-lived helper and capture stdout. Returns false (with *error set)
// on missing binary, timeout, or non-zero exit.
bool run(const QString &program, const QStringList &args, QByteArray *out, QString *error)
{
    MUZAITEN_ASSERT_NOT_GUI("AudioDeviceControl::run");
    const std::string progUtf8 = program.toStdString();
    if (!hasExecutableInPath(progUtf8)) {
        if (error != nullptr)
            *error = QStringLiteral("%1 is not installed").arg(program);
        return false;
    }

    muzaiten::native::ProcessSpec spec;
    spec.executable = progUtf8;
    spec.args.reserve(static_cast<size_t>(args.size()));
    for (const QString &arg : args) {
        spec.args.push_back(arg.toStdString());
    }
    const auto result = muzaiten::native::runSync(spec, std::chrono::milliseconds(kProcessTimeoutMs));
    if (result.timedOut) {
        if (error != nullptr)
            *error = QStringLiteral("%1 timed out").arg(program);
        return false;
    }
    if (!result.ok()) {
        if (error != nullptr) {
            const QString stderrText = QString::fromUtf8(
                result.stderrData.data(), static_cast<qsizetype>(result.stderrData.size())).trimmed();
            *error = stderrText.isEmpty()
                ? QStringLiteral("%1 failed").arg(program)
                : stderrText;
        }
        return false;
    }
    if (out != nullptr) {
        *out = QByteArray(result.stdoutData.data(), static_cast<qsizetype>(result.stdoutData.size()));
    }
    return true;
}

// Parse one pw-dump Device object into a DeviceState. Returns nullopt for
// non-ALSA devices or entries without a hw: path.
std::optional<DeviceState> parseDevice(const QJsonObject &obj)
{
    if (obj.value(QStringLiteral("type")).toString() != QStringLiteral("PipeWire:Interface:Device"))
        return std::nullopt;

    const QJsonObject info  = obj.value(QStringLiteral("info")).toObject();
    const QJsonObject props = info.value(QStringLiteral("props")).toObject();
    if (props.value(QStringLiteral("device.api")).toString() != QStringLiteral("alsa"))
        return std::nullopt;

    const QString hwPath = props.value(QStringLiteral("api.alsa.path")).toString();
    if (hwPath.isEmpty())
        return std::nullopt;

    DeviceState dev;
    dev.pwId        = propToInt(obj.value(QStringLiteral("id")));
    dev.cardIndex   = propToInt(props.value(QStringLiteral("api.alsa.card")));
    dev.hwPath      = hwPath;
    dev.stableId    = props.value(QStringLiteral("device.name")).toString();
    dev.description = props.value(QStringLiteral("device.description")).toString();
    if (dev.description.isEmpty())
        dev.description = props.value(QStringLiteral("device.nick")).toString();
    if (dev.description.isEmpty())
        dev.description = hwPath;

    const QJsonObject params = info.value(QStringLiteral("params")).toObject();

    // The active profile is reported as a single-element Profile array.
    const QJsonArray profile = params.value(QStringLiteral("Profile")).toArray();
    if (!profile.isEmpty()) {
        const QJsonObject cur = profile.first().toObject();
        dev.currentProfileIndex = propToInt(cur.value(QStringLiteral("index")));
        dev.currentProfileName  = cur.value(QStringLiteral("name")).toString();
    }

    // EnumProfile lists every selectable profile; pick out "off" and the
    // highest-priority available audio profile for restore.
    int bestPriority = -1;
    for (const QJsonValue &value : params.value(QStringLiteral("EnumProfile")).toArray()) {
        const QJsonObject p = value.toObject();
        const int index    = propToInt(p.value(QStringLiteral("index")));
        const QString name = p.value(QStringLiteral("name")).toString();
        if (name == QStringLiteral("off")) {
            dev.offProfileIndex = index;
            continue;
        }
        // "available" is the string "yes"/"no"/"unknown"; treat anything but a
        // hard "no" as a restore candidate.
        if (p.value(QStringLiteral("available")).toString() == QStringLiteral("no"))
            continue;
        const int priority = propToInt(p.value(QStringLiteral("priority")), 0);
        if (priority > bestPriority) {
            bestPriority = priority;
            dev.bestAudioProfileIndex = index;
        }
    }

    return dev;
}

// pw-dump without waiting for it: the answer arrives through |done| once the
// process exits, fails or times out, unless |context| is destroyed first.
void dumpWithoutBlocking(QObject *context, std::function<void(std::optional<QByteArray>)> done)
{
    if (!hasExecutableInPath("pw-dump")) {
        done(std::nullopt);
        return;
    }
    const bool hasContext = (context != nullptr);
    const QPointer<QObject> caller(context);
    QObject *dispatcher = hasContext ? context : new QObject();
    auto cancelled = std::make_shared<std::atomic<bool>>(false);
    auto answer = std::make_shared<std::function<void(std::optional<QByteArray>)>>(std::move(done));
    if (hasContext) {
        QObject::connect(context, &QObject::destroyed, [cancelled, answer]() {
            cancelled->store(true, std::memory_order_release);
            *answer = {};
        });
    }

    muzaiten::native::ThreadPool::global().submitDetached([dispatcher, caller, hasContext, cancelled, answer]() {
        muzaiten::native::ProcessSpec spec;
        spec.executable = "pw-dump";
        const auto res = muzaiten::native::runSync(
            spec,
            std::chrono::milliseconds(kProcessTimeoutMs),
            {},
            16 * 1024 * 1024,
            [cancelled]() { return cancelled->load(std::memory_order_acquire); });

        std::optional<QByteArray> payload;
        if (res.ok() && !cancelled->load(std::memory_order_acquire)) {
            payload = QByteArray(res.stdoutData.data(), static_cast<qsizetype>(res.stdoutData.size()));
        }

        if (hasContext) {
            if (!caller) {
                return;
            }
            QMetaObject::invokeMethod(
                dispatcher,
                [answer, caller, payload = std::move(payload)]() mutable {
                    const auto callback = std::exchange(*answer, {});
                    if (callback && caller) {
                        callback(std::move(payload));
                    }
                },
                Qt::QueuedConnection);
        } else {
            QMetaObject::invokeMethod(
                dispatcher,
                [dispatcher, answer, payload = std::move(payload)]() mutable {
                    delete dispatcher;
                    const auto callback = std::exchange(*answer, {});
                    if (callback) {
                        callback(std::move(payload));
                    }
                },
                Qt::QueuedConnection);
        }
    });
}

Tooling systemTooling()
{
    return {
        [] {
            return hasExecutableInPath("pw-dump") && hasExecutableInPath("wpctl");
        },
        []() -> std::optional<QByteArray> {
            QByteArray out;
            if (!run(QStringLiteral("pw-dump"), {}, &out, nullptr))
                return std::nullopt;
            return out;
        },
        [](int pwId, int profileIndex, QString *error) {
            return run(QStringLiteral("wpctl"),
                       {QStringLiteral("set-profile"), QString::number(pwId), QString::number(profileIndex)},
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

Snapshot parseSnapshot(const std::optional<QByteArray> &out)
{
    if (!out)
        return {};
    const QJsonDocument doc = QJsonDocument::fromJson(*out);
    return {doc.isArray() ? doc.array() : QJsonArray()};
}

bool setProfile(const DeviceState &dev, const std::function<int(const DeviceState &)> &selectProfile,
                const QString &missingProfileError, QString *error)
{
    if (dev.pwId < 0) {
        if (error != nullptr)
            *error = QStringLiteral("Device or profile is unknown");
        return false;
    }
    // Cached graph ids are unsuitable authority for a hardware-changing action.
    invalidateSnapshot();
    const auto current = findSelected(snapshot(), dev.stableId, dev.hwPath);
    if (!current || (dev.stableId.isEmpty() && current->pwId != dev.pwId)) {
        if (error != nullptr)
            *error = QStringLiteral("The selected audio device is no longer available");
        return false;
    }
    const int profileIndex = selectProfile(*current);
    if (profileIndex < 0) {
        if (error != nullptr)
            *error = missingProfileError;
        return false;
    }
    const bool changed = currentTooling().setProfile(current->pwId, profileIndex, error);
    if (changed)
        invalidateSnapshot();
    return changed;
}

struct SinkNode {
    int id = -1;
    QString name;
};

std::optional<SinkNode> findSinkNode(const Snapshot &graph, const QString &hwPath)
{
    if (hwPath.isEmpty())
        return std::nullopt;
    const QJsonArray &arr = graph.objects;

    int deviceId = -1;
    for (const QJsonValue &value : arr) {
        if (auto dev = parseDevice(value.toObject()); dev && dev->hwPath == hwPath) {
            deviceId = dev->pwId;
            break;
        }
    }
    if (deviceId < 0)
        return std::nullopt;

    for (const QJsonValue &value : arr) {
        const QJsonObject obj = value.toObject();
        if (obj.value(QStringLiteral("type")).toString() != QStringLiteral("PipeWire:Interface:Node"))
            continue;
        const QJsonObject props = obj.value(QStringLiteral("info")).toObject()
                                      .value(QStringLiteral("props")).toObject();
        if (props.value(QStringLiteral("media.class")).toString() == QStringLiteral("Audio/Sink")
            && propToInt(props.value(QStringLiteral("device.id")), -1) == deviceId) {
            return SinkNode{propToInt(obj.value(QStringLiteral("id"))),
                            props.value(QStringLiteral("node.name")).toString()};
        }
    }
    return std::nullopt;
}

} // namespace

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

quint64 snapshotRevision()
{
    auto &cache = graphCache();
    const std::scoped_lock lock(cache.mutex);
    return cache.revision;
}

Snapshot snapshot()
{
    MUZAITEN_ASSERT_NOT_GUI("AudioDeviceControl::snapshot");
    const quint64 revision = snapshotRevision();
    if (const auto graph = cachedSnapshot())
        return *graph;
    const Snapshot graph = parseSnapshot(currentTooling().dump());
    cacheSnapshot(graph, revision);
    return graph;
}

void readSnapshot(QObject *context, std::function<void(const Snapshot &)> done)
{
    const quint64 revision = snapshotRevision();
    if (const auto graph = cachedSnapshot()) {
        if (context != nullptr) {
            QTimer::singleShot(0, context, [graph = *graph, done = std::move(done)]() { done(graph); });
        } else {
            QTimer::singleShot(0, [graph = *graph, done = std::move(done)]() { done(graph); });
        }
        return;
    }
    const Tooling current = currentTooling();
    if (!current.dumpAsync) {
        done(snapshot());
        return;
    }
    const bool hasContext = (context != nullptr);
    const QPointer<QObject> guard(context);
    current.dumpAsync(context, [guard, hasContext, revision, done = std::move(done)](std::optional<QByteArray> out) {
        const Snapshot graph = parseSnapshot(out);
        cacheSnapshot(graph, revision);
        if (!hasContext || guard)
            done(graph);
    });
}

QVector<DeviceState> enumerate(const Snapshot &graph)
{
    QVector<DeviceState> devices;
    for (const QJsonValue &value : graph.objects) {
        if (auto dev = parseDevice(value.toObject()))
            devices.append(*dev);
    }
    return devices;
}

QVector<DeviceState> enumerate()
{
    return enumerate(snapshot());
}

std::optional<DeviceState> findByHwPath(const QString &hwPath)
{
    if (hwPath.isEmpty())
        return std::nullopt;
    return findSelected(snapshot(), QString(), hwPath);
}

std::optional<DeviceState> findByStableId(const QString &stableId)
{
    if (stableId.isEmpty())
        return std::nullopt;
    return findSelected(snapshot(), stableId, QString());
}

std::optional<DeviceState> findSelected(const QString &stableId, const QString &hwPath)
{
    return stableId.isEmpty() ? findByHwPath(hwPath) : findByStableId(stableId);
}

std::optional<DeviceState> findSelected(const Snapshot &graph, const QString &stableId, const QString &hwPath)
{
    if (stableId.isEmpty() && hwPath.isEmpty())
        return std::nullopt;
    for (const DeviceState &dev : enumerate(graph)) {
        if (stableId.isEmpty() ? dev.hwPath == hwPath : dev.stableId == stableId)
            return dev;
    }
    return std::nullopt;
}

DirectTarget resolveDirect(const QString &stableId, const QString &savedDevice)
{
    DirectTarget target;
    if (stableId.isEmpty()) {
        target.status = savedDevice.isEmpty() ? DirectTarget::Status::Unavailable : DirectTarget::Status::Manual;
        target.hwPath = savedDevice;
        target.description = savedDevice;
        return target;
    }
    if (const auto dev = findByStableId(stableId); dev && !dev->hwPath.isEmpty()) {
        target.status = DirectTarget::Status::Resolved;
        target.hwPath = dev->hwPath;
        target.description = dev->description;
    }
    return target;
}

bool takeOver(const DeviceState &dev, QString *error)
{
    return setProfile(
        dev,
        [](const DeviceState &current) { return current.offProfileIndex; },
        QStringLiteral("No off profile is available for %1").arg(dev.description),
        error);
}

bool release(const DeviceState &dev, int restoreProfileIndex, QString *error)
{
    return setProfile(
        dev,
        [restoreProfileIndex](const DeviceState &current) {
            return restoreProfileIndex >= 0 ? restoreProfileIndex : current.bestAudioProfileIndex;
        },
        QStringLiteral("No audio profile to restore for %1").arg(dev.description),
        error);
}

QString sinkNodeName(const QString &hwPath)
{
    if (hwPath.isEmpty())
        return {};
    const auto sink = findSinkNode(snapshot(), hwPath);
    return sink ? sink->name : QString();
}

int sinkNodeId(const QString &hwPath)
{
    return hwPath.isEmpty() ? -1 : sinkNodeId(snapshot(), hwPath);
}

int sinkNodeId(const Snapshot &graph, const QString &hwPath)
{
    const auto sink = findSinkNode(graph, hwPath);
    return sink ? sink->id : -1;
}

bool sinkNodeReady(const QString &hwPath)
{
    return !hwPath.isEmpty() && sinkNodeReady(snapshot(), hwPath);
}

bool sinkNodeReady(const Snapshot &graph, const QString &hwPath)
{
    const auto sink = findSinkNode(graph, hwPath);
    return sink && !sink->name.isEmpty();
}

} // namespace AudioDeviceControl

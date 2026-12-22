#include "features/ProviderClient.h"

#include "native/Crypto.h"
#include "native/EventLoop.h"
#include "native/Fs.h"
#include "native/Json.h"
#include "native/Process.h"
#include "native/Utf8.h"

#include <QJsonDocument>

#include <algorithm>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <set>
#include <string>
#include <string_view>
#include <system_error>
#include <unistd.h>
#include <vector>

namespace FeatureProvider {
namespace {

using muzaiten::native::AsyncProcess;
using muzaiten::native::EventLoop;
using muzaiten::native::Json;
using muzaiten::native::ProcessSpec;

struct Candidate {
    std::string path;
    std::string source;
};

struct NativeInvocation {
    int exitCode = 4;
    Json result = Json::object();
    std::string errorCode;
    std::string errorMessage;
};

QString toQString(std::string_view sv)
{
    return QString::fromUtf8(sv.data(), static_cast<qsizetype>(sv.size()));
}

std::string toStdString(const QString &s)
{
    const QByteArray utf8 = s.toUtf8();
    return std::string(utf8.constData(), static_cast<std::size_t>(utf8.size()));
}

Json qJsonToNative(const QJsonObject &obj)
{
    if (obj.isEmpty()) {
        return Json::object();
    }
    const QByteArray bytes = QJsonDocument(obj).toJson(QJsonDocument::Compact);
    auto parsed = muzaiten::native::parseJson(
        std::string_view(bytes.constData(), static_cast<std::size_t>(bytes.size())));
    return (parsed && parsed->is_object()) ? std::move(*parsed) : Json::object();
}

QJsonObject nativeToQJson(const Json &obj)
{
    if (!obj.is_object() || obj.empty()) {
        return {};
    }
    const std::string dumped = muzaiten::native::dumpJson(obj);
    const QJsonDocument doc = QJsonDocument::fromJson(
        QByteArray(dumped.data(), static_cast<qsizetype>(dumped.size())));
    return doc.isObject() ? doc.object() : QJsonObject{};
}

bool isExecutableFile(const std::filesystem::path &path)
{
    std::error_code ec;
    if (!std::filesystem::is_regular_file(path, ec)) {
        return false;
    }
    return ::access(path.c_str(), X_OK) == 0;
}

std::string findExecutableOnPath(std::string_view name)
{
    if (name.empty()) {
        return {};
    }
    const char *pathEnv = std::getenv("PATH");
    if (pathEnv == nullptr || pathEnv[0] == '\0') {
        return {};
    }
    for (const std::string_view dir : muzaiten::native::split(pathEnv, ':', false)) {
        const std::filesystem::path candidate = std::filesystem::path(dir) / std::filesystem::path(name);
        if (isExecutableFile(candidate)) {
            std::error_code ec;
            const std::filesystem::path abs = std::filesystem::absolute(candidate, ec);
            return ec ? candidate.string() : abs.string();
        }
    }
    return {};
}

std::string executableAt(std::string_view value)
{
    if (value.empty()) {
        return {};
    }
    const std::filesystem::path p(value);
    if (p.is_absolute() || value.find('/') != std::string_view::npos) {
        if (!isExecutableFile(p)) {
            return {};
        }
        std::error_code ec;
        const std::filesystem::path abs = std::filesystem::absolute(p, ec);
        return ec ? p.string() : abs.string();
    }
    return findExecutableOnPath(value);
}

std::filesystem::path currentExecutableDir()
{
    std::error_code ec;
    const std::filesystem::path exe = std::filesystem::read_symlink("/proc/self/exe", ec);
    if (ec || exe.empty()) {
        return {};
    }
    return exe.parent_path();
}

std::string envString(const char *name)
{
    const char *val = std::getenv(name);
    return val != nullptr ? std::string(val) : std::string{};
}

std::vector<Candidate> candidates(const QString &explicitPath, const QString &savedPath)
{
    std::vector<Candidate> values;
    const auto add = [&](std::string_view path, std::string_view source) {
        const std::string_view trimmed = muzaiten::native::trim(path);
        if (!trimmed.empty()) {
            values.push_back({std::string(trimmed), std::string(source)});
        }
    };
    add(toStdString(explicitPath), "cli");
    add(envString("MUZAITEN_FEATURES_CLAP"), "environment");
    add(toStdString(savedPath), "saved-setting");
    if (const std::filesystem::path exeDir = currentExecutableDir(); !exeDir.empty()) {
        add((exeDir / "muzaiten-features-clap").string(), "sibling");
    }

    const std::string uvToolBin = envString("UV_TOOL_BIN_DIR");
    if (!uvToolBin.empty()) {
        add((std::filesystem::path(uvToolBin) / "muzaiten-features-clap").string(), "UV_TOOL_BIN_DIR");
    }
    if (const std::string uv = findExecutableOnPath("uv"); !uv.empty()) {
        ProcessSpec spec;
        spec.executable = uv;
        spec.args = {"tool", "dir", "--bin"};
        const auto res = muzaiten::native::runSync(spec, std::chrono::milliseconds{2'000});
        if (res.ok()) {
            const std::string_view binDir = muzaiten::native::trim(res.stdoutData);
            if (!binDir.empty()) {
                add((std::filesystem::path(binDir) / "muzaiten-features-clap").string(), "uv-tool-bin");
            }
        }
    }
    if (const std::filesystem::path xdgData = muzaiten::native::xdgDataHome(); !xdgData.empty()) {
        add((xdgData / ".." / "bin" / "muzaiten-features-clap").lexically_normal().string(), "xdg-user-bin");
    }
    add("muzaiten-features-clap", "PATH");
    return values;
}

void relayLine(std::string_view line)
{
    if (!line.empty()) {
        std::fwrite(line.data(), 1, line.size(), stdout);
    }
    std::fputc('\n', stdout);
    std::fflush(stdout);
}

NativeInvocation invokeNative(const std::string &path,
                              const std::string &operation,
                              const Json &parameters,
                              bool relayJsonl,
                              const std::function<bool()> &canceled,
                              int operationTimeoutMs,
                              int idleTimeoutMs)
{
    NativeInvocation invocation;
    const std::string requestId = muzaiten::native::randomUuidV4();
    const Json request = {
        {"protocol_version", 1},
        {"request_id", requestId},
        {"operation", operation},
        {"parameters", parameters.is_object() ? parameters : Json::object()},
    };
    const std::string requestBytes = muzaiten::native::dumpJson(request);

    EventLoop loop;
    std::string buffered;
    std::string stderrBuf;
    constexpr std::size_t kMaxStderrBytes = 64 * 1024;
    bool aborted = false;
    bool terminationRequested = false;
    bool exited = false;
    int childExitCode = -1;
    int childTermSignal = 0;

    const auto startedAt = std::chrono::steady_clock::now();
    auto lastActivity = startedAt;

    std::unique_ptr<AsyncProcess> proc;
    const auto abortNow = [&](std::string code, std::string message) {
        invocation.errorCode = std::move(code);
        invocation.errorMessage = std::move(message);
        aborted = true;
        if (proc) {
            (void)proc->killGroup(SIGKILL);
        }
        loop.quit();
    };

    const auto handleLine = [&](std::string_view rawLine) -> bool {
        const std::string_view line = muzaiten::native::trim(rawLine);
        if (line.empty()) {
            return true;
        }
        auto parsed = muzaiten::native::parseJson(line);
        if (!parsed || !parsed->is_object()) {
            abortNow("malformed_event", parsed ? std::string("provider emitted malformed JSON") : parsed.error());
            return false;
        }
        const Json &event = *parsed;
        if (muzaiten::native::getInt64(event, "protocol_version", -1) != 1
            || muzaiten::native::getString(event, "request_id") != requestId) {
            abortNow("protocol_mismatch", "provider event did not match the request");
            return false;
        }
        const std::string kind = muzaiten::native::getString(event, "event");
        if (relayJsonl && (kind == "progress" || kind == "phase")) {
            relayLine(line);
        }
        if (kind == "result") {
            if (const Json *res = muzaiten::native::getObject(event, "result")) {
                invocation.result = *res;
            }
        } else if (kind == "error") {
            invocation.errorCode = muzaiten::native::getString(event, "code");
            invocation.errorMessage = muzaiten::native::getString(event, "message");
        }
        return true;
    };

    ProcessSpec spec;
    spec.executable = path;
    // Keep the provider in the caller's process group so parent-owned group
    // cancellation (for example SemanticStatusProcess) reaches it cleanly.
    spec.newProcessGroup = false;
    AsyncProcess::Callbacks callbacks;
    callbacks.onStdout = [&](std::span<const uint8_t> chunk) {
        if (aborted || chunk.empty()) {
            return;
        }
        lastActivity = std::chrono::steady_clock::now();
        buffered.append(reinterpret_cast<const char *>(chunk.data()), chunk.size());
        for (std::size_t nl = buffered.find('\n'); nl != std::string::npos; nl = buffered.find('\n')) {
            const std::string line = buffered.substr(0, nl);
            buffered.erase(0, nl + 1);
            if (!handleLine(line)) {
                return;
            }
        }
    };
    callbacks.onStderr = [&](std::span<const uint8_t> chunk) {
        if (chunk.empty() || stderrBuf.size() >= kMaxStderrBytes) {
            return;
        }
        const std::size_t room = kMaxStderrBytes - stderrBuf.size();
        stderrBuf.append(reinterpret_cast<const char *>(chunk.data()), std::min(room, chunk.size()));
    };
    callbacks.onExit = [&](int exitCode, int termSignal) {
        childExitCode = exitCode;
        childTermSignal = termSignal;
        exited = true;
        if (!aborted && !muzaiten::native::trim(buffered).empty()) {
            for (const std::string_view raw : muzaiten::native::split(buffered, '\n', true)) {
                if (!handleLine(raw)) {
                    break;
                }
            }
            buffered.clear();
        }
        loop.quit();
    };

    auto started = AsyncProcess::start(loop, spec, std::move(callbacks));
    if (!started) {
        invocation.exitCode = 3;
        invocation.errorCode = "component_missing";
        invocation.errorMessage = std::move(started.error());
        return invocation;
    }
    proc = std::move(*started);
    (void)proc->writeStdin(requestBytes);
    proc->closeStdin();

    const EventLoop::TimerId pollTimer = loop.scheduleEvery(
        std::chrono::milliseconds{100},
        [&]() {
            if (aborted || exited) {
                return;
            }
            const auto now = std::chrono::steady_clock::now();
            if (!terminationRequested && canceled && canceled()) {
                terminationRequested = true;
                proc->terminate(std::chrono::milliseconds{3'000});
                return;
            }
            if (!terminationRequested && operationTimeoutMs > 0
                && std::chrono::duration_cast<std::chrono::milliseconds>(now - startedAt).count()
                    > operationTimeoutMs) {
                abortNow("timeout", "provider operation timed out");
                return;
            }
            if (!terminationRequested && idleTimeoutMs > 0
                && std::chrono::duration_cast<std::chrono::milliseconds>(now - lastActivity).count()
                    > idleTimeoutMs) {
                abortNow("timeout", "provider operation stalled without progress");
            }
        });

    loop.run();
    (void)loop.cancelTimer(pollTimer);
    proc.reset();

    if (aborted) {
        return invocation;
    }

    invocation.exitCode = terminationRequested
        ? 130
        : (childTermSignal != 0 ? (128 + childTermSignal) : childExitCode);
    if (invocation.exitCode == 0 && (!invocation.result.is_object() || invocation.result.empty())) {
        invocation.exitCode = 4;
        invocation.errorCode = "missing_result";
        invocation.errorMessage = "provider exited without a terminal result";
    }
    return invocation;
}

} // namespace

Invocation invoke(const QString &path,
                  const QString &operation,
                  const QJsonObject &parameters,
                  bool relayJsonl,
                  const std::function<bool()> &canceled,
                  int operationTimeoutMs,
                  int idleTimeoutMs)
{
    const NativeInvocation native = invokeNative(
        toStdString(path),
        toStdString(operation),
        qJsonToNative(parameters),
        relayJsonl,
        canceled,
        operationTimeoutMs,
        idleTimeoutMs);
    Invocation out;
    out.exitCode = native.exitCode;
    out.result = nativeToQJson(native.result);
    out.errorCode = toQString(native.errorCode);
    out.errorMessage = toQString(native.errorMessage);
    return out;
}

std::optional<Resolved> resolveTrusted(const QString &explicitPath, const QString &savedPath)
{
    for (const Candidate &candidate : candidates(explicitPath, savedPath)) {
        const std::string path = executableAt(candidate.path);
        if (!path.empty()) {
            return Resolved{toQString(path), toQString(candidate.source), {}};
        }
    }
    return std::nullopt;
}

std::optional<Resolved> discover(const QString &explicitPath, const QString &savedPath)
{
    std::set<std::string> seen;
    for (const Candidate &candidate : candidates(explicitPath, savedPath)) {
        const std::string path = executableAt(candidate.path);
        if (path.empty()) {
            continue;
        }
        std::error_code ec;
        const std::filesystem::path canonPath = std::filesystem::canonical(std::filesystem::path(path), ec);
        const std::string canonical = ec ? path : canonPath.string();
        if (!seen.insert(canonical).second) {
            continue;
        }
        const NativeInvocation handshake = invokeNative(path, "capabilities", Json::object(), false, [] { return false; }, 5'000, 0);
        if (handshake.exitCode != 0
            || muzaiten::native::getString(handshake.result, "capability") != "clap") {
            continue;
        }
        const Json *versions = muzaiten::native::getArray(handshake.result, "protocol_versions");
        bool supportsV1 = false;
        if (versions != nullptr) {
            for (const Json &v : *versions) {
                if (muzaiten::native::getInt64(v).value_or(-1) == 1) {
                    supportsV1 = true;
                    break;
                }
            }
        }
        if (!supportsV1) {
            continue;
        }
        return Resolved{toQString(path), toQString(candidate.source), nativeToQJson(handshake.result)};
    }
    return std::nullopt;
}

} // namespace FeatureProvider

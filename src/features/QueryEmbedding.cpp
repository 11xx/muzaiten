#include "features/QueryEmbedding.h"

#include "native/EventLoop.h"
#include "native/Json.h"
#include "native/Process.h"
#include "native/Utf8.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <string_view>
#include <system_error>
#include <unistd.h>

namespace QueryEmbedding {
namespace {

using muzaiten::native::AsyncProcess;
using muzaiten::native::EventLoop;
using muzaiten::native::Json;
using muzaiten::native::ProcessSpec;

std::string compactProcessError(std::string value)
{
    for (char &ch : value) {
        if (ch == '\n' || ch == '\r') ch = ' ';
    }
    if (value.size() > 500) {
        value = muzaiten::native::trimUnicode(value.substr(0, 500)) + "...";
    }
    return value;
}

bool isExecutableFile(const std::filesystem::path &path)
{
    std::error_code ec;
    return std::filesystem::is_regular_file(path, ec) && ::access(path.c_str(), X_OK) == 0;
}

std::string findExecutableOnPath(std::string_view name)
{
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

std::string findMuzaitenExecutable()
{
    std::error_code ec;
    const std::filesystem::path exe = std::filesystem::read_symlink("/proc/self/exe", ec);
    if (!ec && !exe.empty()) {
        const std::filesystem::path sibling = exe.parent_path() / "muzaiten";
        if (isExecutableFile(sibling)) {
            return sibling.string();
        }
    }
    return findExecutableOnPath("muzaiten");
}

std::vector<float> normalizedVector(const std::vector<float> &values, std::string *error)
{
    if (values.empty()) {
        if (error != nullptr) {
            *error = "embedding vector is empty";
        }
        return {};
    }

    double normSquared = 0.0;
    for (float value : values) {
        if (!std::isfinite(value)) {
            if (error != nullptr) {
                *error = "embedding vector contains a non-finite value";
            }
            return {};
        }
        normSquared += static_cast<double>(value) * static_cast<double>(value);
    }
    if (!(normSquared > 0.0) || !std::isfinite(normSquared)) {
        if (error != nullptr) {
            *error = "embedding vector must have a finite non-zero norm";
        }
        return {};
    }

    const double scale = 1.0 / std::sqrt(normSquared);
    std::vector<float> normalized;
    normalized.reserve(values.size());
    for (float value : values) {
        normalized.push_back(static_cast<float>(static_cast<double>(value) * scale));
    }
    return normalized;
}

std::vector<float> vectorFromJsonArray(const Json &array, std::string *error)
{
    std::vector<float> raw;
    raw.reserve(array.size());
    for (std::size_t i = 0; i < array.size(); ++i) {
        const Json &value = array[i];
        if (!value.is_number()) {
            if (error != nullptr) {
                *error = "embedding vector entry " + std::to_string(i) + " is not numeric";
            }
            return {};
        }
        const double number = value.get<double>();
        if (!std::isfinite(number)) {
            if (error != nullptr) {
                *error = "embedding vector entry " + std::to_string(i) + " is not finite";
            }
            return {};
        }
        raw.push_back(static_cast<float>(number));
    }
    return normalizedVector(raw, error);
}

} // namespace

std::vector<float> parseVectorJson(std::string_view json, std::string *error)
{
    auto parsed = muzaiten::native::parseJson(json);
    if (!parsed) {
        if (error != nullptr) {
            *error = "could not parse query embedding JSON: " + parsed.error();
        }
        return {};
    }

    if (parsed->is_array()) {
        return vectorFromJsonArray(*parsed, error);
    }
    if (!parsed->is_object()) {
        if (error != nullptr) {
            *error = "query embedding JSON must be an array or object";
        }
        return {};
    }

    const Json *vectorValue = muzaiten::native::getArray(*parsed, "vector");
    if (vectorValue == nullptr) {
        vectorValue = muzaiten::native::getArray(*parsed, "embedding");
    }
    if (vectorValue == nullptr) {
        if (error != nullptr) {
            *error = "query embedding JSON object must contain a vector array";
        }
        return {};
    }
    return vectorFromJsonArray(*vectorValue, error);
}

Result viaFeatures(const std::string &text, const StoreFile &settings, const std::string &featuresPath,
                   int timeoutMs, const std::function<bool()> &canceled)
{
    Result result;
    if (canceled && canceled()) {
        result.error = "semantic search canceled";
        return result;
    }
    const std::string executable = findMuzaitenExecutable();
    if (executable.empty()) {
        result.error = "semantic search requires muzaiten features";
        return result;
    }

    EventLoop loop;
    std::string output;
    std::string stderrBuf;
    constexpr std::size_t kMaxStderrBytes = 64 * 1024;
    bool terminationRequested = false;
    bool wasCanceled = false;
    bool timedOut = false;
    bool exited = false;
    int childExitCode = -1;
    int childTermSignal = 0;

    ProcessSpec spec;
    spec.executable = executable;
    spec.args = {
        "features",
        "query",
        "--text=" + text,
        "--json",
        "--state",
        settings.path(),
        "--features",
        featuresPath,
    };

    AsyncProcess::Callbacks callbacks;
    callbacks.onStdout = [&](std::span<const uint8_t> chunk) {
        if (!chunk.empty()) {
            output.append(reinterpret_cast<const char *>(chunk.data()), chunk.size());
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
        loop.quit();
    };

    auto started = AsyncProcess::start(loop, spec, std::move(callbacks));
    if (!started) {
        result.error = "semantic search could not start muzaiten features";
        return result;
    }
    std::unique_ptr<AsyncProcess> proc = std::move(*started);
    proc->closeStdin();

    const auto startedAt = std::chrono::steady_clock::now();
    const EventLoop::TimerId pollTimer = loop.scheduleEvery(
        std::chrono::milliseconds{100},
        [&]() {
            if (exited || terminationRequested) {
                return;
            }
            const bool cancelRequested = canceled && canceled();
            const bool expired = timeoutMs >= 0
                && std::chrono::duration_cast<std::chrono::milliseconds>(
                       std::chrono::steady_clock::now() - startedAt)
                       .count()
                    >= timeoutMs;
            if (cancelRequested || expired) {
                terminationRequested = true;
                wasCanceled = cancelRequested;
                timedOut = !cancelRequested;
                proc->terminate(std::chrono::milliseconds{6'000});
            }
        });

    loop.run();
    (void)loop.cancelTimer(pollTimer);
    proc.reset();

    if (wasCanceled || timedOut) {
        result.error = wasCanceled
            ? "semantic search canceled"
            : "semantic search query through muzaiten features timed out";
        return result;
    }

    if (childTermSignal != 0 || childExitCode != 0) {
        std::string detail = muzaiten::native::trimUnicode(stderrBuf);
        if (detail.empty()) {
            detail = "query failed";
        }
        result.error = "semantic search requires a ready CLAP provider: " + compactProcessError(std::move(detail));
        return result;
    }

    std::string parseError;
    if (auto parsed = muzaiten::native::parseJson(output); parsed && parsed->is_object()) {
        result.metadata = std::move(*parsed);
    }
    result.vector = parseVectorJson(output, &parseError);
    if (result.vector.empty()) {
        result.error = "semantic search requires a ready CLAP provider: " + parseError;
    }
    return result;
}

} // namespace QueryEmbedding

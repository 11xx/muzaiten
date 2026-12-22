#include "features/QueryEmbedding.h"

#include "native/EventLoop.h"
#include "native/Json.h"
#include "native/Process.h"
#include "native/Utf8.h"

#include <QJsonDocument>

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

std::string toStdString(const QString &s)
{
    const QByteArray utf8 = s.toUtf8();
    return std::string(utf8.constData(), static_cast<std::size_t>(utf8.size()));
}

QString compactProcessError(QString value)
{
    value.replace(QLatin1Char('\n'), QLatin1Char(' '));
    value.replace(QLatin1Char('\r'), QLatin1Char(' '));
    if (value.size() > 500) {
        value = value.left(500).trimmed() + QStringLiteral("...");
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

QVector<float> normalizedVector(const QVector<float> &values, QString *error)
{
    if (values.isEmpty()) {
        if (error != nullptr) {
            *error = QStringLiteral("embedding vector is empty");
        }
        return {};
    }

    double normSquared = 0.0;
    for (float value : values) {
        if (!std::isfinite(value)) {
            if (error != nullptr) {
                *error = QStringLiteral("embedding vector contains a non-finite value");
            }
            return {};
        }
        normSquared += static_cast<double>(value) * static_cast<double>(value);
    }
    if (!(normSquared > 0.0) || !std::isfinite(normSquared)) {
        if (error != nullptr) {
            *error = QStringLiteral("embedding vector must have a finite non-zero norm");
        }
        return {};
    }

    const double scale = 1.0 / std::sqrt(normSquared);
    QVector<float> normalized;
    normalized.reserve(values.size());
    for (float value : values) {
        normalized.push_back(static_cast<float>(static_cast<double>(value) * scale));
    }
    return normalized;
}

QVector<float> vectorFromJsonArray(const Json &array, QString *error)
{
    QVector<float> raw;
    raw.reserve(static_cast<qsizetype>(array.size()));
    for (std::size_t i = 0; i < array.size(); ++i) {
        const Json &value = array[i];
        if (!value.is_number()) {
            if (error != nullptr) {
                *error = QStringLiteral("embedding vector entry %1 is not numeric").arg(static_cast<qsizetype>(i));
            }
            return {};
        }
        const double number = value.get<double>();
        if (!std::isfinite(number)) {
            if (error != nullptr) {
                *error = QStringLiteral("embedding vector entry %1 is not finite").arg(static_cast<qsizetype>(i));
            }
            return {};
        }
        raw.push_back(static_cast<float>(number));
    }
    return normalizedVector(raw, error);
}

} // namespace

QVector<float> parseVectorJson(const QByteArray &json, QString *error)
{
    auto parsed = muzaiten::native::parseJson(
        std::string_view(json.constData(), static_cast<std::size_t>(json.size())));
    if (!parsed) {
        if (error != nullptr) {
            *error = QStringLiteral("could not parse query embedding JSON: %1")
                         .arg(QString::fromUtf8(parsed.error().data(), static_cast<qsizetype>(parsed.error().size())));
        }
        return {};
    }

    if (parsed->is_array()) {
        return vectorFromJsonArray(*parsed, error);
    }
    if (!parsed->is_object()) {
        if (error != nullptr) {
            *error = QStringLiteral("query embedding JSON must be an array or object");
        }
        return {};
    }

    const Json *vectorValue = muzaiten::native::getArray(*parsed, "vector");
    if (vectorValue == nullptr) {
        vectorValue = muzaiten::native::getArray(*parsed, "embedding");
    }
    if (vectorValue == nullptr) {
        if (error != nullptr) {
            *error = QStringLiteral("query embedding JSON object must contain a vector array");
        }
        return {};
    }
    return vectorFromJsonArray(*vectorValue, error);
}

Result viaFeatures(const QString &text, const StoreFile &settings, const QString &featuresPath,
                   int timeoutMs, const std::function<bool()> &canceled)
{
    Result result;
    if (canceled && canceled()) {
        result.error = QStringLiteral("semantic search canceled");
        return result;
    }
    const std::string executable = findMuzaitenExecutable();
    if (executable.empty()) {
        result.error = QStringLiteral("semantic search requires muzaiten features");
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
        toStdString(text),
        "--json",
        "--state",
        toStdString(settings.path()),
        "--features",
        toStdString(featuresPath),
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
        result.error = QStringLiteral("semantic search could not start muzaiten features");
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
            ? QStringLiteral("semantic search canceled")
            : QStringLiteral("semantic search query through muzaiten features timed out");
        return result;
    }

    if (childTermSignal != 0 || childExitCode != 0) {
        QString detail = QString::fromUtf8(stderrBuf.data(), static_cast<qsizetype>(stderrBuf.size())).trimmed();
        if (detail.isEmpty()) {
            detail = QStringLiteral("query failed");
        }
        result.error = QStringLiteral("semantic search requires a ready CLAP provider: %1")
                           .arg(compactProcessError(detail));
        return result;
    }

    const QByteArray outputBytes(output.data(), static_cast<qsizetype>(output.size()));
    QString parseError;
    const QJsonDocument document = QJsonDocument::fromJson(outputBytes);
    if (document.isObject()) {
        result.metadata = document.object();
    }
    result.vector = parseVectorJson(outputBytes, &parseError);
    if (result.vector.isEmpty()) {
        result.error = QStringLiteral("semantic search requires a ready CLAP provider: %1").arg(parseError);
    }
    return result;
}

} // namespace QueryEmbedding

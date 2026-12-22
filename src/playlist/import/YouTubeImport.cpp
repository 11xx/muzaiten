#include "playlist/import/YouTubeImport.h"

#include "native/EventLoop.h"
#include "native/Json.h"
#include "native/Process.h"
#include "native/Utf8.h"

#include <QMetaObject>
#include <QPointer>

#include <atomic>
#include <chrono>
#include <cmath>
#include <csignal>
#include <cstdlib>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <unistd.h>

namespace {

// Kill the fetch only after yt-dlp has produced no output for this long: a
// large but progressing playlist must not be guillotined mid-stream, while a
// genuinely hung process still dies.
constexpr int kIdleTimeoutMs = 60000;
constexpr qsizetype kMaxStdoutBufferBytes = 4 * 1024 * 1024;
constexpr std::size_t kMaxStderrBufferBytes = 64 * 1024;
constexpr qsizetype kMaxPlaylistEntries = 10000;
constexpr double kMaxDurationSecs = 86400.0 * 365.0;

std::string findExecutableInPath(std::string_view name)
{
    if (name.empty()) {
        return {};
    }
    const char *pathEnv = std::getenv("PATH");
    if (pathEnv == nullptr || *pathEnv == '\0') {
        return {};
    }
    const std::string_view pathView(pathEnv);
    std::size_t start = 0;
    while (start <= pathView.size()) {
        const std::size_t colon = pathView.find(':', start);
        const std::string_view dir = (colon == std::string_view::npos)
            ? pathView.substr(start)
            : pathView.substr(start, colon - start);
        const std::filesystem::path candidate = dir.empty()
            ? std::filesystem::path(name)
            : (std::filesystem::path(dir) / name);
        std::error_code ec;
        if (std::filesystem::is_regular_file(candidate, ec) && !ec
            && ::access(candidate.c_str(), X_OK) == 0) {
            return candidate.string();
        }
        if (colon == std::string_view::npos) {
            break;
        }
        start = colon + 1;
    }
    return {};
}

QString jsonStringField(const muzaiten::native::Json &obj, std::string_view key)
{
    if (const auto *field = muzaiten::native::findField(obj, key); field != nullptr && field->is_string()) {
        const std::string &s = field->get_ref<const std::string &>();
        return QString::fromUtf8(s.data(), static_cast<qsizetype>(s.size()));
    }
    return {};
}

// YT Music auto-generated channels are named "Artist - Topic".
QString cleanChannelName(QString name)
{
    if (name.endsWith(QStringLiteral(" - Topic"))) {
        name.chop(QStringLiteral(" - Topic").size());
    }
    return name.trimmed();
}

bool isValidHostChars(std::string_view host) noexcept
{
    if (host.empty() || host.front() == '.' || host.back() == '.'
        || host.front() == '-' || host.back() == '-') {
        return false;
    }
    char prev = '\0';
    for (char c : host) {
        const bool ok = (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '.' || c == '-';
        if (!ok) {
            return false;
        }
        if (c == '.' && prev == '.') {
            return false;
        }
        prev = c;
    }
    return true;
}

bool queryHasListParam(std::string_view query) noexcept
{
    std::size_t pos = 0;
    while (pos < query.size()) {
        const std::size_t amp = query.find('&', pos);
        const std::string_view pair = (amp == std::string_view::npos)
            ? query.substr(pos)
            : query.substr(pos, amp - pos);
        const std::size_t eq = pair.find('=');
        const std::string_view key = (eq == std::string_view::npos) ? pair : pair.substr(0, eq);
        if (key == "list") {
            return true;
        }
        if (amp == std::string_view::npos) {
            break;
        }
        pos = amp + 1;
    }
    return false;
}

// Map one flat-playlist entry object to an ImportEntry, or nullopt to skip it
// (deleted/private/untitled). Shared by the -J test parser and the -j stream so
// both apply identical title/artist/duration rules.
std::optional<PlaylistImport::ImportEntry> entryFromObject(const muzaiten::native::Json &obj)
{
    if (!obj.is_object()) {
        return std::nullopt;
    }
    const QString title = jsonStringField(obj, "title").trimmed();
    if (title.isEmpty() || title == QStringLiteral("[Deleted video]")
        || title == QStringLiteral("[Private video]")) {
        return std::nullopt;
    }

    // Plain-YouTube video titles are often "Artist - Title"; YT Music titles are
    // bare, with the artist on the (auto-generated) channel.
    PlaylistImport::ImportEntry entry = PlaylistImport::parseLine(title);
    if (entry.artist.isEmpty()) {
        QString channel = jsonStringField(obj, "channel");
        if (channel.isEmpty()) {
            channel = jsonStringField(obj, "uploader");
        }
        entry.artist = cleanChannelName(channel);
    }

    const double durationSecs = muzaiten::native::getDouble(obj, "duration", 0.0);
    if (std::isfinite(durationSecs) && durationSecs > 0.0 && durationSecs <= kMaxDurationSecs) {
        entry.durationMs = static_cast<qint64>(durationSecs * 1000.0);
    }
    entry.externalId = jsonStringField(obj, "id");
    return entry;
}

} // namespace

struct YouTubePlaylistFetcher::ActiveFetch {
    muzaiten::native::EventLoop loop;
    std::atomic<bool> cancelled{false};
    std::function<void()> cancelOnLoop;
    std::jthread thread;
};

YouTubePlaylistFetcher::YouTubePlaylistFetcher(QObject *parent)
    : QObject(parent)
{
}

YouTubePlaylistFetcher::~YouTubePlaylistFetcher()
{
    teardownProcess(true);
}

bool YouTubePlaylistFetcher::toolAvailable()
{
    return !findExecutableInPath("yt-dlp").empty();
}

bool YouTubePlaylistFetcher::looksLikePlaylistUrl(const QString &url)
{
    const QString trimmed = url.trimmed();
    if (trimmed.isEmpty() || trimmed.startsWith(QLatin1Char('-'))) {
        return false;
    }
    for (const QChar c : trimmed) {
        if (c.isSpace() || c.unicode() < 0x20U || c.unicode() == 0x7FU) {
            return false;
        }
    }

    const QByteArray utf8 = trimmed.toUtf8();
    const std::string_view raw(utf8.constData(), static_cast<std::size_t>(utf8.size()));
    const std::size_t schemeEnd = raw.find("://");
    if (schemeEnd == std::string_view::npos) {
        return false;
    }
    if (muzaiten::native::toLowerAscii(raw.substr(0, schemeEnd)) != "https") {
        return false;
    }
    const std::string_view rest = raw.substr(schemeEnd + 3);
    const std::size_t authEnd = rest.find_first_of("/?#");
    const std::string_view authority = (authEnd == std::string_view::npos) ? rest : rest.substr(0, authEnd);
    if (authority.empty() || authority.find('@') != std::string_view::npos) {
        return false;
    }

    std::string_view hostPart = authority;
    if (const std::size_t colon = authority.find(':'); colon != std::string_view::npos) {
        hostPart = authority.substr(0, colon);
        const std::string_view portPart = authority.substr(colon + 1);
        if (portPart.empty() || portPart.size() > 5) {
            return false;
        }
        int port = 0;
        for (char c : portPart) {
            if (c < '0' || c > '9') {
                return false;
            }
            port = port * 10 + (c - '0');
        }
        if (port <= 0 || port > 65535) {
            return false;
        }
    }

    const std::string host = muzaiten::native::toLowerAscii(hostPart);
    if (!isValidHostChars(host)) {
        return false;
    }
    const bool isYoutubeHost = host == "youtube.com"
        || host == "youtu.be"
        || (host.size() > 12 && host.ends_with(".youtube.com"));
    if (!isYoutubeHost) {
        return false;
    }

    const std::string_view pathAndQuery = (authEnd == std::string_view::npos)
        ? std::string_view{}
        : rest.substr(authEnd);
    const std::size_t hashPos = pathAndQuery.find('#');
    const std::string_view withoutFrag = (hashPos == std::string_view::npos)
        ? pathAndQuery
        : pathAndQuery.substr(0, hashPos);
    const std::size_t qPos = withoutFrag.find('?');
    const std::string_view pathPart = (qPos == std::string_view::npos) ? withoutFrag : withoutFrag.substr(0, qPos);
    const std::string_view queryPart = (qPos == std::string_view::npos) ? std::string_view{} : withoutFrag.substr(qPos + 1);

    return pathPart.starts_with("/playlist") || queryHasListParam(queryPart);
}

QVector<PlaylistImport::ImportEntry> YouTubePlaylistFetcher::entriesFromJson(
    const QByteArray &json, QString *playlistTitle)
{
    QVector<PlaylistImport::ImportEntry> entries;
    const auto parsed = muzaiten::native::parseJson(
        std::string_view(json.constData(), static_cast<std::size_t>(json.size())));
    if (!parsed || !parsed->is_object()) {
        if (playlistTitle != nullptr) {
            playlistTitle->clear();
        }
        return entries;
    }
    const muzaiten::native::Json &root = *parsed;
    if (playlistTitle != nullptr) {
        *playlistTitle = jsonStringField(root, "title");
    }
    if (const auto *jsonEntries = muzaiten::native::getArray(root, "entries")) {
        for (const auto &value : *jsonEntries) {
            if (entries.size() >= kMaxPlaylistEntries) {
                break;
            }
            if (auto entry = entryFromObject(value)) {
                entries.append(*entry);
            }
        }
    }
    return entries;
}

void YouTubePlaylistFetcher::teardownProcess(bool waitForExit)
{
    auto fetch = std::move(m_activeFetch);
    if (!fetch) {
        return;
    }
    fetch->cancelled.store(true, std::memory_order_release);
    fetch->loop.post([fetch] {
        if (fetch->cancelOnLoop) {
            fetch->cancelOnLoop();
        }
        fetch->loop.quit();
    });
    if (waitForExit) {
        if (fetch->thread.joinable()) {
            fetch->thread.join();
        }
    } else if (fetch->thread.joinable()) {
        fetch->thread.detach();
    }
}

void YouTubePlaylistFetcher::cancel()
{
    teardownProcess(false);
    m_stdoutBuffer.clear();
}

void YouTubePlaylistFetcher::handleStdoutChunk(const QByteArray &chunk)
{
    if (!m_activeFetch || chunk.isEmpty()) {
        return;
    }
    if (m_stdoutBuffer.size() + chunk.size() > kMaxStdoutBufferBytes) {
        teardownProcess(false);
        m_stdoutBuffer.clear();
        emit error(QStringLiteral("Playlist output exceeded the size limit."));
        return;
    }
    m_stdoutBuffer += chunk;

    // -j emits one JSON object per line; parse complete lines with a cursor and
    // compact the remaining partial trailing line once per chunk.
    qsizetype offset = 0;
    qsizetype newline = -1;
    while ((newline = m_stdoutBuffer.indexOf('\n', offset)) >= 0) {
        const QByteArray line = m_stdoutBuffer.mid(offset, newline - offset);
        offset = newline + 1;
        if (line.trimmed().isEmpty()) {
            continue;
        }
        const auto parsed = muzaiten::native::parseJson(
            std::string_view(line.constData(), static_cast<std::size_t>(line.size())));
        if (!parsed || !parsed->is_object() || parsed->empty()) {
            continue;
        }
        const muzaiten::native::Json &obj = *parsed;
        if (m_playlistTitle.isEmpty()) {
            m_playlistTitle = jsonStringField(obj, "playlist_title");
        }
        if (auto entry = entryFromObject(obj)) {
            if (m_entries.size() >= kMaxPlaylistEntries) {
                teardownProcess(false);
                m_stdoutBuffer.clear();
                emit error(QStringLiteral("Playlist exceeded the maximum of %1 entries.").arg(kMaxPlaylistEntries));
                return;
            }
            m_entries.append(*entry);
        }
    }
    if (offset > 0) {
        m_stdoutBuffer.remove(0, offset);
    }
    emit progress(static_cast<int>(m_entries.size()));
}

void YouTubePlaylistFetcher::handleProcessFinished(int exitCode, int termSignal,
                                                   const std::string &stderrData)
{
    auto fetch = std::move(m_activeFetch);
    if (!fetch) {
        return;
    }
    if (fetch->thread.joinable()) {
        fetch->thread.join();
    }
    if (termSignal != 0 || exitCode != 0) {
        const QString stderrText =
            QString::fromUtf8(stderrData.data(), static_cast<qsizetype>(stderrData.size())).trimmed();
        emit error(stderrText.isEmpty()
                       ? QStringLiteral("yt-dlp failed (exit %1).").arg(exitCode)
                       : stderrText.section(QLatin1Char('\n'), -1));
        return;
    }
    if (m_entries.isEmpty()) {
        emit error(QStringLiteral("No tracks found in the playlist."));
        return;
    }
    emit finished(m_entries, m_playlistTitle);
}

void YouTubePlaylistFetcher::handleStartError(const QString &message)
{
    auto fetch = std::move(m_activeFetch);
    if (!fetch) {
        return;
    }
    if (fetch->thread.joinable()) {
        fetch->thread.join();
    }
    emit error(QStringLiteral("Failed to run yt-dlp: %1").arg(message));
}

void YouTubePlaylistFetcher::fetch(const QString &url)
{
    if (m_activeFetch) {
        emit error(QStringLiteral("A fetch is already running."));
        return;
    }
    const QString trimmed = url.trimmed();
    if (trimmed.isEmpty() || trimmed.startsWith(QLatin1Char('-')) || !looksLikePlaylistUrl(trimmed)) {
        emit error(QStringLiteral("Invalid YouTube playlist URL."));
        return;
    }
    const std::string tool = findExecutableInPath("yt-dlp");
    if (tool.empty()) {
        emit error(QStringLiteral("yt-dlp not found in PATH."));
        return;
    }

    m_stdoutBuffer.clear();
    m_entries.clear();
    m_playlistTitle.clear();

    // -j (newline-delimited) + --lazy-playlist stream entries as they are
    // discovered, so the UI can show progress and memory stays flat on large
    // playlists. --ignore-config keeps the fetch deterministic and independent
    // of the user's personal ~/.config/yt-dlp/config. "--" terminates options
    // before the validated URL.
    muzaiten::native::ProcessSpec spec;
    spec.executable = tool;
    const QByteArray urlUtf8 = trimmed.toUtf8();
    spec.args = {
        "--flat-playlist",
        "--lazy-playlist",
        "--ignore-config",
        "--no-warnings",
        "-j",
        "--",
        std::string(urlUtf8.constData(), static_cast<std::size_t>(urlUtf8.size())),
    };
    spec.newProcessGroup = true;
    spec.killOnParentDeath = true;

    auto fetchState = std::make_shared<ActiveFetch>();
    m_activeFetch = fetchState;
    const QPointer<YouTubePlaylistFetcher> self(this);

    fetchState->thread = std::jthread([self, fetchState, spec = std::move(spec)]() mutable {
        std::unique_ptr<muzaiten::native::AsyncProcess> proc;
        muzaiten::native::EventLoop::TimerId idleTimer = 0;
        std::string stderrBuf;

        auto armIdleTimer = [&] {
            if (idleTimer != 0) {
                fetchState->loop.cancelTimer(idleTimer);
            }
            idleTimer = fetchState->loop.scheduleAfter(
                std::chrono::milliseconds(kIdleTimeoutMs),
                [&proc] {
                    if (proc) {
                        proc->killGroup(SIGKILL);
                    }
                });
        };

        fetchState->loop.post([&] {
            if (fetchState->cancelled.load(std::memory_order_acquire)) {
                fetchState->loop.quit();
                return;
            }
            muzaiten::native::AsyncProcess::Callbacks callbacks;
            callbacks.onStdout = [&, self, fetchState](std::span<const uint8_t> data) {
                if (fetchState->cancelled.load(std::memory_order_acquire) || data.empty()) {
                    return;
                }
                armIdleTimer();
                QByteArray chunk(reinterpret_cast<const char *>(data.data()),
                                 static_cast<qsizetype>(data.size()));
                if (self) {
                    QMetaObject::invokeMethod(
                        self,
                        [self, fetchState, chunk = std::move(chunk)] {
                            if (self && self->m_activeFetch == fetchState) {
                                self->handleStdoutChunk(chunk);
                            }
                        },
                        Qt::QueuedConnection);
                }
            };
            callbacks.onStderr = [&stderrBuf](std::span<const uint8_t> data) {
                if (stderrBuf.size() >= kMaxStderrBufferBytes || data.empty()) {
                    return;
                }
                const std::size_t take = std::min(data.size(), kMaxStderrBufferBytes - stderrBuf.size());
                stderrBuf.append(reinterpret_cast<const char *>(data.data()), take);
            };
            callbacks.onExit = [&, self, fetchState](int exitCode, int termSignal) {
                if (idleTimer != 0) {
                    fetchState->loop.cancelTimer(idleTimer);
                    idleTimer = 0;
                }
                fetchState->loop.quit();
                if (fetchState->cancelled.load(std::memory_order_acquire)) {
                    return;
                }
                if (self) {
                    QMetaObject::invokeMethod(
                        self,
                        [self, fetchState, exitCode, termSignal, stderrCopy = stderrBuf] {
                            if (self && self->m_activeFetch == fetchState) {
                                self->handleProcessFinished(exitCode, termSignal, stderrCopy);
                            }
                        },
                        Qt::QueuedConnection);
                }
            };

            auto started = muzaiten::native::AsyncProcess::start(
                fetchState->loop, spec, std::move(callbacks));
            if (!started) {
                const QString msg = QString::fromUtf8(
                    started.error().data(), static_cast<qsizetype>(started.error().size()));
                fetchState->loop.quit();
                if (self && !fetchState->cancelled.load(std::memory_order_acquire)) {
                    QMetaObject::invokeMethod(
                        self,
                        [self, fetchState, msg] {
                            if (self && self->m_activeFetch == fetchState) {
                                self->handleStartError(msg);
                            }
                        },
                        Qt::QueuedConnection);
                }
                return;
            }
            proc = std::move(*started);
            fetchState->cancelOnLoop = [&proc, &idleTimer, &fetchState] {
                if (idleTimer != 0) {
                    fetchState->loop.cancelTimer(idleTimer);
                    idleTimer = 0;
                }
                if (proc) {
                    proc->killGroup(SIGKILL);
                }
            };
            armIdleTimer();
        });

        fetchState->loop.run();
        fetchState->cancelOnLoop = nullptr;
        if (idleTimer != 0) {
            fetchState->loop.cancelTimer(idleTimer);
            idleTimer = 0;
        }
        if (proc && proc->isRunning()) {
            proc->killGroup(SIGKILL);
        }
        proc.reset();
    });
}

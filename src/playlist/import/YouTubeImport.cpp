#include "playlist/import/YouTubeImport.h"

#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonValue>
#include <QProcess>
#include <QStandardPaths>
#include <QTimer>
#include <QUrl>
#include <QUrlQuery>

#include <cmath>
#include <optional>

namespace {

// Kill the fetch only after yt-dlp has produced no output for this long: a
// large but progressing playlist must not be guillotined mid-stream, while a
// genuinely hung process still dies.
constexpr int kIdleTimeoutMs = 60000;
constexpr qsizetype kMaxStdoutBufferBytes = 4 * 1024 * 1024;
constexpr qsizetype kMaxPlaylistEntries = 10000;
constexpr double kMaxDurationSecs = 86400.0 * 365.0;

QString ytDlpPath()
{
    return QStandardPaths::findExecutable(QStringLiteral("yt-dlp"));
}

// YT Music auto-generated channels are named "Artist - Topic".
QString cleanChannelName(QString name)
{
    if (name.endsWith(QStringLiteral(" - Topic"))) {
        name.chop(QStringLiteral(" - Topic").size());
    }
    return name.trimmed();
}

// Map one flat-playlist entry object to an ImportEntry, or nullopt to skip it
// (deleted/private/untitled). Shared by the -J test parser and the -j stream so
// both apply identical title/artist/duration rules.
std::optional<PlaylistImport::ImportEntry> entryFromObject(const QJsonObject &obj)
{
    const QString title = obj.value(QStringLiteral("title")).toString().trimmed();
    if (title.isEmpty() || title == QStringLiteral("[Deleted video]")
        || title == QStringLiteral("[Private video]")) {
        return std::nullopt;
    }

    // Plain-YouTube video titles are often "Artist - Title"; YT Music titles are
    // bare, with the artist on the (auto-generated) channel.
    PlaylistImport::ImportEntry entry = PlaylistImport::parseLine(title);
    if (entry.artist.isEmpty()) {
        QString channel = obj.value(QStringLiteral("channel")).toString();
        if (channel.isEmpty()) {
            channel = obj.value(QStringLiteral("uploader")).toString();
        }
        entry.artist = cleanChannelName(channel);
    }

    const double durationSecs = obj.value(QStringLiteral("duration")).toDouble();
    if (std::isfinite(durationSecs) && durationSecs > 0.0 && durationSecs <= kMaxDurationSecs) {
        entry.durationMs = static_cast<qint64>(durationSecs * 1000.0);
    }
    entry.externalId = obj.value(QStringLiteral("id")).toString();
    return entry;
}

} // namespace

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
    return !ytDlpPath().isEmpty();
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
    const QUrl parsed(trimmed, QUrl::StrictMode);
    if (!parsed.isValid() || parsed.scheme() != QStringLiteral("https") || !parsed.userInfo().isEmpty()) {
        return false;
    }
    const QString host = parsed.host().toLower();
    if (host != QStringLiteral("youtube.com") && !host.endsWith(QStringLiteral(".youtube.com")) && host != QStringLiteral("youtu.be")) {
        return false;
    }
    return QUrlQuery(parsed).hasQueryItem(QStringLiteral("list"))
        || parsed.path().startsWith(QStringLiteral("/playlist"));
}

QVector<PlaylistImport::ImportEntry> YouTubePlaylistFetcher::entriesFromJson(
    const QByteArray &json, QString *playlistTitle)
{
    QVector<PlaylistImport::ImportEntry> entries;
    const QJsonObject root = QJsonDocument::fromJson(json).object();
    if (playlistTitle != nullptr) {
        *playlistTitle = root.value(QStringLiteral("title")).toString();
    }
    const QJsonArray jsonEntries = root.value(QStringLiteral("entries")).toArray();
    for (const QJsonValue &value : jsonEntries) {
        if (entries.size() >= kMaxPlaylistEntries) {
            break;
        }
        if (auto entry = entryFromObject(value.toObject())) {
            entries.append(*entry);
        }
    }
    return entries;
}

void YouTubePlaylistFetcher::teardownProcess(bool waitForExit)
{
    if (m_process == nullptr) {
        return;
    }
    QProcess *process = m_process;
    m_process = nullptr;
    if (m_idleTimer != nullptr) {
        m_idleTimer->stop();
        m_idleTimer = nullptr;
    }
    process->disconnect(this);
    if (process->state() != QProcess::NotRunning) {
        process->kill();
        process->waitForFinished(waitForExit ? 1000 : 250);
    }
    if (waitForExit) {
        delete process;
    } else {
        process->deleteLater();
    }
}

void YouTubePlaylistFetcher::cancel()
{
    teardownProcess(false);
    m_stdoutBuffer.clear();
}

void YouTubePlaylistFetcher::readLines()
{
    if (m_process == nullptr) {
        return;
    }
    if (m_idleTimer != nullptr) {
        m_idleTimer->start();  // restart the inactivity countdown on fresh output
    }
    const QByteArray chunk = m_process->readAllStandardOutput();
    if (chunk.isEmpty()) {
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
        const QJsonObject obj = QJsonDocument::fromJson(line).object();
        if (obj.isEmpty()) {
            continue;
        }
        if (m_playlistTitle.isEmpty()) {
            m_playlistTitle = obj.value(QStringLiteral("playlist_title")).toString();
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

void YouTubePlaylistFetcher::fetch(const QString &url)
{
    if (m_process != nullptr) {
        emit error(QStringLiteral("A fetch is already running."));
        return;
    }
    const QString trimmed = url.trimmed();
    if (trimmed.isEmpty() || trimmed.startsWith(QLatin1Char('-')) || !looksLikePlaylistUrl(trimmed)) {
        emit error(QStringLiteral("Invalid YouTube playlist URL."));
        return;
    }
    const QString tool = ytDlpPath();
    if (tool.isEmpty()) {
        emit error(QStringLiteral("yt-dlp not found in PATH."));
        return;
    }

    m_stdoutBuffer.clear();
    m_entries.clear();
    m_playlistTitle.clear();

    m_process = new QProcess(this);
    m_process->setProgram(tool);
    // -j (newline-delimited) + --lazy-playlist stream entries as they are
    // discovered, so the UI can show progress and memory stays flat on large
    // playlists. --ignore-config keeps the fetch deterministic and independent
    // of the user's personal ~/.config/yt-dlp/config. "--" terminates options
    // before the validated URL.
    m_process->setArguments({QStringLiteral("--flat-playlist"),
                             QStringLiteral("--lazy-playlist"),
                             QStringLiteral("--ignore-config"),
                             QStringLiteral("--no-warnings"),
                             QStringLiteral("-j"),
                             QStringLiteral("--"),
                             trimmed});

    m_idleTimer = new QTimer(m_process);
    m_idleTimer->setSingleShot(true);
    m_idleTimer->setInterval(kIdleTimeoutMs);
    connect(m_idleTimer, &QTimer::timeout, m_process, &QProcess::kill);

    connect(m_process, &QProcess::readyReadStandardOutput, this,
            &YouTubePlaylistFetcher::readLines);

    connect(m_process, &QProcess::finished, this,
            [this](int exitCode, QProcess::ExitStatus status) {
                if (m_process == nullptr) {
                    return;  // errorOccurred() or cancel() already cleaned up
                }
                readLines();  // drain any tail output before tearing down
                if (m_process == nullptr) {
                    return;  // readLines() aborted on size/entry cap
                }
                QProcess *process = m_process;
                m_process = nullptr;
                m_idleTimer = nullptr;  // child of process; deleted with it below
                const QString stderrText =
                    QString::fromUtf8(process->readAllStandardError()).trimmed();
                process->deleteLater();
                if (status != QProcess::NormalExit || exitCode != 0) {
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
            });
    connect(m_process, &QProcess::errorOccurred, this, [this](QProcess::ProcessError) {
        if (m_process == nullptr) {
            return;  // finished() already handled it
        }
        QProcess *process = m_process;
        m_process = nullptr;
        m_idleTimer = nullptr;
        process->deleteLater();
        emit error(QStringLiteral("Failed to run yt-dlp: %1").arg(process->errorString()));
    });

    m_idleTimer->start();
    m_process->start();
}

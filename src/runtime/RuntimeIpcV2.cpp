#include "runtime/RuntimeIpcV2.h"

#include "artwork/ArtworkSignerClient.h"
#include "app/AppCore.h"
#include "app/AppPaths.h"
#include "app/LegacyConversion.h"
#include "app/LegacySource.h"
#include "app/RecoveryFolder.h"
#include "app/StoreGeneration.h"
#include "app/StorePathChecks.h"
#include "core/Album.h"
#include "core/AllocatorTuning.h"
#include "core/Artist.h"
#include "core/GenreTags.h"
#include "core/MediaRef.h"
#include "core/MetadataBlob.h"
#include "core/MusicSort.h"
#include "core/Playlist.h"
#include "core/QueuePlaylistDiff.h"
#include "core/Rating.h"
#include "core/ScanRoot.h"
#include "core/ScanReadWitness.h"
#include "core/SecretRedactor.h"
#include "core/TrackJson.h"
#include "db/Database.h"
#include "db/PlaylistDatabase.h"
#include "db/SettingsStore.h"
#include "domain/Checkpoint.h"
#include "domain/CheckpointRestore.h"
#include "domain/CoreStore.h"
#include "domain/DomainCommands.h"
#include "domain/DomainCoordinator.h"
#include "extensions/ExtensionArtwork.h"
#include "extensions/ExtensionAuth.h"
#include "extensions/ExtensionCatalogueWire.h"
#include "extensions/ServiceRouting.h"
#include "extensions/ExtensionHost.h"
#include "extensions/ExtensionSecrets.h"
#include "features/FeatureStore.h"
#include "ui/AudioAnalysisData.h"
#include "features/QueryEmbedding.h"
#include "features/QueryVectorCache.h"
#include "fs/LinkRoot.h"
#include "musicdata/TypeId.h"
#include "playback/AudioDeviceControl.h"
#include "playback/PlaybackBackend.h"
#include "playback/PlaybackProfileJson.h"
#include "player/PlayerCore.h"
#include "playlist/PlaylistImport.h"
#include "playlist/PlaylistExport.h"
#include "playlist/import/YouTubeImport.h"
#include "playlist/PlaylistMatcher.h"
#include "playlist/PlaylistMatchIndex.h"
#include "reco/GenreCuration.h"
#include "reco/RadioProfile.h"
#include "reco/RadioProfileExchange.h"
#include "reco/RadioSession.h"
#include "reco/SelectedRadioLibrary.h"
#include "reco/TasteProfile.h"
#include "reco/TrackScorer.h"
#include "runtime/AnalysisService.h"
#include "runtime/ImportService.h"
#include "runtime/LibraryReader.h"
#include "runtime/LocalCatalogue.h"
#include "runtime/OutputController.h"
#include "runtime/PlaybackStateKeeper.h"
#include "runtime/QueueSession.h"
#include "runtime/ObservedPlaylists.h"
#include "runtime/ObservedPlayback.h"
#include "runtime/RemotePlaylist.h"
#include "runtime/RatingSyncService.h"
#include "scanner/ArtworkSizing.h"
#include "scanner/LibraryScanner.h"
#include "scanner/TagReader.h"
#include "scrobble/LastFmScrobbler.h"
#include "scrobble/ListenBrainzHub.h"
#include "scrobble/ListenBrainzUrl.h"
#include "scrobble/ListenHistoryStore.h"
#include "scrobble/ScrobbleDeliveryStore.h"
#include "scrobble/ScrobbleDestination.h"
#include "search/Exclusion.h"
#include "search/RankConfig.h"
#include "search/SearchIndex.h"
#include "search/SearchQuery.h"
#include "search/SearchRecord.h"
#include "search/SearchSource.h"

#include <QCryptographicHash>
#include <QCryptographicHash>
#include <QDateTime>
#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QPointer>
#include <QFutureWatcher>
#include <QRegularExpression>
#include <QScopeGuard>
#include <QThread>
#include <QTimeZone>
#include <QTimer>
#include <QSocketNotifier>

#include <pthread.h>
#include <set>
#include <sys/resource.h>
#include <QUrl>
#include <QUrlQuery>
#include <QXmlStreamReader>
#include <QtConcurrent/QtConcurrentRun>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <limits>
#include <utility>

#ifdef Q_OS_UNIX
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace {

constexpr int kDefaultListLimit = 500;
constexpr int kMaxCollectionLimit = 10'000'000;
constexpr int kDefaultSearchLimit = 100;
constexpr int kDefaultHistoryLimit = 100;
constexpr int kDefaultSnapshotLimit = 200;
constexpr qsizetype kMaxArtworkNegativeCacheEntries = 4096;

QJsonObject makeError(const QString &message, const QString &code = {})
{
    QJsonObject out{{QStringLiteral("error"), message}};
    if (!code.isEmpty()) out.insert(QStringLiteral("code"), code);
    return out;
}

QString inferNoticeSeverity(const QString &message)
{
    const QString lower = message.toLower();
    static const QStringList kErrorTerms{
        QStringLiteral("failed"),       QStringLiteral("fail"),        QStringLiteral("error"),
        QStringLiteral("unable"),       QStringLiteral("could not"),   QStringLiteral("cannot"),
        QStringLiteral("can't"),        QStringLiteral("expired"),     QStringLiteral("unavailable"),
        QStringLiteral("stalled"),      QStringLiteral("refused"),     QStringLiteral("denied"),
        QStringLiteral("rejected"),     QStringLiteral("corrupt"),     QStringLiteral("damaged"),
        QStringLiteral("missing"),      QStringLiteral("timed out"),   QStringLiteral("timeout"),
        QStringLiteral("unreachable"),  QStringLiteral("broken"),      QStringLiteral("invalid"),
        QStringLiteral("unauthorized"), QStringLiteral("forbidden"),
    };
    for (const QString &term : kErrorTerms) {
        if (lower.contains(term)) return QStringLiteral("error");
    }
    static const QStringList kWarningTerms{
        QStringLiteral("warning"),   QStringLiteral("warn"),     QStringLiteral("retry"),
        QStringLiteral("retrying"),  QStringLiteral("slow"),     QStringLiteral("degraded"),
        QStringLiteral("fallback"),  QStringLiteral("offline"),  QStringLiteral("rate limit"),
        QStringLiteral("rate-limit"),
    };
    for (const QString &term : kWarningTerms) {
        if (lower.contains(term)) return QStringLiteral("warning");
    }
    return QStringLiteral("info");
}

bool isPlaybackNoticeMessage(const QString &message)
{
    const QString lower = message.toLower();
    static const QStringList kPlaybackTerms{
        QStringLiteral("play"),     QStringLiteral("audio"),    QStringLiteral("stream"),
        QStringLiteral("decoder"),  QStringLiteral("output"),   QStringLiteral("device"),
        QStringLiteral("alsa"),     QStringLiteral("pipewire"), QStringLiteral("pulse"),
        QStringLiteral("stall"),    QStringLiteral("buffer"),   QStringLiteral("track"),
        QStringLiteral("mpv"),      QStringLiteral("ffmpeg"),   QStringLiteral("gstreamer"),
        QStringLiteral("tidal"),    QStringLiteral("qobuz"),    QStringLiteral("bandcamp"),
        QStringLiteral("subsonic"),
    };
    for (const QString &term : kPlaybackTerms) {
        if (lower.contains(term)) return true;
    }
    return false;
}

QString playInstanceStateName(muzaiten::PlayInstanceState state)
{
    using S = muzaiten::PlayInstanceState;
    switch (state) {
    case S::None: return QStringLiteral("none");
    case S::Pending: return QStringLiteral("pending");
    case S::Audible: return QStringLiteral("audible");
    case S::Paused: return QStringLiteral("paused");
    case S::Ended: return QStringLiteral("ended");
    case S::Refused: return QStringLiteral("refused");
    }
    return QStringLiteral("none");
}

QString cleanDirPath(const QString &raw)
{
    const QString trimmed = raw.trimmed();
    if (trimmed.isEmpty()) return {};
    QString cleaned = QDir::cleanPath(QFileInfo(trimmed).absoluteFilePath());
    if (cleaned.size() > 1 && cleaned.endsWith(QLatin1Char('/'))) {
        cleaned.chop(1);
    }
    return cleaned;
}

QString scrobbleStorageOutcomeText(ScrobbleSessions::Result result)
{
    using R = ScrobbleSessions::Result;
    switch (result) {
    case R::Ok: return QStringLiteral("Credential available");
    case R::Missing: return QStringLiteral("No credential configured");
    case R::Locked: return QStringLiteral("Credential storage is locked");
    case R::Denied: return QStringLiteral("Credential storage access was denied");
    case R::Unavailable: return QStringLiteral("Credential storage is unavailable");
    case R::Busy: return QStringLiteral("Credential storage is busy");
    case R::Cancelled: return QStringLiteral("The destination or storage changed");
    case R::ReadOnly: return QStringLiteral("Credential storage is read-only");
    case R::Damaged: return QStringLiteral("The credential vault is damaged");
    case R::Unsupported: return QStringLiteral("The credential vault format is unsupported");
    case R::AuthenticationFailed: return QStringLiteral("The vault passphrase was rejected");
    case R::InvalidPassphrase: return QStringLiteral("Invalid passphrase");
    case R::WrongProfile: return QStringLiteral("The vault belongs to a different profile");
    case R::Conflict: return QStringLiteral("The stored values conflict or changed during verification");
    case R::VolatileDestination: return QStringLiteral("Choose a persistent keyring collection");
    }
    return QStringLiteral("Credential storage is unavailable");
}

QVector<QPair<QString, QString>> enumerateAlsaCardsFallback()
{
    QVector<QPair<QString, QString>> cards;
    QFile f(QStringLiteral("/proc/asound/cards"));
    if (!f.open(QIODevice::ReadOnly | QIODevice::Text)) {
        return cards;
    }
    static const QRegularExpression re(
        QStringLiteral(R"(^\s*(\d+)\s+\[.*?\]\s*:\s*\S+\s+-\s+(.+)$)"));
    const QString text = QString::fromLocal8Bit(f.readAll());
    for (const QString &line : text.split(QLatin1Char('\n'))) {
        const QRegularExpressionMatch m = re.match(line);
        if (!m.hasMatch()) continue;
        const QString index = m.captured(1).trimmed();
        const QString name = m.captured(2).trimmed();
        const QString hw = QStringLiteral("hw:%1").arg(index);
        cards.append({name, hw});
    }
    return cards;
}

QString outputRouteName(OutputStatus::Route route)
{
    switch (route) {
    case OutputStatus::Route::System: return QStringLiteral("system");
    case OutputStatus::Route::Preferred: return QStringLiteral("preferred");
    case OutputStatus::Route::Waiting: return QStringLiteral("waiting");
    case OutputStatus::Route::Fallback: return QStringLiteral("fallback");
    case OutputStatus::Route::Direct: return QStringLiteral("direct");
    case OutputStatus::Route::Unsupported: return QStringLiteral("unsupported");
    }
    return QStringLiteral("system");
}

double cosineSimilarity(const QVector<float> &left, const QVector<float> &right)
{
    if (left.isEmpty() || left.size() != right.size()) {
        return std::numeric_limits<double>::quiet_NaN();
    }
    double dot = 0.0;
    double leftNorm = 0.0;
    double rightNorm = 0.0;
    for (qsizetype i = 0; i < left.size(); ++i) {
        const double a = left.at(i);
        const double b = right.at(i);
        if (!std::isfinite(a) || !std::isfinite(b)) {
            return std::numeric_limits<double>::quiet_NaN();
        }
        dot += a * b;
        leftNorm += a * a;
        rightNorm += b * b;
    }
    if (!(leftNorm > 0.0) || !(rightNorm > 0.0)) {
        return std::numeric_limits<double>::quiet_NaN();
    }
    return dot / (std::sqrt(leftNorm) * std::sqrt(rightNorm));
}

QString resolvePlaylistEntryPath(const QString &rawPath, const QDir &baseDir)
{
    QString p = rawPath.trimmed();
    if (p.isEmpty()) return {};
    if (p.startsWith(QLatin1String("file://"), Qt::CaseInsensitive)) {
        const QUrl url(p);
        if (url.isLocalFile()) {
            p = url.toLocalFile();
        }
    }
    if (p.contains(QLatin1String("://"))) {
        return p;
    }
    const QFileInfo fi(p);
    if (fi.isAbsolute()) {
        return QDir::cleanPath(p);
    }
    return QDir::cleanPath(baseDir.filePath(p));
}

QVector<PlaylistImport::ImportEntry> parsePlsFile(const QString &filePath, QString *errorOut)
{
    QFile file(filePath);
    if (!file.open(QIODevice::ReadOnly | QIODevice::Text)) {
        if (errorOut) *errorOut = QStringLiteral("Could not open playlist file: %1").arg(file.errorString());
        return {};
    }
    QMap<int, QString> files;
    QMap<int, QString> titles;
    QMap<int, qint64> lengths;
    static const QRegularExpression keyRe(QStringLiteral("^(File|Title|Length)(\\d+)=(.*)$"),
                                          QRegularExpression::CaseInsensitiveOption);
    while (!file.atEnd()) {
        const QString line = QString::fromUtf8(file.readLine()).trimmed();
        const auto m = keyRe.match(line);
        if (!m.hasMatch()) continue;
        const QString kind = m.captured(1).toLower();
        const int idx = m.captured(2).toInt();
        const QString val = m.captured(3).trimmed();
        if (idx <= 0) continue;
        if (kind == QLatin1String("file")) files.insert(idx, val);
        else if (kind == QLatin1String("title")) titles.insert(idx, val);
        else if (kind == QLatin1String("length")) lengths.insert(idx, val.toLongLong());
    }
    QVector<PlaylistImport::ImportEntry> entries;
    for (auto it = files.cbegin(); it != files.cend(); ++it) {
        const int idx = it.key();
        const QString titleText = titles.value(idx);
        PlaylistImport::ImportEntry entry = !titleText.isEmpty()
            ? PlaylistImport::parseLine(titleText)
            : PlaylistImport::parseLine(QFileInfo(it.value()).completeBaseName());
        entry.directPath = it.value();
        if (entry.rawLine.isEmpty()) entry.rawLine = it.value();
        const qint64 secs = lengths.value(idx, 0);
        if (secs > 0) entry.durationMs = secs * 1000;
        entries.push_back(std::move(entry));
    }
    return entries;
}

QVector<PlaylistImport::ImportEntry> parseXspfFile(const QString &filePath, QString *playlistTitleOut,
                                                   QString *errorOut)
{
    QFile file(filePath);
    if (!file.open(QIODevice::ReadOnly | QIODevice::Text)) {
        if (errorOut) *errorOut = QStringLiteral("Could not open playlist file: %1").arg(file.errorString());
        return {};
    }
    QXmlStreamReader xml(&file);
    QVector<PlaylistImport::ImportEntry> entries;
    bool inTrackList = false;
    bool inTrack = false;
    PlaylistImport::ImportEntry current;
    while (!xml.atEnd()) {
        const auto token = xml.readNext();
        if (token == QXmlStreamReader::StartElement) {
            const QString name = xml.name().toString().toLower();
            if (name == QLatin1String("tracklist")) {
                inTrackList = true;
            } else if (inTrackList && name == QLatin1String("track")) {
                inTrack = true;
                current = {};
            } else if (!inTrackList && !inTrack && name == QLatin1String("title")) {
                const QString title = xml.readElementText().trimmed();
                if (playlistTitleOut && playlistTitleOut->isEmpty()) *playlistTitleOut = title;
            } else if (inTrack) {
                if (name == QLatin1String("location")) current.directPath = xml.readElementText().trimmed();
                else if (name == QLatin1String("title")) current.title = xml.readElementText().trimmed();
                else if (name == QLatin1String("creator")) current.artist = xml.readElementText().trimmed();
                else if (name == QLatin1String("album")) current.album = xml.readElementText().trimmed();
                else if (name == QLatin1String("annotation")) current.comment = xml.readElementText().trimmed();
                else if (name == QLatin1String("duration")) {
                    const qint64 ms = xml.readElementText().trimmed().toLongLong();
                    if (ms > 0) current.durationMs = ms;
                }
            }
        } else if (token == QXmlStreamReader::EndElement) {
            const QString name = xml.name().toString().toLower();
            if (name == QLatin1String("track") && inTrack) {
                inTrack = false;
                if (!current.directPath.isEmpty() || !current.title.isEmpty()) {
                    if (current.title.isEmpty() && !current.directPath.isEmpty()) {
                        const auto guessed = PlaylistImport::parseLine(QFileInfo(current.directPath).completeBaseName());
                        current.title = guessed.title;
                        if (current.artist.isEmpty()) current.artist = guessed.artist;
                    }
                    if (current.rawLine.isEmpty()) {
                        current.rawLine = !current.directPath.isEmpty() ? current.directPath : current.title;
                    }
                    entries.push_back(std::move(current));
                }
            } else if (name == QLatin1String("tracklist")) {
                inTrackList = false;
            }
        }
    }
    if (xml.hasError() && errorOut) {
        *errorOut = QStringLiteral("Invalid XSPF playlist XML: %1").arg(xml.errorString());
        return {};
    }
    return entries;
}

QString checkpointDigestHex(const muzaiten::musicdata::BundleRecoveryPoint &point)
{
    return QString::fromLatin1(
        QByteArray(reinterpret_cast<const char *>(point.digest.data()), static_cast<qsizetype>(point.digest.size())).toHex());
}

QString checkpointKindName(muzaiten::domain::CheckpointPointKind kind)
{
    using muzaiten::domain::CheckpointPointKind;
    switch (kind) {
    case CheckpointPointKind::Current: return QStringLiteral("current");
    case CheckpointPointKind::Retained: return QStringLiteral("retained");
    case CheckpointPointKind::Prefix: return QStringLiteral("prefix");
    }
    return QStringLiteral("current");
}

qint64 checkpointDirSizeBytes(const QString &dirPath)
{
    qint64 total = 0;
    QDirIterator it(dirPath, QDir::Files, QDirIterator::Subdirectories);
    while (it.hasNext()) {
        it.next();
        total += it.fileInfo().size();
    }
    return total;
}

bool pathOverlapsProfile(const std::filesystem::path &candidate, const AppPaths::Profile &profile)
{
    try {
        const auto resolved = StorePaths::resolvedPath(QFile::decodeName(candidate.c_str()));
        for (const auto &path : {profile.root, profile.data, profile.state, profile.cache, profile.config}) {
            if (path.isEmpty()) continue;
            const auto storage = StorePaths::resolvedPath(path);
            if (StorePaths::within(resolved, storage) || StorePaths::within(storage, resolved)) {
                return true;
            }
        }
    } catch (const StorePaths::Refusal &) {
        return true;
    }
    return false;
}

int parseClampedInt(const QJsonObject &args, const QString &key, int fallback, int minVal, int maxVal)
{
    if (!args.contains(key)) return fallback;
    const qint64 raw = args.value(key).toInteger(fallback);
    return static_cast<int>(std::clamp<qint64>(raw, minVal, maxVal));
}

// Computes [start, end) slice bounds for a collection of `total` items.
// `limit == 0` is unbounded and returns all items from `start` through `total`.
std::pair<int, int> computeCollectionSlice(int total, int offset, int limit) noexcept
{
    const int start = std::clamp(offset, 0, total);
    if (limit <= 0) {
        return {start, total};
    }
    const int remaining = total - start;
    return {start, start + std::min(remaining, limit)};
}

constexpr qsizetype kArtworkSyncMaxItems = 96;
constexpr qsizetype kArtworkReadyMaxBatch = 64;
constexpr int kLocalArtworkLimit = 16;
constexpr int kArtworkReadyCoalesceMs = 16;
constexpr qint64 kArtworkDwellLocalMs = 100;
constexpr qint64 kArtworkDwellExtensionMs = 150;
constexpr qint64 kArtworkDwellIdleOverrideMs = 80;
constexpr qint64 kArtworkPrefetchIdleMs = 250;

qint64 artworkSyncNowMs() noexcept
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

bool isValidSha256HexString(const QString &s) noexcept
{
    if (s.size() != 64) return false;
    for (const QChar c : s) {
        const ushort u = c.unicode();
        const bool ok = (u >= '0' && u <= '9') || (u >= 'a' && u <= 'f');
        if (!ok) return false;
    }
    return true;
}

QString bytesToLowerHexString(std::span<const std::uint8_t> bytes)
{
    if (bytes.empty()) return {};
    static constexpr char kHex[] = "0123456789abcdef";
    QString out;
    out.reserve(static_cast<qsizetype>(bytes.size() * 2));
    for (const std::uint8_t b : bytes) {
        out.append(QLatin1Char(kHex[b >> 4]));
        out.append(QLatin1Char(kHex[b & 0x0FU]));
    }
    return out;
}

QJsonObject buildArtworkSyncResultObject(const QString &key,
                                         const QString &status,
                                         const QString &path,
                                         const QString &contentId,
                                         int tier,
                                         bool opaque,
                                         std::optional<std::uint32_t> avgRgb,
                                         const QString &paletteHex = {},
                                         const QString &placeholderHex = {})
{
    QJsonObject obj{
        {QStringLiteral("key"), key},
        {QStringLiteral("status"), status},
        {QStringLiteral("path"), path},
        {QStringLiteral("content_id"), contentId},
        {QStringLiteral("tier"), tier},
        {QStringLiteral("opaque"), opaque},
    };
    if (avgRgb.has_value()) obj.insert(QStringLiteral("avg_rgb"), static_cast<qint64>(*avgRgb));
    if (!paletteHex.isEmpty()) obj.insert(QStringLiteral("palette"), paletteHex);
    if (!placeholderHex.isEmpty()) obj.insert(QStringLiteral("placeholder"), placeholderHex);
    return obj;
}

muzaiten::artwork::Priority parseArtworkPriority(const QJsonObject &args, bool isCurrentTrack) noexcept
{
    const QString p = args.value(QStringLiteral("priority")).toString().trimmed().toLower();
    if (p == QLatin1String("critical") || p == QLatin1String("p0")) return muzaiten::artwork::Priority::Critical;
    if (p == QLatin1String("prefetch") || p == QLatin1String("p2")) return muzaiten::artwork::Priority::Prefetch;
    if (p == QLatin1String("viewport") || p == QLatin1String("p1")) return muzaiten::artwork::Priority::Viewport;
    return isCurrentTrack ? muzaiten::artwork::Priority::Critical : muzaiten::artwork::Priority::Viewport;
}

QString localArtworkNegativeKey(const QString &directory, const QString &filePath, int tier)
{
    return directory + QLatin1Char('\x1f') + filePath + QLatin1Char('\x1f') + QString::number(tier);
}

muzaiten::artwork::ExtensionRequest coverRequest(
    const QString &extension, const QString &owner, const QString &subject,
    const QString &ref, const QString &sha, bool provisional)
{
    return {extension.toStdString(), owner.toStdString(), subject.toStdString(),
            ref.toStdString(), sha.toStdString(), provisional};
}

QString extensionArtworkNegativeKey(const QString &extensionId, const QString &connectionId,
                                    const QString &artworkRef, const QString &sha256, int tier)
{
    return extensionId + QLatin1Char('\x1f') + connectionId + QLatin1Char('\x1f')
        + artworkRef + QLatin1Char('\x1f') + sha256 + QLatin1Char('\x1f')
        + QString::number(tier);
}

QString hashHexShort(const QString &input)
{
    return QString::fromLatin1(QCryptographicHash::hash(input.toUtf8(), QCryptographicHash::Sha256).toHex().left(32));
}

QString playlistItemStatusName(PlaylistItemStatus status)
{
    switch (status) {
    case PlaylistItemStatus::Matched: return QStringLiteral("matched");
    case PlaylistItemStatus::Missing: return QStringLiteral("missing");
    case PlaylistItemStatus::Pending: return QStringLiteral("pending");
    case PlaylistItemStatus::MultiMatch: return QStringLiteral("multi_match");
    case PlaylistItemStatus::Approximate: return QStringLiteral("approximate");
    }
    return QStringLiteral("matched");
}

// Convert sorted UTF-16 QChar positions from Search::highlightPositions into
// coalesced UTF-8 byte-offset [start, end] pairs for the given string.
QJsonArray utf8HighlightSpans(const QString &text, const QVector<int> &utf16Positions)
{
    QJsonArray out;
    if (text.isEmpty() || utf16Positions.isEmpty()) return out;

    const qsizetype len = text.size();
    QVector<int> byteStart(len);
    QVector<int> byteEnd(len);
    int byteOff = 0;
    for (qsizetype i = 0; i < len; ++i) {
        const QChar ch = text.at(i);
        if (ch.isHighSurrogate() && i + 1 < len && text.at(i + 1).isLowSurrogate()) {
            byteStart[i] = byteOff;
            byteEnd[i] = byteOff + 4;
            byteStart[i + 1] = byteOff;
            byteEnd[i + 1] = byteOff + 4;
            byteOff += 4;
            ++i;
            continue;
        }
        const ushort u = ch.unicode();
        const int width = u < 0x80 ? 1 : (u < 0x800 ? 2 : 3);
        byteStart[i] = byteOff;
        byteEnd[i] = byteOff + width;
        byteOff += width;
    }

    int curStart = -1;
    int curEnd = -1;
    for (const int pos : utf16Positions) {
        if (pos < 0 || pos >= static_cast<int>(len)) continue;
        const int s = byteStart.at(pos);
        const int e = byteEnd.at(pos);
        if (curStart < 0) {
            curStart = s;
            curEnd = e;
        } else if (s <= curEnd) {
            curEnd = std::max(curEnd, e);
        } else {
            out.append(QJsonArray{curStart, curEnd});
            curStart = s;
            curEnd = e;
        }
    }
    if (curStart >= 0) {
        out.append(QJsonArray{curStart, curEnd});
    }
    return out;
}

QJsonObject computeResultSpans(const Track &track, const Search::SearchQuery &query, bool fuzzy)
{
    const QString title = track.title.isEmpty() && !track.path.isEmpty() ? track.filename : track.title;
    const QString path = TrackJson::publicPath(track.path);
    return {
        {QStringLiteral("title"),
         utf8HighlightSpans(title, Search::highlightPositions(title, query, Search::HighlightField::Title, fuzzy))},
        {QStringLiteral("artist"),
         utf8HighlightSpans(track.artistName,
                            Search::highlightPositions(track.artistName, query, Search::HighlightField::Artist, fuzzy))},
        {QStringLiteral("album"),
         utf8HighlightSpans(track.albumTitle,
                            Search::highlightPositions(track.albumTitle, query, Search::HighlightField::Album, fuzzy))},
        {QStringLiteral("path"),
         utf8HighlightSpans(path, Search::highlightPositions(path, query, Search::HighlightField::Path, fuzzy))},
    };
}

QString subjectKindName(ExtensionCatalogue::SubjectKind kind)
{
    using ExtensionCatalogue::SubjectKind;
    switch (kind) {
    case SubjectKind::Track: return QStringLiteral("track");
    case SubjectKind::Recording: return QStringLiteral("recording");
    case SubjectKind::Release: return QStringLiteral("release");
    case SubjectKind::ReleaseGroup: return QStringLiteral("release_group");
    case SubjectKind::Artist: return QStringLiteral("artist");
    case SubjectKind::Work: return QStringLiteral("work");
    case SubjectKind::Playlist: return QStringLiteral("playlist");
    case SubjectKind::Genre: return QStringLiteral("genre");
    case SubjectKind::Link: return QStringLiteral("link");
    }
    return QStringLiteral("track");
}

std::optional<ExtensionCatalogue::SubjectKind> parseSubjectKind(const QString &name)
{
    using ExtensionCatalogue::SubjectKind;
    const QString lower = name.trimmed().toLower();
    if (lower == QLatin1String("track")) return SubjectKind::Track;
    if (lower == QLatin1String("recording")) return SubjectKind::Recording;
    if (lower == QLatin1String("release") || lower == QLatin1String("album")) return SubjectKind::Release;
    if (lower == QLatin1String("release_group") || lower == QLatin1String("release-group")) return SubjectKind::ReleaseGroup;
    if (lower == QLatin1String("artist")) return SubjectKind::Artist;
    if (lower == QLatin1String("work")) return SubjectKind::Work;
    if (lower == QLatin1String("playlist")) return SubjectKind::Playlist;
    if (lower == QLatin1String("genre")) return SubjectKind::Genre;
    if (lower == QLatin1String("link")) return SubjectKind::Link;
    return std::nullopt;
}

QString reportedScopeName(ExtensionCatalogue::ReportedScope scope)
{
    switch (scope) {
    case ExtensionCatalogue::ReportedScope::Unspecified: return QStringLiteral("unspecified");
    case ExtensionCatalogue::ReportedScope::Account: return QStringLiteral("account");
    case ExtensionCatalogue::ReportedScope::Public: return QStringLiteral("public");
    }
    return QStringLiteral("unspecified");
}

QString playabilityName(ExtensionCatalogue::Playability p)
{
    switch (p) {
    case ExtensionCatalogue::Playability::Unknown: return QStringLiteral("unknown");
    case ExtensionCatalogue::Playability::Playable: return QStringLiteral("playable");
    case ExtensionCatalogue::Playability::Unplayable: return QStringLiteral("unplayable");
    }
    return QStringLiteral("unknown");
}

template <typename T>
const T *factValue(const ExtensionCatalogue::Fact<T> &fact)
{
    return std::get_if<T>(&fact);
}

QJsonObject referenceToJson(const ExtensionCatalogue::Reference &ref)
{
    return {
        {QStringLiteral("service"), ref.service},
        {QStringLiteral("item"), ref.item},
        {QStringLiteral("key"), ref.key},
    };
}

QJsonObject catalogueItemToJson(const ExtensionCatalogue::Item &item)
{
    QJsonObject src = referenceToJson(item.source.ref);
    src.insert(QStringLiteral("scope"), reportedScopeName(item.source.reportedScope));

    QJsonObject obj{
        {QStringLiteral("source"), src},
        {QStringLiteral("kind"), subjectKindName(item.kind)},
        {QStringLiteral("playable"), playabilityName(item.playability())},
        {QStringLiteral("deliverable"), item.isDeliverable()},
        {QStringLiteral("delivering_key"), item.deliveringKey()},
    };

    if (!item.occurrenceKey.isEmpty()) obj.insert(QStringLiteral("occurrence_key"), item.occurrenceKey);
    if (item.addedAtMs) obj.insert(QStringLiteral("added_at_ms"), *item.addedAtMs);
    if (const auto *title = factValue(item.fields.title)) obj.insert(QStringLiteral("title"), *title);
    if (const auto *name = factValue(item.fields.name)) obj.insert(QStringLiteral("name"), *name);
    if (const auto *rel = factValue(item.fields.released)) obj.insert(QStringLiteral("released"), *rel);
    if (const auto *origRel = factValue(item.fields.originalReleased)) obj.insert(QStringLiteral("original_released"), *origRel);
    if (const auto *ver = factValue(item.fields.version)) obj.insert(QStringLiteral("version"), *ver);
    if (const auto *dur = factValue(item.fields.durationMs)) obj.insert(QStringLiteral("duration_ms"), static_cast<qint64>(*dur));
    if (const auto *exp = factValue(item.fields.explicitContent)) obj.insert(QStringLiteral("explicit"), *exp);
    if (const auto *sup = factValue(item.supplier)) obj.insert(QStringLiteral("supplier"), *sup);

    if (const auto *credits = factValue(item.fields.credits)) {
        QJsonArray arr;
        QString joined;
        for (const auto &c : *credits) {
            QJsonObject co{{QStringLiteral("name"), c.name}};
            if (c.join) co.insert(QStringLiteral("join"), *c.join);
            if (c.artist) {
                QJsonObject a = referenceToJson(c.artist->ref);
                a.insert(QStringLiteral("scope"), reportedScopeName(c.artist->reportedScope));
                co.insert(QStringLiteral("artist"), a);
            }
            arr.append(co);
            joined += c.name;
            if (c.join) joined += *c.join;
        }
        obj.insert(QStringLiteral("credits"), arr);
        if (!joined.isEmpty()) obj.insert(QStringLiteral("artist"), joined);
    }
    if (const auto *genres = factValue(item.fields.genres)) {
        obj.insert(QStringLiteral("genres"), QJsonArray::fromStringList(QStringList(genres->cbegin(), genres->cend())));
    }
    if (const auto *labels = factValue(item.fields.labels)) {
        obj.insert(QStringLiteral("labels"), QJsonArray::fromStringList(QStringList(labels->cbegin(), labels->cend())));
    }
    if (item.trackNumber) obj.insert(QStringLiteral("track_number"), *item.trackNumber);
    if (item.discNumber) obj.insert(QStringLiteral("disc_number"), *item.discNumber);
    if (!item.likeStatus.isEmpty()) obj.insert(QStringLiteral("like_status"), item.likeStatus);

    if (item.artwork) {
        QJsonObject art{
            {QStringLiteral("ref"), item.artwork->ref},
            {QStringLiteral("handle"), item.artwork->handle.isNull()
                ? QString{}
                : item.artwork->handle.toString(QUuid::WithoutBraces)},
        };
        if (item.artwork->sha256) art.insert(QStringLiteral("sha256"), QString::fromLatin1(item.artwork->sha256->toHex()));
        if (item.artwork->width) art.insert(QStringLiteral("width"), *item.artwork->width);
        if (item.artwork->height) art.insert(QStringLiteral("height"), *item.artwork->height);
        if (item.artwork->provisional) art.insert(QStringLiteral("provisional"), true);
        obj.insert(QStringLiteral("artwork"), art);
    }
    if (item.release) {
        QJsonObject rel{{QStringLiteral("title"), item.release->title}};
        if (item.release->ref) rel.insert(QStringLiteral("ref"), referenceToJson(*item.release->ref));
        obj.insert(QStringLiteral("release"), rel);
    }
    if (item.listing) {
        QJsonObject l = referenceToJson(item.listing->source.ref);
        l.insert(QStringLiteral("scope"), reportedScopeName(item.listing->source.reportedScope));
        l.insert(QStringLiteral("playable"), playabilityName(item.listing->playable));
        if (const auto *form = factValue(item.listing->form)) l.insert(QStringLiteral("form"), *form);
        if (!item.listing->identifiers.isEmpty()) {
            l.insert(QStringLiteral("identifiers"),
                     QJsonArray::fromStringList(QStringList(item.listing->identifiers.cbegin(), item.listing->identifiers.cend())));
        }
        if (const auto *qual = factValue(item.listing->quality)) {
            QJsonArray qa;
            for (const auto &r : *qual) {
                QJsonObject ro;
                if (r.codec) ro.insert(QStringLiteral("codec"), *r.codec);
                if (r.bitDepth) ro.insert(QStringLiteral("bit_depth"), static_cast<qint64>(*r.bitDepth));
                if (r.sampleRateHz) ro.insert(QStringLiteral("sample_rate_hz"), static_cast<qint64>(*r.sampleRateHz));
                if (r.channels) ro.insert(QStringLiteral("channels"), static_cast<qint64>(*r.channels));
                if (r.bitrateKbps) ro.insert(QStringLiteral("bitrate_kbps"), static_cast<qint64>(*r.bitrateKbps));
                qa.append(ro);
            }
            l.insert(QStringLiteral("quality"), qa);
        }
        obj.insert(QStringLiteral("listing"), l);
    }
    return obj;
}

QJsonObject componentToJson(const ExtensionCatalogue::Component &c)
{
    using K = ExtensionCatalogue::Component::Kind;
    using A = ExtensionCatalogue::Component::Action;
    QString kindName = QStringLiteral("text");
    switch (c.kind) {
    case K::Group: kindName = QStringLiteral("group"); break;
    case K::Heading: kindName = QStringLiteral("heading"); break;
    case K::Header: kindName = QStringLiteral("header"); break;
    case K::Text: kindName = QStringLiteral("text"); break;
    case K::List: kindName = QStringLiteral("list"); break;
    case K::Grid: kindName = QStringLiteral("grid"); break;
    case K::Action: kindName = QStringLiteral("action"); break;
    }
    QString actionName = QStringLiteral("unavailable");
    switch (c.action) {
    case A::OpenDestination: actionName = QStringLiteral("open_destination"); break;
    case A::Search: actionName = QStringLiteral("search"); break;
    case A::Enqueue: actionName = QStringLiteral("enqueue"); break;
    case A::PlayNext: actionName = QStringLiteral("play_next"); break;
    case A::PlayNow: actionName = QStringLiteral("play_now"); break;
    case A::Rate: actionName = QStringLiteral("rate"); break;
    case A::Prefer: actionName = QStringLiteral("prefer"); break;
    case A::Invoke: actionName = QStringLiteral("invoke"); break;
    case A::Unavailable: actionName = QStringLiteral("unavailable"); break;
    }

    QJsonObject obj{
        {QStringLiteral("kind"), kindName},
        {QStringLiteral("text"), c.text},
    };
    if (!c.subtitle.isEmpty()) obj.insert(QStringLiteral("subtitle"), c.subtitle);
    if (!c.target.isEmpty()) obj.insert(QStringLiteral("target"), c.target);
    if (c.kind == K::Action) {
        obj.insert(QStringLiteral("action"), actionName);
        obj.insert(QStringLiteral("action_index"), c.actionIndex);
        if (c.actionRow >= 0) obj.insert(QStringLiteral("action_row"), c.actionRow);
        if (c.rating >= 0) obj.insert(QStringLiteral("rating"), c.rating);
        if (!c.preference.isEmpty()) obj.insert(QStringLiteral("preference"), c.preference);
    }
    if (!c.rows.isEmpty()) {
        QJsonArray rowsArr;
        for (const int r : c.rows) rowsArr.append(r);
        obj.insert(QStringLiteral("rows"), rowsArr);
    }
    if (c.subject) {
        obj.insert(QStringLiteral("subject"), QJsonObject{
            {QStringLiteral("row"), c.subject->row},
            {QStringLiteral("cover"), c.subject->cover},
        });
    }
    if (!c.children.isEmpty()) {
        QJsonArray childrenArr;
        for (const auto &child : c.children) childrenArr.append(componentToJson(child));
        obj.insert(QStringLiteral("children"), childrenArr);
    }
    return obj;
}

QJsonObject catalogueResultToJson(const QUuid &routeId, quint64 serial, const ExtensionCatalogue::Result &res)
{
    QString modeName = QStringLiteral("flat");
    switch (res.presentation.mode) {
    case ExtensionCatalogue::Presentation::Mode::Flat: modeName = QStringLiteral("flat"); break;
    case ExtensionCatalogue::Presentation::Mode::Layout: modeName = QStringLiteral("layout"); break;
    case ExtensionCatalogue::Presentation::Mode::Fallback: modeName = QStringLiteral("fallback"); break;
    }
    QJsonArray comps;
    for (const auto &c : res.presentation.components) comps.append(componentToJson(c));

    QJsonObject out{
        {QStringLiteral("route_id"), routeId.toString(QUuid::WithoutBraces)},
        {QStringLiteral("serial"), static_cast<qint64>(serial)},
        {QStringLiteral("collection_kind"), res.collectionKind},
        {QStringLiteral("ordering"), res.ordering},
        {QStringLiteral("session"), QJsonObject{
            {QStringLiteral("extension_id"), res.session.extension},
            {QStringLiteral("connection_id"), res.session.connection.id},
            {QStringLiteral("connection_generation"), res.session.connection.generation},
            {QStringLiteral("process_generation"), static_cast<qint64>(res.session.processGeneration)},
        }},
        {QStringLiteral("presentation"), QJsonObject{
            {QStringLiteral("mode"), modeName},
            {QStringLiteral("components"), comps},
        }},
    };

    if (const auto *page = std::get_if<ExtensionCatalogue::Page>(&res.content)) {
        out.insert(QStringLiteral("kind"), QStringLiteral("page"));
        QJsonArray items;
        for (const auto &it : page->items) items.append(catalogueItemToJson(it));
        out.insert(QStringLiteral("items"), items);
        out.insert(QStringLiteral("next_cursor"),
                   page->next.isNull() ? QString{} : page->next.toString(QUuid::WithoutBraces));
        out.insert(QStringLiteral("has_more"), !page->next.isNull());
        if (page->totalCount) out.insert(QStringLiteral("total_count"), *page->totalCount);
        else out.insert(QStringLiteral("total_count"), QJsonValue::Null);
    } else if (const auto *rootItem = std::get_if<ExtensionCatalogue::Item>(&res.content)) {
        out.insert(QStringLiteral("kind"), QStringLiteral("item"));
        out.insert(QStringLiteral("item"), catalogueItemToJson(*rootItem));
        QJsonArray items;
        for (const auto &it : res.detailItems) items.append(catalogueItemToJson(it));
        out.insert(QStringLiteral("items"), items);
        out.insert(QStringLiteral("next_cursor"),
                   res.detailNext.isNull() ? QString{} : res.detailNext.toString(QUuid::WithoutBraces));
        out.insert(QStringLiteral("has_more"), !res.detailNext.isNull());
        if (res.detailTotalCount) out.insert(QStringLiteral("total_count"), *res.detailTotalCount);
        else out.insert(QStringLiteral("total_count"), QJsonValue::Null);
        out.insert(QStringLiteral("detail_dynamic"), res.detailDynamic);
    }
    return out;
}

void wipeQString(QString &text)
{
    if (!text.isEmpty()) {
        auto *ptr = reinterpret_cast<volatile unsigned char *>(text.data());
        const qsizetype byteCount = text.size() * static_cast<qsizetype>(sizeof(QChar));
        for (qsizetype i = 0; i < byteCount; ++i) {
            ptr[i] = 0;
        }
        std::atomic_signal_fence(std::memory_order_seq_cst);
    }
    text.clear();
}

QString extensionIdFromArgs(const QJsonObject &args)
{
    QString id = args.value(QStringLiteral("id")).toString().trimmed();
    if (id.isEmpty()) {
        id = args.value(QStringLiteral("extension_id")).toString().trimmed();
    }
    return id;
}

QString signInStateName(ExtensionSignIn::State state, bool hasSession)
{
    using enum ExtensionSignIn::State;
    if (!hasSession && state == Unavailable) {
        return QStringLiteral("idle");
    }
    switch (state) {
    case Pending: return QStringLiteral("pending");
    case Finished: return QStringLiteral("finished");
    case Cancelled: return QStringLiteral("cancelled");
    case TimedOut: return QStringLiteral("timed_out");
    case Unavailable: return QStringLiteral("unavailable");
    case Failed: return QStringLiteral("failed");
    case Invalidated: return QStringLiteral("invalidated");
    }
    return QStringLiteral("unavailable");
}

QString signInStateMessage(ExtensionSignIn::State state, bool hasSession)
{
    using enum ExtensionSignIn::State;
    if (!hasSession && state == Unavailable) {
        return {};
    }
    switch (state) {
    case Pending: return QStringLiteral("Waiting for the extension's sign-in request.");
    case Finished: return QStringLiteral("Sign-in interaction finished. Checking account readiness.");
    case Cancelled: return QStringLiteral("Sign-in cancelled.");
    case TimedOut: return QStringLiteral("Sign-in timed out.");
    case Unavailable: return QStringLiteral("Native sign-in is unavailable for this connection.");
    case Failed: return QStringLiteral("The extension could not complete sign-in.");
    case Invalidated: return QStringLiteral("Sign-in ended because the extension or connection changed.");
    }
    return {};
}

QJsonObject serializeSignInView(const QString &extensionId, const ExtensionSignIn::View &view, bool hasSession)
{
    using namespace ExtensionSignIn;
    const bool active = view.state == State::Pending;
    const bool done = hasSession && view.state != State::Pending;
    const bool succeeded = view.state == State::Finished;
    const QString stateStr = signInStateName(view.state, hasSession);
    QString stage = stateStr;
    QString statusText = signInStateMessage(view.state, hasSession);
    QString errorText;
    if (hasSession && (view.state == State::TimedOut || view.state == State::Unavailable
                       || view.state == State::Failed || view.state == State::Invalidated)) {
        errorText = statusText;
    }

    QString message = statusText;
    QString ticket;
    bool waiting = false;
    QString promptKind;
    QString actionLabel;
    QString promptLabel;
    bool promptSecret = false;
    QString inputKind;
    bool canAnswer = false;
    bool canLaunch = false;
    QString launchUrl;
    QString verificationUri;
    QString userCode;
    QJsonArray choicesArr;
    QJsonArray fieldsArr;

    if (active && !view.prompt) {
        stage = QStringLiteral("waiting");
    } else if (view.prompt) {
        const Prompt &prompt = *view.prompt;
        ticket = prompt.ticket;
        waiting = prompt.waiting;
        if (!prompt.purpose.isEmpty()) {
            message = prompt.purpose;
        }
        if (std::holds_alternative<Confirm>(prompt.form)) {
            stage = QStringLiteral("confirm");
            promptKind = QStringLiteral("confirm");
            actionLabel = QStringLiteral("Confirm");
            promptLabel = QStringLiteral("Confirm");
            statusText = message;
            canAnswer = true;
        } else if (const auto *choose = std::get_if<Choose>(&prompt.form)) {
            stage = QStringLiteral("choose");
            promptKind = QStringLiteral("choose");
            actionLabel = QStringLiteral("Continue");
            promptLabel = QStringLiteral("Choose an option");
            statusText = message;
            canAnswer = true;
            for (const auto &opt : choose->options) {
                choicesArr.append(QJsonObject{
                    {QStringLiteral("id"), opt.id},
                    {QStringLiteral("label"), opt.label},
                });
            }
            fieldsArr.append(QJsonObject{
                {QStringLiteral("id"), QStringLiteral("value")},
                {QStringLiteral("label"), promptLabel},
                {QStringLiteral("kind"), QStringLiteral("choice")},
                {QStringLiteral("masked"), false},
                {QStringLiteral("required"), true},
                {QStringLiteral("options"), choicesArr},
            });
        } else if (const auto *open = std::get_if<OpenUrl>(&prompt.form)) {
            stage = QStringLiteral("open_url");
            promptKind = QStringLiteral("open_url");
            actionLabel = QStringLiteral("Open browser");
            promptLabel = QStringLiteral("Browser sign-in");
            launchUrl = open->url.toString(QUrl::FullyEncoded);
            verificationUri = launchUrl;
            statusText = QStringLiteral("Open %1 in the browser?").arg(open->url.authority());
            canLaunch = true;
        } else if (std::holds_alternative<Loopback>(prompt.form)) {
            stage = prompt.waiting ? QStringLiteral("loopback_waiting") : QStringLiteral("loopback");
            promptKind = QStringLiteral("loopback_wait");
            actionLabel = QStringLiteral("Wait for callback");
            promptLabel = QStringLiteral("Browser callback");
            statusText = prompt.waiting ? QStringLiteral("Waiting for the browser callback.") : message;
            canAnswer = !prompt.waiting;
        } else if (const auto *device = std::get_if<DeviceCode>(&prompt.form)) {
            stage = QStringLiteral("device_code");
            promptKind = QStringLiteral("device_code");
            actionLabel = QStringLiteral("Open browser");
            promptLabel = QStringLiteral("Device code");
            launchUrl = device->url.toString(QUrl::FullyEncoded);
            verificationUri = launchUrl;
            userCode = device->code;
            statusText = QStringLiteral("Copy or note this code before opening the browser.");
            canLaunch = true;
        } else if (const auto *masked = std::get_if<MaskedInput>(&prompt.form)) {
            stage = QStringLiteral("masked_input");
            promptKind = QStringLiteral("masked_input");
            actionLabel = QStringLiteral("Submit");
            inputKind = masked->credential;
            promptLabel = masked->credential == QLatin1String("password")
                ? QStringLiteral("Password")
                : (masked->credential == QLatin1String("token")
                    ? QStringLiteral("Access token")
                    : QStringLiteral("One-time code"));
            promptSecret = true;
            statusText = message;
            canAnswer = true;
            fieldsArr.append(QJsonObject{
                {QStringLiteral("id"), QStringLiteral("value")},
                {QStringLiteral("label"), promptLabel},
                {QStringLiteral("kind"), inputKind},
                {QStringLiteral("masked"), true},
                {QStringLiteral("required"), true},
                {QStringLiteral("max_bytes"), 1024},
            });
        }
    }

    const QString title = view.extensionName.isEmpty()
        ? QStringLiteral("Sign in")
        : QStringLiteral("Sign in to %1").arg(view.extensionName);

    return {
        {QStringLiteral("extension_id"), extensionId},
        {QStringLiteral("extension_name"), view.extensionName},
        {QStringLiteral("connection_id"), view.connectionId},
        {QStringLiteral("active"), active},
        {QStringLiteral("state"), stateStr},
        {QStringLiteral("stage"), stage},
        {QStringLiteral("title"), title},
        {QStringLiteral("message"), message},
        {QStringLiteral("status_text"), statusText},
        {QStringLiteral("error"), errorText},
        {QStringLiteral("done"), done},
        {QStringLiteral("succeeded"), succeeded},
        {QStringLiteral("ticket"), ticket},
        {QStringLiteral("waiting"), waiting},
        {QStringLiteral("prompt_kind"), promptKind},
        {QStringLiteral("action_label"), actionLabel},
        {QStringLiteral("prompt_label"), promptLabel},
        {QStringLiteral("prompt_secret"), promptSecret},
        {QStringLiteral("input_kind"), inputKind},
        {QStringLiteral("can_answer"), canAnswer},
        {QStringLiteral("can_launch"), canLaunch},
        {QStringLiteral("can_cancel"), active},
        {QStringLiteral("launch_url"), launchUrl},
        {QStringLiteral("verification_uri"), verificationUri},
        {QStringLiteral("user_code"), userCode},
        {QStringLiteral("choices"), choicesArr},
        {QStringLiteral("fields"), fieldsArr},
    };
}

QString vaultBackendRpcName(ExtensionSecretBackend backend)
{
    switch (backend) {
    case ExtensionSecretBackend::Keyring: return QStringLiteral("keyring");
    case ExtensionSecretBackend::SessionMemory: return QStringLiteral("memory");
    case ExtensionSecretBackend::Passphrase: return QStringLiteral("passphrase");
    }
    return QStringLiteral("keyring");
}

QString vaultBackendDisplayName(ExtensionSecretBackend backend)
{
    switch (backend) {
    case ExtensionSecretBackend::Keyring: return QStringLiteral("OS keyring");
    case ExtensionSecretBackend::SessionMemory: return QStringLiteral("Memory for this session");
    case ExtensionSecretBackend::Passphrase: return QStringLiteral("Passphrase vault");
    }
    return QStringLiteral("OS keyring");
}

std::optional<ExtensionSecretBackend> parseVaultBackend(const QString &name)
{
    const QString lower = name.trimmed().toLower();
    if (lower == QLatin1String("keyring")) return ExtensionSecretBackend::Keyring;
    if (lower == QLatin1String("passphrase")) return ExtensionSecretBackend::Passphrase;
    if (lower == QLatin1String("memory") || lower == QLatin1String("session-memory")
        || lower == QLatin1String("session_memory")) {
        return ExtensionSecretBackend::SessionMemory;
    }
    return std::nullopt;
}

QString vaultResultName(ExtensionSecrets::Result result)
{
    using R = ExtensionSecrets::Result;
    switch (result) {
    case R::Ok: return QStringLiteral("ok");
    case R::Missing: return QStringLiteral("missing");
    case R::Locked: return QStringLiteral("locked");
    case R::Denied: return QStringLiteral("denied");
    case R::Unavailable: return QStringLiteral("unavailable");
    case R::Busy: return QStringLiteral("busy");
    case R::Cancelled: return QStringLiteral("cancelled");
    case R::ReadOnly: return QStringLiteral("read_only");
    case R::Damaged: return QStringLiteral("damaged");
    case R::Unsupported: return QStringLiteral("unsupported");
    case R::AuthenticationFailed: return QStringLiteral("authentication_failed");
    case R::InvalidPassphrase: return QStringLiteral("invalid_passphrase");
    case R::WrongProfile: return QStringLiteral("wrong_profile");
    case R::Conflict: return QStringLiteral("conflict");
    case R::VolatileDestination: return QStringLiteral("volatile_destination");
    }
    return QStringLiteral("unavailable");
}

QString vaultStorageDescription(ExtensionSecretStatus status)
{
    if (status.backend == ExtensionSecretBackend::SessionMemory) {
        return QStringLiteral("Stored in memory for this session only.");
    }
    switch (status.health) {
    case ExtensionSecretHealth::Unchecked:
    case ExtensionSecretHealth::Ready:
        return QStringLiteral("Managed automatically by your desktop OS keyring.");
    case ExtensionSecretHealth::Locked:
        return QStringLiteral("The OS keyring is locked. Unlock it in your desktop and retry.");
    case ExtensionSecretHealth::Denied:
        return QStringLiteral("The OS keyring denied access.");
    default:
        return QStringLiteral("OS keyring unavailable. Switch to Passphrase vault or Memory for this session.");
    }
}

QString vaultStateDescription(ExtensionSecrets::VaultState vault, ExtensionSecretBackend backend, bool vaultExists)
{
    using R = ExtensionSecrets::Result;
    if (vault.opening) {
        return QStringLiteral("Checking passphrase vault...");
    }
    if (backend != ExtensionSecretBackend::Passphrase) {
        if (vault.unlocked) {
            return QStringLiteral("Passphrase vault unlocked (not active while %1 is selected).")
                .arg(vaultBackendDisplayName(backend));
        }
        if (vault.result == R::Ok || vault.result == R::Missing || vault.result == R::Locked) {
            return QStringLiteral("Passphrase vault is optional. Use it only if your desktop has no OS keyring or you want to copy credentials.");
        }
    }
    switch (vault.result) {
    case R::Ok:
    case R::Missing:
        if (vault.unlocked) return QStringLiteral("Passphrase vault unlocked.");
        return QStringLiteral("Create a passphrase vault for this profile.");
    case R::Locked:
        return vaultExists
            ? QStringLiteral("The passphrase vault is locked.")
            : QStringLiteral("Create a passphrase vault for this profile.");
    case R::Denied: return QStringLiteral("Check the passphrase vault's file permissions.");
    case R::VolatileDestination:
    case R::Unavailable: return QStringLiteral("The passphrase vault is unavailable.");
    case R::ReadOnly: return QStringLiteral("The passphrase vault is read-only.");
    case R::Damaged: return QStringLiteral("The passphrase vault is damaged.");
    case R::Unsupported: return QStringLiteral("This passphrase vault format or KDF is unsupported.");
    case R::WrongProfile: return QStringLiteral("The passphrase vault belongs to a different profile.");
    case R::AuthenticationFailed:
        return QStringLiteral("The passphrase did not authenticate this vault. Check the passphrase and try again.");
    case R::InvalidPassphrase:
        return QStringLiteral("Enter 1 to 1,024 UTF-8 bytes of valid single-line text.");
    case R::Conflict: return QStringLiteral("A passphrase vault already exists. Use Unlock vault.");
    case R::Busy: return QStringLiteral("Credential storage is busy. Try again.");
    case R::Cancelled: return QStringLiteral("The vault operation was cancelled.");
    }
    return QStringLiteral("The passphrase vault is unavailable.");
}

QJsonObject albumToJson(const Album &album, const QString &representativePath)
{
    const QString selectionKey = album.selectionKey();
    QJsonObject obj{
        {QStringLiteral("id"), album.id},
        {QStringLiteral("selection_key"), selectionKey},
        {QStringLiteral("title"), album.title},
        {QStringLiteral("album_artist"), album.albumArtistName},
        {QStringLiteral("date"), album.date},
        {QStringLiteral("original_date"), album.originalDate},
        {QStringLiteral("track_count"), album.trackCount},
        {QStringLiteral("representative_dir"), album.representativeDir},
        {QStringLiteral("representative_path"), representativePath},
        {QStringLiteral("artwork_token"),
         RuntimeIpcV2::artworkTokenForAlbum(album.representativeDir, representativePath, selectionKey)},
        {QStringLiteral("effective_rating"), album.effectiveRating0To100},
        {QStringLiteral("has_user_rating"), album.hasUserRating},
        {QStringLiteral("average_rating"), album.averageRating0To100},
        {QStringLiteral("added_mtime"), album.addedMtime},
    };
    if (album.browseId.startsWith(QLatin1String("release_"))) {
        obj.insert(QStringLiteral("release_id"), album.browseId);
    }
    return obj;
}

QJsonObject playlistSummaryToJson(const Playlist &pl, qint64 totalDurationMs, bool isCore)
{
    QJsonObject obj{
        {QStringLiteral("id"), pl.id},
        {QStringLiteral("name"), pl.name},
        {QStringLiteral("comment"), pl.comment},
        {QStringLiteral("track_count"), pl.itemCount},
        {QStringLiteral("total_duration_ms"), totalDurationMs},
        {QStringLiteral("created_at"), pl.createdAt},
        {QStringLiteral("updated_at"), pl.updatedAt},
        {QStringLiteral("is_core"), isCore},
    };
    if (!pl.coreId.isEmpty()) obj.insert(QStringLiteral("core_id"), pl.coreId);
    return obj;
}

PlaylistItem playlistItemFromTrack(const Track &track)
{
    PlaylistItem item;
    item.trackPath = track.path;
    item.titleSnapshot = track.title.isEmpty() ? track.filename : track.title;
    item.artistSnapshot = track.artistName;
    item.albumSnapshot = track.albumTitle;
    item.durationMs = track.durationMs;
    item.status = PlaylistItemStatus::Matched;
    item.localFile = track.localFile;
    item.localCatalogue = track.localCatalogue;
    item.extensionListing = track.extensionListing;
    if (track.localCatalogue) {
        item.recordingId = track.localCatalogue->recording;
    }
    if (track.localFile) {
        item.boundSourceId = track.localFile->id;
    } else if (!track.extensionListingId.isEmpty()) {
        item.boundSourceId = track.extensionListingId;
    }
    return item;
}

QJsonArray playlistCandidates(const QStringList &paths, const QHash<QString, Search::SearchRecord> &records = {})
{
    QJsonArray candidates;
    for (const QString &path : paths) {
        QJsonObject candidate{{QStringLiteral("path"), path}};
        if (const auto it = records.constFind(path); it != records.cend()) {
            candidate.insert(QStringLiteral("title"), it->title);
            candidate.insert(QStringLiteral("artist"), it->artistName);
            candidate.insert(QStringLiteral("album"), it->albumTitle);
            candidate.insert(QStringLiteral("label"), it->artistName.isEmpty()
                ? it->title : QStringLiteral("%1 - %2").arg(it->artistName, it->title));
        } else {
            candidate.insert(QStringLiteral("label"), QFileInfo(path).fileName());
        }
        candidates.append(candidate);
    }
    return candidates;
}

QJsonObject playlistTrackJson(const PlaylistItem &item, const QJsonObject &track)
{
    QString kind;
    switch (item.routeIssue.kind) {
    case ListingRouteFailure::Kind::None: break;
    case ListingRouteFailure::Kind::Ambiguous: kind = QStringLiteral("ambiguous"); break;
    case ListingRouteFailure::Kind::ExtensionDisabled: kind = QStringLiteral("extension_disabled"); break;
    case ListingRouteFailure::Kind::AccountNotSignedIn: kind = QStringLiteral("account_not_signed_in"); break;
    case ListingRouteFailure::Kind::ChooseAccount: kind = QStringLiteral("choose_account"); break;
    case ListingRouteFailure::Kind::NoProvider: kind = QStringLiteral("no_provider"); break;
    }
    QJsonObject route;
    if (!kind.isEmpty())
        route = {{QStringLiteral("kind"), kind}, {QStringLiteral("message"), item.routeIssue.message}};
    QJsonObject trackObj = track;
    if (!item.recordingId.isEmpty() && trackObj.value(QStringLiteral("recording_id")).toString().isEmpty()) {
        trackObj.insert(QStringLiteral("recording_id"), item.recordingId);
    }
    const QString releaseId = item.localCatalogue ? item.localCatalogue->release : QString{};
    if (!releaseId.isEmpty() && trackObj.value(QStringLiteral("release_id")).toString().isEmpty()) {
        trackObj.insert(QStringLiteral("release_id"), releaseId);
    }
    QJsonObject out{
        {QStringLiteral("item_id"), item.id},
        {QStringLiteral("occurrence_id"), item.occurrenceId},
        {QStringLiteral("ordinal"), item.ordinal},
        {QStringLiteral("added_at"), item.addedAt},
        {QStringLiteral("status"), playlistItemStatusName(item.status)},
        {QStringLiteral("source_text"), item.sourceText},
        {QStringLiteral("comment"), item.comment},
        {QStringLiteral("recording_id"), item.recordingId},
        {QStringLiteral("candidates"), playlistCandidates(item.candidatePaths)},
        {QStringLiteral("route_issue"), route},
        {QStringLiteral("track"), trackObj},
    };
    if (!releaseId.isEmpty()) out.insert(QStringLiteral("release_id"), releaseId);
    return out;
}

muzaiten::domain::PlaylistOccurrenceInput reviewedPlaylistInput(const PlaylistItem &item, bool replace = false)
{
    auto input = LocalCatalogue::playlistInput(item, replace, false);
    auto &meta = *input.privateMetadata;
    meta.reviewStatus = playlistItemStatusName(item.status).toStdString();
    meta.candidatePaths.emplace();
    for (const auto &path : item.candidatePaths)
        meta.candidatePaths->push_back(path.toStdString());
    return input;
}

void assignPlaylistMatch(PlaylistItem &item, const Track &track, PlaylistItemStatus status)
{
    const auto match = playlistItemFromTrack(track);
    item.trackPath = match.trackPath;
    if (!track.path.isEmpty()) {
        item.titleSnapshot = match.titleSnapshot;
        item.artistSnapshot = match.artistSnapshot;
        item.albumSnapshot = match.albumSnapshot;
        item.durationMs = match.durationMs;
    }
    item.recordingId = match.recordingId;
    item.boundSourceId = match.boundSourceId;
    item.localFile = match.localFile;
    item.localCatalogue = match.localCatalogue;
    item.extensionListing = match.extensionListing;
    item.status = status;
}

qint64 parseSnapshotSavedAt(const QJsonObject &snap)
{
    qint64 savedAt = snap.value(QStringLiteral("savedAt")).toInteger(0);
    if (savedAt <= 0) {
        savedAt = static_cast<qint64>(snap.value(QStringLiteral("savedAt")).toDouble(0));
    }
    return savedAt;
}

QString compositeSnapshotKey(const QJsonObject &snap)
{
    return QStringLiteral("%1|%2|%3")
        .arg(snap.value(QStringLiteral("id")).toString(),
             QString::number(parseSnapshotSavedAt(snap)),
             snap.value(QStringLiteral("name")).toString());
}

QString synthesizeSnapshotName(const QJsonObject &snap, const QString &kind, qint64 savedAt, int ordinal)
{
    const QString explicitName = snap.value(QStringLiteral("name")).toString().trimmed();
    if (!explicitName.isEmpty()) return explicitName;

    const QString ts = savedAt > 0
        ? QDateTime::fromSecsSinceEpoch(savedAt).toString(QStringLiteral("yyyy-MM-dd HH:mm"))
        : QString{};
    const QString source = snap.value(QStringLiteral("source")).toString().trimmed();
    if (kind == QLatin1String("radio") || kind == QLatin1String("radio_backlog") || source == QLatin1String("radio")) {
        return ts.isEmpty() ? QStringLiteral("Radio session") : QStringLiteral("Radio session %1").arg(ts);
    }
    if (kind == QLatin1String("previous")) {
        return ts.isEmpty() ? QStringLiteral("Previous queue") : QStringLiteral("Previous queue (%1)").arg(ts);
    }
    return ts.isEmpty()
        ? QStringLiteral("Saved queue #%1").arg(std::max(1, ordinal))
        : QStringLiteral("Saved queue (%1)").arg(ts);
}

QJsonObject normalizeSnapshotEntry(const QJsonObject &snap, const QString &kind, int ordinal = 1)
{
    QString key = snap.value(QStringLiteral("key")).toString();
    const QString id = snap.value(QStringLiteral("id")).toString();
    if (key.isEmpty()) key = id;
    const qint64 savedAt = parseSnapshotSavedAt(snap);
    const int currentIndex = snap.contains(QStringLiteral("index"))
        ? snap.value(QStringLiteral("index")).toInt(-1)
        : snap.value(QStringLiteral("currentIndex")).toInt(-1);
    const QJsonArray tracks = snap.value(QStringLiteral("tracks")).toArray();
    return {
        {QStringLiteral("key"), key},
        {QStringLiteral("id"), id.isEmpty() ? key : id},
        {QStringLiteral("kind"), kind},
        {QStringLiteral("name"), synthesizeSnapshotName(snap, kind, savedAt, ordinal)},
        {QStringLiteral("source"), snap.value(QStringLiteral("source")).toString()},
        {QStringLiteral("source_kind"), snap.value(QStringLiteral("sourceKind")).toString()},
        {QStringLiteral("source_name"), snap.value(QStringLiteral("sourceName")).toString()},
        {QStringLiteral("saved_at"), savedAt},
        {QStringLiteral("current_index"), currentIndex},
        {QStringLiteral("track_count"), static_cast<int>(tracks.size())},
    };
}

bool isFatalCatalogueErrorCode(const QString &code)
{
    return code == QLatin1String("capability_denied")
        || code == QLatin1String("extension_unavailable")
        || code == QLatin1String("route_invalidated")
        || code == QLatin1String("route-invalidated")
        || code == QLatin1String("stale_connection");
}

bool parseSortDescending(const QJsonObject &args)
{
    if (args.contains(QStringLiteral("sort_desc"))) {
        return args.value(QStringLiteral("sort_desc")).toBool(false);
    }
    return args.value(QStringLiteral("dir")).toString().trimmed().toLower() == QLatin1String("desc");
}

MusicSort::SortField parseAlbumSortField(const QString &sortKey)
{
    if (sortKey == QLatin1String("title") || sortKey == QLatin1String("album")) {
        return MusicSort::SortField::Title;
    }
    if (sortKey == QLatin1String("year")) {
        return MusicSort::SortField::Year;
    }
    if (sortKey == QLatin1String("date") || sortKey == QLatin1String("added")
        || sortKey == QLatin1String("date_added") || sortKey == QLatin1String("dateadded")) {
        return MusicSort::SortField::DateAdded;
    }
    if (sortKey == QLatin1String("artist") || sortKey == QLatin1String("album_artist")
        || sortKey == QLatin1String("albumartist")) {
        return MusicSort::SortField::AlbumArtist;
    }
    if (sortKey == QLatin1String("rating")) {
        return MusicSort::SortField::Rating;
    }
    if (sortKey == QLatin1String("track_count") || sortKey == QLatin1String("tracks")
        || sortKey == QLatin1String("trackcount")) {
        return MusicSort::SortField::TrackCount;
    }
    return MusicSort::SortField::Year;
}

QString extractFourDigitYear(const QString &dateStr)
{
    const QString trimmed = dateStr.trimmed();
    if (trimmed.size() < 4) return {};
    const QString prefix = trimmed.left(4);
    bool ok = false;
    const int year = prefix.toInt(&ok);
    return (ok && year > 0) ? prefix : QString{};
}

QStringList legacyGroupLabelsForTrack(LibraryReader::Stores &stores, const Track &t, BrowseGroupMode mode)
{
    if (mode == BrowseGroupMode::TrackArtist) {
        const QString name = !t.artistName.trimmed().isEmpty()
            ? t.artistName.trimmed()
            : t.albumArtistName.trimmed();
        return {name.isEmpty() ? QStringLiteral("Unknown artist") : name};
    }
    if (mode == BrowseGroupMode::Year) {
        QString year = extractFourDigitYear(t.originalDate);
        if (year.isEmpty()) year = extractFourDigitYear(t.date);
        return {year.isEmpty() ? QStringLiteral("Unknown year") : year};
    }
    if (mode == BrowseGroupMode::Genre) {
        QStringList raw = stores.library.genresForTrack(t.path);
        if (raw.isEmpty()) {
            raw = stores.library.fullMetadata(t.path).tags.value(QStringLiteral("GENRE"));
        }
        QStringList out;
        QSet<QString> seen;
        for (const QString &g : raw) {
            const QString trimmed = g.trimmed();
            const QString folded = trimmed.toLower();
            if (folded.isEmpty() || seen.contains(folded)) continue;
            seen.insert(folded);
            out.push_back(trimmed);
        }
        if (out.isEmpty()) out.push_back(QStringLiteral("Unknown genre"));
        return out;
    }
    if (mode == BrowseGroupMode::Composer) {
        const auto meta = stores.library.fullMetadata(t.path);
        QStringList out;
        QSet<QString> seen;
        for (const QString &c : meta.tags.value(QStringLiteral("COMPOSER"))) {
            const QString trimmed = c.trimmed();
            const QString folded = trimmed.toLower();
            if (folded.isEmpty() || seen.contains(folded)) continue;
            seen.insert(folded);
            out.push_back(trimmed);
        }
        if (out.isEmpty()) out.push_back(QStringLiteral("Unknown composer"));
        return out;
    }
    const QString aa = !t.albumArtistName.trimmed().isEmpty()
        ? t.albumArtistName.trimmed()
        : t.artistName.trimmed();
    return {aa.isEmpty() ? QStringLiteral("Unknown artist") : aa};
}

bool legacyLabelsMatchGroup(const QStringList &labels, const QString &target)
{
    for (const QString &label : labels) {
        if (QString::compare(label, target, Qt::CaseInsensitive) == 0) {
            return true;
        }
    }
    return false;
}

// Core owns distinct occurrences in the queue and playlist. Pair them before
// player admission so filtering an unavailable row cannot shift later links.
QueueSession::PlaylistLinks projectPlaylistRows(QVector<Track> &tracks,
                                                const QueueSession::PlaylistLinks &links = {},
                                                const QVector<Track> &live = {})
{
    QHash<QString, QString> queueByPlaylist;
    for (auto it = links.cbegin(); it != links.cend(); ++it)
        queueByPlaylist.insert(it.value(), it.key());
    QHash<QString, const Track *> byId;
    for (const auto &row : live) byId.insert(row.queueOccurrenceId, &row);

    QueueSession::PlaylistLinks projected;
    for (Track &row : tracks) {
        const auto playlistId = row.queueOccurrenceId;
        QString queueId = queueByPlaylist.take(playlistId);
        const auto *prior = byId.value(queueId);
        if (queueId.isEmpty() || (prior && (prior->path != row.path
                || queuePlaylistCanonicalKey(*prior) != queuePlaylistCanonicalKey(row)
                || prior->localFile != row.localFile || prior->extensionConnectionId != row.extensionConnectionId))) {
            queueId = QString::fromStdString(muzaiten::musicdata::TypeId::mint("occurrence").format());
        }
        row.queueOccurrenceId = queueId;
        if (!playlistId.isEmpty()) projected.insert(queueId, playlistId);
    }
    return projected;
}

QJsonObject diffTrackSummaryJson(const Track &track, const QString &op = {})
{
    const QString path = TrackJson::publicPath(track.path);
    const QString title = track.title.isEmpty() && !path.isEmpty()
        ? (track.filename.isEmpty() ? QFileInfo(path).completeBaseName() : track.filename)
        : track.title;
    const QString artist = track.artistName.isEmpty() ? track.albumArtistName : track.artistName;
    QJsonObject obj{
        {QStringLiteral("title"), title},
        {QStringLiteral("artist"), artist},
        {QStringLiteral("album"), track.albumTitle},
        {QStringLiteral("path"), path},
    };
    if (!op.isEmpty()) {
        obj.insert(QStringLiteral("op"), op);
    }
    return obj;
}

QJsonObject buildQueuePlaylistDiffReply(qint64 playlistId, const QString &coreId, const QString &playlistName,
                                        const QVector<Track> &liveQueue,
                                        const QueuePlaylistDiffResult &diff)
{
    const auto &liveToBase = diff.liveToBase;

    QHash<int, const QueuePlaylistDiffHunk *> removedByBase;
    QHash<int, const QueuePlaylistDiffHunk *> movedByLive;
    QHash<int, const QueuePlaylistDiffHunk *> addedByLive;
    QVector<int> removedBases;
    QJsonArray addedArr;
    QJsonArray removedArr;

    for (const QueuePlaylistDiffHunk &hunk : diff.hunks) {
        switch (hunk.kind) {
        case QueuePlaylistDiffHunk::Kind::Removed:
            removedByBase.insert(hunk.baseIndex, &hunk);
            removedBases.push_back(hunk.baseIndex);
            removedArr.append(diffTrackSummaryJson(hunk.track));
            break;
        case QueuePlaylistDiffHunk::Kind::Moved:
            movedByLive.insert(hunk.liveIndex, &hunk);
            break;
        case QueuePlaylistDiffHunk::Kind::Added:
            addedByLive.insert(hunk.liveIndex, &hunk);
            addedArr.append(diffTrackSummaryJson(hunk.track));
            break;
        }
    }
    std::sort(removedBases.begin(), removedBases.end());

    const auto entryFor = [](const QueuePlaylistDiffHunk &hunk, const QString &kind) {
        auto json = diffTrackSummaryJson(hunk.track, kind);
        json.insert(QStringLiteral("hunk_id"), hunk.id);
        json.insert(QStringLiteral("old_index"), hunk.baseIndex);
        json.insert(QStringLiteral("new_index"), hunk.liveIndex);
        json.insert(QStringLiteral("ephemeral"), hunk.ephemeralDetour);
        return json;
    };
    QJsonArray entriesArr;
    int nextRemovedPos = 0;
    for (int j = 0; j < static_cast<int>(liveQueue.size()); ++j) {
        if (const auto *added = addedByLive.value(j, nullptr)) {
            entriesArr.append(entryFor(*added, QStringLiteral("add")));
        } else if (const auto *moved = movedByLive.value(j, nullptr)) {
            entriesArr.append(entryFor(*moved, QStringLiteral("move")));
        } else if (liveToBase.at(j) >= 0) {
            const int baseIdx = liveToBase.at(j);
            while (nextRemovedPos < removedBases.size() && removedBases.at(nextRemovedPos) < baseIdx) {
                const int remBase = removedBases.at(nextRemovedPos++);
                if (const auto *rem = removedByBase.value(remBase, nullptr)) {
                    entriesArr.append(entryFor(*rem, QStringLiteral("remove")));
                }
            }
            entriesArr.append(diffTrackSummaryJson(liveQueue.at(j), QStringLiteral("keep")));
        }
    }
    while (nextRemovedPos < removedBases.size()) {
        const int remBase = removedBases.at(nextRemovedPos++);
        if (const auto *rem = removedByBase.value(remBase, nullptr)) {
            entriesArr.append(entryFor(*rem, QStringLiteral("remove")));
        }
    }

    const bool hasDiff = diff.hasSubstantiveChanges();
    const QString summary = hasDiff ? diff.compactSummary() : QStringLiteral("In sync");

    QJsonObject out{
        {QStringLiteral("playlist_id"), playlistId},
        {QStringLiteral("playlist_name"), playlistName},
        {QStringLiteral("has_diff"), hasDiff},
        {QStringLiteral("added_count"), diff.addedCount},
        {QStringLiteral("removed_count"), diff.removedCount},
        {QStringLiteral("moved_count"), diff.movedCount},
        {QStringLiteral("ephemeral_count"), diff.ephemeralCount},
        {QStringLiteral("reordered"), diff.movedCount > 0},
        {QStringLiteral("summary"), summary},
        {QStringLiteral("added"), addedArr},
        {QStringLiteral("removed"), removedArr},
        {QStringLiteral("entries"), entriesArr},
    };
    if (!coreId.isEmpty()) {
        out.insert(QStringLiteral("core_id"), coreId);
    }
    return out;
}

} // namespace

RuntimeIpcV2::RuntimeIpcV2(AppCore &core, QObject *parent)
    : QObject(parent)
    , m_core(core)
{
    m_telemetry.configureFromEnvironment(AppPaths::stateDir(m_core.m_stores.profile(), false));
}

RuntimeIpcV2::~RuntimeIpcV2()
{
    m_shuttingDown = true;
    m_telemetry.shutdown();
    m_clientTelemetryStates.clear();
    if (m_libraryChangedTimer != nullptr) m_libraryChangedTimer->stop();
    if (m_idleMemoryTrimTimer != nullptr) m_idleMemoryTrimTimer->stop();
    m_libraryChangedPending = false;
    m_deferredSearchRebuildAfterScan = false;
    if (m_artworkSyncDwellTimer != nullptr) m_artworkSyncDwellTimer->stop();
    if (m_artworkReadyCoalesceTimer != nullptr) m_artworkReadyCoalesceTimer->stop();
    shutdownArtworkSigning();
    resetArtworkSyncCoreReader();
    m_artworkSyncClients.clear();
    m_legacyArtworkDedupCounts.clear();
    cancelAllSignIns();
    closeAllCatalogueRoutes();
    if (m_searchWorker != nullptr) {
        m_searchWorker->supersedeBuild();
    }
    if (m_searchThread != nullptr && m_searchThread->isRunning()) {
        m_searchThread->setParent(nullptr);
        connect(m_searchThread, &QThread::finished, m_searchThread, &QObject::deleteLater);
        m_searchThread->requestInterruption();
        m_searchThread->quit();
    }
    if (m_artworkStore) {
        m_localArtworkNotifier.reset();
        m_artworkStore->shutdown();
        m_artworkStore.reset();
    }
    if (m_libraryReader != nullptr) {
        m_libraryReader->stop();
    }
}

QJsonArray RuntimeIpcV2::v2Capabilities()
{
    return {
        QStringLiteral("library"),
        QStringLiteral("search"),
        QStringLiteral("artwork"),
        QStringLiteral("artwork-sync"),
        QStringLiteral("playlists"),
        QStringLiteral("files"),
        QStringLiteral("history"),
        QStringLiteral("history-local-scrobbles"),
        QStringLiteral("scrobble"),
        QStringLiteral("ratings"),
        QStringLiteral("extensions-catalogue"),
        QStringLiteral("extensions-signin"),
        QStringLiteral("extensions-vault"),
        QStringLiteral("radio"),
        QStringLiteral("timebase"),
        QStringLiteral("audio-profile"),
        QStringLiteral("curation"),
        QStringLiteral("analysis"),
        QStringLiteral("semantic-search"),
        QStringLiteral("recovery"),
        QStringLiteral("debug-telemetry"),
    };
}

QString RuntimeIpcV2::artworkKeyForTrack(const Track &track)
{
    if (track.hasServiceSource() || !track.extensionArtworkRef.isEmpty() || !track.extensionArtworkSha256.isEmpty()) {
        QString extId;
        if (const auto media = MediaRef::fromUri(track.path)) {
            extId = media->extensionId;
        } else if (track.extensionListing) {
            extId = track.extensionListing->ownerExtension;
        }
        if (!track.extensionArtworkSha256.isEmpty() || !track.extensionArtworkRef.isEmpty()) {
            return QStringLiteral("ext:") + hashHexShort(
                extId + QLatin1Char('|') + track.extensionConnectionId + QLatin1Char('|')
                + track.extensionArtworkRef + QLatin1Char('|') + track.extensionArtworkSha256);
        }
        return {};
    }
    const QString path = TrackJson::publicPath(track.path);
    if (path.isEmpty()) return {};
    const QString parentDir = TrackJson::publicPath(track.parentDir);
    const QString dir = !parentDir.isEmpty() ? parentDir : QFileInfo(path).absolutePath();
    if (!dir.isEmpty()) {
        return QStringLiteral("local:") + hashHexShort(dir);
    }
    if (!path.isEmpty()) {
        return QStringLiteral("local:") + hashHexShort(path);
    }
    return {};
}

QString RuntimeIpcV2::artworkTokenForAlbum(const QString &representativeDir, const QString &representativePath,
                                           const QString &selectionKey)
{
    if (!representativeDir.isEmpty()) return QStringLiteral("local:") + hashHexShort(representativeDir);
    if (!representativePath.isEmpty()) return QStringLiteral("local:") + hashHexShort(representativePath);
    if (!selectionKey.isEmpty()) return QStringLiteral("album:") + hashHexShort(selectionKey);
    return {};
}

static void addLocalTrackSource(QJsonObject &json, const Track &track)
{
    if (!track.localFile || track.localFile->adHoc || track.localFile->id.isEmpty()
        || track.missing || track.hasServiceSource() || !track.extensionListingId.isEmpty()
        || isExtensionMedia(track.path)) return;
    json.insert(QStringLiteral("source_file"), track.localFile->id);
    json.insert(QStringLiteral("source_version"), QString::number(track.localFile->placementVersion));
    if (!track.localCatalogue || track.localCatalogue->albumKey.isEmpty()) return;
    const auto &catalogue = *track.localCatalogue;
    // A file-only queue identity uses the file ID as a grouping key. Its Library
    // release must be resolved by file and placement version before navigation.
    if (catalogue.albumKey == track.localFile->id) return;
    json.insert(QStringLiteral("source_album"), catalogue.albumKey);
    const QJsonArray identity{catalogue.albumKey, catalogue.slot, catalogue.recording, track.localFile->id};
    json.insert(QStringLiteral("source_track"), QString::fromLatin1(QCryptographicHash::hash(
        QJsonDocument(identity).toJson(QJsonDocument::Compact), QCryptographicHash::Sha256).toHex()));
}

QJsonObject RuntimeIpcV2::trackToJson(const Track &track, int index, const TrackJsonContext *ctx)
{
    const QString path = TrackJson::publicPath(track.path);
    const bool isService = track.hasServiceSource() || isExtensionMedia(path);
    QString extId;
    if (const auto media = MediaRef::fromUri(track.path)) {
        extId = media->extensionId;
    } else if (track.extensionListing && !track.extensionListing->ownerExtension.isEmpty()) {
        extId = track.extensionListing->ownerExtension;
    }

    QString parentDir;
    if (!path.isEmpty() && !isService) {
        parentDir = TrackJson::publicPath(track.parentDir);
        if (parentDir.isEmpty()) parentDir = QFileInfo(path).absolutePath();
    }

    QJsonValue preference = QJsonValue::Null;
    if (ctx && ctx->preferences) {
        const auto it = ctx->preferences->constFind(track.path);
        if (it != ctx->preferences->cend()
            && (*it == QLatin1String("like") || *it == QLatin1String("dislike"))) {
            preference = *it;
        }
    }
    if (preference.isNull()
        && (track.extensionLikeStatus == QLatin1String("like")
            || track.extensionLikeStatus == QLatin1String("dislike"))) {
        preference = track.extensionLikeStatus;
    }

    const int userRating = (track.hasUserRating && track.effectiveRating0To100 >= 0)
        ? track.effectiveRating0To100
        : Rating::unset;

    QString effectiveArtworkRef = track.extensionArtworkRef;
    QString effectiveArtworkSha256 = track.extensionArtworkSha256;
    QString effectiveListingId = track.extensionListingId;
    if (isService && effectiveArtworkRef.isEmpty() && ctx && ctx->core) {
        if (const auto hint = ctx->core->lookupCachedExtensionArtwork(track.path, track.extensionConnectionId)) {
            effectiveArtworkRef = hint->artworkRef;
            if (effectiveArtworkSha256.isEmpty() && !hint->artworkSha256.isEmpty()) {
                effectiveArtworkSha256 = hint->artworkSha256;
            }
            if (effectiveListingId.isEmpty() && !hint->listingId.isEmpty()) {
                effectiveListingId = hint->listingId;
            }
        }
    }

    QString artworkKey;
    if (effectiveArtworkRef != track.extensionArtworkRef
        || effectiveArtworkSha256 != track.extensionArtworkSha256) {
        Track effectiveTrack = track;
        effectiveTrack.extensionArtworkRef = effectiveArtworkRef;
        effectiveTrack.extensionArtworkSha256 = effectiveArtworkSha256;
        artworkKey = artworkKeyForTrack(effectiveTrack);
    } else {
        artworkKey = artworkKeyForTrack(track);
    }
    QJsonObject json{
        // Backwards-compatible v1 keys.
        {QStringLiteral("path"), path},
        {QStringLiteral("title"), track.title.isEmpty() && !path.isEmpty() ? track.filename : track.title},
        {QStringLiteral("artist"), track.artistName},
        {QStringLiteral("album"), track.albumTitle},
        {QStringLiteral("duration"), std::round(static_cast<double>(track.durationMs) / 10.0) / 100.0},
        // Core v2 keys always present.
        {QStringLiteral("duration_ms"), track.durationMs},
    };
    addLocalTrackSource(json, track);
    if (!track.albumArtistName.isEmpty()) json.insert(QStringLiteral("album_artist"), track.albumArtistName);
    if (track.trackNumber > 0) json.insert(QStringLiteral("track_number"), track.trackNumber);
    if (track.discNumber > 0) json.insert(QStringLiteral("disc_number"), track.discNumber);
    if (!track.date.isEmpty()) json.insert(QStringLiteral("date"), track.date);
    if (!track.codec.isEmpty()) json.insert(QStringLiteral("codec"), track.codec);
    if (track.sampleRateHz > 0) json.insert(QStringLiteral("sample_rate_hz"), track.sampleRateHz);
    if (track.bitrateKbps > 0) json.insert(QStringLiteral("bitrate_kbps"), track.bitrateKbps);
    if (track.bitDepth > 0) json.insert(QStringLiteral("bit_depth"), track.bitDepth);
    if (track.hasUserRating) json.insert(QStringLiteral("has_user_rating"), true);
    if (userRating >= 0) json.insert(QStringLiteral("user_rating"), userRating);
    if (track.effectiveRating0To100 >= 0) json.insert(QStringLiteral("effective_rating"), track.effectiveRating0To100);
    if (!preference.isNull()) json.insert(QStringLiteral("preference"), preference);
    const bool isRadioPick = ctx && ctx->radioPickPaths && ctx->radioPickPaths->contains(track.path);
    if (isRadioPick) {
        json.insert(QStringLiteral("is_radio_pick"), true);
    }
    const bool isGenerated = isRadioPick
        || (ctx && ctx->generatedOccurrenceIds && !track.queueOccurrenceId.isEmpty()
            && ctx->generatedOccurrenceIds->contains(track.queueOccurrenceId));
    if (isGenerated) {
        json.insert(QStringLiteral("is_generated"), true);
    }
    if (ctx && ctx->neverRadioPaths && ctx->neverRadioPaths->contains(track.path)) {
        json.insert(QStringLiteral("never_radio"), true);
    }
    if (ctx && ctx->noLearnPaths && ctx->noLearnPaths->contains(track.path)) {
        json.insert(QStringLiteral("no_learn"), true);
    }
    if (!parentDir.isEmpty()) json.insert(QStringLiteral("parent_dir"), parentDir);
    if (!extId.isEmpty()) json.insert(QStringLiteral("extension_id"), extId);
    if (!track.extensionConnectionId.isEmpty()) {
        json.insert(QStringLiteral("extension_connection_id"), track.extensionConnectionId);
    }
    if (!effectiveArtworkRef.isEmpty()) {
        json.insert(QStringLiteral("extension_artwork_ref"), effectiveArtworkRef);
    }
    if (!effectiveArtworkSha256.isEmpty()) {
        json.insert(QStringLiteral("extension_artwork_sha256"), effectiveArtworkSha256);
    }
    if (!effectiveListingId.isEmpty()) {
        json.insert(QStringLiteral("listing_id"), effectiveListingId);
    }
    if (!track.extensionAlbumKey.isEmpty()) {
        json.insert(QStringLiteral("extension_album_key"), track.extensionAlbumKey);
    }
    if (!artworkKey.isEmpty()) json.insert(QStringLiteral("artwork_key"), artworkKey);
    if (track.localCatalogue) {
        const QString recId = !track.localCatalogue->canonicalRecording.isEmpty()
            ? track.localCatalogue->canonicalRecording
            : (!track.localCatalogue->recording.isEmpty()
                   ? track.localCatalogue->recording
                   : track.localCatalogue->observedRecording);
        if (!recId.isEmpty()) json.insert(QStringLiteral("recording_id"), recId);
        if (!track.localCatalogue->release.isEmpty()) {
            json.insert(QStringLiteral("release_id"), track.localCatalogue->release);
        }
    }
    const auto portable = TrackJson::portable(track);
    if (!portable.isEmpty()) json.insert(QStringLiteral("portable"), portable);
    if (!track.queueOccurrenceId.isEmpty()) {
        json.insert(QStringLiteral("occurrence_id"), track.queueOccurrenceId);
    }
    if (index >= 0) {
        json.insert(QStringLiteral("index"), index);
    }
    if (track.effectiveRating0To100 >= 0) {
        json.insert(QStringLiteral("rating"), track.effectiveRating0To100);
    }
    return json;
}

namespace {
QJsonObject trackSessionJson(const ExtensionCatalogue::Session &session)
{
    return {{QStringLiteral("extension_id"), session.extension},
            {QStringLiteral("connection_id"), session.connection.id},
            {QStringLiteral("connection_generation"), session.connection.generation},
            {QStringLiteral("process_generation"), static_cast<qint64>(session.processGeneration)}};
}
}

void RuntimeIpcV2::addTrackNavigation(QJsonObject &json, const Track &track) const
{
    const bool service = track.hasServiceSource() || !track.extensionListingId.isEmpty() || isExtensionMedia(track.path);
    if (!service) {
        if (!json.contains(QStringLiteral("source_file"))) addLocalTrackSource(json, track);
        if ((track.localFile && !track.localFile->adHoc && track.localCatalogue)
            || (!m_core.m_catalogueOwner && m_core.m_database && !track.path.isEmpty()
                && !m_core.m_database->trackForPath(track.path).path.isEmpty()))
            json.insert(QStringLiteral("local_library"), true);
        return;
    }
    if (!m_core.m_extensions || track.queueOccurrenceId.isEmpty()) return;

    if (track.extensionEntities) {
        const auto session = m_core.m_extensions->readyTrackSession(track, ExtensionCatalogue::capability);
        if (session && track.extensionEntities->extension == session->extension) {
            using enum ExtensionCatalogue::SubjectKind;
            const auto targetFor = [&](const EntityReference &ref, ExtensionCatalogue::SubjectKind kind) {
                const QString dest = m_core.m_extensions->declaredEntityDestination(*session, {ref, kind});
                if (dest.isEmpty()) return QJsonObject{};
                auto target = trackSessionJson(*session);
                target.insert(QStringLiteral("type"), QStringLiteral("catalogue-detail"));
                target.insert(QStringLiteral("destination"), dest);
                target.insert(QStringLiteral("service"), ref.service);
                target.insert(QStringLiteral("item"), ref.item);
                target.insert(QStringLiteral("key"), ref.key);
                target.insert(QStringLiteral("kind"), subjectKindName(kind));
                return target;
            };
            QJsonObject links;
            for (const auto &artist : track.extensionEntities->artists) {
                const auto target = targetFor(artist, Artist);
                if (target.isEmpty()) continue;
                links.insert(QStringLiteral("artist"), target);
                break;
            }
            if (track.extensionEntities->release) {
                const auto target = targetFor(*track.extensionEntities->release, Release);
                if (!target.isEmpty()) links.insert(QStringLiteral("album"), target);
            }
            if (!links.isEmpty()) json.insert(QStringLiteral("entity_links"), links);
        }
    }
    if (const auto radio = m_core.m_extensions->readyTrackSession(track, QStringLiteral("radio")))
        json.insert(QStringLiteral("extension_radio"), trackSessionJson(*radio));
}

QJsonObject RuntimeIpcV2::serializeTrack(const Track &track, int index) const
{
    TrackJsonContext ctx;
    ctx.radioPickPaths = &m_core.m_radioPickPaths;
    ctx.generatedOccurrenceIds = m_core.m_queueSession ? &m_core.m_queueSession->generatedOccurrenceIds() : nullptr;
    ctx.core = &m_core;
    return trackToJson(track, index, &ctx);
}

void RuntimeIpcV2::addQueueTrackIndicators(QJsonObject &json, const Track &track, int row,
                                             int current, int playNextEnd) const
{
    const bool service = track.hasServiceSource() || isExtensionMedia(track.path);
    json.insert(QStringLiteral("missing"), track.missing && !service);
    json.insert(QStringLiteral("play_next_ordinal"),
                current >= -1 && row > current && row < playNextEnd ? row - current : 0);

    QJsonValue issue(QJsonValue::Null);
    if (service) {
        const auto routing = m_core.serviceRouting();
        const auto route = routing->routeTrack(track);
        const QString wait = routing->playbackWaitReason(track, route);
        QString kind;
        switch (route.status) {
        case ServiceRouteResult::Status::Routed:
            if (!wait.isEmpty()) kind = QStringLiteral("waiting");
            break;
        case ServiceRouteResult::Status::Ambiguous: kind = QStringLiteral("ambiguous"); break;
        case ServiceRouteResult::Status::ExtensionDisabled: kind = QStringLiteral("extension-disabled"); break;
        case ServiceRouteResult::Status::ConnectionsLoading: kind = QStringLiteral("connections-loading"); break;
        case ServiceRouteResult::Status::AccountNotSignedIn: kind = QStringLiteral("sign-in-required"); break;
        case ServiceRouteResult::Status::ChooseAccount: kind = QStringLiteral("choose-account"); break;
        case ServiceRouteResult::Status::NoProvider: kind = QStringLiteral("no-provider"); break;
        }
        if (!kind.isEmpty()) {
            const QString message = !wait.isEmpty() ? wait
                : !route.message.isEmpty() ? route.message : QStringLiteral("Playback route unavailable");
            issue = QJsonObject{{QStringLiteral("kind"), kind},
                               {QStringLiteral("message"), muzaiten::SecretRedactor::global().redactString(message)}};
        }
    }
    json.insert(QStringLiteral("route_issue"), issue);
}

void RuntimeIpcV2::wireSignals()
{
    if (m_signalsWired) return;
    m_signalsWired = true;

    if (m_core.m_ipc != nullptr) {
        connect(m_core.m_ipc, &IpcServer::clientDisconnected, this, &RuntimeIpcV2::onClientDisconnected);
    }
    if (m_core.m_scanService != nullptr) {
        connect(m_core.m_scanService, &ScanService::busyChanged, this, [this](bool busy) {
            if (m_libraryReader != nullptr) {
                m_libraryReader->setScanRunning(busy);
            }
            if (!busy) {
                m_lastScanProgress.reset();
                if (m_libraryChangedPending) {
                    flushLibraryChanged();
                } else if (m_deferredSearchRebuildAfterScan) {
                    m_deferredSearchRebuildAfterScan = false;
                    if (m_searchWorker != nullptr && !m_shuttingDown) {
                        QMetaObject::invokeMethod(m_searchWorker, &Search::SearchWorker::buildIndex,
                                                  Qt::QueuedConnection);
                    }
                }
                maybeFlushSignedArtworkObservations();
                scheduleIdleMemoryTrim();
            }
            const QJsonObject jobs = m_core.ipcActiveJobsJson();
            publishDomainEvent(QStringLiteral("library"),
                               {QStringLiteral("scan_busy"), QStringLiteral("active_jobs")}, {
                {QStringLiteral("running"), busy},
                {QStringLiteral("scan_pending_fill_count"), jobs.value(QStringLiteral("scan_pending_fill_count"))},
                {QStringLiteral("scan_fill_paused"), jobs.value(QStringLiteral("scan_fill_paused"))},
                {QStringLiteral("scan_settling"), jobs.value(QStringLiteral("scan_settling"))},
                {QStringLiteral("active_jobs"), jobs},
            });
        });
        connect(m_core.m_scanService, &ScanService::fillStateChanged, this, [this] {
            const QJsonObject jobs = m_core.ipcActiveJobsJson();
            publishDomainEvent(QStringLiteral("library"),
                               {QStringLiteral("scan_busy"), QStringLiteral("active_jobs")}, {
                {QStringLiteral("running"), m_core.m_scanService->running()},
                {QStringLiteral("scan_pending_fill_count"), jobs.value(QStringLiteral("scan_pending_fill_count"))},
                {QStringLiteral("scan_fill_paused"), jobs.value(QStringLiteral("scan_fill_paused"))},
                {QStringLiteral("scan_settling"), jobs.value(QStringLiteral("scan_settling"))},
                {QStringLiteral("active_jobs"), jobs},
            });
        });
        connect(m_core.m_scanService, &ScanService::progress, this, [this](ScanProgress value) {
            m_lastScanProgress = value;
            const QJsonObject jobs = m_core.ipcActiveJobsJson();
            publishDomainEvent(QStringLiteral("library"),
                               {QStringLiteral("scan_progress"), QStringLiteral("active_jobs")}, {
                {QStringLiteral("scan_progress"), QJsonObject{
                    {QStringLiteral("enumerated"), value.enumerated},
                    {QStringLiteral("total"), value.total},
                    {QStringLiteral("processed"), value.processed},
                    {QStringLiteral("remaining"), value.remaining},
                    {QStringLiteral("phase"), value.phase},
                    {QStringLiteral("background"), value.background},
                }},
                {QStringLiteral("scan_pending_fill_count"), jobs.value(QStringLiteral("scan_pending_fill_count"))},
                {QStringLiteral("scan_fill_paused"), jobs.value(QStringLiteral("scan_fill_paused"))},
                {QStringLiteral("scan_settling"), jobs.value(QStringLiteral("scan_settling"))},
                {QStringLiteral("active_jobs"), jobs},
            });
        });
        connect(m_core.m_scanService, &ScanService::finished, this, [this](ScanOutcome value) {
            m_lastScanOutcome = value;
            m_lastScanProgress.reset();
            const bool stillRunning = m_core.m_scanService != nullptr && m_core.m_scanService->running();
            if (!stillRunning) {
                if (m_libraryReader != nullptr) {
                    m_libraryReader->setScanRunning(false);
                }
                if (m_libraryChangedPending) {
                    flushLibraryChanged();
                } else if (m_deferredSearchRebuildAfterScan) {
                    m_deferredSearchRebuildAfterScan = false;
                    if (m_searchWorker != nullptr && !m_shuttingDown) {
                        QMetaObject::invokeMethod(m_searchWorker, &Search::SearchWorker::buildIndex,
                                                  Qt::QueuedConnection);
                    }
                }
                scheduleIdleMemoryTrim();
            }
            maybeFlushSignedArtworkObservations();
            const QJsonObject jobs = m_core.ipcActiveJobsJson();
            publishDomainEvent(QStringLiteral("library"),
                               {QStringLiteral("scan_finished"), QStringLiteral("active_jobs")}, {
                {QStringLiteral("scan_outcome"), QJsonObject{
                    {QStringLiteral("enumerated"), value.enumerated},
                    {QStringLiteral("indexed"), value.indexed},
                    {QStringLiteral("skipped"), value.skipped},
                    {QStringLiteral("canceled"), value.canceled},
                    {QStringLiteral("background"), value.background},
                    {QStringLiteral("error"), value.error},
                }},
                {QStringLiteral("scan_pending_fill_count"), jobs.value(QStringLiteral("scan_pending_fill_count"))},
                {QStringLiteral("scan_fill_paused"), jobs.value(QStringLiteral("scan_fill_paused"))},
                {QStringLiteral("scan_settling"), jobs.value(QStringLiteral("scan_settling"))},
                {QStringLiteral("active_jobs"), jobs},
            });
        });
        connect(m_core.m_scanService, &ScanService::libraryChanged, this, &RuntimeIpcV2::notifyLibraryChanged);
        connect(m_core.m_scanService, &ScanService::playlistsChanged, this, &RuntimeIpcV2::notifyPlaylistsChanged);
    }
    if (m_core.m_analysisService != nullptr) {
        connect(m_core.m_analysisService, &AnalysisService::statusChanged, this, [this](const AnalysisStatus &) {
            publishDomainEvent(QStringLiteral("library"),
                               {QStringLiteral("analysis"), QStringLiteral("active_jobs")}, {
                {QStringLiteral("active_jobs"), m_core.ipcActiveJobsJson()},
            });
        });
    }
    if (m_core.m_importService) {
        connect(m_core.m_importService, &ImportService::mpdFinished, this,
            [this](int imported, const QString &error, bool canceled) {
                m_mpdNotice = canceled ? QStringLiteral("MPD import canceled") : error.isEmpty()
                    ? QStringLiteral("Imported %1 tracks from MPD").arg(imported) : error;
                publishDomainEvent(QStringLiteral("library"), {QStringLiteral("mpd_import")},
                    {{QStringLiteral("message"), m_mpdNotice}, {QStringLiteral("imported"), imported}});
            });
    }
    if (m_core.m_analysisService) {
        connect(m_core.m_analysisService, &AnalysisService::semanticModelFinished, this, [this](const QString &error) {
            m_semanticModelNotice = error.isEmpty() ? QStringLiteral("Semantic model download complete") : error;
            publishDomainEvent(QStringLiteral("library"), {QStringLiteral("semantic_model")},
                {{QStringLiteral("message"), m_semanticModelNotice}});
        });
    }
    if (m_core.m_ratingSyncService != nullptr) {
        connect(m_core.m_ratingSyncService, &RatingSyncService::ratingChanged, this,
                [this](const QString &path, int effectiveRating, bool) {
                    notifyRatingChanged(path, effectiveRating);
                });
        connect(m_core.m_ratingSyncService, &RatingSyncService::albumRatingChanged, this, [this] {
            ++m_libraryRevision;
            publishDomainEvent(QStringLiteral("library"), {QStringLiteral("album_rating")});
        });
    }
    if (m_core.m_queueSession != nullptr) {
        connect(m_core.m_queueSession, &QueueSession::snapshotsChanged, this, [this] {
            ++m_playlistsRevision;
            publishDomainEvent(QStringLiteral("playlists"), {QStringLiteral("queue_snapshots")});
        });
        connect(m_core.m_queueSession, &QueueSession::playlistItemsChanged, this, &RuntimeIpcV2::notifyPlaylistsChanged);
        connect(m_core.m_queueSession, &QueueSession::sourceChanged, this, [this] {
            if (!m_core.m_inIpcCommand) {
                ++m_core.m_ipcEffectWatermark;
                m_core.publishIpcCoveringDelta(QStringLiteral("queue"), {QStringLiteral("queue_source")});
            }
        });
    }
    if (m_core.m_extensions != nullptr) {
        connect(m_core.m_extensions, &ExtensionHost::catalogueUpdated, this, &RuntimeIpcV2::onCatalogueUpdated);
        connect(m_core.m_extensions, &ExtensionHost::catalogueArtworkUpdated, this, &RuntimeIpcV2::onCatalogueArtworkUpdated);
        connect(m_core.m_extensions, &ExtensionHost::extensionsChanged, this, [this] {
            publishDomainEvent(QStringLiteral("extensions"), {QStringLiteral("extensions")});
        });
        connect(m_core.m_extensions, &ExtensionHost::signInChanged, this, [this](const QString &extensionId) {
            publishDomainEvent(QStringLiteral("extensions"), {QStringLiteral("signin")},
                               {{QStringLiteral("extension_id"), extensionId}});
        });
        connect(m_core.m_extensions, &ExtensionHost::secretVaultChanged, this, [this] {
            publishDomainEvent(QStringLiteral("extensions"), {QStringLiteral("vault")});
        });
        connect(m_core.m_extensions, &ExtensionHost::serviceRoutingChanged, this,
                [this](std::shared_ptr<const ServiceRoutingTable> routing) {
                    if (m_libraryReader != nullptr) {
                        m_libraryReader->setServiceRouting(std::move(routing));
                    }
                    publishDomainEvent(QStringLiteral("extensions"), {QStringLiteral("service_routing")});
                });
    }
    if (m_core.m_player != nullptr) {
        connect(m_core.m_player, &PlayerCore::radioActiveChanged, this, [this](bool active) {
            publishDomainEvent(QStringLiteral("radio"), {QStringLiteral("radio_active")},
                               {{QStringLiteral("active"), active}});
        });
        connect(m_core.m_player, &PlayerCore::stopAfterChanged, this, [this] {
            if (m_core.m_player != nullptr
                && m_core.m_player->stopAfterStatus().mode == PlayerCore::StopAfterMode::None) {
                m_stopAfterModeLabel = QStringLiteral("off");
            }
            if (!m_core.m_inIpcCommand) {
                ++m_core.m_ipcEffectWatermark;
                m_core.publishIpcCoveringDelta(QStringLiteral("playback"), {QStringLiteral("stop_after")});
            }
        });
        connect(m_core.m_player, &PlayerCore::libraryShufflePercentChanged, this, [this](int) {
            if (!m_core.m_inIpcCommand) {
                ++m_core.m_ipcEffectWatermark;
                m_core.publishIpcCoveringDelta(QStringLiteral("playback"), {QStringLiteral("library_shuffle_percent")});
            }
        });
        connect(m_core.m_player, &PlayerCore::radioShufflePercentChanged, this, [this](int) {
            if (!m_core.m_inIpcCommand) {
                ++m_core.m_ipcEffectWatermark;
                m_core.publishIpcCoveringDelta(QStringLiteral("playback"), {QStringLiteral("radio_shuffle_percent")});
            }
        });
        connect(m_core.m_player, &PlayerCore::timebaseChanged, this,
                [this](const muzaiten::TimebaseSnapshot &tb) {
                    if (m_lastPublishedTimebase && *m_lastPublishedTimebase == tb) return;
                    m_lastPublishedTimebase = tb;
                    if (!m_core.m_inIpcCommand) {
                        ++m_core.m_ipcEffectWatermark;
                        m_core.publishIpcCoveringDelta(QStringLiteral("playback"), {QStringLiteral("timebase")});
                    }
                });

        auto publishPlaybackError = [this](const QString &playInstanceId, const QString &stateName,
                                           const QString &code, const QString &rawMessage) {
            QString redacted = muzaiten::SecretRedactor::global().redactString(rawMessage).trimmed();
            if (redacted.isEmpty()) {
                redacted = !code.isEmpty() ? code : QStringLiteral("Playback failed");
            }
            if (!playInstanceId.isEmpty() && playInstanceId == m_lastPublishedFailedInstanceId
                && redacted == m_lastPublishedFailedMessage) {
                return;
            }
            m_lastPublishedFailedInstanceId = playInstanceId;
            m_lastPublishedFailedMessage = redacted;
            const quint64 noticeId = ++m_nextNoticeId;
            QJsonObject payload{
                {QStringLiteral("event"), QStringLiteral("playback_error")},
                {QStringLiteral("notice_id"), static_cast<qint64>(noticeId)},
                {QStringLiteral("play_instance_id"), playInstanceId},
                {QStringLiteral("state"), stateName},
                {QStringLiteral("severity"), QStringLiteral("error")},
                {QStringLiteral("message"), redacted},
                {QStringLiteral("timeout_ms"), 7500},
            };
            if (!code.isEmpty()) payload.insert(QStringLiteral("code"), code);
            publishDomainEvent(QStringLiteral("playback"),
                               {QStringLiteral("play_instance"), QStringLiteral("playback_error")}, payload);
            publishDomainEvent(QStringLiteral("notices"),
                               {QStringLiteral("notice"), QStringLiteral("playback_error")}, payload);
        };

        connect(m_core.m_player, &PlayerCore::playInstanceFailed, this,
                [publishPlaybackError](const muzaiten::PlayInstanceId &playInstanceId,
                                       const QString &errorCode, const QString &errorMessage) {
                    publishPlaybackError(playInstanceId, QStringLiteral("refused"), errorCode, errorMessage);
                });
        connect(m_core.m_player, &PlayerCore::playInstanceChanged, this,
                [this, publishPlaybackError](const muzaiten::PlayInstanceId &playInstanceId,
                                             muzaiten::PlayInstanceState state,
                                             const QString &occurrenceId) {
                    Q_UNUSED(occurrenceId);
                    if (state == muzaiten::PlayInstanceState::Pending
                        || state == muzaiten::PlayInstanceState::Audible) {
                        if (playInstanceId != m_lastPublishedFailedInstanceId) {
                            m_lastPublishedFailedInstanceId.clear();
                            m_lastPublishedFailedMessage.clear();
                        }
                        return;
                    }
                    if (state == muzaiten::PlayInstanceState::Refused && m_core.m_player != nullptr) {
                        const QString errMsg = m_core.m_player->playbackErrorMessage();
                        const QString errCode = m_core.m_player->playbackErrorCode();
                        if (!errMsg.isEmpty() || !errCode.isEmpty()) {
                            publishPlaybackError(playInstanceId, playInstanceStateName(state), errCode, errMsg);
                        }
                    }
                });
        connect(m_core.m_player, &PlayerCore::playbackStallChanged, this,
                [this, publishPlaybackError] {
                    const QString reason = muzaiten::SecretRedactor::global().redactString(
                        m_core.m_player->playbackStallReason().trimmed());
                    const QString occurrence = reason.isEmpty() ? QString{} : m_core.m_player->currentOccurrenceId();
                    if (reason == m_lastPublishedStallReason && occurrence == m_lastPublishedStalledOccurrence) return;
                    m_lastPublishedStallReason = reason;
                    m_lastPublishedStalledOccurrence = occurrence;
                    publishDomainEvent(QStringLiteral("playback"), {QStringLiteral("stall")}, {
                        {QStringLiteral("event"), QStringLiteral("playback_stall_changed")},
                        {QStringLiteral("stalled_occurrence_id"), occurrence},
                        {QStringLiteral("stall_message"), reason},
                    });
                    if (!reason.isEmpty()) {
                        publishPlaybackError(m_core.m_player->playInstanceId(), QStringLiteral("stalled"),
                                             QStringLiteral("playback_stalled"), reason);
                    }
                });
        const auto publishSkippedTrack = [this](const Track &track, const QString &reason, const QString &code) {
            const QString redacted = muzaiten::SecretRedactor::global().redactString(reason).trimmed();
            publishDomainEvent(QStringLiteral("notices"), {QStringLiteral("notice")}, {
                {QStringLiteral("event"), QStringLiteral("track_skipped")},
                {QStringLiteral("notice_id"), static_cast<qint64>(++m_nextNoticeId)},
                {QStringLiteral("occurrence_id"), track.queueOccurrenceId},
                {QStringLiteral("severity"), QStringLiteral("warning")},
                {QStringLiteral("code"), code},
                {QStringLiteral("message"), redacted.isEmpty() ? QStringLiteral("Track skipped")
                    : QStringLiteral("Track skipped: %1").arg(redacted)},
                {QStringLiteral("timeout_ms"), 7500},
            });
        };
        connect(m_core.m_player, &PlayerCore::trackStartSkipped, this, publishSkippedTrack);
        connect(m_core.m_player, &PlayerCore::trackUnresolvable, this, [publishSkippedTrack](const Track &track) {
            publishSkippedTrack(track, QStringLiteral("Track path could not be resolved"), QStringLiteral("unresolvable"));
        });
        connect(m_core.m_player, &PlayerCore::queueTracksChanged, this, [this] {
            if (!m_core.m_inIpcCommand)
                publishDomainEvent(QStringLiteral("queue"), {QStringLiteral("queue_tracks")});
        });
        connect(m_core.m_player, &PlayerCore::playNextRangeChanged, this, [this] {
            if (!m_core.m_inIpcCommand) {
                ++m_core.m_ipcEffectWatermark;
                m_core.publishIpcCoveringDelta(QStringLiteral("queue"), {QStringLiteral("play_next_insert_index")});
            }
        });
    }
    if (m_core.m_playback != nullptr) {
        connect(m_core.m_playback, &PlaybackBackend::outputStatusChanged, this, [this] {
            if (!m_core.m_inIpcCommand) {
                ++m_core.m_ipcEffectWatermark;
                m_core.publishIpcCoveringDelta(QStringLiteral("playback"), {QStringLiteral("output")});
            }
        });
    }
    connect(&m_core, &AppCore::notice, this, [this](QString message, int timeoutMs) {
        const QString redacted = muzaiten::SecretRedactor::global().redactString(std::move(message)).trimmed();
        if (redacted.isEmpty()) return;
        const QString severity = inferNoticeSeverity(redacted);
        const int effectiveTimeoutMs = timeoutMs > 0
            ? timeoutMs
            : (severity == QLatin1String("error") ? 7000 : 4000);
        const quint64 noticeId = ++m_nextNoticeId;
        const QJsonObject payload{
            {QStringLiteral("event"), QStringLiteral("notice")},
            {QStringLiteral("notice_id"), static_cast<qint64>(noticeId)},
            {QStringLiteral("message"), redacted},
            {QStringLiteral("timeout_ms"), effectiveTimeoutMs},
            {QStringLiteral("severity"), severity},
        };
        publishDomainEvent(QStringLiteral("notices"), {QStringLiteral("notice")}, payload);
        if (isPlaybackNoticeMessage(redacted)) {
            publishDomainEvent(QStringLiteral("playback"), {QStringLiteral("notice")}, payload);
        }
    });
    connect(&m_core, &AppCore::radioLoadingChanged, this, [this](bool loading) {
        publishDomainEvent(QStringLiteral("radio"), {QStringLiteral("radio_loading")},
                           {{QStringLiteral("loading"), loading}});
    });
    connect(&m_core, &AppCore::dynamicQueueStateChanged, this, [this] {
        publishDomainEvent(QStringLiteral("queue"), {QStringLiteral("dynamic_queue")}, {
            {QStringLiteral("dynamic_queue_has_more"), m_core.dynamicQueueHasMore()},
            {QStringLiteral("dynamic_queue_loading"), m_core.dynamicQueueLoading()},
            {QStringLiteral("dynamic_queue_generated"), m_core.dynamicQueueIsGenerated()},
            {QStringLiteral("queue_continuation_kind"), m_core.queueContinuationKind()},
            {QStringLiteral("queue_can_generate"), m_core.queueCanGenerate()},
            {QStringLiteral("queue_autoplay_source"), m_core.queueAutoplaySource()},
            {QStringLiteral("queue_autoplay_run"), m_core.queueAutoplayRun()},
            {QStringLiteral("queue_generated_start_index"), m_core.queueGeneratedStartIndex()},
            {QStringLiteral("status"), m_core.ipcStatus()},
        });
    });
    connect(&m_core, &AppCore::featureIndexMaintenanceStarted, this, [this] {
        publishDomainEvent(QStringLiteral("library"),
                           {QStringLiteral("analysis"), QStringLiteral("active_jobs")}, {
            {QStringLiteral("active_jobs"), m_core.ipcActiveJobsJson()},
        });
    });
    connect(&m_core, &AppCore::featureIndexMaintenanceFinished, this, [this] {
        publishDomainEvent(QStringLiteral("library"),
                           {QStringLiteral("analysis"), QStringLiteral("active_jobs")}, {
            {QStringLiteral("active_jobs"), m_core.ipcActiveJobsJson()},
        });
    });
    connect(&m_core, &AppCore::queueAutoplayChanged, this, [this](bool) {
        if (!m_core.m_inIpcCommand) {
            ++m_core.m_ipcEffectWatermark;
            m_core.publishIpcCoveringDelta(QStringLiteral("queue"), {QStringLiteral("autoplay")});
        }
    });
    connect(&m_core, &AppCore::backfillStatusChanged, this, [this] {
        publishDomainEvent(QStringLiteral("scrobble"),
                           {QStringLiteral("backfill"), QStringLiteral("active_jobs")}, {
            {QStringLiteral("active_jobs"), m_core.ipcActiveJobsJson()},
        });
    });
    connect(&m_core, &AppCore::scrobbleCredentialsChanged, this, [this](const QString &id) {
        if (!id.isEmpty()) {
            m_scrobbleLastErrors.remove(id);
            m_scrobbleLastTestStatus.remove(id);
            m_scrobbleHealth.remove(id);
        }
        publishDomainEvent(QStringLiteral("scrobble"), {QStringLiteral("credentials")},
                           {{QStringLiteral("destination_id"), id}});
    });
    connect(&m_core, &AppCore::scrobbleDestinationDisabled, this, [this](const QString &id, const QString &message) {
        if (!id.isEmpty() && !message.isEmpty()) {
            m_scrobbleLastErrors.insert(id, message);
        }
        publishDomainEvent(QStringLiteral("scrobble"), {QStringLiteral("destination_disabled")},
                           {{QStringLiteral("destination_id"), id}});
    });
    if (m_core.m_listenBrainzHub != nullptr) {
        connect(m_core.m_listenBrainzHub, &ListenBrainzHub::backlogProcessed, this, [this](const QString &id) {
            publishDomainEvent(QStringLiteral("scrobble"), {QStringLiteral("backlog")},
                               {{QStringLiteral("destination_id"), id}});
        });
        connect(m_core.m_listenBrainzHub, &ListenBrainzHub::submissionFailed, this,
                [this](const QString &id, const QString &message) {
                    if (!id.isEmpty()) m_scrobbleLastErrors.insert(id, message);
                });
        connect(m_core.m_listenBrainzHub, &ListenBrainzHub::disabledAfterFailures, this,
                [this](const QString &id, const QString &message) {
                    if (!id.isEmpty()) m_scrobbleLastErrors.insert(id, message);
                });
    }
    if (m_core.m_lastFmScrobbler != nullptr) {
        connect(m_core.m_lastFmScrobbler, &LastFmScrobbler::backlogProcessed, this, [this] {
            publishDomainEvent(QStringLiteral("scrobble"), {QStringLiteral("backlog")},
                               {{QStringLiteral("destination_id"), ScrobbleDestinationConfig::lastFmId()}});
        });
        connect(m_core.m_lastFmScrobbler, &LastFmScrobbler::submissionFailed, this,
                [this](const QString &message) {
                    m_scrobbleLastErrors.insert(ScrobbleDestinationConfig::lastFmId(), message);
                });
        connect(m_core.m_lastFmScrobbler, &LastFmScrobbler::disabledAfterFailures, this,
                [this](const QString &message) {
                    m_scrobbleLastErrors.insert(ScrobbleDestinationConfig::lastFmId(), message);
                });
    }
    if (m_core.m_recoveryFolder != nullptr) {
        connect(m_core.m_recoveryFolder, &RecoveryFolder::changed, this, [this] {
            publishDomainEvent(QStringLiteral("library"), {QStringLiteral("recovery_folder")});
        });
    }

    onCoreCatalogueBound();
}

void RuntimeIpcV2::onCoreCatalogueBound()
{
    ++m_artworkGeneration;
    invalidateArtworkSync();
    resetArtworkEvidence();
    resetArtworkSyncCoreReader();
    m_playlistHistory.clear();
    m_playlistImportPreviews.clear();
    // DomainCoordinator holds a single observer slot per change category;
    // RuntimeHost owns those slots and forwards Core notifications to AppCore.
}

void RuntimeIpcV2::notifyCoreRatingsChanged()
{
    ++m_libraryRevision;
    if (m_searchWorker != nullptr && !m_shuttingDown) {
        QMetaObject::invokeMethod(m_searchWorker, &Search::SearchWorker::buildIndex, Qt::QueuedConnection);
    }
    publishDomainEvent(QStringLiteral("library"), {QStringLiteral("ratings")});
}

void RuntimeIpcV2::beginShutdown(std::function<void()> done)
{
    if (m_shuttingDown) {
        if (done) done();
        return;
    }
    m_shuttingDown = true;
    m_telemetry.shutdown();
    m_clientTelemetryStates.clear();
    if (m_libraryChangedTimer != nullptr) m_libraryChangedTimer->stop();
    if (m_idleMemoryTrimTimer != nullptr) m_idleMemoryTrimTimer->stop();
    m_libraryChangedPending = false;
    m_deferredSearchRebuildAfterScan = false;
    cancelAllSignIns();
    closeAllCatalogueRoutes();
    m_pendingSearchQueries.clear();
    m_activeCatalogueArtwork.clear();
    m_queuedCatalogueArtwork.clear();

    struct Drain {
        int pending = 1;
        std::function<void()> done;
    };
    auto drain = std::make_shared<Drain>();
    drain->done = std::move(done);
    const auto arrived = [drain] {
        if (--drain->pending == 0 && drain->done) {
            drain->done();
        }
    };

    if (m_libraryReader != nullptr) {
        ++drain->pending;
        connect(m_libraryReader, &LibraryReader::stopped, this, arrived, Qt::SingleShotConnection);
        m_libraryReader->stop();
    }
    if (m_artworkSyncDwellTimer != nullptr) m_artworkSyncDwellTimer->stop();
    if (m_artworkReadyCoalesceTimer != nullptr) m_artworkReadyCoalesceTimer->stop();
    shutdownArtworkSigning();
    resetArtworkSyncCoreReader();
    m_artworkSyncClients.clear();
    m_legacyArtworkDedupCounts.clear();
    if (m_artworkStore) {
        m_localArtworkNotifier.reset();
        m_artworkStore->shutdown();
        m_artworkStore.reset();
    }
    if (m_searchThread != nullptr && m_searchThread->isRunning()) {
        ++drain->pending;
        if (m_searchWorker != nullptr) {
            m_searchWorker->supersedeBuild();
        }
        QThread *thread = m_searchThread;
        m_searchThread = nullptr;
        m_searchWorker = nullptr;
        connect(thread, &QThread::finished, this, [thread, arrived] {
            thread->wait();
            thread->deleteLater();
            arrived();
        }, Qt::SingleShotConnection);
        thread->requestInterruption();
        thread->quit();
    }
    arrived();
}

bool RuntimeIpcV2::isIdleMemoryTrimTimerActiveForTest() const
{
    return m_idleMemoryTrimTimer != nullptr && m_idleMemoryTrimTimer->isActive();
}

void RuntimeIpcV2::scheduleIdleMemoryTrim()
{
    if (m_shuttingDown) return;
    if (m_idleMemoryTrimTimer == nullptr) {
        m_idleMemoryTrimTimer = new QTimer(this);
        m_idleMemoryTrimTimer->setSingleShot(true);
        connect(m_idleMemoryTrimTimer, &QTimer::timeout, this, &RuntimeIpcV2::performIdleMemoryTrim);
    }
    int delayMs = 30000;
    if (const QByteArray override = qgetenv("MZT_RUNTIME_IDLE_TRIM_MS"); !override.isEmpty()) {
        bool ok = false;
        const int parsed = override.toInt(&ok);
        if (ok) delayMs = std::clamp(parsed, 20, 600000);
    }
    m_idleMemoryTrimTimer->start(delayMs);
}

void RuntimeIpcV2::performIdleMemoryTrim()
{
    if (m_shuttingDown) return;
    if (isLibraryScanActive()) {
        scheduleIdleMemoryTrim();
        return;
    }
    if (m_libraryReader != nullptr) {
        m_libraryReader->releaseIdleMemory(/*dropBrowseIndex=*/true);
    }
    m_core.trimMemoryCaches();
    if (m_searchWorker != nullptr) {
        QMetaObject::invokeMethod(m_searchWorker, &Search::SearchWorker::releaseIdleMemory, Qt::QueuedConnection);
    }
    if (m_artworkSyncCoreReader) {
        m_artworkSyncCoreReader->shrinkMemory();
    }
    muzaiten::AllocatorTuning::reclaimUnusedMemory();
}

LibraryReader *RuntimeIpcV2::ensureLibraryReader()
{
    scheduleIdleMemoryTrim();
    if (m_libraryReader != nullptr) return m_libraryReader;
    LibraryReader::Paths paths;
    paths.library = m_core.m_stores.library(false);
    paths.playlists = m_core.m_selectedHistory ? StoreFile{} : m_core.m_stores.playlists(false);
    paths.history = m_core.legacyHistoryFile();
    paths.features = m_core.featuresPath();
    paths.selectedHistory = m_core.m_selectedHistory;
    paths.delivery = m_core.m_deliveryPath;
    auto catalogue = m_core.m_selectedHistory
        ? std::make_shared<muzaiten::domain::CorePath>(m_core.m_selectedHistory->corePath())
        : std::shared_ptr<const muzaiten::domain::CorePath>{};
    m_libraryReader = new LibraryReader(std::move(paths), std::move(catalogue), this);
    m_libraryReader->setServiceRouting(m_core.serviceRouting());
    if (m_core.m_scanService != nullptr && m_core.m_scanService->running()) {
        m_libraryReader->setScanRunning(true);
    }
    return m_libraryReader;
}

Search::SearchWorker *RuntimeIpcV2::ensureSearchWorker()
{
    scheduleIdleMemoryTrim();
    if (m_searchWorker != nullptr) return m_searchWorker;
    auto corePath = m_core.m_selectedHistory
        ? std::make_shared<muzaiten::domain::CorePath>(m_core.m_selectedHistory->corePath())
        : std::shared_ptr<const muzaiten::domain::CorePath>{};
    m_searchThread = new QThread(this);
    m_searchWorker = new Search::SearchWorker(m_core.m_stores.library(false), nullptr, {}, std::move(corePath));
    m_searchWorker->moveToThread(m_searchThread);
    connect(m_searchThread, &QThread::finished, m_searchWorker, &QObject::deleteLater);

    connect(m_searchWorker, &Search::SearchWorker::indexGrew, this, [this](int count) {
        m_indexedTracks = count;
        if (m_searchState == SearchIndexState::Cold) m_searchState = SearchIndexState::Loading;
    });
    connect(m_searchWorker, &Search::SearchWorker::indexLoaded, this, [this](int count) {
        m_indexedTracks = count;
        m_searchState = SearchIndexState::Ready;
        m_searchLastError.clear();
        flushPendingSearchRequests();
        publishDomainEvent(QStringLiteral("search"), {QStringLiteral("index_loaded")}, {
            {QStringLiteral("index_state"), searchIndexStateName()},
            {QStringLiteral("indexed_tracks"), m_indexedTracks},
        });
    });
    connect(m_searchWorker, &Search::SearchWorker::indexRefreshing, this, [this] {
        m_searchState = SearchIndexState::Refreshing;
    });
    connect(m_searchWorker, &Search::SearchWorker::indexRefreshed, this, [this](int count) {
        m_indexedTracks = count;
        m_searchState = SearchIndexState::Ready;
        m_searchLastError.clear();
        flushPendingSearchRequests();
        publishDomainEvent(QStringLiteral("search"), {QStringLiteral("index_refreshed")}, {
            {QStringLiteral("index_state"), searchIndexStateName()},
            {QStringLiteral("indexed_tracks"), m_indexedTracks},
        });
    });
    connect(m_searchWorker, &Search::SearchWorker::indexError, this, [this](const QString &err) {
        m_searchLastError = err;
        m_searchState = SearchIndexState::Error;
        flushPendingSearchRequests();
        publishDomainEvent(QStringLiteral("search"), {QStringLiteral("index_error")}, {
            {QStringLiteral("index_state"), searchIndexStateName()},
            {QStringLiteral("last_error"), err},
            {QStringLiteral("indexed_tracks"), m_indexedTracks},
        });
    });
    connect(m_searchWorker, &Search::SearchWorker::ratingsUpdated, this, [this] {
        publishDomainEvent(QStringLiteral("search"), {QStringLiteral("ratings_updated")}, {
            {QStringLiteral("indexed_tracks"), m_indexedTracks},
        });
    });

    m_searchState = SearchIndexState::Loading;
    m_searchThread->start();
    refreshSearchRanking();
    QMetaObject::invokeMethod(m_searchWorker, &Search::SearchWorker::buildIndex, Qt::QueuedConnection);
    return m_searchWorker;
}

void RuntimeIpcV2::refreshSearchRanking()
{
    if (m_searchWorker == nullptr) return;
    const auto config = m_core.m_database != nullptr
        ? Search::RankConfig::fromJsonString(m_core.m_database->setting(QStringLiteral("search.ranking")))
        : Search::RankConfig::defaultConfig();
    QMetaObject::invokeMethod(m_searchWorker, [worker = m_searchWorker, config] {
        worker->setDetailedRanking(config);
    }, Qt::QueuedConnection);
}

muzaiten::artwork::ArtworkStore *RuntimeIpcV2::ensureArtworkStore()
{
    if (m_artworkStore) return m_artworkStore.get();
    const QString cacheDir = AppPaths::cacheDir(m_core.m_stores.profile(), true);
    muzaiten::artwork::StoreConfig cfg;
    cfg.cacheDir = QFile::encodeName(cacheDir).toStdString();
    if (m_core.m_state != nullptr) {
        cfg.fixedBudgetBytes = std::max<qint64>(
            0, m_core.m_state->setting(QStringLiteral("artwork.cacheBudgetBytes")).toLongLong());
    }
    cfg.onLocalChange = [this] {
        QMetaObject::invokeMethod(this, [this] {
            if (m_localArtworkNotifier)
                QTimer::singleShot(100, m_localArtworkNotifier.get(), [this] { deliverLocalArtworkChanges(); });
        }, Qt::QueuedConnection);
    };
    m_artworkStore = std::make_unique<muzaiten::artwork::ArtworkStore>(std::move(cfg));
    if (const int fd = m_artworkStore->localChangeDescriptor(); fd >= 0) {
        m_localArtworkNotifier = std::make_unique<QSocketNotifier>(fd, QSocketNotifier::Read);
        connect(m_localArtworkNotifier.get(), &QSocketNotifier::activated, this,
                [this] { m_artworkStore->drainLocalChanges(); });
    }
    return m_artworkStore.get();
}

void RuntimeIpcV2::deliverLocalArtworkChanges()
{
    if (m_shuttingDown || !m_core.m_ipc || !m_artworkStore) return;
    const auto changed = m_artworkStore->takeChangedDirectories();
    if (changed.empty()) return;
    for (const auto id : m_artworkSyncClients.keys()) {
        const auto client = m_artworkSyncClients.constFind(id);
        if (client == m_artworkSyncClients.cend()) continue;
        QJsonArray keys;
        const auto &dirs = client->localDirectories;
        for (auto it = dirs.cbegin(); it != dirs.cend(); ++it)
            if (changed.contains(it.value().toStdString())) keys.append(it.key());
        if (!keys.isEmpty()) m_core.m_ipc->sendEventToClient(id, {
            {QStringLiteral("type"), QStringLiteral("artwork-sources-changed")},
            {QStringLiteral("keys"), keys},
        });
    }
}

QString RuntimeIpcV2::searchIndexStateName() const
{
    switch (m_searchState) {
    case SearchIndexState::Cold: return QStringLiteral("cold");
    case SearchIndexState::Loading: return QStringLiteral("loading");
    case SearchIndexState::Ready: return QStringLiteral("ready");
    case SearchIndexState::Refreshing: return QStringLiteral("refreshing");
    case SearchIndexState::Error: return QStringLiteral("error");
    }
    return QStringLiteral("cold");
}

void RuntimeIpcV2::flushLibraryChanged()
{
    if (m_libraryChangedTimer != nullptr) m_libraryChangedTimer->stop();
    if (m_idleMemoryTrimTimer != nullptr) m_idleMemoryTrimTimer->stop();
    m_libraryChangedPending = false;
    if (m_shuttingDown) return;
    ++m_libraryRevision;
    m_localArtworkMisses.clear();
    m_extensionArtworkMisses.clear();
    ++m_artworkGeneration;
    // A scan or evidence commit changes local membership. Service requests
    // keep their own account, descriptor and cache lifetime guards.
    const bool scanRunning = m_core.m_scanService != nullptr && m_core.m_scanService->running();
    if (scanRunning) {
        m_deferredSearchRebuildAfterScan = true;
    } else {
        m_deferredSearchRebuildAfterScan = false;
        if (m_searchWorker != nullptr && !m_shuttingDown) {
            QMetaObject::invokeMethod(m_searchWorker, &Search::SearchWorker::buildIndex, Qt::QueuedConnection);
        }
    }
    publishDomainEvent(QStringLiteral("library"), {QStringLiteral("library")}, {
        {QStringLiteral("library_revision"), static_cast<qint64>(m_libraryRevision)},
    });
}

void RuntimeIpcV2::notifyLibraryChanged()
{
    if (m_shuttingDown) return;
    if (m_core.m_scanService != nullptr && m_core.m_scanService->running()) {
        m_libraryChangedPending = true;
        if (m_libraryChangedTimer == nullptr) {
            m_libraryChangedTimer = new QTimer(this);
            m_libraryChangedTimer->setSingleShot(true);
            m_libraryChangedTimer->setInterval(10000);
            connect(m_libraryChangedTimer, &QTimer::timeout, this, &RuntimeIpcV2::flushLibraryChanged);
        }
        if (!m_libraryChangedTimer->isActive()) {
            m_libraryChangedTimer->start();
        }
        return;
    }
    flushLibraryChanged();
}

std::pair<QObject *, Async::Revision> RuntimeIpcV2::acquireLibraryReadSlot(LibraryReadKind kind)
{
    const quint64 clientId = m_core.m_ipc != nullptr ? m_core.m_ipc->currentIpcClientId() : 0;
    const auto key = qMakePair(clientId, static_cast<int>(kind));
    auto &slot = m_libraryReadSlots[key];
    if (!slot.context) {
        slot.context = new QObject(this);
    }
    const Async::Revision rev = ++slot.revision;
    return {slot.context.data(), rev};
}

void RuntimeIpcV2::notifyCurrentTrackChanged(const Track &track)
{
    const QString id = artworkKeyForTrack(track);
    if (id != m_currentArtworkTrackIdentity) {
        m_currentArtworkTrackIdentity = id;
        m_currentArtworkKey = id;
        m_currentArtworkPath.clear();
    }
    m_lastPublishedDurationMs = track.durationMs > 0 ? track.durationMs : -1;
    if (!m_core.m_inIpcCommand && m_core.m_ipc != nullptr) {
        ++m_core.m_ipcEffectWatermark;
        m_core.publishIpcCoveringDelta(QStringLiteral("playback"), {
            QStringLiteral("current_track"),
            QStringLiteral("artwork"),
            QStringLiteral("duration"),
        });
    }
}

void RuntimeIpcV2::notifyCurrentTrackUpdated(const Track &track)
{
    const QString id = artworkKeyForTrack(track);
    if (id != m_currentArtworkTrackIdentity) {
        m_currentArtworkTrackIdentity = id;
        m_currentArtworkKey = id;
        m_currentArtworkPath.clear();
    }
    if (track.durationMs > 0) {
        m_lastPublishedDurationMs = track.durationMs;
    }
    if (!m_core.m_inIpcCommand && m_core.m_ipc != nullptr) {
        ++m_core.m_ipcEffectWatermark;
        m_core.publishIpcCoveringDelta(QStringLiteral("playback"), {
            QStringLiteral("current_track"),
            QStringLiteral("duration"),
        });
    }
}

void RuntimeIpcV2::notifyDurationChanged(qint64 durationMs)
{
    if (durationMs <= 0) return;
    if (m_lastPublishedDurationMs >= 0 && std::abs(durationMs - m_lastPublishedDurationMs) < 50) {
        return;
    }
    m_lastPublishedDurationMs = durationMs;
    if (!m_core.m_inIpcCommand && m_core.m_ipc != nullptr) {
        ++m_core.m_ipcEffectWatermark;
        m_core.publishIpcCoveringDelta(QStringLiteral("playback"), {QStringLiteral("duration")});
    }
}

void RuntimeIpcV2::notifyPlaylistsChanged()
{
    ++m_playlistsRevision;
    publishDomainEvent(QStringLiteral("playlists"), {QStringLiteral("playlists")}, {
        {QStringLiteral("playlists_revision"), static_cast<qint64>(m_playlistsRevision)},
    });
}

void RuntimeIpcV2::notifyRatingChanged(const QString &path, int effectiveRating, const QString &recordingSubject,
                                       const QString &extensionConnectionId)
{
    ++m_libraryRevision;
    if (m_searchWorker != nullptr && !m_shuttingDown) {
        QMetaObject::invokeMethod(m_searchWorker, [w = m_searchWorker, path, effectiveRating, recordingSubject] {
            w->updateTrackRating(path, effectiveRating, recordingSubject, /*persistCache=*/true);
        }, Qt::QueuedConnection);
    }
    QJsonObject payload{
        {QStringLiteral("path"), TrackJson::publicPath(path)},
        {QStringLiteral("effective_rating"),
         effectiveRating < 0 ? QJsonValue(QJsonValue::Null) : QJsonValue(effectiveRating)},
    };
    if (!extensionConnectionId.isEmpty()) {
        payload.insert(QStringLiteral("extension_connection_id"), extensionConnectionId);
    }
    publishDomainEvent(QStringLiteral("library"), {QStringLiteral("rating")}, payload);
}

QVector<Track> RuntimeIpcV2::findCachedExtensionTracks(const QString &uri, const QString &connectionId) const
{
    QVector<Track> exactMatches;
    QVector<Track> publicMatches;
    const auto targetRef = MediaRef::fromUri(uri);
    if (!targetRef) return exactMatches;
    const auto routing = m_core.serviceRouting();

    const auto matchItem = [&](const ExtensionCatalogue::Session &session,
                               const ExtensionCatalogue::Item &item) {
        if (!connectionId.isEmpty() && session.connection.id != connectionId) return;
        auto projected = ExtensionCatalogue::projectTrackFromItem(
            session.extension, session.connection.id, routing.get(), item, /*requireDeliverable=*/false);
        if (!projected) return;
        const bool isPublicOnRoute = !connectionId.isEmpty() && projected->extensionConnectionId.isEmpty();
        if (!connectionId.isEmpty() && !isPublicOnRoute && projected->extensionConnectionId != connectionId) return;
        bool matched = (projected->path == uri);
        if (!matched) {
            if (const auto projRef = MediaRef::fromUri(projected->path)) {
                matched = (projRef->extensionId == targetRef->extensionId && projRef->item == targetRef->item);
            }
        }
        if (!matched) return;
        QVector<Track> batch{std::move(*projected)};
        m_core.hydrateExtensionTracks(batch);
        if (isPublicOnRoute) {
            publicMatches.push_back(std::move(batch.front()));
        } else {
            exactMatches.push_back(std::move(batch.front()));
        }
    };

    const auto matchResult = [&](const ExtensionCatalogue::Result &res) {
        if (!connectionId.isEmpty() && res.session.connection.id != connectionId) return;
        if (const auto *page = std::get_if<ExtensionCatalogue::Page>(&res.content)) {
            for (const auto &it : page->items) {
                matchItem(res.session, it);
            }
        } else if (const auto *rootItem = std::get_if<ExtensionCatalogue::Item>(&res.content)) {
            matchItem(res.session, *rootItem);
            for (const auto &it : res.detailItems) {
                matchItem(res.session, it);
            }
        }
    };

    for (auto it = m_catalogueRoutes.cbegin(); it != m_catalogueRoutes.cend(); ++it) {
        const CatalogueRouteState &route = it.value();
        if (route.lastDetailResult) {
            matchResult(*route.lastDetailResult);
        }
        if (route.lastPageResult) {
            matchResult(*route.lastPageResult);
        }
    }
    return !exactMatches.isEmpty() ? exactMatches : publicMatches;
}

std::optional<Track> RuntimeIpcV2::findCachedExtensionTrack(const QString &uri, const QString &connectionId) const
{
    auto matches = findCachedExtensionTracks(uri, connectionId);
    if (matches.isEmpty()) return std::nullopt;
    return std::move(matches.front());
}

QJsonObject RuntimeIpcV2::serializeCatalogueResult(const QUuid &routeId, quint64 serial,
                                                   const ExtensionCatalogue::Result &res) const
{
    QJsonObject out = catalogueResultToJson(routeId, serial, res);
    const auto route = m_catalogueRoutes.constFind(routeId);
    if (route != m_catalogueRoutes.cend() && route->lastDetailSerial == serial
        && !route->observedRevision.isEmpty() && out.value(QStringLiteral("item")).toObject()
            .value(QStringLiteral("kind")) == QLatin1String("playlist"))
        out.insert(QStringLiteral("observed_revision"), route->observedRevision);
    if (!m_core.m_selectedHistory) return out;
    const auto routing = m_core.serviceRouting();
    const QString &extId = res.session.extension;
    const QString &connId = res.session.connection.id;

    if (const auto *page = std::get_if<ExtensionCatalogue::Page>(&res.content)) {
        QVector<Track> projected;
        QVector<int> itemIndices;
        projected.reserve(page->items.size());
        itemIndices.reserve(page->items.size());
        for (int i = 0; i < page->items.size(); ++i) {
            if (auto t = ExtensionCatalogue::projectTrackFromItem(extId, connId, routing.get(), page->items.at(i), false)) {
                projected.push_back(std::move(*t));
                itemIndices.push_back(i);
            }
        }
        if (!projected.isEmpty()) {
            m_core.hydrateExtensionTracks(projected, /*fresherLive=*/true);
            std::optional<muzaiten::domain::CoreStore> coreReader;
            const auto lookupCoreIds = [&](const Track &t, QString &recOut, QString &relOut) {
                if (t.localCatalogue) {
                    recOut = !t.localCatalogue->canonicalRecording.isEmpty()
                        ? t.localCatalogue->canonicalRecording
                        : t.localCatalogue->recording;
                    relOut = t.localCatalogue->release;
                }
                if (recOut.isEmpty() && !t.extensionListingId.isEmpty()) {
                    if (!coreReader) {
                        if (auto opened = muzaiten::domain::CoreStore::open(
                                m_core.m_selectedHistory->corePath())) {
                            coreReader.emplace(std::move(*opened));
                        }
                    }
                    if (coreReader) {
                        if (auto rec = coreReader->recordingForHeldListing(t.extensionListingId.toStdString());
                            rec && *rec && !(*rec)->empty()) {
                            recOut = QString::fromStdString(**rec);
                        }
                    }
                }
            };
            QJsonArray items = out.value(QStringLiteral("items")).toArray();
            bool itemsChanged = false;
            for (int k = 0; k < projected.size(); ++k) {
                const int eff = projected.at(k).effectiveRating0To100;
                QString recId;
                QString relId;
                lookupCoreIds(projected.at(k), recId, relId);
                const int idx = itemIndices.at(k);
                if ((eff >= 0 || !recId.isEmpty() || !relId.isEmpty()) && idx >= 0 && idx < items.size()) {
                    QJsonObject obj = items.at(idx).toObject();
                    if (eff >= 0) obj.insert(QStringLiteral("effective_rating"), eff);
                    if (!recId.isEmpty()) obj.insert(QStringLiteral("recording_id"), recId);
                    if (!relId.isEmpty()) obj.insert(QStringLiteral("release_id"), relId);
                    items.replace(idx, obj);
                    itemsChanged = true;
                }
            }
            if (itemsChanged) out.insert(QStringLiteral("items"), items);
        }
    } else if (const auto *rootItem = std::get_if<ExtensionCatalogue::Item>(&res.content)) {
        QVector<Track> projected;
        QVector<int> itemIndices;
        projected.reserve(res.detailItems.size() + 1);
        itemIndices.reserve(res.detailItems.size() + 1);
        if (auto rt = ExtensionCatalogue::projectTrackFromItem(extId, connId, routing.get(), *rootItem, false)) {
            projected.push_back(std::move(*rt));
            itemIndices.push_back(-1);
        }
        for (int i = 0; i < res.detailItems.size(); ++i) {
            if (auto t = ExtensionCatalogue::projectTrackFromItem(extId, connId, routing.get(), res.detailItems.at(i), false)) {
                projected.push_back(std::move(*t));
                itemIndices.push_back(i);
            }
        }
        if (!projected.isEmpty()) {
            m_core.hydrateExtensionTracks(projected, /*fresherLive=*/true);
            std::optional<muzaiten::domain::CoreStore> coreReader;
            const auto lookupCoreIds = [&](const Track &t, QString &recOut, QString &relOut) {
                if (t.localCatalogue) {
                    recOut = !t.localCatalogue->canonicalRecording.isEmpty()
                        ? t.localCatalogue->canonicalRecording
                        : t.localCatalogue->recording;
                    relOut = t.localCatalogue->release;
                }
                if (recOut.isEmpty() && !t.extensionListingId.isEmpty()) {
                    if (!coreReader) {
                        if (auto opened = muzaiten::domain::CoreStore::open(
                                m_core.m_selectedHistory->corePath())) {
                            coreReader.emplace(std::move(*opened));
                        }
                    }
                    if (coreReader) {
                        if (auto rec = coreReader->recordingForHeldListing(t.extensionListingId.toStdString());
                            rec && *rec && !(*rec)->empty()) {
                            recOut = QString::fromStdString(**rec);
                        }
                    }
                }
            };
            QJsonArray items = out.value(QStringLiteral("items")).toArray();
            bool itemsChanged = false;
            for (int k = 0; k < projected.size(); ++k) {
                const int eff = projected.at(k).effectiveRating0To100;
                QString recId;
                QString relId;
                lookupCoreIds(projected.at(k), recId, relId);
                if (eff < 0 && recId.isEmpty() && relId.isEmpty()) continue;
                const int idx = itemIndices.at(k);
                if (idx < 0) {
                    QJsonObject obj = out.value(QStringLiteral("item")).toObject();
                    if (eff >= 0) obj.insert(QStringLiteral("effective_rating"), eff);
                    if (!recId.isEmpty()) obj.insert(QStringLiteral("recording_id"), recId);
                    if (!relId.isEmpty()) obj.insert(QStringLiteral("release_id"), relId);
                    out.insert(QStringLiteral("item"), obj);
                } else if (idx < items.size()) {
                    QJsonObject obj = items.at(idx).toObject();
                    if (eff >= 0) obj.insert(QStringLiteral("effective_rating"), eff);
                    if (!recId.isEmpty()) obj.insert(QStringLiteral("recording_id"), recId);
                    if (!relId.isEmpty()) obj.insert(QStringLiteral("release_id"), relId);
                    items.replace(idx, obj);
                    itemsChanged = true;
                }
            }
            if (itemsChanged) out.insert(QStringLiteral("items"), items);
        }
    }
    return out;
}

QString RuntimeIpcV2::currentArtworkKey() const
{
    if (m_core.m_player != nullptr) {
        const QString liveId = artworkKeyForTrack(m_core.m_player->currentTrack());
        if (liveId != m_currentArtworkTrackIdentity) {
            return liveId;
        }
    }
    if (!m_currentArtworkKey.isEmpty()) return m_currentArtworkKey;
    if (m_core.m_player != nullptr) {
        return artworkKeyForTrack(m_core.m_player->currentTrack());
    }
    return {};
}

QString RuntimeIpcV2::currentArtworkPath() const
{
    if (m_core.m_player != nullptr) {
        const QString liveId = artworkKeyForTrack(m_core.m_player->currentTrack());
        if (liveId != m_currentArtworkTrackIdentity) {
            return {};
        }
    }
    if (!m_currentArtworkPath.isEmpty() && QFileInfo::exists(m_currentArtworkPath)) {
        return m_currentArtworkPath;
    }
    return {};
}

void RuntimeIpcV2::publishDomainEvent(const QString &domain, const QStringList &changedKeys, const QJsonObject &extra)
{
    if (m_shuttingDown || m_core.m_ipc == nullptr) return;
    ++m_core.m_ipcEffectWatermark;
    QJsonObject payload = extra;
    payload.insert(QStringLiteral("type"), QStringLiteral("delta"));
    payload.insert(QStringLiteral("domain"), domain);
    payload.insert(QStringLiteral("revision"), static_cast<qint64>(m_core.m_ipcEffectWatermark));
    payload.insert(QStringLiteral("effect_watermark"), static_cast<qint64>(m_core.m_ipcEffectWatermark));
    payload.insert(QStringLiteral("changed_keys"), QJsonArray::fromStringList(changedKeys));
    m_core.m_ipc->publishEvent(domain, m_core.m_ipcEffectWatermark, payload);
}

std::optional<QJsonObject> RuntimeIpcV2::dispatch(const QString &command, const QJsonObject &args,
                                                  const QString &effectiveActor, quint64 effectiveCommandId)
{
    Q_UNUSED(effectiveCommandId);

    // Library
    if (command == QLatin1String("library-artists")) return handleLibraryArtists(args);
    if (command == QLatin1String("library-albums")) return handleLibraryAlbums(args);
    if (command == QLatin1String("library-tracks")) return handleLibraryTracks(args);
    if (command == QLatin1String("library-track-details")) return handleLibraryTrackDetails(args);
    if (command == QLatin1String("library-roots-list")) return handleLibraryRootsList();
    if (command == QLatin1String("library-roots-add")) return handleLibraryRootsAdd(args);
    if (command == QLatin1String("library-roots-remove")) return handleLibraryRootsRemove(args);
    if (command == QLatin1String("library-link-roots-list")) return handleLibraryLinkRootsList();
    if (command == QLatin1String("library-link-roots-apply")) return handleLibraryLinkRootsApply(args);
    if (command == QLatin1String("library-mpd")) return handleMpdSource(args);
    if (command == QLatin1String("library-remove-missing")) return handleRemoveMissing();
    if (command == QLatin1String("library-scan-config")) return handleLibraryScanConfig(args);
    if (command == QLatin1String("library-scan-start")) return handleLibraryScanStart(args);
    if (command == QLatin1String("library-scan-status")) return handleLibraryScanStatus();
    if (command == QLatin1String("library-scan-cancel")) return handleLibraryScanCancel();
    if (command == QLatin1String("library-scan-resume")) return handleLibraryScanResume();
    if (command == QLatin1String("library-scan-discard")) return handleLibraryScanDiscard();

    // Search
    if (command == QLatin1String("search-query")) return handleSearchQuery(args, /*legacyShape=*/false);
    if (command == QLatin1String("search")) return handleSearchQuery(args, /*legacyShape=*/true);
    if (command == QLatin1String("search-status")) return handleSearchStatus();
    if (command == QLatin1String("search-rebuild")) return handleSearchRebuild();

    // Artwork
    if (command == QLatin1String("artwork-resolve")) return handleArtworkResolve(args);
    if (command == QLatin1String("artwork-sync")) return handleArtworkSync(args);
    if (command == QLatin1String("artwork-cache-status")) return handleArtworkCacheStatus();
    if (command == QLatin1String("artwork-cache-set-budget")) return handleArtworkCacheSetBudget(args);
    if (command == QLatin1String("artwork-cache-clear")) return handleArtworkCacheClear();

    // Debug Telemetry & Side-Effect-Free Artwork Explain
    if (command == QLatin1String("debug-telemetry-status")) return handleDebugTelemetryStatus();
    if (command == QLatin1String("debug-telemetry-set")) return handleDebugTelemetrySet(args);
    if (command == QLatin1String("debug-telemetry-client-state")) return handleDebugTelemetryClientState(args);
    if (command == QLatin1String("debug-telemetry-explain-artwork")) return handleDebugTelemetryExplainArtwork(args);

    // Queue & Transport extras
    if (command == QLatin1String("queue-play-next")) return handleQueuePlayNext(args, effectiveActor);
    if (command == QLatin1String("queue-deduplicate")) return handleQueueDeduplicate(effectiveActor);
    if (command == QLatin1String("queue-collapse-play-next")) return handleQueueCollapsePlayNext();
    if (command == QLatin1String("queue-set-autoplay")) return handleQueueSetAutoplay(args);
    if (command == QLatin1String("queue-play-config")) return handleQueuePlayConfig(args);
    if (command == QLatin1String("queue-set-live-mirror")) return handleQueueSetLiveMirror(args);
    if (command == QLatin1String("queue-load-more")) return handleQueueLoadMore(args);
    if (command == QLatin1String("queue-playlist-diff")) return handleQueuePlaylistDiff(args);
    if (command == QLatin1String("observed-diff")) return handleObservedDiff(args, effectiveActor);
    if (command == QLatin1String("queue-playlist-remote")) return handleQueuePlaylistRemote(args);
    if (command == QLatin1String("queue-playlist-edit-diff")) return handleQueuePlaylistDiff(args, effectiveActor, true);
    if (command == QLatin1String("queue-playlist-sync")) return handleQueuePlaylistSync(args, effectiveActor);
    if (command == QLatin1String("stop-after-status")) return handleStopAfterStatus();
    if (command == QLatin1String("stop-after-set")) return handleStopAfterSet(args);
    if (command == QLatin1String("shuffle-percent")) return handleShufflePercent(args);

    // Output / Playback Profile & Playback Resume
    if (command == QLatin1String("audio-profile-status")) return handleAudioProfileStatus();
    if (command == QLatin1String("audio-profile-set")) return handleAudioProfileSet(args);
    if (command == QLatin1String("audio-device-takeover")) return handleAudioDeviceTakeover(args);
    if (command == QLatin1String("audio-device-release")) return handleAudioDeviceRelease(args);
    if (command == QLatin1String("playback-resume-status")) return handlePlaybackResumeStatus();
    if (command == QLatin1String("playback-resume-apply")) return handlePlaybackResumeApply(args);

    // Playlists & Auto-saved Queue Snapshots
    if (command == QLatin1String("observed-playlists")) return handleObservedPlaylists(args, effectiveActor);
    if (command == QLatin1String("playlists-list")) return handlePlaylistsList();
    if (command == QLatin1String("playlist-tracks")) return handlePlaylistTracks(args);
    if (command == QLatin1String("playlist-create")) return handlePlaylistCreate(args);
    if (command == QLatin1String("playlist-rename")) return handlePlaylistRename(args);
    if (command == QLatin1String("playlist-delete")) return handlePlaylistDelete(args);
    if (command == QLatin1String("playlist-add-items")
        || command == QLatin1String("playlist-remove-items")
        || command == QLatin1String("playlist-reorder-items")
        || command == QLatin1String("playlist-move-items")
        || command == QLatin1String("playlist-insert-items")
        || command == QLatin1String("playlist-edit-match")
        || command == QLatin1String("playlist-edit-comment")
        || command == QLatin1String("playlist-resolve-multi-matches")
        || command == QLatin1String("playlist-remove-missing")
        || command == QLatin1String("playlist-remove-duplicates")
        || command == QLatin1String("playlist-undo")
        || command == QLatin1String("playlist-redo")
        || command == QLatin1String("playlist-export"))
        return handlePlaylistEdit(command, args, effectiveActor);
    if (command == QLatin1String("playlist-play")) return handlePlaylistPlayOrEnqueue(args, /*play=*/true, effectiveActor);
    if (command == QLatin1String("playlist-enqueue")) return handlePlaylistPlayOrEnqueue(args, /*play=*/false, effectiveActor);
    if (command == QLatin1String("playlist-import-file")) return handlePlaylistImportFile(args);
    if (command == QLatin1String("queue-snapshots-list")) return handleQueueSnapshotsList();
    if (command == QLatin1String("queue-snapshot-tracks")) return handleQueueSnapshotTracks(args);
    if (command == QLatin1String("queue-snapshot-restore")) return handleQueueSnapshotRestore(args);
    if (command == QLatin1String("queue-snapshot-merge")) {
        const QString key = args.value(QStringLiteral("key")).toString();
        if (key.isEmpty()) return makeError(QStringLiteral("Choose a saved queue"), QStringLiteral("invalid-request"));
        if (!m_core.m_queueSession) return makeError(QStringLiteral("Queue session is unavailable"));
        const auto snapshot = m_core.m_queueSession->queueSnapshotByKey(key);
        if (snapshot.isEmpty()) return makeError(QStringLiteral("Queue snapshot not found"), QStringLiteral("not-found"));
        const int added = m_core.m_queueSession->mergeSnapshot(snapshot, effectiveActor);
        if (added <= 0) return makeError(QStringLiteral("Saved queue has no tracks to add"), QStringLiteral("empty-queue"));
        return QJsonObject{{QStringLiteral("added"), added}, {QStringLiteral("status"), m_core.ipcStatus()}};
    }
    if (command == QLatin1String("queue-snapshot-save-as")) return handleQueueSnapshotSaveAs(args);
    if (command == QLatin1String("queue-snapshots-remove")) return handleQueueSnapshotsRemove(args);

    // Files
    if (command == QLatin1String("files-roots")) return handleFilesRoots();
    if (command == QLatin1String("files-list")) return handleFilesList(args);
    if (command == QLatin1String("files-import-directory")) return handleFilesImportDirectory(args);

    // History & Scrobblers
    if (command == QLatin1String("history-list")) return handleHistoryList(args);
    if (command == QLatin1String("history-stats")) return handleHistoryStats();
    if (command == QLatin1String("history-scrobble-selected")) return handleHistoryScrobbleSelected(args);
    if (command == QLatin1String("history-forget-behavior")) return handleHistoryForgetBehavior(args);
    if (command == QLatin1String("scrobblers-status")) return handleScrobblersStatus();
    if (command == QLatin1String("scrobblers-set-offline")) return handleScrobblersSetOffline(args);
    if (command == QLatin1String("scrobbler-retry-pending")) return handleScrobblerRetryPending(args);
    if (command == QLatin1String("scrobbler-clear-backlog")) return handleScrobblerClearBacklog(args);
    if (command == QLatin1String("scrobbler-set-enabled")) return handleScrobblerSetEnabled(args);
    if (command == QLatin1String("scrobbler-add")) return handleScrobblerAdd(args);
    if (command == QLatin1String("scrobbler-remove")) return handleScrobblerRemove(args);
    if (command == QLatin1String("scrobbler-credentials-set")) return handleScrobblerCredentialsSet(args);
    if (command == QLatin1String("scrobbler-credential-action")) return handleScrobblerCredentialAction(args);
    if (command == QLatin1String("scrobbler-test")) return handleScrobblerTest(args);
    if (command == QLatin1String("scrobbler-lastfm-auth-begin")) return handleScrobblerLastFmAuthBegin(args);
    if (command == QLatin1String("scrobbler-backfill-start")) return handleScrobblerBackfillStart(args);
    if (command == QLatin1String("scrobbler-backfill-cancel")) return handleScrobblerBackfillCancel();
    if (command == QLatin1String("scrobbler-backfill-reset")) return handleScrobblerBackfillReset(args);

    // Rating / Flags
    if (command == QLatin1String("rating-tags-sync")) return handleRatingTagsSync(args);
    if (command == QLatin1String("rating-review-list")) return handleRatingReview(args, false);
    if (command == QLatin1String("rating-review-resolve")) return handleRatingReview(args, true);
    if (command == QLatin1String("personal-annotation-inspect")) return handlePersonalAnnotation(args, false);
    if (command == QLatin1String("personal-annotation-clear-rating"))
        return handlePersonalAnnotation(args, false, true);
    if (command == QLatin1String("personal-annotation-resolve")) return handlePersonalAnnotation(args, true);
    if (command == QLatin1String("duplicate-copies-list")) return handleDuplicateCopies(args, false);
    if (command == QLatin1String("duplicate-copy-pin")) return handleDuplicateCopies(args, true);
    if (command == QLatin1String("rate-album")) return handleRateAlbum(args);
    if (command == QLatin1String("track-flags-get")) return handleTrackFlagsGet(args);
    if (command == QLatin1String("track-flags-set")) return handleTrackFlagsSet(args);

    // Extensions Catalogue
    if (command == QLatin1String("extension-catalogue-open")) return handleExtensionCatalogueOpen(args);
    if (command == QLatin1String("extension-catalogue-browse")) return handleExtensionCatalogueBrowse(args);
    if (command == QLatin1String("extension-catalogue-search")) return handleExtensionCatalogueSearch(args);
    if (command == QLatin1String("extension-catalogue-detail")) return handleExtensionCatalogueDetail(args);
    if (command == QLatin1String("extension-catalogue-close")) return handleExtensionCatalogueClose(args);
    if (command == QLatin1String("extension-catalogue-action")) return handleExtensionCatalogueAction(args);
    if (command == QLatin1String("extension-catalogue-direct-action")) return handleExtensionCatalogueDirectAction(args);
    if (command == QLatin1String("extension-accounts-list")) return handleExtensionAccountsList(args);
    if (command == QLatin1String("extension-account-switch")) return handleExtensionAccountSwitch(args);

    // Extension Sign-In & Secret Vault
    if (command == QLatin1String("extension-management-options")) return handleExtensionManagementOptions(args);
    if (command == QLatin1String("extension-capability-grant")) return handleExtensionCapabilityGrant(args);
    if (command == QLatin1String("extension-credentials-copy")) return handleExtensionCredentialsCopy(args);
    if (command == QLatin1String("extension-signin-begin")) return handleExtensionSignInBegin(args);
    if (command == QLatin1String("extension-signin-view")) return handleExtensionSignInView(args);
    if (command == QLatin1String("extension-signin-answer")) return handleExtensionSignInAnswer(args);
    if (command == QLatin1String("extension-signin-launch")) return handleExtensionSignInLaunch(args);
    if (command == QLatin1String("extension-signin-cancel")) return handleExtensionSignInCancel(args);
    if (command == QLatin1String("extension-vault-status")) return handleExtensionVaultStatus();
    if (command == QLatin1String("extension-vault-select-backend")) return handleExtensionVaultSelectBackend(args);
    if (command == QLatin1String("extension-vault-open")) return handleExtensionVaultOpen(args);
    if (command == QLatin1String("extension-vault-lock")) return handleExtensionVaultLock();

    // Radio, Taste, Ranking, Genre Curation
    if (command == QLatin1String("extension-radio-start")) return handleExtensionRadioStart(args, effectiveActor);
    if (command == QLatin1String("radio-status")) return handleRadioStatus();
    if (command == QLatin1String("radio-toggle")) return handleRadioToggle(args);
    if (command == QLatin1String("radio-refresh")) return handleRadioRefresh(args);
    if (command == QLatin1String("radio-config-set")) return handleRadioConfigSet(args);
    if (command == QLatin1String("radio-profiles-list")) return handleRadioProfilesList();
    if (command == QLatin1String("radio-profile-edit")) return handleRadioProfileEdit(args);
    if (command == QLatin1String("radio-profile-exchange")) return handleRadioProfileExchange(args);
    if (command == QLatin1String("radio-profile-select")) return handleRadioProfileSelect(args);
    if (command == QLatin1String("radio-profile-undo")) return handleRadioProfileUndo();
    if (command == QLatin1String("radio-profile-redo")) return handleRadioProfileRedo();
    if (command == QLatin1String("taste-profile-status")) return handleTasteProfileStatus();
    if (command == QLatin1String("taste-profile-exclude")) return handleTasteProfileExclude(args);
    if (command == QLatin1String("ranking-config-get")) return handleRankingConfigGet();
    if (command == QLatin1String("ranking-config-set")) return handleRankingConfigSet(args);
    if (command == QLatin1String("genre-curation-status")) return handleGenreCurationStatus();
    if (command == QLatin1String("genre-curation-set")) return handleGenreCurationSet(args);

    // Audio Analysis & Semantic Search
    if (command == QLatin1String("analysis-status")) return handleAnalysisStatus();
    if (command == QLatin1String("semantic-provider-status")) return handleSemanticProvider(args, false);
    if (command == QLatin1String("semantic-model-download")) return handleSemanticProvider(args, true);
    if (command == QLatin1String("analysis-semantic-config")) return handleAnalysisSemanticConfig(args);
    if (command == QLatin1String("analysis-start")) return handleAnalysisStart(args);
    if (command == QLatin1String("analysis-cancel")) return handleAnalysisCancel();
    if (command == QLatin1String("semantic-search-status")) return handleSemanticSearchStatus();
    if (command == QLatin1String("semantic-search-query")) return handleSemanticSearchQuery(args);

    // Checkpoints, Recovery Folder, Legacy Adoption
    if (command == QLatin1String("checkpoints-list")) return handleCheckpointsList(args);
    if (command == QLatin1String("checkpoint-restore")) return handleCheckpointRestore(args);
    if (command == QLatin1String("recovery-folder-set")) return handleRecoveryFolderSet(args);
    if (command == QLatin1String("legacy-adoption-status")) return handleLegacyAdoptionStatus();
    if (command == QLatin1String("legacy-adoption-run")) return handleLegacyAdoptionRun(args);
    if (command == QLatin1String("ui-legacy-settings-export")) return handleUiLegacySettingsExport();

    return std::nullopt;
}

// ============================================================================
// 1. Library
// ============================================================================

QJsonObject RuntimeIpcV2::handleLibraryArtists(const QJsonObject &args)
{
    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return {};
        return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
    }

    const BrowseGroupMode mode = browseGroupModeFromKey(args.value(QStringLiteral("group_mode")).toString());
    const QString filter = args.value(QStringLiteral("filter")).toString().trimmed();
    const QString sortKey = args.value(QStringLiteral("sort")).toString().trimmed().toLower();
    const bool descending = parseSortDescending(args);
    const int offset = parseClampedInt(args, QStringLiteral("offset"), 0, 0, kMaxCollectionLimit);
    const int limit = parseClampedInt(args, QStringLiteral("limit"), kDefaultListLimit, 0, kMaxCollectionLimit);

    auto sharedReply = std::make_shared<IpcServer::Reply>(std::move(reply));
    auto finish = [this, sharedReply, filter, sortKey, descending, offset, limit](QVector<Artist> artists) mutable {
        if (!filter.isEmpty()) {
            QVector<Artist> matched;
            matched.reserve(artists.size());
            for (const Artist &a : artists) {
                if (a.name.contains(filter, Qt::CaseInsensitive)
                    || a.sortName.contains(filter, Qt::CaseInsensitive)) {
                    matched.push_back(a);
                }
            }
            artists = std::move(matched);
        }

        const bool sortByCount = sortKey == QLatin1String("album_count");
        std::stable_sort(artists.begin(), artists.end(), [sortByCount, descending](const Artist &a, const Artist &b) {
            if (sortByCount && a.albumCount != b.albumCount) {
                return descending ? (a.albumCount > b.albumCount) : (a.albumCount < b.albumCount);
            }
            const QString &ka = a.sortName.isEmpty() ? a.name : a.sortName;
            const QString &kb = b.sortName.isEmpty() ? b.name : b.sortName;
            const int cmp = QString::localeAwareCompare(ka, kb);
            if (cmp != 0) return descending ? (cmp > 0) : (cmp < 0);
            return a.selectionKey() < b.selectionKey();
        });

        const int total = static_cast<int>(artists.size());
        const auto [start, end] = computeCollectionSlice(total, offset, limit);
        QJsonArray arr;
        for (int i = start; i < end; ++i) {
            const Artist &a = artists.at(i);
            arr.append(QJsonObject{
                {QStringLiteral("id"), a.id},
                {QStringLiteral("selection_key"), a.selectionKey()},
                {QStringLiteral("name"), a.name},
                {QStringLiteral("sort_name"), a.sortName},
                {QStringLiteral("album_count"), a.albumCount},
            });
        }
        if (*sharedReply) {
            (*sharedReply)({
                {QStringLiteral("revision"), static_cast<qint64>(m_libraryRevision)},
                {QStringLiteral("total_count"), total},
                {QStringLiteral("offset"), start},
                {QStringLiteral("limit"), limit},
                {QStringLiteral("has_more"), end < total},
                {QStringLiteral("artists"), arr},
            });
        }
    };

    auto *reader = ensureLibraryReader();
    auto [ctx, readRevision] = acquireLibraryReadSlot(LibraryReadKind::Artists);
    if (reader->readsLocalCatalogue()) {
        LibraryReader::CatalogueQuery query;
        query.page = LibraryReader::CatalogueQuery::Page::Artists;
        query.groupMode = mode;
        query.showPlaceholders = args.value(QStringLiteral("show_placeholders")).toBool(
            m_core.m_state->setting(QStringLiteral("scan.guessedPlaceholders"), QStringLiteral("0")) == QLatin1String("1"));
        reader->localCatalogue(ctx, readRevision, std::move(query),
            [finish = std::move(finish), sharedReply](Async::Result<LibraryReader::CatalogueRows> res) mutable {
                if (res.status == Async::Status::Superseded) {
                    if (*sharedReply) (*sharedReply)(makeError(QStringLiteral("Request superseded by a newer library query"), QStringLiteral("superseded")));
                    return;
                }
                if (!res.ok() || !res.value) {
                    if (*sharedReply) (*sharedReply)(makeError(res.error.message.isEmpty() ? QStringLiteral("Library read failed") : res.error.message));
                    return;
                }
                finish(std::move(res.value->artists));
            });
        return {};
    }

    reader->read(ctx, readRevision,
        [mode](LibraryReader::Stores &stores) -> QVector<Artist> {
            if (mode == BrowseGroupMode::AlbumArtist || mode == BrowseGroupMode::AlbumArtistCombined) {
                return stores.library.albumArtists();
            }
            // Group legacy library tracks by track_artist, genre, year, or composer.
            QHash<QString, QString> displayByFolded;
            QHash<QString, QSet<QString>> albumsByFolded;
            for (const Track &t : stores.library.allTracks()) {
                const QString albumKey = t.albumArtistName + QLatin1Char('\x1f') + t.albumTitle;
                for (const QString &label : legacyGroupLabelsForTrack(stores, t, mode)) {
                    const QString folded = label.toLower();
                    if (!displayByFolded.contains(folded)) {
                        displayByFolded.insert(folded, label);
                    }
                    albumsByFolded[folded].insert(albumKey);
                }
            }
            QVector<Artist> out;
            out.reserve(albumsByFolded.size());
            for (auto it = albumsByFolded.cbegin(); it != albumsByFolded.cend(); ++it) {
                Artist a;
                a.name = displayByFolded.value(it.key());
                a.albumCount = static_cast<int>(it.value().size());
                out.push_back(std::move(a));
            }
            return out;
        },
        [finish = std::move(finish), sharedReply](Async::Result<QVector<Artist>> res) mutable {
            if (res.status == Async::Status::Superseded) {
                if (*sharedReply) (*sharedReply)(makeError(QStringLiteral("Request superseded by a newer library query"), QStringLiteral("superseded")));
                return;
            }
            if (!res.ok() || !res.value) {
                if (*sharedReply) (*sharedReply)(makeError(res.error.message.isEmpty() ? QStringLiteral("Library read failed") : res.error.message));
                return;
            }
            finish(std::move(*res.value));
        });
    return {};
}

QJsonObject RuntimeIpcV2::handleLibraryAlbums(const QJsonObject &args)
{
    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return {};
        return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
    }

    const BrowseGroupMode mode = browseGroupModeFromKey(args.value(QStringLiteral("group_mode")).toString());
    const QString artist = args.value(QStringLiteral("artist")).toString();
    const QString filter = args.value(QStringLiteral("filter")).toString().trimmed();
    const QString sortKey = args.value(QStringLiteral("sort")).toString().trimmed().toLower();
    const bool descending = parseSortDescending(args);
    const bool reverseGroups = args.value(QStringLiteral("reverse_groups")).toBool(false);
    const int offset = parseClampedInt(args, QStringLiteral("offset"), 0, 0, kMaxCollectionLimit);
    const int limit = parseClampedInt(args, QStringLiteral("limit"), kDefaultListLimit, 0, kMaxCollectionLimit);

    const MusicSort::SortField field = parseAlbumSortField(sortKey);

    struct AlbumRow {
        Album album;
        QString representativePath;
    };

    auto sharedReply = std::make_shared<IpcServer::Reply>(std::move(reply));
    auto finish = [revision = m_libraryRevision, sharedReply, filter, field, descending, reverseGroups, offset, limit](
                      QVector<AlbumRow> rows) mutable {
        if (!filter.isEmpty()) {
            QVector<AlbumRow> matched;
            matched.reserve(rows.size());
            for (auto &row : rows) {
                if (row.album.title.contains(filter, Qt::CaseInsensitive)
                    || row.album.albumArtistName.contains(filter, Qt::CaseInsensitive)
                    || row.album.date.contains(filter, Qt::CaseInsensitive)) {
                    matched.push_back(std::move(row));
                }
            }
            rows = std::move(matched);
        }

        const auto cmp = MusicSort::makeComparator<Album>(
            field, descending ? MusicSort::SortDirection::Descending : MusicSort::SortDirection::Ascending, reverseGroups);
        std::stable_sort(rows.begin(), rows.end(), [&cmp](const AlbumRow &a, const AlbumRow &b) {
            return cmp(a.album, b.album);
        });

        const int total = static_cast<int>(rows.size());
        const auto [start, end] = computeCollectionSlice(total, offset, limit);
        QJsonArray arr;
        for (int i = start; i < end; ++i) {
            arr.append(albumToJson(rows.at(i).album, rows.at(i).representativePath));
        }
        if (*sharedReply) {
            (*sharedReply)({
                {QStringLiteral("revision"), static_cast<qint64>(revision)},
                {QStringLiteral("total_count"), total},
                {QStringLiteral("offset"), start},
                {QStringLiteral("limit"), limit},
                {QStringLiteral("has_more"), end < total},
                {QStringLiteral("playlist_editions"), true},
                {QStringLiteral("albums"), arr},
            });
        }
    };

    auto *reader = ensureLibraryReader();
    auto [ctx, readRevision] = acquireLibraryReadSlot(LibraryReadKind::Albums);
    if (reader->readsLocalCatalogue()) {
        LibraryReader::CatalogueQuery query;
        query.page = LibraryReader::CatalogueQuery::Page::Albums;
        query.artist = artist;
        query.groupMode = mode;
        query.showPlaceholders = args.value(QStringLiteral("show_placeholders")).toBool(
            m_core.m_state->setting(QStringLiteral("scan.guessedPlaceholders"), QStringLiteral("0")) == QLatin1String("1"));
        query.allArtists = artist.isEmpty();
        query.applySlice = true;
        query.sliceOffset = offset;
        query.sliceLimit = limit > 0 ? std::optional<int>(limit) : std::nullopt;
        query.filter = filter;
        query.sortField = field;
        query.sortDescending = descending;
        query.reverseGroups = reverseGroups;
        reader->localCatalogue(ctx, readRevision, std::move(query),
            [revision = m_libraryRevision, finish = std::move(finish), sharedReply, offset, limit](Async::Result<LibraryReader::CatalogueRows> res) mutable {
                if (res.status == Async::Status::Superseded) {
                    if (*sharedReply) (*sharedReply)(makeError(QStringLiteral("Request superseded by a newer library query"), QStringLiteral("superseded")));
                    return;
                }
                if (!res.ok() || !res.value) {
                    if (*sharedReply) (*sharedReply)(makeError(res.error.message.isEmpty() ? QStringLiteral("Library read failed") : res.error.message));
                    return;
                }
                if (res.value->totalCount >= 0) {
                    const auto &albums = res.value->albums;
                    const auto &repPaths = res.value->albumRepresentativePaths;
                    const int total = res.value->totalCount;
                    const int start = std::min(offset, total);
                    const int end = start + static_cast<int>(albums.size());
                    QJsonArray arr;
                    for (qsizetype i = 0; i < albums.size(); ++i) {
                        const QString rep = i < repPaths.size() ? repPaths.at(i) : QString{};
                        arr.append(albumToJson(albums.at(i), rep));
                    }
                    if (*sharedReply) {
                        (*sharedReply)({
                            {QStringLiteral("revision"), static_cast<qint64>(revision)},
                            {QStringLiteral("total_count"), total},
                            {QStringLiteral("offset"), start},
                            {QStringLiteral("limit"), limit},
                            {QStringLiteral("has_more"), end < total},
                            {QStringLiteral("playlist_editions"), true},
                            {QStringLiteral("albums"), arr},
                        });
                    }
                    return;
                }
                QVector<AlbumRow> rows;
                const auto &albums = res.value->albums;
                const auto &repPaths = res.value->albumRepresentativePaths;
                rows.reserve(albums.size());
                for (qsizetype i = 0; i < albums.size(); ++i) {
                    const QString rep = i < repPaths.size() ? repPaths.at(i) : QString{};
                    rows.push_back({albums.at(i), rep});
                }
                finish(std::move(rows));
            });
        return {};
    }

    reader->read(ctx, readRevision,
        [artist, mode](LibraryReader::Stores &stores) -> QVector<AlbumRow> {
            QVector<AlbumRow> rows;
            if (artist.isEmpty()) {
                const QVector<Database::AlbumWithPath> all = stores.library.allAlbumsWithRepresentativePath();
                rows.reserve(all.size());
                for (const Database::AlbumWithPath &entry : all) {
                    rows.push_back({entry.album, entry.representativePath});
                }
                return rows;
            }
            if (mode == BrowseGroupMode::AlbumArtist || mode == BrowseGroupMode::AlbumArtistCombined) {
                const QVector<Album> albums = stores.library.albumsForArtist(artist);
                QHash<QString, QString> firstPathByAlbum;
                for (const Track &t : stores.library.tracksForArtist(artist)) {
                    if (!firstPathByAlbum.contains(t.albumTitle)) {
                        firstPathByAlbum.insert(t.albumTitle, t.path);
                    }
                }
                rows.reserve(albums.size());
                for (const Album &a : albums) {
                    rows.push_back({a, firstPathByAlbum.value(a.title)});
                }
                return rows;
            }
            const QVector<Database::AlbumWithPath> all = stores.library.allAlbumsWithRepresentativePath();
            QHash<QString, Database::AlbumWithPath> albumByKey;
            albumByKey.reserve(all.size());
            for (const Database::AlbumWithPath &entry : all) {
                albumByKey.insert(entry.album.albumArtistName + QLatin1Char('\x1f') + entry.album.title, entry);
            }
            struct MatchedAlbum {
                int trackCount = 0;
                QString firstTrackPath;
            };
            QHash<QString, MatchedAlbum> matchedByKey;
            QStringList orderKeys;
            for (const Track &t : stores.library.allTracks()) {
                if (!legacyLabelsMatchGroup(legacyGroupLabelsForTrack(stores, t, mode), artist)) {
                    continue;
                }
                const QString albumKey = t.albumArtistName + QLatin1Char('\x1f') + t.albumTitle;
                auto it = matchedByKey.find(albumKey);
                if (it == matchedByKey.end()) {
                    orderKeys.push_back(albumKey);
                    matchedByKey.insert(albumKey, {1, t.path});
                } else {
                    ++it->trackCount;
                }
            }
            rows.reserve(orderKeys.size());
            for (const QString &albumKey : orderKeys) {
                const MatchedAlbum m = matchedByKey.value(albumKey);
                const auto albIt = albumByKey.constFind(albumKey);
                if (albIt != albumByKey.cend()) {
                    Album alb = albIt->album;
                    alb.trackCount = m.trackCount;
                    const QString rep = !albIt->representativePath.isEmpty() ? albIt->representativePath : m.firstTrackPath;
                    rows.push_back({std::move(alb), rep});
                }
            }
            return rows;
        },
        [finish = std::move(finish), sharedReply](Async::Result<QVector<AlbumRow>> res) mutable {
            if (res.status == Async::Status::Superseded) {
                if (*sharedReply) (*sharedReply)(makeError(QStringLiteral("Request superseded by a newer library query"), QStringLiteral("superseded")));
                return;
            }
            if (!res.ok() || !res.value) {
                if (*sharedReply) (*sharedReply)(makeError(res.error.message.isEmpty() ? QStringLiteral("Library read failed") : res.error.message));
                return;
            }
            finish(std::move(*res.value));
        });
    return {};
}

QJsonObject RuntimeIpcV2::handleLibraryTracks(const QJsonObject &args)
{
    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return {};
        return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
    }

    const BrowseGroupMode mode = browseGroupModeFromKey(args.value(QStringLiteral("group_mode")).toString());
    const QString artist = args.value(QStringLiteral("artist")).toString();
    QStringList albums;
    if (args.contains(QStringLiteral("albums")) && args.value(QStringLiteral("albums")).isArray()) {
        for (const auto &v : args.value(QStringLiteral("albums")).toArray()) {
            if (v.isString() && !v.toString().isEmpty()) albums.append(v.toString());
        }
    }
    const QString filter = args.value(QStringLiteral("filter")).toString().trimmed();
    const QString sortKey = args.value(QStringLiteral("sort")).toString().trimmed().toLower();
    const bool descending = parseSortDescending(args);
    const int offset = parseClampedInt(args, QStringLiteral("offset"), 0, 0, kMaxCollectionLimit);
    const int limit = parseClampedInt(args, QStringLiteral("limit"), kDefaultListLimit, 0, kMaxCollectionLimit);

    MusicSort::SortField field = MusicSort::SortField::TrackNumber;
    if (sortKey == QLatin1String("title")) field = MusicSort::SortField::Title;
    else if (sortKey == QLatin1String("album")) field = MusicSort::SortField::AlbumTitle;
    else if (sortKey == QLatin1String("artist")) field = MusicSort::SortField::Artist;
    else if (sortKey == QLatin1String("duration")) field = MusicSort::SortField::Duration;
    else if (sortKey == QLatin1String("year")) field = MusicSort::SortField::Year;
    else if (sortKey == QLatin1String("rating")) field = MusicSort::SortField::Rating;
    else if (sortKey == QLatin1String("date")) field = MusicSort::SortField::DateAdded;

    struct TrackPage {
        QVector<Track> tracks;
        QSet<QString> neverRadio;
        QSet<QString> noLearn;
    };

    auto sharedReply = std::make_shared<IpcServer::Reply>(std::move(reply));
    auto finish = [this, sharedReply, filter, field, descending, offset, limit](TrackPage page) mutable {
        auto &tracks = page.tracks;
        if (!filter.isEmpty()) {
            QVector<Track> matched;
            matched.reserve(tracks.size());
            for (const Track &t : tracks) {
                if (t.title.contains(filter, Qt::CaseInsensitive)
                    || t.artistName.contains(filter, Qt::CaseInsensitive)
                    || t.albumTitle.contains(filter, Qt::CaseInsensitive)
                    || t.albumArtistName.contains(filter, Qt::CaseInsensitive)
                    || t.filename.contains(filter, Qt::CaseInsensitive)) {
                    matched.push_back(t);
                }
            }
            tracks = std::move(matched);
        }

        const auto cmp = MusicSort::makeComparator<Track>(
            field, descending ? MusicSort::SortDirection::Descending : MusicSort::SortDirection::Ascending, false);
        std::stable_sort(tracks.begin(), tracks.end(), cmp);

        const int total = static_cast<int>(tracks.size());
        const auto [start, end] = computeCollectionSlice(total, offset, limit);
        TrackJsonContext ctx;
        ctx.radioPickPaths = &m_core.m_radioPickPaths;
        ctx.neverRadioPaths = &page.neverRadio;
        ctx.noLearnPaths = &page.noLearn;

        QJsonArray arr;
        for (int i = start; i < end; ++i) {
            arr.append(trackToJson(tracks.at(i), -1, &ctx));
        }
        if (*sharedReply) {
            (*sharedReply)({
                {QStringLiteral("revision"), static_cast<qint64>(m_libraryRevision)},
                {QStringLiteral("total_count"), total},
                {QStringLiteral("offset"), start},
                {QStringLiteral("limit"), limit},
                {QStringLiteral("has_more"), end < total},
                {QStringLiteral("tracks"), arr},
            });
        }
    };

    auto *reader = ensureLibraryReader();
    const QByteArray sourceFile = args.value(QStringLiteral("source_file")).toString().toUtf8();
    auto [reqCtx, readRevision] = acquireLibraryReadSlot(
        sourceFile.isEmpty() ? LibraryReadKind::Tracks : LibraryReadKind::TrackSource);
    if (reader->readsLocalCatalogue()) {
        LibraryReader::CatalogueQuery query;
        query.page = LibraryReader::CatalogueQuery::Page::Tracks;
        query.sourceFile = sourceFile;
        query.artist = artist;
        query.albums = albums;
        query.groupMode = mode;
        query.showPlaceholders = args.value(QStringLiteral("show_placeholders")).toBool(
            m_core.m_state->setting(QStringLiteral("scan.guessedPlaceholders"), QStringLiteral("0")) == QLatin1String("1"));
        query.allArtists = artist.isEmpty();
        query.applySlice = true;
        query.sliceOffset = offset;
        query.sliceLimit = limit > 0 ? std::optional<int>(limit) : std::nullopt;
        query.filter = filter;
        query.sortField = field;
        query.sortDescending = descending;
        reader->localCatalogue(reqCtx, readRevision, std::move(query),
            [this, finish = std::move(finish), sharedReply, offset, limit](Async::Result<LibraryReader::CatalogueRows> res) mutable {
                if (res.status == Async::Status::Superseded) {
                    if (*sharedReply) (*sharedReply)(makeError(QStringLiteral("Request superseded by a newer library query"), QStringLiteral("superseded")));
                    return;
                }
                if (!res.ok() || !res.value) {
                    if (*sharedReply) (*sharedReply)(makeError(res.error.message.isEmpty() ? QStringLiteral("Library read failed") : res.error.message));
                    return;
                }
                if (res.value->totalCount >= 0) {
                    const int total = res.value->totalCount;
                    const int start = std::min(offset, total);
                    const int end = start + static_cast<int>(res.value->tracks.size());
                    TrackJsonContext jsonCtx;
                    jsonCtx.radioPickPaths = &m_core.m_radioPickPaths;
                    QJsonArray arr;
                    for (const Track &t : res.value->tracks) {
                        arr.append(trackToJson(t, -1, &jsonCtx));
                    }
                    if (*sharedReply) {
                        (*sharedReply)({
                            {QStringLiteral("revision"), static_cast<qint64>(m_libraryRevision)},
                            {QStringLiteral("total_count"), total},
                            {QStringLiteral("offset"), start},
                            {QStringLiteral("limit"), limit},
                            {QStringLiteral("has_more"), end < total},
                            {QStringLiteral("tracks"), arr},
                        });
                    }
                    return;
                }
                TrackPage page;
                page.tracks = std::move(res.value->tracks);
                finish(std::move(page));
            });
        return {};
    }

    reader->read(reqCtx, readRevision,
        [artist, albums, mode](LibraryReader::Stores &stores) -> TrackPage {
            TrackPage page;
            if (artist.isEmpty()) {
                page.tracks = stores.library.allTracks(albums);
            } else if (mode == BrowseGroupMode::AlbumArtist || mode == BrowseGroupMode::AlbumArtistCombined) {
                page.tracks = stores.library.tracksForArtist(artist, albums);
            } else {
                const QVector<Track> all = stores.library.allTracks(albums);
                page.tracks.reserve(all.size());
                for (const Track &t : all) {
                    if (legacyLabelsMatchGroup(legacyGroupLabelsForTrack(stores, t, mode), artist)) {
                        page.tracks.push_back(t);
                    }
                }
            }
            page.neverRadio = stores.library.flaggedPaths(Database::TrackFlag::NeverRadio);
            page.noLearn = stores.library.flaggedPaths(Database::TrackFlag::NoLearn);
            return page;
        },
        [finish = std::move(finish), sharedReply](Async::Result<TrackPage> res) mutable {
            if (res.status == Async::Status::Superseded) {
                if (*sharedReply) (*sharedReply)(makeError(QStringLiteral("Request superseded by a newer library query"), QStringLiteral("superseded")));
                return;
            }
            if (!res.ok() || !res.value) {
                if (*sharedReply) (*sharedReply)(makeError(res.error.message.isEmpty() ? QStringLiteral("Library read failed") : res.error.message));
                return;
            }
            finish(std::move(*res.value));
        });
    return {};
}

QJsonObject RuntimeIpcV2::handleLibraryTrackDetails(const QJsonObject &args)
{
    const QString pathArg = args.value(QStringLiteral("path")).toString();
    const QString connArg = args.value(QStringLiteral("extension_connection_id")).toString().trimmed();
    const QString recordingArg = args.value(QStringLiteral("recording")).toString();
    const QString fileArg = args.value(QStringLiteral("file")).toString();
    if (pathArg.isEmpty() && recordingArg.isEmpty() && fileArg.isEmpty()) {
        return makeError(QStringLiteral("library-track-details requires \"path\", \"recording\", or \"file\""),
                         QStringLiteral("invalid-request"));
    }

    struct DetailBundle {
        Track track;
        MetadataBlob::FullMetadata fullMeta;
        QStringList genres;
        QString origin = QStringLiteral("library");
        QJsonObject extensionInfo;
        bool neverRadio = false;
        bool noLearn = false;
        int listenCount = 0;
        qint64 lastPlayedSecs = 0;
    };

    const auto buildBundleJson = [this](const DetailBundle &bundle) -> QJsonObject {
        QSet<QString> neverSet;
        QSet<QString> noLearnSet;
        if (bundle.neverRadio) neverSet.insert(bundle.track.path);
        if (bundle.noLearn) noLearnSet.insert(bundle.track.path);
        TrackJsonContext ctx;
        ctx.radioPickPaths = &m_core.m_radioPickPaths;
        ctx.neverRadioPaths = &neverSet;
        ctx.noLearnPaths = &noLearnSet;

        QJsonObject tagsObj;
        for (auto it = bundle.fullMeta.tags.cbegin(); it != bundle.fullMeta.tags.cend(); ++it) {
            tagsObj.insert(it.key(), QJsonArray::fromStringList(it.value()));
        }
        const QString codec = !bundle.track.codec.isEmpty() ? bundle.track.codec : bundle.fullMeta.codec;
        const int sampleRate = bundle.track.sampleRateHz > 0 ? bundle.track.sampleRateHz : bundle.fullMeta.sampleRateHz;
        const int bitrate = bundle.track.bitrateKbps > 0 ? bundle.track.bitrateKbps : bundle.fullMeta.bitrateKbps;
        const int bitDepth = bundle.track.bitDepth > 0 ? bundle.track.bitDepth : bundle.fullMeta.bitDepth;
        const int channels = bundle.track.channels > 0 ? bundle.track.channels : bundle.fullMeta.channels;
        const QString composer = bundle.fullMeta.tags.value(QStringLiteral("COMPOSER")).join(QStringLiteral("; "));
        const QString comment = bundle.fullMeta.tags.value(QStringLiteral("COMMENT")).join(QStringLiteral("\n"));
        const QString genreJoined = bundle.genres.join(QStringLiteral(", "));
        const QString yearStr = !extractFourDigitYear(bundle.track.date).isEmpty()
            ? extractFourDigitYear(bundle.track.date)
            : extractFourDigitYear(bundle.track.originalDate);
        const int yearVal = yearStr.toInt();
        const int playCount = std::max(bundle.track.playCount, bundle.listenCount);
        const double durationSec = static_cast<double>(bundle.track.durationMs) / 1000.0;
        const QString publicPath = TrackJson::publicPath(bundle.track.path);
        const QString titleDisplay = bundle.track.title.isEmpty() && !publicPath.isEmpty()
            ? (!bundle.track.filename.isEmpty() ? bundle.track.filename : QFileInfo(publicPath).completeBaseName())
            : bundle.track.title;

        QJsonObject trackObj = trackToJson(bundle.track, -1, &ctx);
        addTrackNavigation(trackObj, bundle.track);
        if (bundle.origin == QLatin1String("library") && !bundle.track.hasServiceSource())
            trackObj.insert(QStringLiteral("local_library"), true);
        if (!composer.isEmpty()) trackObj.insert(QStringLiteral("composer"), composer);
        if (!genreJoined.isEmpty()) trackObj.insert(QStringLiteral("genre"), genreJoined);
        if (!comment.isEmpty()) trackObj.insert(QStringLiteral("comment"), comment);
        if (yearVal > 0) trackObj.insert(QStringLiteral("year"), yearVal);
        if (channels > 0) trackObj.insert(QStringLiteral("channels"), channels);
        if (bundle.track.fileSize > 0) trackObj.insert(QStringLiteral("file_size"), bundle.track.fileSize);
        trackObj.insert(QStringLiteral("duration_sec"), durationSec);
        trackObj.insert(QStringLiteral("play_count"), playCount);
        trackObj.insert(QStringLiteral("date_added"), bundle.track.fileMtime);
        trackObj.insert(QStringLiteral("last_played"), bundle.lastPlayedSecs);

        QJsonObject out{
            {QStringLiteral("found"), true},
            {QStringLiteral("origin"), bundle.origin},
            {QStringLiteral("title"), titleDisplay},
            {QStringLiteral("artist"), bundle.track.artistName},
            {QStringLiteral("album"), bundle.track.albumTitle},
            {QStringLiteral("album_artist"), bundle.track.albumArtistName},
            {QStringLiteral("composer"), composer},
            {QStringLiteral("genre"), genreJoined},
            {QStringLiteral("date"), bundle.track.date},
            {QStringLiteral("year"), yearVal},
            {QStringLiteral("track_number"), bundle.track.trackNumber},
            {QStringLiteral("disc_number"), bundle.track.discNumber},
            {QStringLiteral("comment"), comment},
            {QStringLiteral("path"), publicPath},
            {QStringLiteral("file_size"), bundle.track.fileSize},
            {QStringLiteral("codec"), codec},
            {QStringLiteral("bitrate_kbps"), bitrate},
            {QStringLiteral("sample_rate_hz"), sampleRate},
            {QStringLiteral("bit_depth"), bitDepth},
            {QStringLiteral("channels"), channels},
            {QStringLiteral("duration_sec"), durationSec},
            {QStringLiteral("duration_ms"), bundle.track.durationMs},
            {QStringLiteral("play_count"), playCount},
            {QStringLiteral("date_added"), bundle.track.fileMtime},
            {QStringLiteral("last_played"), bundle.lastPlayedSecs},
            {QStringLiteral("track"), trackObj},
            {QStringLiteral("audio"), QJsonObject{
                {QStringLiteral("codec"), codec},
                {QStringLiteral("sample_rate_hz"), sampleRate},
                {QStringLiteral("bitrate_kbps"), bitrate},
                {QStringLiteral("bit_depth"), bitDepth},
                {QStringLiteral("channels"), channels},
                {QStringLiteral("duration_ms"), bundle.track.durationMs},
                {QStringLiteral("duration_sec"), durationSec},
                {QStringLiteral("file_size"), bundle.track.fileSize},
                {QStringLiteral("file_mtime"), bundle.track.fileMtime},
            }},
            {QStringLiteral("metadata"), QJsonObject{
                {QStringLiteral("tags"), tagsObj},
            }},
            {QStringLiteral("genres"), QJsonArray::fromStringList(bundle.genres)},
            {QStringLiteral("rating"), QJsonObject{
                {QStringLiteral("file_rating"), bundle.track.rating0To100},
                {QStringLiteral("effective_rating"), bundle.track.effectiveRating0To100},
                {QStringLiteral("has_user_rating"), bundle.track.hasUserRating},
                {QStringLiteral("user_rating"),
                 (bundle.track.hasUserRating && bundle.track.effectiveRating0To100 >= 0)
                     ? bundle.track.effectiveRating0To100 : Rating::unset},
            }},
            {QStringLiteral("preference"), trackObj.value(QStringLiteral("preference"))},
            {QStringLiteral("flags"), QJsonObject{
                {QStringLiteral("never_radio"), bundle.neverRadio},
                {QStringLiteral("no_learn"), bundle.noLearn},
            }},
        };
        if (!bundle.extensionInfo.isEmpty()) {
            out.insert(QStringLiteral("extension"), bundle.extensionInfo);
        }
        return out;
    };

    const auto findQueueTrack = [this, &connArg](const QString &needle) -> std::optional<Track> {
        if (needle.isEmpty() || m_core.m_player == nullptr) return std::nullopt;
        const bool needleExt = isExtensionMedia(needle);
        const QString cleanedNeedle = needleExt ? needle : QDir::cleanPath(needle);
        const QString absNeedle = needleExt ? needle : QFileInfo(needle).absoluteFilePath();
        const auto matches = [&](const Track &t) {
            if (t.path.isEmpty()) return false;
            if (!connArg.isEmpty() && t.extensionConnectionId != connArg) return false;
            if (t.path == needle) return true;
            if (!needleExt && !isExtensionMedia(t.path)) {
                const QString tc = QDir::cleanPath(t.path);
                return tc == cleanedNeedle || tc == absNeedle;
            }
            return false;
        };
        const Track cur = m_core.m_player->currentTrack();
        if (matches(cur)) return cur;
        for (const Track &t : m_core.m_player->queue()) {
            if (matches(t)) return t;
        }
        return std::nullopt;
    };

    const auto buildExtensionReply = [this, &buildBundleJson](const Track &extTrack) -> QJsonObject {
        DetailBundle bundle;
        bundle.origin = QStringLiteral("extension");
        bundle.track = extTrack;
        QString extId;
        if (const auto media = MediaRef::fromUri(extTrack.path)) {
            extId = media->extensionId;
        } else if (extTrack.extensionListing && !extTrack.extensionListing->ownerExtension.isEmpty()) {
            extId = extTrack.extensionListing->ownerExtension;
        }
        QString service;
        if (extTrack.extensionListing && !extTrack.extensionListing->service.isEmpty()) {
            service = extTrack.extensionListing->service;
        } else {
            service = extId;
        }
        QString provider;
        if (m_core.m_extensions != nullptr && !extId.isEmpty()) {
            for (const auto &st : m_core.m_extensions->extensions()) {
                if (st.id == extId) {
                    provider = st.name;
                    break;
                }
            }
        }
        if (provider.isEmpty()) {
            provider = !extTrack.sourceAttribution.isEmpty() ? extTrack.sourceAttribution : extId;
        }
        QJsonObject extInfo{
            {QStringLiteral("extension_id"), extId},
            {QStringLiteral("provider"), provider},
            {QStringLiteral("service"), service},
        };
        if (!extTrack.extensionConnectionId.isEmpty()) {
            extInfo.insert(QStringLiteral("connection_id"), extTrack.extensionConnectionId);
        }
        if (!extTrack.extensionListingId.isEmpty()) {
            extInfo.insert(QStringLiteral("listing_id"), extTrack.extensionListingId);
        }
        if (!extTrack.sourceAttribution.isEmpty()) {
            extInfo.insert(QStringLiteral("source_attribution"), extTrack.sourceAttribution);
        }
        if (!extTrack.isrc.isEmpty()) {
            extInfo.insert(QStringLiteral("isrc"), extTrack.isrc);
        }
        bundle.extensionInfo = std::move(extInfo);
        bundle.neverRadio = m_core.trackFlag(bundle.track.path, QStringLiteral("never_radio"));
        bundle.noLearn = m_core.trackFlag(bundle.track.path, QStringLiteral("no_learn"));
        if (m_core.m_listenHistory != nullptr) {
            const auto aff = m_core.m_listenHistory->trackAffinities().value(bundle.track.path);
            bundle.listenCount = std::max(aff.listenCount, aff.playEvents);
            bundle.lastPlayedSecs = aff.lastPlayedAtSecs;
        }
        return buildBundleJson(bundle);
    };

    Track resolved;
    bool fromLibrary = false;
    if (!recordingArg.isEmpty()) {
        const auto tracks = m_core.portableTracks(QStringLiteral("recording"), recordingArg);
        if (!tracks.isEmpty()) {
            resolved = tracks.front();
            fromLibrary = true;
        } else {
            return makeError(QStringLiteral("Track not found"), QStringLiteral("not-found"));
        }
    } else if (!fileArg.isEmpty()) {
        const auto tracks = m_core.portableTracks(QStringLiteral("file"), fileArg);
        if (!tracks.isEmpty()) {
            resolved = tracks.front();
            fromLibrary = true;
        } else {
            return makeError(QStringLiteral("Track not found"), QStringLiteral("not-found"));
        }
    } else {
        if (isExtensionMedia(pathArg)) {
            if (const auto queued = findQueueTrack(pathArg)) {
                return buildExtensionReply(*queued);
            }
            QJsonObject errObj = makeError(
                QStringLiteral("Extension track is unavailable: %1").arg(pathArg),
                QStringLiteral("track_unavailable"));
            errObj.insert(QStringLiteral("path"), pathArg);
            return errObj;
        }

        const auto queued = findQueueTrack(pathArg);
        if (queued && (isExtensionMedia(queued->path) || queued->hasServiceSource())) {
            return buildExtensionReply(*queued);
        }

        const auto sources = m_core.radioSources();
        const QString cleanedPath = QDir::cleanPath(pathArg);
        const QString absPath = QFileInfo(pathArg).absoluteFilePath();
        resolved = sources.trackForPath(absPath);
        if (resolved.path.isEmpty() && cleanedPath != absPath) {
            resolved = sources.trackForPath(cleanedPath);
        }
        if (resolved.path.isEmpty() && m_core.m_database != nullptr) {
            resolved = m_core.m_database->trackForPath(absPath);
            if (resolved.path.isEmpty() && cleanedPath != absPath) {
                resolved = m_core.m_database->trackForPath(cleanedPath);
            }
        }
        if (!resolved.path.isEmpty()) {
            fromLibrary = true;
        } else {
            // Ad-hoc local file probe outside library scan roots.
            const QString probePath = absPath.isEmpty() ? cleanedPath : absPath;
            const QFileInfo probeInfo(probePath);
            const QString displayName = probeInfo.fileName().isEmpty() ? probePath : probeInfo.fileName();
            const QString publicProbe = TrackJson::publicPath(probePath);
#ifdef Q_OS_UNIX
            const QByteArray nativePath = QFile::encodeName(probePath);
            struct stat st {};
            if (::stat(nativePath.constData(), &st) != 0) {
                const int err = errno;
                if (err == ENOENT || err == ENOTDIR) {
                    QJsonObject errObj = makeError(
                        QStringLiteral("Local file not found on disk: %1").arg(displayName),
                        QStringLiteral("file_missing"));
                    errObj.insert(QStringLiteral("path"), publicProbe);
                    errObj.insert(QStringLiteral("os_error"), QString::fromLocal8Bit(std::strerror(err)));
                    return errObj;
                }
                if (err == EACCES || err == EPERM) {
                    QJsonObject errObj = makeError(
                        QStringLiteral("Cannot read local file (permission denied): %1").arg(displayName),
                        QStringLiteral("permission_denied"));
                    errObj.insert(QStringLiteral("path"), publicProbe);
                    errObj.insert(QStringLiteral("os_error"), QString::fromLocal8Bit(std::strerror(err)));
                    return errObj;
                }
                QJsonObject errObj = makeError(
                    QStringLiteral("Cannot read audio metadata: %1").arg(QString::fromLocal8Bit(std::strerror(err))),
                    QStringLiteral("unreadable_audio"));
                errObj.insert(QStringLiteral("path"), publicProbe);
                errObj.insert(QStringLiteral("os_error"), QString::fromLocal8Bit(std::strerror(err)));
                return errObj;
            }
            if (S_ISDIR(st.st_mode)) {
                QJsonObject errObj = makeError(
                    QStringLiteral("Cannot read audio metadata: path is a directory (%1)").arg(displayName),
                    QStringLiteral("unreadable_audio"));
                errObj.insert(QStringLiteral("path"), publicProbe);
                return errObj;
            }
            const bool rootNoReadBits = (::geteuid() == 0)
                && ((st.st_mode & (S_IRUSR | S_IRGRP | S_IROTH)) == 0);
            if (rootNoReadBits || ::access(nativePath.constData(), R_OK) != 0) {
                const int err = rootNoReadBits ? EACCES : errno;
                if (err == EACCES || err == EPERM) {
                    QJsonObject errObj = makeError(
                        QStringLiteral("Cannot read local file (permission denied): %1").arg(displayName),
                        QStringLiteral("permission_denied"));
                    errObj.insert(QStringLiteral("path"), publicProbe);
                    errObj.insert(QStringLiteral("os_error"), QString::fromLocal8Bit(std::strerror(err)));
                    return errObj;
                }
                QJsonObject errObj = makeError(
                    QStringLiteral("Cannot read audio metadata: %1").arg(QString::fromLocal8Bit(std::strerror(err))),
                    QStringLiteral("unreadable_audio"));
                errObj.insert(QStringLiteral("path"), publicProbe);
                errObj.insert(QStringLiteral("os_error"), QString::fromLocal8Bit(std::strerror(err)));
                return errObj;
            }
            const int probeFd = ::open(nativePath.constData(), O_RDONLY | O_CLOEXEC);
            if (probeFd < 0) {
                const int err = errno;
                if (err == EACCES || err == EPERM) {
                    QJsonObject errObj = makeError(
                        QStringLiteral("Cannot read local file (permission denied): %1").arg(displayName),
                        QStringLiteral("permission_denied"));
                    errObj.insert(QStringLiteral("path"), publicProbe);
                    errObj.insert(QStringLiteral("os_error"), QString::fromLocal8Bit(std::strerror(err)));
                    return errObj;
                }
                if (err == ENOENT || err == ENOTDIR) {
                    QJsonObject errObj = makeError(
                        QStringLiteral("Local file not found on disk: %1").arg(displayName),
                        QStringLiteral("file_missing"));
                    errObj.insert(QStringLiteral("path"), publicProbe);
                    errObj.insert(QStringLiteral("os_error"), QString::fromLocal8Bit(std::strerror(err)));
                    return errObj;
                }
                QJsonObject errObj = makeError(
                    QStringLiteral("Cannot read audio metadata: %1").arg(QString::fromLocal8Bit(std::strerror(err))),
                    QStringLiteral("unreadable_audio"));
                errObj.insert(QStringLiteral("path"), publicProbe);
                errObj.insert(QStringLiteral("os_error"), QString::fromLocal8Bit(std::strerror(err)));
                return errObj;
            }
            ::close(probeFd);
            const qint64 probedSize = static_cast<qint64>(st.st_size);
#else
            if (!probeInfo.exists()) {
                QJsonObject errObj = makeError(
                    QStringLiteral("Local file not found on disk: %1").arg(displayName),
                    QStringLiteral("file_missing"));
                errObj.insert(QStringLiteral("path"), publicProbe);
                return errObj;
            }
            if (probeInfo.isDir()) {
                QJsonObject errObj = makeError(
                    QStringLiteral("Cannot read audio metadata: path is a directory (%1)").arg(displayName),
                    QStringLiteral("unreadable_audio"));
                errObj.insert(QStringLiteral("path"), publicProbe);
                return errObj;
            }
            if (!probeInfo.isReadable()) {
                QJsonObject errObj = makeError(
                    QStringLiteral("Cannot read local file (permission denied): %1").arg(displayName),
                    QStringLiteral("permission_denied"));
                errObj.insert(QStringLiteral("path"), publicProbe);
                return errObj;
            }
            const qint64 probedSize = probeInfo.size();
#endif
            auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
            if (!reply) {
                if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return {};
                return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
            }
            auto sharedReply = std::make_shared<IpcServer::Reply>(std::move(reply));
            auto *ctx = new QObject(this);
            struct AdhocOutcome {
                DetailBundle bundle;
                QString scanError;
            };
            ensureLibraryReader()->read(ctx, 1,
                [probePath, probedSize, queued](LibraryReader::Stores &stores) -> AdhocOutcome {
                    AdhocOutcome outcome;
                    TagReader tagReader;
                    MetadataBlob::FullMetadata fullMeta;
                    Track probed = tagReader.read(probePath, &fullMeta);
                    if (!probed.scanError.isEmpty()) {
                        outcome.scanError = probed.scanError;
                        return outcome;
                    }
                    if (probed.fileSize <= 0 && probedSize > 0) probed.fileSize = probedSize;
                    if (queued) {
                        if (probed.title.isEmpty()) probed.title = queued->title;
                        if (probed.artistName.isEmpty()) probed.artistName = queued->artistName;
                        if (probed.albumTitle.isEmpty()) probed.albumTitle = queued->albumTitle;
                        if (probed.albumArtistName.isEmpty()) probed.albumArtistName = queued->albumArtistName;
                        if (probed.date.isEmpty()) probed.date = queued->date;
                        if (probed.durationMs <= 0 && queued->durationMs > 0) probed.durationMs = queued->durationMs;
                        if (probed.effectiveRating0To100 < 0 && queued->effectiveRating0To100 >= 0) {
                            probed.effectiveRating0To100 = queued->effectiveRating0To100;
                            probed.hasUserRating = queued->hasUserRating;
                        }
                    }
                    outcome.bundle.origin = QStringLiteral("adhoc_local");
                    outcome.bundle.track = std::move(probed);
                    outcome.bundle.fullMeta = std::move(fullMeta);
                    outcome.bundle.genres = GenreTags::fromMetadata(outcome.bundle.fullMeta);
                    if (outcome.bundle.genres.isEmpty()) {
                        outcome.bundle.genres = outcome.bundle.fullMeta.tags.value(QStringLiteral("GENRE"));
                    }
                    outcome.bundle.neverRadio = stores.library.trackFlag(
                        outcome.bundle.track.path, Database::TrackFlag::NeverRadio);
                    outcome.bundle.noLearn = stores.library.trackFlag(
                        outcome.bundle.track.path, Database::TrackFlag::NoLearn);
                    const auto aff = stores.history.trackAffinities().value(outcome.bundle.track.path);
                    outcome.bundle.listenCount = std::max(aff.listenCount, aff.playEvents);
                    outcome.bundle.lastPlayedSecs = aff.lastPlayedAtSecs;
                    return outcome;
                },
                [ctx, sharedReply, buildBundleJson, publicProbe](Async::Result<AdhocOutcome> res) mutable {
                    ctx->deleteLater();
                    if (!*sharedReply) return;
                    if (!res.ok() || !res.value) {
                        (*sharedReply)(makeError(
                            res.error.message.isEmpty() ? QStringLiteral("Track details failed") : res.error.message));
                        return;
                    }
                    if (!res.value->scanError.isEmpty()) {
                        QJsonObject errObj = makeError(
                            QStringLiteral("Cannot read audio metadata: %1").arg(res.value->scanError),
                            QStringLiteral("unreadable_audio"));
                        errObj.insert(QStringLiteral("path"), publicProbe);
                        (*sharedReply)(std::move(errObj));
                        return;
                    }
                    (*sharedReply)(buildBundleJson(res.value->bundle));
                });
            return {};
        }
    }

    if (fromLibrary && (isExtensionMedia(resolved.path) || resolved.hasServiceSource())) {
        return buildExtensionReply(resolved);
    }

    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return {};
        return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
    }

    auto sharedReply = std::make_shared<IpcServer::Reply>(std::move(reply));
    auto sendBundle = [sharedReply, buildBundleJson](DetailBundle bundle) mutable {
        if (*sharedReply) {
            (*sharedReply)(buildBundleJson(bundle));
        }
    };

    auto *reader = ensureLibraryReader();
    auto *ctx = new QObject(this);
    if (reader->readsLocalCatalogue() && resolved.localFile) {
        reader->localFileDetails(ctx, resolved,
            [this, ctx, resolved, sendBundle = std::move(sendBundle)](Async::Result<LibraryReader::LocalFileDetails> res) mutable {
                ctx->deleteLater();
                DetailBundle bundle;
                bundle.origin = QStringLiteral("library");
                bundle.track = resolved;
                if (res.ok() && res.value && *res.value) {
                    bundle.track = (*res.value)->first;
                    bundle.fullMeta = (*res.value)->second;
                    bundle.genres = bundle.fullMeta.tags.value(QStringLiteral("GENRE"));
                }
                bundle.neverRadio = m_core.trackFlag(bundle.track.path, QStringLiteral("never_radio"));
                bundle.noLearn = m_core.trackFlag(bundle.track.path, QStringLiteral("no_learn"));
                if (m_core.m_listenHistory != nullptr) {
                    const auto aff = m_core.m_listenHistory->trackAffinities().value(bundle.track.path);
                    bundle.listenCount = std::max(aff.listenCount, aff.playEvents);
                    bundle.lastPlayedSecs = aff.lastPlayedAtSecs;
                }
                sendBundle(std::move(bundle));
            });
        return {};
    }

    reader->read(ctx, 1,
        [resolved](LibraryReader::Stores &stores) -> DetailBundle {
            DetailBundle bundle;
            bundle.origin = QStringLiteral("library");
            bundle.track = stores.library.trackForPath(resolved.path);
            if (bundle.track.path.isEmpty()) bundle.track = resolved;
            stores.library.enrichTrackForStatus(bundle.track);
            bundle.fullMeta = stores.library.fullMetadata(bundle.track.path);
            bundle.genres = stores.library.genresForTrack(bundle.track.path);
            if (bundle.genres.isEmpty()) {
                bundle.genres = bundle.fullMeta.tags.value(QStringLiteral("GENRE"));
            }
            bundle.neverRadio = stores.library.trackFlag(bundle.track.path, Database::TrackFlag::NeverRadio);
            bundle.noLearn = stores.library.trackFlag(bundle.track.path, Database::TrackFlag::NoLearn);
            const auto aff = stores.history.trackAffinities().value(bundle.track.path);
            bundle.listenCount = std::max(aff.listenCount, aff.playEvents);
            bundle.lastPlayedSecs = aff.lastPlayedAtSecs;
            return bundle;
        },
        [ctx, sendBundle = std::move(sendBundle), sharedReply](Async::Result<DetailBundle> res) mutable {
            ctx->deleteLater();
            if (!res.ok() || !res.value) {
                if (*sharedReply) (*sharedReply)(makeError(res.error.message.isEmpty() ? QStringLiteral("Track details failed") : res.error.message));
                return;
            }
            sendBundle(std::move(*res.value));
        });
    return {};
}

void RuntimeIpcV2::replyWithLibraryRoots(IpcServer::Reply reply)
{
    auto *ctx = new QObject(this);
    ensureLibraryReader()->read(
        ctx, 1,
        [](LibraryReader::Stores &stores) -> QJsonArray {
            QJsonArray roots;
            for (const ScanRoot &r : stores.library.scanRoots()) {
                int trackCount = 0;
                if (const auto fps = stores.library.trackFingerprints(r.path); fps.has_value()) {
                    for (auto it = fps->cbegin(); it != fps->cend(); ++it) {
                        if (!it.value().missing) ++trackCount;
                    }
                }
                roots.append(QJsonObject{
                    {QStringLiteral("id"), r.id},
                    {QStringLiteral("name"), r.name},
                    {QStringLiteral("path"), r.path},
                    {QStringLiteral("exists"), QFileInfo(r.path).isDir()},
                    {QStringLiteral("track_count"), trackCount},
                    {QStringLiteral("scan_enabled"), r.scanEnabled},
                    {QStringLiteral("library_enabled"), r.libraryEnabled},
                    {QStringLiteral("last_scanned_at"), r.lastScannedAt},
                    {QStringLiteral("last_error"), r.lastError},
                });
            }
            return roots;
        },
        [ctx, reply = std::move(reply)](Async::Result<QJsonArray> res) mutable {
            ctx->deleteLater();
            if (!res.ok() || !res.value) {
                reply(makeError(res.error.message.isEmpty()
                    ? QStringLiteral("Failed to list source directories") : res.error.message));
                return;
            }
            reply({{QStringLiteral("roots"), *res.value}});
        });
}

QJsonObject RuntimeIpcV2::handleLibraryRootsList()
{
    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return {};
        return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
    }
    replyWithLibraryRoots(std::move(reply));
    return {};
}

QJsonObject RuntimeIpcV2::handleLibraryRootsAdd(const QJsonObject &args)
{
    if (m_core.m_database == nullptr) {
        return makeError(QStringLiteral("Library database is unavailable"), QStringLiteral("unavailable"));
    }
    const int targetId = args.value(QStringLiteral("id")).toInt(0);
    const QString cleaned = cleanDirPath(args.value(QStringLiteral("path")).toString());
    if (cleaned.isEmpty() && targetId <= 0) {
        return makeError(QStringLiteral("library-roots-add requires a non-empty \"path\""),
                         QStringLiteral("invalid-request"));
    }
    const QVector<ScanRoot> precheck = m_core.m_database->scanRoots();
    bool matchesExisting = false;
    for (const ScanRoot &r : precheck) {
        if (targetId > 0) {
            if (r.id == targetId) {
                matchesExisting = true;
                break;
            }
        } else if (!cleaned.isEmpty() && cleanDirPath(r.path) == cleaned) {
            matchesExisting = true;
            break;
        }
    }
    if (!matchesExisting) {
        if (targetId > 0 || cleaned.isEmpty()) {
            return makeError(QStringLiteral("Source directory not found"), QStringLiteral("not-found"));
        }
        const QFileInfo info(cleaned);
        if (!info.exists() || !info.isDir()) {
            return makeError(QStringLiteral("Directory does not exist: %1").arg(cleaned),
                             QStringLiteral("not-found"));
        }
    }

    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return {};
        return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
    }

    const QString explicitName = args.value(QStringLiteral("name")).toString().trimmed();
    const bool hasScanEnabled = args.contains(QStringLiteral("scan_enabled"));
    const bool hasLibraryEnabled = args.contains(QStringLiteral("library_enabled"));
    const bool scanEnabled = args.value(QStringLiteral("scan_enabled")).toBool(true);
    const bool libraryEnabled = args.value(QStringLiteral("library_enabled")).toBool(true);

    auto sharedReply = std::make_shared<IpcServer::Reply>(std::move(reply));
    m_core.beginLibraryRootsUpdate([this, targetId, cleaned, explicitName, hasScanEnabled, hasLibraryEnabled,
                                    scanEnabled, libraryEnabled, sharedReply]() mutable {
        const QVector<ScanRoot> existing = m_core.m_database->scanRoots();
        ScanRoot target;
        bool found = false;
        for (const ScanRoot &r : existing) {
            if (targetId > 0) {
                if (r.id == targetId) {
                    target = r;
                    found = true;
                    break;
                }
            } else if (!cleaned.isEmpty() && cleanDirPath(r.path) == cleaned) {
                target = r;
                found = true;
                break;
            }
        }
        if (!found) {
            if (targetId > 0) {
                m_core.endLibraryRootsUpdate(std::nullopt);
                if (*sharedReply) {
                    (*sharedReply)(makeError(QStringLiteral("Source directory not found"),
                                             QStringLiteral("not-found")));
                }
                return;
            }
            target.name = !explicitName.isEmpty()
                ? explicitName
                : (QFileInfo(cleaned).fileName().isEmpty() ? cleaned : QFileInfo(cleaned).fileName());
            target.path = cleaned;
            target.scanEnabled = scanEnabled;
            target.libraryEnabled = libraryEnabled;
        } else {
            if (!explicitName.isEmpty()) target.name = explicitName;
            if (hasScanEnabled) target.scanEnabled = scanEnabled;
            if (hasLibraryEnabled) target.libraryEnabled = libraryEnabled;
        }
        if (!m_core.m_database->saveScanRoot(target)) {
            const QString err = m_core.m_database->lastError();
            m_core.endLibraryRootsUpdate(std::nullopt);
            if (*sharedReply) (*sharedReply)(makeError(err.isEmpty() ? QStringLiteral("Failed to save source directory") : err));
            return;
        }
        const QVector<ScanRoot> updated = m_core.m_database->scanRoots();
        m_core.endLibraryRootsUpdate(updated);
        notifyLibraryChanged();
        if (*sharedReply) {
            replyWithLibraryRoots(std::move(*sharedReply));
        }
    });
    return {};
}

QJsonObject RuntimeIpcV2::handleLibraryRootsRemove(const QJsonObject &args)
{
    if (m_core.m_database == nullptr) {
        return makeError(QStringLiteral("Library database is unavailable"), QStringLiteral("unavailable"));
    }
    const QString cleaned = cleanDirPath(args.value(QStringLiteral("path")).toString());
    const int targetId = args.value(QStringLiteral("id")).toInt(0);
    if (cleaned.isEmpty() && targetId <= 0) {
        return makeError(QStringLiteral("library-roots-remove requires \"path\" or \"id\""),
                         QStringLiteral("invalid-request"));
    }

    const QVector<ScanRoot> existing = m_core.m_database->scanRoots();
    int foundId = 0;
    for (const ScanRoot &r : existing) {
        if ((targetId > 0 && r.id == targetId)
            || (!cleaned.isEmpty() && cleanDirPath(r.path) == cleaned)) {
            foundId = r.id;
            break;
        }
    }
    if (foundId <= 0) {
        return makeError(QStringLiteral("Source directory not found"), QStringLiteral("not-found"));
    }

    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return {};
        return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
    }
    auto sharedReply = std::make_shared<IpcServer::Reply>(std::move(reply));
    m_core.beginLibraryRootsUpdate([this, foundId, sharedReply]() mutable {
        if (!m_core.m_database->removeScanRoot(foundId)) {
            const QString err = m_core.m_database->lastError();
            m_core.endLibraryRootsUpdate(std::nullopt);
            if (*sharedReply) (*sharedReply)(makeError(err.isEmpty() ? QStringLiteral("Failed to remove source directory") : err));
            return;
        }
        const QVector<ScanRoot> updated = m_core.m_database->scanRoots();
        m_core.endLibraryRootsUpdate(updated);
        notifyLibraryChanged();
        if (*sharedReply) {
            replyWithLibraryRoots(std::move(*sharedReply));
        }
    });
    return {};
}

QJsonObject RuntimeIpcV2::handleLibraryLinkRootsList()
{
    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return {};
        return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
    }

    auto *ctx = new QObject(this);
    ensureLibraryReader()->read(
        ctx, 1,
        [](LibraryReader::Stores &stores) -> QJsonObject {
            QJsonArray rootsArr;
            const QVector<LinkRoot> roots = stores.library.linkRoots();
            for (const LinkRoot &lr : roots) {
                rootsArr.append(QJsonObject{
                    {QStringLiteral("id"), lr.id},
                    {QStringLiteral("name"), lr.name},
                    {QStringLiteral("source_prefix"), lr.sourcePrefix},
                    {QStringLiteral("target_prefix"), lr.targetPrefix},
                    {QStringLiteral("old_prefix"), lr.sourcePrefix},
                    {QStringLiteral("new_prefix"), lr.targetPrefix},
                    {QStringLiteral("priority"), lr.priority},
                    {QStringLiteral("readable"), lr.readable},
                    {QStringLiteral("writable"), lr.writable},
                    {QStringLiteral("enabled"), lr.enabled},
                    {QStringLiteral("target_exists"), QFileInfo(lr.targetPrefix).isDir()},
                });
            }
            QSet<QString> unlinkedSet;
            for (const ScanRoot &sr : stores.library.scanRoots()) {
                if (!QFileInfo(sr.path).isDir()) {
                    bool covered = false;
                    for (const LinkRoot &lr : roots) {
                        if (lr.enabled && !lr.sourcePrefix.isEmpty()
                            && (sr.path == lr.sourcePrefix || sr.path.startsWith(lr.sourcePrefix + QLatin1Char('/')))) {
                            covered = true;
                            break;
                        }
                    }
                    if (!covered) unlinkedSet.insert(sr.path);
                }
            }
            for (const QString &missingPath : stores.library.missingTrackPaths()) {
                const QString parent = QFileInfo(missingPath).absolutePath();
                if (parent.isEmpty() || QFileInfo(parent).isDir()) continue;
                bool covered = false;
                for (const LinkRoot &lr : roots) {
                    if (lr.enabled && !lr.sourcePrefix.isEmpty()
                        && (missingPath == lr.sourcePrefix || missingPath.startsWith(lr.sourcePrefix + QLatin1Char('/')))) {
                        covered = true;
                        break;
                    }
                }
                if (!covered) unlinkedSet.insert(parent);
            }
            QStringList unlinkedList = unlinkedSet.values();
            unlinkedList.sort(Qt::CaseInsensitive);
            return {
                {QStringLiteral("link_roots"), rootsArr},
                {QStringLiteral("unlinked_prefixes"), QJsonArray::fromStringList(unlinkedList)},
            };
        },
        [ctx, reply = std::move(reply)](Async::Result<QJsonObject> res) mutable {
            ctx->deleteLater();
            if (!res.ok() || !res.value) {
                reply(makeError(res.error.message.isEmpty()
                    ? QStringLiteral("Failed to list link roots") : res.error.message));
                return;
            }
            reply(*res.value);
        });
    return {};
}

QJsonObject RuntimeIpcV2::handleLibraryLinkRootsApply(const QJsonObject &args)
{
    if (m_core.m_database == nullptr) {
        return makeError(QStringLiteral("Library database is unavailable"), QStringLiteral("unavailable"));
    }
    const QString oldRaw = args.contains(QStringLiteral("old_prefix"))
        ? args.value(QStringLiteral("old_prefix")).toString()
        : args.value(QStringLiteral("source_prefix")).toString();
    const QString newRaw = args.contains(QStringLiteral("new_prefix"))
        ? args.value(QStringLiteral("new_prefix")).toString()
        : args.value(QStringLiteral("target_prefix")).toString();
    const bool remove = args.value(QStringLiteral("remove")).toBool(false);

    const QString oldPrefix = cleanDirPath(oldRaw);
    const QString newPrefix = cleanDirPath(newRaw);
    if (oldPrefix.isEmpty()) {
        return makeError(QStringLiteral("library-link-roots-apply requires a non-empty \"old_prefix\""),
                         QStringLiteral("invalid-request"));
    }
    if (!remove) {
        if (newPrefix.isEmpty()) {
            return makeError(QStringLiteral("library-link-roots-apply requires a non-empty \"new_prefix\""),
                             QStringLiteral("invalid-request"));
        }
        if (!QFileInfo(newPrefix).isDir()) {
            return makeError(QStringLiteral("Target directory does not exist: %1").arg(newPrefix),
                             QStringLiteral("not-found"));
        }
    }

    const QVector<LinkRoot> existing = m_core.m_database->linkRoots();
    LinkRoot match;
    bool found = false;
    for (const LinkRoot &lr : existing) {
        if (cleanDirPath(lr.sourcePrefix) == oldPrefix) {
            match = lr;
            found = true;
            break;
        }
    }

    if (remove) {
        if (!found) {
            return makeError(QStringLiteral("Link root not found for prefix: %1").arg(oldPrefix),
                             QStringLiteral("not-found"));
        }
        if (!m_core.m_database->removeLinkRoot(match.id)) {
            return makeError(m_core.m_database->lastError());
        }
        publishDomainEvent(QStringLiteral("library"), {QStringLiteral("link_roots")});
        return {
            {QStringLiteral("updated_count"), 0},
            {QStringLiteral("removed"), true},
            {QStringLiteral("message"), QStringLiteral("Removed link root for %1.").arg(oldPrefix)},
        };
    }

    LinkRoot target = found ? match : LinkRoot{};
    target.name = args.value(QStringLiteral("name")).toString().trimmed();
    if (target.name.isEmpty()) {
        target.name = found && !match.name.isEmpty()
            ? match.name
            : (QFileInfo(newPrefix).fileName().isEmpty() ? newPrefix : QFileInfo(newPrefix).fileName());
    }
    target.sourcePrefix = oldPrefix;
    target.targetPrefix = newPrefix;
    if (args.contains(QStringLiteral("priority"))) {
        target.priority = args.value(QStringLiteral("priority")).toInt(100);
    } else if (!found) {
        target.priority = 100 + static_cast<int>(existing.size()) * 10;
    }
    target.readable = args.value(QStringLiteral("readable")).toBool(true);
    target.writable = args.value(QStringLiteral("writable")).toBool(false);
    target.enabled = args.value(QStringLiteral("enabled")).toBool(true);

    if (!m_core.m_database->saveLinkRoot(target)) {
        return makeError(m_core.m_database->lastError());
    }

    int updatedCount = 0;
    if (const auto fps = m_core.m_database->trackFingerprints(oldPrefix); fps.has_value()) {
        updatedCount = static_cast<int>(fps->size());
    }
    publishDomainEvent(QStringLiteral("library"), {QStringLiteral("link_roots")});
    return {
        {QStringLiteral("updated_count"), updatedCount},
        {QStringLiteral("old_prefix"), oldPrefix},
        {QStringLiteral("new_prefix"), newPrefix},
        {QStringLiteral("message"),
         QStringLiteral("Linked %1 to %2 (%3 library tracks matched).").arg(oldPrefix, newPrefix).arg(updatedCount)},
    };
}

QJsonObject RuntimeIpcV2::handleMpdSource(const QJsonObject &args)
{
    if (!m_core.m_state || !m_core.m_importService) return makeError(QStringLiteral("MPD import is unavailable"));
    auto &settings = *m_core.m_state;
    auto &service = *m_core.m_importService;
    const auto action = args.value(QStringLiteral("action")).toString(QStringLiteral("status"));
    MpdImportRequest request;
    request.host = settings.setting(QStringLiteral("mpd.host"), request.host);
    request.port = settings.setting(QStringLiteral("mpd.port"), QStringLiteral("6600")).toUShort();
    request.musicDirectory = settings.setting(QStringLiteral("mpd.musicDirectory"));
    request.configPath = settings.setting(QStringLiteral("mpd.configPath"));
    if (action == QLatin1String("settings") || action == QLatin1String("import")) {
        const auto host = args.value(QStringLiteral("host"));
        const auto directory = args.value(QStringLiteral("music_directory"));
        const auto password = args.value(QStringLiteral("password"));
        const int port = args.value(QStringLiteral("port")).toInt(args.contains(QStringLiteral("port")) ? -1 : request.port);
        if ((!host.isUndefined() && (!host.isString() || host.toString().trimmed().isEmpty()))
            || (!directory.isUndefined() && !directory.isString()) || port <= 0 || port > 65535
            || (!password.isUndefined() && (!password.isString() || password.toString().contains(QChar::Null)
                || password.toString().contains(QLatin1Char('\n')) || password.toString().contains(QLatin1Char('\r'))))) {
            return makeError(QStringLiteral("Enter a host, a port from 1 to 65535, and a valid music directory and password"),
                             QStringLiteral("invalid-request"));
        }
        request.host = host.toString(request.host).trimmed();
        request.port = static_cast<quint16>(port);
        request.musicDirectory = directory.toString(request.musicDirectory).trimmed();
        request.password = password.toString(settings.setting(QStringLiteral("mpd.password")));
        if (action == QLatin1String("import") && (service.mpdRunning() || request.musicDirectory.isEmpty())) {
            return makeError(service.mpdRunning() ? QStringLiteral("MPD import is already running")
                : QStringLiteral("Set the MPD music directory before importing"), QStringLiteral("mpd-unavailable"));
        }
        if (!host.isUndefined()) settings.setSetting(QStringLiteral("mpd.host"), request.host);
        if (args.contains(QStringLiteral("port"))) settings.setSetting(QStringLiteral("mpd.port"), QString::number(port));
        if (!directory.isUndefined()) settings.setSetting(QStringLiteral("mpd.musicDirectory"), request.musicDirectory);
        if (!password.isUndefined()) settings.setSetting(QStringLiteral("mpd.password"), request.password);
        if (action == QLatin1String("import")) service.importMpd(request);
    } else if (action == QLatin1String("cancel")) {
        service.cancelMpd();
    } else if (action != QLatin1String("status")) {
        return makeError(QStringLiteral("Choose status, settings, import, or cancel"), QStringLiteral("invalid-request"));
    }
    return {
        {QStringLiteral("host"), request.host}, {QStringLiteral("port"), request.port},
        {QStringLiteral("music_directory"), request.musicDirectory},
        {QStringLiteral("password_set"), !settings.setting(QStringLiteral("mpd.password")).isEmpty()},
        {QStringLiteral("running"), service.mpdRunning()}, {QStringLiteral("message"), m_mpdNotice},
    };
}

QJsonObject RuntimeIpcV2::handleRemoveMissing()
{
    if (m_core.m_selectedHistory) {
        return makeError(QStringLiteral("Rescan Core library sources to refresh missing files"),
                         QStringLiteral("rescan-required"));
    }
    if (!m_core.m_database || !m_core.m_playlistDb) {
        return makeError(QStringLiteral("The library is unavailable"));
    }
    const auto removed = m_core.m_database->removeMissingTracks(m_core.m_database->missingTrackPaths());
    if (!removed) return makeError(m_core.m_database->lastError());
    if (!removed->isEmpty()) {
        if (m_core.m_playlistDb->markItemsMissing(*removed) < 0) return makeError(m_core.m_playlistDb->lastError());
        const QSet<QString> paths(removed->cbegin(), removed->cend());
        QVector<int> rows;
        const auto &queue = m_core.m_player->queue();
        for (int row = 0; row < queue.size(); ++row) {
            if (paths.contains(queue.at(row).path)) rows.append(row);
        }
        if (!rows.isEmpty()) m_core.m_player->removeRows(rows);
        publishDomainEvent(QStringLiteral("library"), {QStringLiteral("missing_tracks")});
        publishDomainEvent(QStringLiteral("playlists"), {QStringLiteral("items")});
    }
    return {{QStringLiteral("removed"), static_cast<int>(removed->size())}};
}

QJsonObject RuntimeIpcV2::handleLibraryScanConfig(const QJsonObject &args)
{
    if (!m_core.m_state) return makeError(QStringLiteral("Runtime settings are unavailable"));
    const auto profile = args.value(QStringLiteral("power"));
    const auto placeholders = args.value(QStringLiteral("show_placeholders"));
    const auto excludedDirs = args.value(QStringLiteral("excluded_directories"));
    const auto resetExcluded = args.value(QStringLiteral("reset_excluded_directories"));
    if (!profile.isUndefined() && profile != QLatin1String("background")
        && profile != QLatin1String("balanced") && profile != QLatin1String("turbo")) {
        return makeError(QStringLiteral("Choose Background, Balanced, or Turbo"), QStringLiteral("invalid-request"));
    }
    if (!placeholders.isUndefined() && !placeholders.isBool()) {
        return makeError(QStringLiteral("show_placeholders must be a boolean"), QStringLiteral("invalid-request"));
    }
    if (!resetExcluded.isUndefined() && !resetExcluded.isBool()) {
        return makeError(QStringLiteral("reset_excluded_directories must be a boolean"), QStringLiteral("invalid-request"));
    }
    std::vector<std::string> parsedExcluded;
    if (!excludedDirs.isUndefined()) {
        if (!excludedDirs.isArray()) {
            return makeError(QStringLiteral("excluded_directories must be an array of strings"), QStringLiteral("invalid-request"));
        }
        const QJsonArray arr = excludedDirs.toArray();
        parsedExcluded.reserve(static_cast<std::size_t>(arr.size()));
        for (const QJsonValue &entry : arr) {
            if (!entry.isString()) {
                return makeError(QStringLiteral("excluded_directories entries must be strings"), QStringLiteral("invalid-request"));
            }
            parsedExcluded.push_back(entry.toString().toUtf8().toStdString());
        }
    }
    const auto profileKey = QStringLiteral("scan.profile");
    const auto guessedKey = QStringLiteral("scan.guessedPlaceholders");
    const bool doResetExcluded = resetExcluded.toBool(false);
    const bool exclusionsUpdated = doResetExcluded || !excludedDirs.isUndefined();
    if (!profile.isUndefined()) m_core.m_state->setSetting(profileKey, profile.toString());
    if (!placeholders.isUndefined()) m_core.m_state->setSetting(guessedKey, placeholders.toBool() ? QStringLiteral("1") : QStringLiteral("0"));
    if (doResetExcluded) {
        ScanService::resetExcludedDirectories(*m_core.m_state, m_core.m_database.get());
    } else if (!excludedDirs.isUndefined()) {
        ScanService::saveExcludedDirectories(*m_core.m_state, parsedExcluded, m_core.m_database.get());
    }
    const QJsonObject config{
        {QStringLiteral("power"), m_core.m_state->setting(profileKey, QStringLiteral("balanced"))},
        {QStringLiteral("show_placeholders"), m_core.m_state->setting(guessedKey, QStringLiteral("0")) == QLatin1String("1")},
        {QStringLiteral("excluded_directories"), ScanService::excludedDirectoriesJson(*m_core.m_state)},
    };
    if (!profile.isUndefined() || !placeholders.isUndefined() || exclusionsUpdated) {
        publishDomainEvent(QStringLiteral("library"), {QStringLiteral("scan_config")},
                           {{QStringLiteral("scan_config"), config}});
    }
    if (exclusionsUpdated) {
        flushLibraryChanged();
    }
    return config;
}

QJsonObject RuntimeIpcV2::handleLibraryScanStart(const QJsonObject &args)
{
    if (m_core.m_scanService == nullptr) {
        return makeError(QStringLiteral("Scan service is unavailable"));
    }
    const QString root = args.value(QStringLiteral("root")).toString().trimmed();
    const int rootId = args.value(QStringLiteral("root_id")).toInt(0);
    const bool force = args.value(QStringLiteral("force")).toBool(false);
    if (m_core.m_scanService->scanning()) {
        return {
            {QStringLiteral("started"), false},
            {QStringLiteral("running"), m_core.m_scanService->running()},
            {QStringLiteral("scanning"), m_core.m_scanService->scanning()},
            {QStringLiteral("root"), root.isEmpty() ? QString{} : QDir::cleanPath(root)},
            {QStringLiteral("root_id"), rootId},
            {QStringLiteral("message"), QStringLiteral("A scan is already running.")},
        };
    }
    QString cleanRoot;
    bool hasEnabledRoots = true;
    if (!root.isEmpty()) {
        cleanRoot = QDir::cleanPath(root);
        m_core.m_scanService->startScan(cleanRoot, rootId);
    } else {
        if (m_core.m_database != nullptr) {
            hasEnabledRoots = false;
            const QVector<ScanRoot> roots = m_core.m_database->scanRoots();
            for (const ScanRoot &r : roots) {
                if (r.scanEnabled) {
                    hasEnabledRoots = true;
                    break;
                }
            }
        }
        if (hasEnabledRoots) {
            m_core.m_scanService->scanEnabledSourceDirectories(force);
        }
    }
    const bool running = m_core.m_scanService->running();
    const bool scanning = m_core.m_scanService->scanning();
    const bool started = !cleanRoot.isEmpty()
        ? (running || scanning)
        : (hasEnabledRoots && (running || scanning));
    QString msg;
    if (!cleanRoot.isEmpty()) {
        msg = started
            ? QStringLiteral("Started scan of %1.").arg(cleanRoot)
            : QStringLiteral("Could not start scan of %1.").arg(cleanRoot);
    } else if (!hasEnabledRoots) {
        msg = QStringLiteral("No scan-enabled source directories.");
    } else if (!started) {
        msg = QStringLiteral("No scan started for enabled source directories.");
    } else {
        msg = QStringLiteral("Started scan of enabled source directories.");
    }
    return {
        {QStringLiteral("started"), started},
        {QStringLiteral("running"), running},
        {QStringLiteral("scanning"), scanning},
        {QStringLiteral("root"), cleanRoot},
        {QStringLiteral("root_id"), rootId},
        {QStringLiteral("message"), msg},
    };
}

QJsonObject RuntimeIpcV2::handleLibraryScanStatus()
{
    const bool running = m_core.m_scanService != nullptr && m_core.m_scanService->running();
    const bool scanning = m_core.m_scanService != nullptr && m_core.m_scanService->scanning();
    const bool idle = m_core.m_scanService == nullptr || m_core.m_scanService->idle();
    const QJsonObject jobs = m_core.ipcActiveJobsJson();
    QJsonObject out{
        {QStringLiteral("running"), running},
        {QStringLiteral("scanning"), scanning},
        {QStringLiteral("idle"), idle},
        {QStringLiteral("scan_pending_fill_count"), jobs.value(QStringLiteral("scan_pending_fill_count"))},
        {QStringLiteral("scan_fill_paused"), jobs.value(QStringLiteral("scan_fill_paused"))},
        {QStringLiteral("scan_settling"), jobs.value(QStringLiteral("scan_settling"))},
        {QStringLiteral("active_jobs"), jobs},
        {QStringLiteral("revision"), static_cast<qint64>(m_libraryRevision)},
    };
    if (m_lastScanProgress) {
        out.insert(QStringLiteral("progress"), QJsonObject{
            {QStringLiteral("enumerated"), m_lastScanProgress->enumerated},
            {QStringLiteral("total"), m_lastScanProgress->total},
            {QStringLiteral("processed"), m_lastScanProgress->processed},
            {QStringLiteral("remaining"), m_lastScanProgress->remaining},
            {QStringLiteral("phase"), m_lastScanProgress->phase},
            {QStringLiteral("background"), m_lastScanProgress->background},
        });
    } else {
        out.insert(QStringLiteral("progress"), QJsonValue::Null);
    }
    if (m_lastScanOutcome) {
        out.insert(QStringLiteral("last_outcome"), QJsonObject{
            {QStringLiteral("enumerated"), m_lastScanOutcome->enumerated},
            {QStringLiteral("indexed"), m_lastScanOutcome->indexed},
            {QStringLiteral("skipped"), m_lastScanOutcome->skipped},
            {QStringLiteral("canceled"), m_lastScanOutcome->canceled},
            {QStringLiteral("background"), m_lastScanOutcome->background},
            {QStringLiteral("error"), m_lastScanOutcome->error},
        });
    } else {
        out.insert(QStringLiteral("last_outcome"), QJsonValue::Null);
    }
    return out;
}

QJsonObject RuntimeIpcV2::handleLibraryScanCancel()
{
    if (m_core.m_scanService == nullptr) {
        return makeError(QStringLiteral("Scan service is unavailable"));
    }
    m_core.m_scanService->cancel();
    return {
        {QStringLiteral("canceled"), true},
        {QStringLiteral("running"), m_core.m_scanService->running()},
        {QStringLiteral("active_jobs"), m_core.ipcActiveJobsJson()},
    };
}

QJsonObject RuntimeIpcV2::handleLibraryScanResume()
{
    if (m_core.m_scanService == nullptr) {
        return makeError(QStringLiteral("Scan service is unavailable"));
    }
    m_core.m_scanService->resumeFill();
    return {
        {QStringLiteral("running"), m_core.m_scanService->running()},
        {QStringLiteral("active_jobs"), m_core.ipcActiveJobsJson()},
    };
}

QJsonObject RuntimeIpcV2::handleLibraryScanDiscard()
{
    if (m_core.m_scanService == nullptr) {
        return makeError(QStringLiteral("Scan service is unavailable"));
    }
    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return {};
        // Direct non-IPC call fallback (e.g. unit test calling dispatch directly).
        std::optional<QJsonObject> syncResult;
        m_core.m_scanService->discardPendingFill([this, &syncResult](bool ok, const QString &error) {
            syncResult = ok
                ? QJsonObject{{QStringLiteral("active_jobs"), m_core.ipcActiveJobsJson()}}
                : makeError(error.isEmpty() ? QStringLiteral("Could not discard pending metadata fill") : error);
        });
        return syncResult.value_or(QJsonObject{{QStringLiteral("active_jobs"), m_core.ipcActiveJobsJson()}});
    }
    auto sharedReply = std::make_shared<IpcServer::Reply>(std::move(reply));
    m_core.m_scanService->discardPendingFill([this, sharedReply](bool ok, const QString &error) {
        if (!*sharedReply) return;
        if (!ok) {
            (*sharedReply)(makeError(error.isEmpty() ? QStringLiteral("Could not discard pending metadata fill") : error));
            return;
        }
        (*sharedReply)({
            {QStringLiteral("active_jobs"), m_core.ipcActiveJobsJson()},
        });
    });
    return {};
}

// ============================================================================
// 2. 98k Search
// ============================================================================

QJsonObject RuntimeIpcV2::handleSearchQuery(const QJsonObject &args, bool legacyShape)
{
    const QString query = args.value(QStringLiteral("query")).toString().trimmed();
    if (query.isEmpty()) {
        return makeError(QStringLiteral("search needs a non-empty \"query\""), QStringLiteral("invalid-request"));
    }

    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return {};
        return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
    }

    PendingSearchRequest req;
    req.queryId = args.contains(QStringLiteral("query_id"))
        ? static_cast<quint64>(std::max<qint64>(0, args.value(QStringLiteral("query_id")).toInteger(0)))
        : m_nextSearchQueryId++;
    if (req.queryId == 0) req.queryId = m_nextSearchQueryId++;
    req.query = query;
    req.fuzzy = args.value(QStringLiteral("fuzzy")).toBool(false);
    req.offset = parseClampedInt(args, QStringLiteral("offset"), 0, 0, kMaxCollectionLimit);
    req.limit = legacyShape
        ? parseClampedInt(args, QStringLiteral("limit"), 50, 1, 500)
        : parseClampedInt(args, QStringLiteral("limit"), kDefaultSearchLimit, 0, kMaxCollectionLimit);
    req.includeSpans = !legacyShape && args.value(QStringLiteral("include_spans")).toBool(true);
    req.legacyShape = legacyShape;
    req.reply = std::move(reply);

    dispatchOrQueueSearch(std::move(req));
    return {};
}

void RuntimeIpcV2::dispatchOrQueueSearch(PendingSearchRequest req)
{
    (void)ensureSearchWorker();
    if (m_searchState == SearchIndexState::Cold || m_searchState == SearchIndexState::Loading) {
        m_pendingSearchQueries.push_back(std::move(req));
        return;
    }
    executeSearchRequest(std::move(req));
}

void RuntimeIpcV2::flushPendingSearchRequests()
{
    auto pending = std::exchange(m_pendingSearchQueries, {});
    for (auto &req : pending) {
        executeSearchRequest(std::move(req));
    }
}

void RuntimeIpcV2::executeSearchRequest(PendingSearchRequest req)
{
    if (m_shuttingDown || m_searchWorker == nullptr) {
        if (req.reply) req.reply(makeError(QStringLiteral("Search worker is unavailable")));
        return;
    }
    scheduleIdleMemoryTrim();
    const auto submitStart = std::chrono::steady_clock::now();
    const quint64 queryId = req.queryId;
    const QString query = req.query;
    const bool fuzzy = req.fuzzy;
    m_searchWorker->submitDetailedQuery(
        queryId, query, fuzzy, this,
        [this, req = std::move(req), submitStart](Search::DetailedQueryResult res) mutable {
            if (!req.reply) return;
            const int totalResults = static_cast<int>(res.results.size());
            const auto [start, end] = computeCollectionSlice(totalResults, req.offset, req.limit);

            if (req.legacyShape) {
                QJsonArray resultsArr;
                for (int i = start; i < end; ++i) {
                    const Track track = Search::trackFromRecord(res.results.at(i).rec);
                    resultsArr.append(serializeTrack(track));
                }
                req.reply({{QStringLiteral("results"), resultsArr}});
                return;
            }

            const auto spansStart = std::chrono::steady_clock::now();
            const Search::SearchQuery parsed = req.includeSpans ? Search::SearchQuery::parse(req.query) : Search::SearchQuery{};
            QJsonArray resultsArr;
            for (int i = start; i < end; ++i) {
                const auto &scored = res.results.at(i);
                const Track track = Search::trackFromRecord(scored.rec);
                QJsonObject entry{
                    {QStringLiteral("score"), scored.score},
                    {QStringLiteral("track"), serializeTrack(track)},
                };
                if (req.includeSpans) {
                    entry.insert(QStringLiteral("spans"), computeResultSpans(track, parsed, req.fuzzy));
                }
                resultsArr.append(std::move(entry));
            }
            const auto spansEnd = std::chrono::steady_clock::now();
            const qint64 spansUs = std::chrono::duration_cast<std::chrono::microseconds>(spansEnd - spansStart).count();
            const qint64 totalUs = std::chrono::duration_cast<std::chrono::microseconds>(spansEnd - submitStart).count();

            req.reply({
                {QStringLiteral("query_id"), static_cast<qint64>(req.queryId)},
                {QStringLiteral("index_state"), searchIndexStateName()},
                {QStringLiteral("indexed_tracks"), res.indexedTracks},
                {QStringLiteral("total_matches"), res.totalMatches},
                {QStringLiteral("hidden_matches"), res.hiddenMatches},
                {QStringLiteral("offset"), start},
                {QStringLiteral("limit"), req.limit},
                {QStringLiteral("has_more"), end < totalResults},
                {QStringLiteral("timing_us"), QJsonObject{
                    {QStringLiteral("parse_us"), res.parseUs},
                    {QStringLiteral("match_us"), res.matchUs},
                    {QStringLiteral("spans_us"), spansUs},
                    {QStringLiteral("total_us"), totalUs},
                    {QStringLiteral("narrowing_cache_hit"), res.narrowingCacheHit},
                }},
                {QStringLiteral("results"), resultsArr},
            });
        });
}

QJsonObject RuntimeIpcV2::handleSearchStatus()
{
    (void)ensureSearchWorker();
    return {
        {QStringLiteral("index_state"), searchIndexStateName()},
        {QStringLiteral("indexed_tracks"), m_indexedTracks},
        {QStringLiteral("last_error"), m_searchLastError},
    };
}

QJsonObject RuntimeIpcV2::handleSearchRebuild()
{
    auto *worker = ensureSearchWorker();
    m_searchState = m_indexedTracks > 0 ? SearchIndexState::Refreshing : SearchIndexState::Loading;
    QMetaObject::invokeMethod(worker, &Search::SearchWorker::rebuildIndex, Qt::QueuedConnection);
    return {
        {QStringLiteral("rebuilding"), true},
        {QStringLiteral("index_state"), searchIndexStateName()},
        {QStringLiteral("indexed_tracks"), m_indexedTracks},
    };
}

// ============================================================================
// 3. Artwork
// ============================================================================

bool RuntimeIpcV2::localArtworkMissCurrent(const QString &key, const QString &directory, const QString &file) const
{
    return m_localArtworkMisses.contains(key) && m_artworkStore
        && m_artworkStore->localMissCurrent(QFile::encodeName(directory).toStdString(),
                                           QFile::encodeName(file).toStdString());
}

void RuntimeIpcV2::rememberLocalArtworkMiss(const QString &key)
{
    if (key.isEmpty()) return;
    if (m_localArtworkMisses.size() >= kMaxArtworkNegativeCacheEntries) {
        m_localArtworkMisses.clear();
    }
    m_localArtworkMisses.insert(key);
}

void RuntimeIpcV2::rememberExtensionArtworkMiss(const QString &key)
{
    if (key.isEmpty()) return;
    if (m_extensionArtworkMisses.size() >= kMaxArtworkNegativeCacheEntries) {
        m_extensionArtworkMisses.clear();
    }
    m_extensionArtworkMisses.insert(key);
}

void RuntimeIpcV2::publishArtworkUpdatedEvent(const QString &cacheKey, const QString &path, bool invalidated,
                                              const QString &contentId, int tier)
{
    QJsonObject extra{
        {QStringLiteral("cache_key"), cacheKey},
        {QStringLiteral("path"), path},
        {QStringLiteral("invalidated"), invalidated},
    };
    if (!contentId.isEmpty()) extra.insert(QStringLiteral("content_id"), contentId);
    if (tier > 0) extra.insert(QStringLiteral("tier"), tier);
    publishDomainEvent(QStringLiteral("artwork"), {QStringLiteral("artwork_updated")}, extra);
}

QJsonObject RuntimeIpcV2::buildArtworkMissReply(const QString &missStatus,
                                                bool isCurrentTrack, const QString &currentTrackIdentity)
{
    const bool matchesCurrentTrack = isCurrentTrack && m_core.m_player &&
        currentTrackIdentity == artworkKeyForTrack(m_core.m_player->currentTrack());
    if (matchesCurrentTrack && missStatus == QLatin1String("definitive_missing")) {
        m_currentArtworkPath.clear();
    }
    return {
        {QStringLiteral("hit"), false},
        {QStringLiteral("status"), missStatus},
        {QStringLiteral("key"), QString{}},
        {QStringLiteral("cache_key"), QString{}},
        {QStringLiteral("content_id"), QString{}},
        {QStringLiteral("tier"), 0},
        {QStringLiteral("width"), 0},
        {QStringLiteral("height"), 0},
        {QStringLiteral("mime"), QStringLiteral("image/jpeg")},
        {QStringLiteral("opaque"), true},
    };
}

QJsonObject RuntimeIpcV2::buildArtworkStoreReply(const muzaiten::artwork::ResolveResult &res,
                                                 const QString &delivery,
                                                 bool isCurrentTrack, const QString &currentTrackIdentity,
                                                 QString *cacheKeyOut, QString *pathOut)
{
    if (cacheKeyOut != nullptr) cacheKeyOut->clear();
    if (pathOut != nullptr) pathOut->clear();

    if (res.status != muzaiten::artwork::ResolveStatus::Ready || res.contentId.empty() || res.path.empty()) {
        const QString missStatus = (res.status == muzaiten::artwork::ResolveStatus::TransientMissing
                                    || res.status == muzaiten::artwork::ResolveStatus::Superseded)
            ? QStringLiteral("transient_missing")
            : QStringLiteral("definitive_missing");
        return buildArtworkMissReply(missStatus, isCurrentTrack, currentTrackIdentity);
    }

    const QString contentId = QString::fromStdString(res.contentId);
    const QString cacheKey = contentId + QLatin1Char('-') + QString::number(res.tier);
    const QString path = QFile::decodeName(QByteArray::fromStdString(res.path));
    const QString mime = (res.format == muzaiten::artwork::RenditionFormat::Png)
        ? QStringLiteral("image/png")
        : QStringLiteral("image/jpeg");

    if (cacheKeyOut != nullptr) *cacheKeyOut = cacheKey;
    if (pathOut != nullptr) *pathOut = path;

    const bool matchesCurrentTrack = isCurrentTrack && m_core.m_player &&
        currentTrackIdentity == artworkKeyForTrack(m_core.m_player->currentTrack());
    if (matchesCurrentTrack) {
        m_currentArtworkTrackIdentity = currentTrackIdentity;
        m_currentArtworkKey = cacheKey;
        m_currentArtworkPath = path;
    }

    QJsonObject out{
        {QStringLiteral("hit"), true},
        {QStringLiteral("status"), QStringLiteral("ready")},
        {QStringLiteral("key"), cacheKey},
        {QStringLiteral("cache_key"), cacheKey},
        {QStringLiteral("content_id"), contentId},
        {QStringLiteral("tier"), res.tier},
        {QStringLiteral("width"), res.width},
        {QStringLiteral("height"), res.height},
        {QStringLiteral("mime"), mime},
        {QStringLiteral("opaque"), res.opaque},
        {QStringLiteral("avg_rgb"), static_cast<qint64>(res.avgRgb)},
    };
    if (delivery == QLatin1String("base64")) {
        const QByteArray raw(reinterpret_cast<const char *>(res.bytes.data()),
                             static_cast<qsizetype>(res.bytes.size()));
        if (raw.isEmpty()) {
            return makeError(QStringLiteral("Failed to read cached artwork bytes"));
        }
        out.insert(QStringLiteral("bytes_b64"), QString::fromLatin1(raw.toBase64()));
    } else if (!path.isEmpty()) {
        out.insert(QStringLiteral("path"), path);
    } else if (delivery == QLatin1String("auto") && !res.bytes.empty()) {
        const QByteArray raw(reinterpret_cast<const char *>(res.bytes.data()),
                             static_cast<qsizetype>(res.bytes.size()));
        out.insert(QStringLiteral("bytes_b64"), QString::fromLatin1(raw.toBase64()));
    } else {
        return makeError(QStringLiteral("Failed to resolve artwork path"));
    }
    return out;
}

QJsonObject RuntimeIpcV2::buildArtworkStatusJson(const muzaiten::artwork::StoreStatus &st) const
{
    return {
        {QStringLiteral("persistent"), st.persistent},
        {QStringLiteral("budget_mode"), st.isFixedBudget ? QStringLiteral("fixed") : QStringLiteral("auto")},
        {QStringLiteral("effective_budget_bytes"), static_cast<qint64>(st.effectiveBudgetBytes)},
        {QStringLiteral("used_bytes"), static_cast<qint64>(st.usedBytes)},
        {QStringLiteral("entry_count"), static_cast<qint64>(st.entryCount)},
        {QStringLiteral("auto_ceiling_bytes"), static_cast<qint64>(st.autoCeilingBytes)},
        {QStringLiteral("fixed_budget_bytes"), static_cast<qint64>(st.fixedBudgetBytes)},
        // Backwards-compatible aliases for existing IPC clients & tests.
        {QStringLiteral("covers"), static_cast<qint64>(st.entryCount)},
        {QStringLiteral("payload_bytes"), static_cast<qint64>(st.usedBytes)},
        {QStringLiteral("disk_bytes"), static_cast<qint64>(st.diskBytes)},
        {QStringLiteral("budget_bytes"), static_cast<qint64>(st.effectiveBudgetBytes)},
        {QStringLiteral("user_budget_bytes"), static_cast<qint64>(st.fixedBudgetBytes)},
        {QStringLiteral("recommended_budget_bytes"), static_cast<qint64>(st.autoCeilingBytes)},
        {QStringLiteral("limited_by_free_space"), st.limitedByFreeSpace},
    };
}

QJsonObject RuntimeIpcV2::handleArtworkResolve(const QJsonObject &args)
{
    QString source = args.value(QStringLiteral("source")).toString().trimmed().toLower();
    const QString reqKey = args.value(QStringLiteral("key")).toString().trimmed();
    QString directory = args.value(QStringLiteral("directory")).toString();
    QString path = args.value(QStringLiteral("path")).toString();
    QString extensionId = args.value(QStringLiteral("extension_id")).toString();
    QString connectionId = args.value(QStringLiteral("connection_id")).toString();
    QString artworkRef = args.value(QStringLiteral("artwork_ref")).toString();
    QString sha256 = args.value(QStringLiteral("sha256")).toString();
    QString mediaUri = args.value(QStringLiteral("media_uri")).toString().trimmed();
    if (mediaUri.isEmpty()) {
        if (reqKey.startsWith(QLatin1String("muzaiten-ext:"))) mediaUri = reqKey;
        else if (path.startsWith(QLatin1String("muzaiten-ext:"))) mediaUri = path;
    }
    QString recordingId = args.value(QStringLiteral("recording_id")).toString().trimmed();
    QString releaseId = args.value(QStringLiteral("release_id")).toString().trimmed();
    QString listingId = args.value(QStringLiteral("listing_id")).toString().trimmed();
    const bool preferRelease = args.value(QStringLiteral("prefer_release")).toBool(true);
    const bool forceCheck = args.value(QStringLiteral("force_check")).toBool(false);
    const int requestedSize = parseClampedInt(args, QStringLiteral("size"), 256, 16, ArtworkSizing::kMaxCoverSize);
    QString delivery = args.value(QStringLiteral("delivery")).toString().trimmed().toLower();
    if (delivery.isEmpty()) delivery = QStringLiteral("path");
    if (delivery != QLatin1String("path") && delivery != QLatin1String("base64") && delivery != QLatin1String("auto")) {
        return makeError(QStringLiteral("artwork-resolve \"delivery\" must be path, base64, or auto"),
                         QStringLiteral("invalid-request"));
    }

    const bool isCoreKey = reqKey.startsWith(QLatin1String("core:"));
    if (isCoreKey) {
        const QString coreId = reqKey.mid(5).trimmed();
        if (recordingId.isEmpty() && coreId.startsWith(QLatin1String("recording_"))) recordingId = coreId;
        if (releaseId.isEmpty() && coreId.startsWith(QLatin1String("release_"))) releaseId = coreId;
    }

    bool isCurrentTrack = false;
    QString currentIdentity;
    QString subjectUri;
    QString mediaItem;
    QString subjectConnectionId;
    bool subjectConnectionKnown = false;
    bool subjectProvisional = args.value(QStringLiteral("provisional")).toBool()
        || args.value(QStringLiteral("ext_artwork_provisional")).toBool();
    bool metaCacheBlockedByPin = false;
    if (source == QLatin1String("current")) {
        isCurrentTrack = true;
        const Track cur = m_core.m_player ? m_core.m_player->currentTrack() : Track{};
        if (cur.path.isEmpty()) {
            return buildArtworkMissReply(QStringLiteral("definitive_missing"), false, {});
        }
        currentIdentity = artworkKeyForTrack(cur);
        if (cur.localCatalogue) {
            if (recordingId.isEmpty()) {
                recordingId = !cur.localCatalogue->canonicalRecording.isEmpty()
                    ? cur.localCatalogue->canonicalRecording
                    : cur.localCatalogue->recording;
            }
            if (releaseId.isEmpty()) releaseId = cur.localCatalogue->release;
        }
        listingId = cur.extensionListingId;
        if (cur.hasServiceSource()) {
            source = QStringLiteral("extension");
            if (mediaUri.isEmpty()) mediaUri = cur.path;
            if (const auto media = MediaRef::fromUri(cur.path)) {
                extensionId = media->extensionId;
                subjectUri = media->toUri();
                mediaItem = media->item;
            } else if (cur.extensionListing) {
                extensionId = cur.extensionListing->ownerExtension;
            }
            connectionId = cur.extensionConnectionId;
            artworkRef = cur.extensionArtworkRef;
            sha256 = cur.extensionArtworkSha256;
            subjectProvisional = cur.extensionArtworkProvisional;
            subjectConnectionId = (cur.isPublicExtensionListing() || cur.extensionArtworkPublicFallback)
                ? QString{}
                : cur.extensionConnectionId;
            subjectConnectionKnown = true;
        } else {
            source = QStringLiteral("local");
            path = cur.path;
            directory = !cur.parentDir.isEmpty() ? cur.parentDir : QFileInfo(cur.path).absolutePath();
        }
    } else if (source.isEmpty()) {
        if (isCoreKey) {
            source = QStringLiteral("core");
        } else {
            source = (!extensionId.isEmpty() || !artworkRef.isEmpty() || isExtensionMedia(mediaUri))
                ? QStringLiteral("extension")
                : QStringLiteral("local");
        }
    }

    const bool allowNowPlaying1024 = isCurrentTrack || args.value(QStringLiteral("now_playing")).toBool(false);
    const int tier = ArtworkSizing::canonicalTier(requestedSize, allowNowPlaying1024);
    const muzaiten::artwork::Priority priority = parseArtworkPriority(args, isCurrentTrack);
    const bool readBytes = (delivery == QLatin1String("base64"));

    if (artworkRef.isEmpty() && !mediaUri.isEmpty()
        && (source == QLatin1String("extension")
            || (source == QLatin1String("local") && mediaUri.startsWith(QLatin1String("muzaiten-ext:"))))) {
        if (const auto hint = m_core.lookupCachedExtensionArtwork(mediaUri, connectionId, &metaCacheBlockedByPin)) {
            source = QStringLiteral("extension");
            if (extensionId.isEmpty()) extensionId = hint->extensionId;
            artworkRef = hint->artworkRef;
            subjectProvisional = hint->provisional;
            subjectConnectionId = hint->isPublic
                ? QString{}
                : (!hint->connectionId.isEmpty() ? hint->connectionId : connectionId);
            subjectConnectionKnown = true;
            if (sha256.isEmpty() && !hint->artworkSha256.isEmpty()) sha256 = hint->artworkSha256;
            if (listingId.isEmpty() && !hint->listingId.isEmpty()) listingId = hint->listingId;
            if (recordingId.isEmpty() && !hint->recordingId.isEmpty()) recordingId = hint->recordingId;
            if (releaseId.isEmpty() && !hint->releaseId.isEmpty()) releaseId = hint->releaseId;
        }
    }
    if (source == QLatin1String("local") && directory.isEmpty() && path.isEmpty() && !mediaUri.isEmpty()) {
        if (const auto parsed = MediaRef::fromUri(mediaUri)) {
            source = QStringLiteral("extension");
            if (extensionId.isEmpty()) extensionId = parsed->extensionId;
            if (subjectUri.isEmpty()) subjectUri = parsed->toUri();
            if (mediaItem.isEmpty()) mediaItem = parsed->item;
        }
    }

    auto attachCoreHints = [](QJsonObject obj, const QString &pal, const QString &ph,
                              const QString &contentId = {}) -> QJsonObject {
        if (!pal.isEmpty()) obj.insert(QStringLiteral("palette"), pal);
        if (!ph.isEmpty()) obj.insert(QStringLiteral("placeholder"), ph);
        if (!contentId.isEmpty() && obj.value(QStringLiteral("content_id")).toString().isEmpty()) {
            obj.insert(QStringLiteral("content_id"), contentId);
        }
        return obj;
    };

    auto makeReadyFromProbe = [&](const muzaiten::artwork::ProbeResult &probe,
                                  const QString &pal, const QString &ph) -> QJsonObject {
        muzaiten::artwork::ResolveResult r;
        r.status = muzaiten::artwork::ResolveStatus::Ready;
        r.contentId = probe.contentId;
        r.tier = probe.tier;
        r.width = probe.tier;
        r.height = probe.tier;
        r.format = probe.format;
        r.opaque = probe.opaque;
        r.avgRgb = probe.avgRgb;
        r.path = probe.path;
        if (readBytes && !probe.path.empty()) {
            QFile f(QFile::decodeName(QByteArray::fromStdString(probe.path)));
            if (f.open(QIODevice::ReadOnly)) {
                const QByteArray raw = f.readAll();
                r.bytes.assign(reinterpret_cast<const std::uint8_t *>(raw.constData()),
                               reinterpret_cast<const std::uint8_t *>(raw.constData()) + raw.size());
            }
        }
        return attachCoreHints(buildArtworkStoreReply(r, delivery, isCurrentTrack, currentIdentity), pal, ph);
    };

    QString corePaletteHex;
    QString corePlaceholderHex;
    QString coreContentId;
    bool isCoreFallbackLocal = false;

    if (source == QLatin1String("core")
        || (source == QLatin1String("local") && directory.isEmpty() && path.isEmpty()
            && (!recordingId.isEmpty() || !releaseId.isEmpty()))) {
        if (recordingId.isEmpty() && releaseId.isEmpty()) {
            return buildArtworkMissReply(QStringLiteral("missing"), isCurrentTrack, currentIdentity);
        }
        const CoreArtworkLookup coreLookup = resolveArtworkViaCore(
            nullptr, recordingId, releaseId, preferRelease, tier, allowNowPlaying1024,
            /*hintsOnly=*/false, /*allowLowerTierFallback=*/true);
        corePaletteHex = coreLookup.paletteHex;
        corePlaceholderHex = coreLookup.placeholderHex;
        coreContentId = coreLookup.contentId;
        if (coreLookup.warmHit.hit) {
            const std::pair<std::string, int> touchPair{coreLookup.warmHit.contentId, coreLookup.warmHit.tier};
            ensureArtworkStore()->touchRenditions(
                std::span<const std::pair<std::string, int>>(&touchPair, 1), coreLookup.warmHitIsExtension);
            return makeReadyFromProbe(coreLookup.warmHit, corePaletteHex, corePlaceholderHex);
        }
        if (!coreLookup.fallbackLocalPath.isEmpty()) {
            source = QStringLiteral("local");
            path = coreLookup.fallbackLocalPath;
            directory = QFileInfo(path).absolutePath();
            isCoreFallbackLocal = true;
        } else {
            return attachCoreHints(
                buildArtworkMissReply(QStringLiteral("missing"), isCurrentTrack, currentIdentity),
                corePaletteHex, corePlaceholderHex, coreContentId);
        }
    }

    if (source == QLatin1String("local")) {
        if (directory.isEmpty() && !path.isEmpty()) {
            directory = QFileInfo(path).absolutePath();
        }
        if (directory.isEmpty() && path.isEmpty()) {
            return attachCoreHints(
                buildArtworkMissReply(QStringLiteral("definitive_missing"), false, {}),
                corePaletteHex, corePlaceholderHex);
        }
        QString negKey = localArtworkNegativeKey(directory, path, tier);
        if (!forceCheck) {
            // 1. Direct alias warm hit always wins over Core.
            const auto directProbe = ensureArtworkStore()->probeLocal(
                QFile::encodeName(directory).toStdString(),
                QFile::encodeName(path).toStdString(),
                tier, allowNowPlaying1024);
            if (directProbe.hit) {
                if (!isCoreFallbackLocal) reconcileLocalArtwork(directory, path, directProbe.contentId, tier);
                m_localArtworkMisses.remove(negKey);
                const std::pair<std::string, int> touchPair{directProbe.contentId, directProbe.tier};
                ensureArtworkStore()->touchRenditions(
                    std::span<const std::pair<std::string, int>>(&touchPair, 1), false);
                return makeReadyFromProbe(directProbe, corePaletteHex, corePlaceholderHex);
            }
            if (localArtworkMissCurrent(negKey, directory, path)) {
                // Local file was already confirmed missing: fall back to Core now.
                bool switchedToFallbackLocal = false;
                if (!isCoreFallbackLocal && (!recordingId.isEmpty() || !releaseId.isEmpty())) {
                    const CoreArtworkLookup coreLookup = resolveArtworkViaCore(
                        nullptr, recordingId, releaseId, preferRelease, tier, allowNowPlaying1024,
                        /*hintsOnly=*/false, /*allowLowerTierFallback=*/true);
                    if (!coreLookup.paletteHex.isEmpty()) corePaletteHex = coreLookup.paletteHex;
                    if (!coreLookup.placeholderHex.isEmpty()) corePlaceholderHex = coreLookup.placeholderHex;
                    if (!coreLookup.contentId.isEmpty()) coreContentId = coreLookup.contentId;
                    if (coreLookup.warmHit.hit) {
                        const std::pair<std::string, int> touchPair{coreLookup.warmHit.contentId, coreLookup.warmHit.tier};
                        ensureArtworkStore()->touchRenditions(
                            std::span<const std::pair<std::string, int>>(&touchPair, 1), coreLookup.warmHitIsExtension);
                        return makeReadyFromProbe(coreLookup.warmHit, corePaletteHex, corePlaceholderHex);
                    }
                    if (!coreLookup.fallbackLocalPath.isEmpty() && coreLookup.fallbackLocalPath != path) {
                        const QString fbDir = QFileInfo(coreLookup.fallbackLocalPath).absolutePath();
                        const QString fbNegKey = localArtworkNegativeKey(fbDir, coreLookup.fallbackLocalPath, tier);
                        if (!localArtworkMissCurrent(fbNegKey, fbDir, coreLookup.fallbackLocalPath)) {
                            path = coreLookup.fallbackLocalPath;
                            directory = fbDir;
                            negKey = fbNegKey;
                            isCoreFallbackLocal = true;
                            switchedToFallbackLocal = true;
                        }
                    }
                }
                if (!switchedToFallbackLocal) {
                    return attachCoreHints(
                        buildArtworkMissReply(QStringLiteral("definitive_missing"), isCurrentTrack, currentIdentity),
                        corePaletteHex, corePlaceholderHex, coreContentId);
                }
            } else if (!isCoreFallbackLocal && (!recordingId.isEmpty() || !releaseId.isEmpty())) {
                // Cold local file: decode its own art first; only fetch Core hints for metadata.
                const CoreArtworkLookup hints = resolveArtworkViaCore(
                    nullptr, recordingId, releaseId, preferRelease, tier, allowNowPlaying1024, /*hintsOnly=*/true);
                if (!hints.paletteHex.isEmpty()) corePaletteHex = hints.paletteHex;
                if (!hints.placeholderHex.isEmpty()) corePlaceholderHex = hints.placeholderHex;
            }
        } else {
            m_localArtworkMisses.remove(negKey);
        }
        const auto deferCat = isCurrentTrack
            ? IpcServer::DeferCategory::Interactive
            : IpcServer::DeferCategory::BulkArtwork;
        auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply(deferCat) : IpcServer::Reply{};
        if (!reply) {
            if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return {};
            return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
        }

        const QPointer<RuntimeIpcV2> guard(this);
        const quint64 generation = m_artworkGeneration;
        auto sharedReply = std::make_shared<IpcServer::Reply>(std::move(reply));
        const std::string dirStd = QFile::encodeName(directory).toStdString();
        const std::string pathStd = QFile::encodeName(path).toStdString();
        const std::string legacyDedupKey = muzaiten::artwork::ArtworkStore::localJobKey(dirStd, pathStd, tier);
        trackLegacyArtworkDedupKey(legacyDedupKey);
        ensureArtworkStore()->resolveLocalAsync(
            dirStd, pathStd,
            tier, allowNowPlaying1024, priority, forceCheck, readBytes,
            [guard, sharedReply, negKey, delivery, isCurrentTrack, currentIdentity, generation, legacyDedupKey,
             path, pathStd, recordingId, releaseId, preferRelease, tier, allowNowPlaying1024, priority,
             forceCheck, readBytes, isCoreFallbackLocal, corePaletteHex, corePlaceholderHex](
                muzaiten::artwork::ResolveResult res) mutable {
                if (!guard) return;
                QMetaObject::invokeMethod(
                    guard.data(),
                    [guard, sharedReply, negKey, delivery, isCurrentTrack, currentIdentity, generation, legacyDedupKey,
                     path, pathStd, recordingId, releaseId, preferRelease, tier, allowNowPlaying1024, priority,
                     forceCheck, readBytes, isCoreFallbackLocal, corePaletteHex, corePlaceholderHex,
                     res = std::move(res)]() mutable {
                        if (!guard) return;
                        guard->releaseLegacyArtworkDedupKey(legacyDedupKey);
                        if (guard->m_shuttingDown || !*sharedReply) return;
                        if (res.status == muzaiten::artwork::ResolveStatus::Ready) {
                            guard->m_localArtworkMisses.remove(negKey);
                            QString cacheKey;
                            QString materializedPath;
                            QJsonObject payload = guard->buildArtworkStoreReply(
                                res, delivery, isCurrentTrack, currentIdentity, &cacheKey, &materializedPath);
                            if (!corePaletteHex.isEmpty()) payload.insert(QStringLiteral("palette"), corePaletteHex);
                            if (!corePlaceholderHex.isEmpty()) payload.insert(QStringLiteral("placeholder"), corePlaceholderHex);
                            (*sharedReply)(payload);
                            if (!payload.contains(QStringLiteral("error")) && res.newlyMaterialized) {
                                guard->publishArtworkUpdatedEvent(
                                    cacheKey, materializedPath, /*invalidated=*/false,
                                    QString::fromStdString(res.contentId), res.tier);
                            }
                            if (generation == guard->m_artworkGeneration && !isCoreFallbackLocal)
                                guard->reconcileLocalArtwork({}, path, res.contentId, tier, &res);
                            return;
                        }
                        const bool definitive = (res.status == muzaiten::artwork::ResolveStatus::DefinitiveMissing);
                        if (definitive && generation == guard->m_artworkGeneration) {
                            guard->rememberLocalArtworkMiss(negKey);
                        }
                        QString pal = corePaletteHex;
                        QString ph = corePlaceholderHex;
                        QString fallbackContentId;
                        if (definitive && !isCoreFallbackLocal
                            && (!recordingId.isEmpty() || !releaseId.isEmpty())) {
                            const CoreArtworkLookup coreLookup = guard->resolveArtworkViaCore(
                                nullptr, recordingId, releaseId, preferRelease, tier, allowNowPlaying1024,
                                /*hintsOnly=*/false, /*allowLowerTierFallback=*/true);
                            if (!coreLookup.paletteHex.isEmpty()) pal = coreLookup.paletteHex;
                            if (!coreLookup.placeholderHex.isEmpty()) ph = coreLookup.placeholderHex;
                            if (!coreLookup.contentId.isEmpty()) fallbackContentId = coreLookup.contentId;
                            if (coreLookup.warmHit.hit) {
                                const std::pair<std::string, int> touchPair{
                                    coreLookup.warmHit.contentId, coreLookup.warmHit.tier};
                                guard->ensureArtworkStore()->touchRenditions(
                                    std::span<const std::pair<std::string, int>>(&touchPair, 1),
                                    coreLookup.warmHitIsExtension);
                                muzaiten::artwork::ResolveResult r;
                                r.status = muzaiten::artwork::ResolveStatus::Ready;
                                r.contentId = coreLookup.warmHit.contentId;
                                r.tier = coreLookup.warmHit.tier;
                                r.width = coreLookup.warmHit.tier;
                                r.height = coreLookup.warmHit.tier;
                                r.format = coreLookup.warmHit.format;
                                r.opaque = coreLookup.warmHit.opaque;
                                r.avgRgb = coreLookup.warmHit.avgRgb;
                                r.path = coreLookup.warmHit.path;
                                if (readBytes && !r.path.empty()) {
                                    QFile f(QFile::decodeName(QByteArray::fromStdString(r.path)));
                                    if (f.open(QIODevice::ReadOnly)) {
                                        const QByteArray raw = f.readAll();
                                        r.bytes.assign(reinterpret_cast<const std::uint8_t *>(raw.constData()),
                                                       reinterpret_cast<const std::uint8_t *>(raw.constData()) + raw.size());
                                    }
                                }
                                QJsonObject payload = guard->buildArtworkStoreReply(
                                    r, delivery, isCurrentTrack, currentIdentity);
                                if (!pal.isEmpty()) payload.insert(QStringLiteral("palette"), pal);
                                if (!ph.isEmpty()) payload.insert(QStringLiteral("placeholder"), ph);
                                (*sharedReply)(payload);
                                return;
                            }
                            if (!coreLookup.fallbackLocalPath.isEmpty() && coreLookup.fallbackLocalPath != path) {
                                const QString fbDir = QFileInfo(coreLookup.fallbackLocalPath).absolutePath();
                                const QString fbNegKey = localArtworkNegativeKey(
                                    fbDir, coreLookup.fallbackLocalPath, tier);
                                if (!guard->localArtworkMissCurrent(fbNegKey, fbDir, coreLookup.fallbackLocalPath)) {
                                    const std::string fbDirStd = QFile::encodeName(fbDir).toStdString();
                                    const std::string fbPathStd = QFile::encodeName(coreLookup.fallbackLocalPath).toStdString();
                                    const std::string fbDedupKey = muzaiten::artwork::ArtworkStore::localJobKey(
                                        fbDirStd, fbPathStd, tier);
                                    guard->trackLegacyArtworkDedupKey(fbDedupKey);
                                    guard->ensureArtworkStore()->resolveLocalAsync(
                                        fbDirStd, fbPathStd,
                                        tier, allowNowPlaying1024, priority, /*forceCheck=*/false, readBytes,
                                        [guard, sharedReply, fbNegKey, delivery, isCurrentTrack, currentIdentity,
                                         generation, fbDedupKey, pal, ph](muzaiten::artwork::ResolveResult fbRes) mutable {
                                            if (!guard) return;
                                            QMetaObject::invokeMethod(
                                                guard.data(),
                                                [guard, sharedReply, fbNegKey, delivery, isCurrentTrack, currentIdentity,
                                                 generation, fbDedupKey, pal, ph,
                                                 fbRes = std::move(fbRes)]() mutable {
                                                    if (!guard) return;
                                                    guard->releaseLegacyArtworkDedupKey(fbDedupKey);
                                                    if (guard->m_shuttingDown || !*sharedReply) return;
                                                    if (fbRes.status == muzaiten::artwork::ResolveStatus::Ready) {
                                                        guard->m_localArtworkMisses.remove(fbNegKey);
                                                        QJsonObject payload = guard->buildArtworkStoreReply(
                                                            fbRes, delivery, isCurrentTrack, currentIdentity);
                                                        if (!pal.isEmpty()) payload.insert(QStringLiteral("palette"), pal);
                                                        if (!ph.isEmpty()) payload.insert(QStringLiteral("placeholder"), ph);
                                                        (*sharedReply)(payload);
                                                        return;
                                                    }
                                                    if (fbRes.status == muzaiten::artwork::ResolveStatus::DefinitiveMissing
                                                        && generation == guard->m_artworkGeneration) {
                                                        guard->rememberLocalArtworkMiss(fbNegKey);
                                                    }
                                                    QJsonObject missPayload = guard->buildArtworkMissReply(
                                                        QStringLiteral("definitive_missing"),
                                                        isCurrentTrack && generation == guard->m_artworkGeneration,
                                                        currentIdentity);
                                                    if (!pal.isEmpty()) missPayload.insert(QStringLiteral("palette"), pal);
                                                    if (!ph.isEmpty()) missPayload.insert(QStringLiteral("placeholder"), ph);
                                                    (*sharedReply)(missPayload);
                                                },
                                                Qt::QueuedConnection);
                                        });
                                    return;
                                }
                            }
                        }
                        const QString missStatus = definitive
                            ? QStringLiteral("definitive_missing")
                            : QStringLiteral("transient_missing");
                        QJsonObject missPayload = guard->buildArtworkMissReply(
                            missStatus, isCurrentTrack && generation == guard->m_artworkGeneration, currentIdentity);
                        if (!pal.isEmpty()) missPayload.insert(QStringLiteral("palette"), pal);
                        if (!ph.isEmpty()) missPayload.insert(QStringLiteral("placeholder"), ph);
                        if (!fallbackContentId.isEmpty()) missPayload.insert(QStringLiteral("content_id"), fallbackContentId);
                        (*sharedReply)(missPayload);
                    },
                    Qt::QueuedConnection);
            });
        return {};
    }

    if (source == QLatin1String("extension")) {
        const QUuid routeId = QUuid::fromString(args.value(QStringLiteral("route_id")).toString());
        const QUuid artworkHandle = QUuid::fromString(args.value(QStringLiteral("artwork_handle")).toString());
        const bool hasExplicitDetail = args.contains(QStringLiteral("detail"));
        const bool explicitDetail = args.value(QStringLiteral("detail")).toBool(false);
        const quint64 explicitSerial = args.contains(QStringLiteral("serial"))
            ? static_cast<quint64>(std::max<qint64>(0, args.value(QStringLiteral("serial")).toInteger(0)))
            : 0;

        QUuid matchedRouteId;
        QUuid matchedHandle;
        quint64 matchedSerial = 0;
        bool matchedDetail = false;

        if (args.contains(QStringLiteral("artwork_handle"))) {
            const auto route = m_catalogueRoutes.constFind(routeId);
            const auto stale = [&] {
                return buildArtworkMissReply(QStringLiteral("transient_missing"), isCurrentTrack, currentIdentity);
            };
            if (route == m_catalogueRoutes.cend() || !m_core.m_ipc || !route->lastSession
                || route->clientId != m_core.m_ipc->currentIpcClientId()) return stale();
            const auto *found = hasExplicitDetail && !explicitDetail ? nullptr : route->artwork(artworkHandle, true);
            matchedDetail = found != nullptr;
            if (!found && (!hasExplicitDetail || !explicitDetail)) found = route->artwork(artworkHandle, false);
            matchedSerial = matchedDetail ? route->lastDetailSerial : route->lastPageSerial;
            if (!found || !matchedSerial || (explicitSerial && explicitSerial != matchedSerial)) return stale();
            matchedRouteId = routeId;
            matchedHandle = artworkHandle;
            extensionId = route->extensionId;
            connectionId = route->lastSession->connection.id;
            artworkRef = found->ref;
            sha256 = found->sha256 ? QString::fromLatin1(found->sha256->toHex()) : QString{};
            const auto meta = route->artworkMeta(artworkHandle, matchedDetail);
            subjectUri = meta.subjectUri;
            mediaItem = meta.mediaItem;
            subjectConnectionId = meta.subjectConnectionId;
            subjectConnectionKnown = true;
            subjectProvisional = meta.subjectProvisional;
        } else if (!mediaUri.isEmpty()) {
            if (const auto parsed = MediaRef::fromUri(mediaUri)) {
                if (extensionId.isEmpty()) extensionId = parsed->extensionId;
                if (subjectUri.isEmpty()) subjectUri = parsed->toUri();
                if (mediaItem.isEmpty()) mediaItem = parsed->item;
            }
        }
        if (!subjectConnectionKnown) {
            subjectConnectionId = connectionId;
        }

        if (m_artworkVersions.size() >= 256) {
            m_artworkVersions.removeIf([](auto it) { return it.value().expired(); });
        }
        const auto version = artworkVersion(extensionId, subjectConnectionId, subjectUri,
                                            artworkRef, sha256, subjectProvisional, forceCheck);
        const bool hasLiveCatalogueHandle = !matchedRouteId.isNull() && !matchedHandle.isNull() && matchedSerial > 0;
        const bool canFetchByRefOrItem = m_core.m_extensions != nullptr
            && !extensionId.isEmpty()
            && (!artworkRef.isEmpty() || (!mediaItem.isEmpty() && !metaCacheBlockedByPin))
            && m_core.m_extensions->canFetchTrackArtwork(extensionId, connectionId);
        const bool extFetchable = hasLiveCatalogueHandle || canFetchByRefOrItem;

        if (!forceCheck && !extensionId.isEmpty()) {
            const auto request = coverRequest(extensionId, subjectConnectionId, subjectUri,
                                              artworkRef, sha256, subjectProvisional);
            auto *store = ensureArtworkStore();
            const auto choice = store->selectExtension(request, tier, allowNowPlaying1024);
            if (choice.probe.hit && (!choice.needsValidation || !extFetchable)) {
                store->backfillExtension(request, choice);
                const auto &probe = choice.probe;
                const std::pair<std::string, int> touch{probe.contentId, probe.tier};
                store->touchRenditions(std::span<const std::pair<std::string, int>>(&touch, 1), true);
                reconcileExtensionArtwork(subjectUri, subjectConnectionId, probe.contentId);
                if (hasLiveCatalogueHandle && !probe.provisional && !subjectProvisional) {
                    ArtworkSyncItem item;
                    item.routeId = matchedRouteId;
                    item.artworkHandle = matchedHandle;
                    item.catalogueSerial = matchedSerial;
                    item.catalogueDetail = matchedDetail;
                    item.tier = probe.tier;
                    item.priority = priority;
                    item.extensionId = extensionId;
                    item.connectionId = connectionId;
                    item.subjectUri = subjectUri;
                    item.subjectConnectionId = subjectConnectionId;
                    item.artworkRef = artworkRef;
                    item.version = version;
                    recoverArtworkOriginal(item, probe);
                }
                return makeReadyFromProbe(probe, corePaletteHex, corePlaceholderHex);
            }
        }
        if ((!forceCheck || !extFetchable) && (!recordingId.isEmpty() || !releaseId.isEmpty())) {
            const CoreArtworkLookup coreLookup = resolveArtworkViaCore(
                nullptr, recordingId, releaseId, preferRelease, tier, allowNowPlaying1024,
                /*hintsOnly=*/false, /*allowLowerTierFallback=*/!extFetchable);
            corePaletteHex = coreLookup.paletteHex;
            corePlaceholderHex = coreLookup.placeholderHex;
            coreContentId = coreLookup.contentId;
            if (coreLookup.warmHit.hit) {
                const std::pair<std::string, int> touchPair{coreLookup.warmHit.contentId, coreLookup.warmHit.tier};
                ensureArtworkStore()->touchRenditions(
                    std::span<const std::pair<std::string, int>>(&touchPair, 1), coreLookup.warmHitIsExtension);
                return makeReadyFromProbe(coreLookup.warmHit, corePaletteHex, corePlaceholderHex);
            }
        }

        if (extensionId.isEmpty() || (artworkRef.isEmpty() && mediaItem.isEmpty())) {
            return attachCoreHints(
                buildArtworkMissReply(QStringLiteral("definitive_missing"), isCurrentTrack, currentIdentity),
                corePaletteHex, corePlaceholderHex, coreContentId);
        }
        if (m_core.m_extensions == nullptr || (artworkRef.isEmpty() && !extFetchable)) {
            return attachCoreHints(
                buildArtworkMissReply(QStringLiteral("transient_missing"), false, {}),
                corePaletteHex, corePlaceholderHex, coreContentId);
        }
        const QString effectiveNegRef = !artworkRef.isEmpty()
            ? artworkRef
            : (QStringLiteral("item:") + mediaItem);
        const QString negKey = extensionArtworkNegativeKey(extensionId, connectionId, effectiveNegRef, sha256, tier);
        if (forceCheck) {
            m_extensionArtworkMisses.remove(negKey);
        } else if (m_extensionArtworkMisses.contains(negKey)) {
            return attachCoreHints(
                buildArtworkMissReply(QStringLiteral("definitive_missing"), isCurrentTrack, currentIdentity),
                corePaletteHex, corePlaceholderHex, coreContentId);
        }
        const auto deferCat = isCurrentTrack
            ? IpcServer::DeferCategory::Interactive
            : IpcServer::DeferCategory::BulkArtwork;
        auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply(deferCat) : IpcServer::Reply{};
        if (!reply) {
            if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return {};
            return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
        }
        PendingExtensionArtworkRequest req{
            extensionId, connectionId, artworkRef, sha256,
            matchedRouteId, matchedHandle, matchedSerial, matchedDetail,
            tier, allowNowPlaying1024, priority, negKey,
            delivery, forceCheck, isCurrentTrack, currentIdentity, std::move(reply),
            0, {}, recordingId, releaseId, listingId, corePaletteHex, corePlaceholderHex,
            subjectUri, mediaItem, subjectConnectionId, subjectProvisional,
        };
        req.version = version;
        req.epoch = m_artworkEvidenceEpoch;
        req.transport = artworkTransport(extensionId);
        req.requestedRef = artworkRef;
        req.requestedProvisional = subjectProvisional;
        resolveExtensionArtworkViaCatalogueOrHelper(std::move(req));
        return {};
    }

    return makeError(QStringLiteral("artwork-resolve \"source\" must be local, extension, current, or core"),
                     QStringLiteral("invalid-request"));
}

const ExtensionCatalogue::Item *RuntimeIpcV2::CatalogueRouteState::artworkItem(const QUuid &handle, bool detail) const
{
    const auto &result = detail ? lastDetailResult : lastPageResult;
    if (!result || handle.isNull()) return nullptr;
    const auto matches = [&](const ExtensionCatalogue::Item &item) {
        return item.artwork && item.artwork->handle == handle;
    };
    if (const auto *root = std::get_if<ExtensionCatalogue::Item>(&result->content); root && matches(*root))
        return root;
    const auto &items = detail ? result->detailItems : std::get<ExtensionCatalogue::Page>(result->content).items;
    const auto match = std::ranges::find_if(items, matches);
    return match == items.cend() ? nullptr : &*match;
}

const ExtensionCatalogue::Artwork *RuntimeIpcV2::CatalogueRouteState::artwork(const QUuid &handle, bool detail) const
{
    const auto *item = artworkItem(handle, detail);
    return item && item->artwork ? &*item->artwork : nullptr;
}

void RuntimeIpcV2::CatalogueRouteState::rebuildArtworkMeta(bool detail)
{
    auto &map = detail ? detailArtworkMeta : pageArtworkMeta;
    map.clear();
    const auto &result = detail ? lastDetailResult : lastPageResult;
    if (!result) return;
    const QString extId = !result->session.extension.isEmpty() ? result->session.extension : extensionId;
    const QString sessionConnId = result->session.connection.id;
    const auto recordItem = [&](const ExtensionCatalogue::Item &item) {
        if (!item.artwork || item.artwork->handle.isNull()) return;
        CatalogueArtworkMeta meta;
        meta.subjectProvisional = item.artwork->provisional;
        if (item.isTrackLike() && !item.isBatchWrapper()) {
            const QString bareItem = (item.listing && !item.listing->source.ref.key.isEmpty())
                ? item.listing->source.ref.key
                : item.source.ref.key;
            if (!bareItem.isEmpty()) {
                const QString uri = MediaRef{extId, bareItem}.toUri();
                if (!uri.isEmpty()) {
                    meta.subjectUri = uri;
                    meta.mediaItem = bareItem;
                }
            }
        }
        const bool isPublic = item.source.reportedScope == ExtensionCatalogue::ReportedScope::Public
            && (!item.listing || item.listing->source.reportedScope == ExtensionCatalogue::ReportedScope::Public);
        meta.subjectConnectionId = isPublic ? QString{} : sessionConnId;
        map.insert(item.artwork->handle, std::move(meta));
    };
    if (const auto *root = std::get_if<ExtensionCatalogue::Item>(&result->content)) {
        recordItem(*root);
    }
    const auto &items = detail ? result->detailItems : std::get<ExtensionCatalogue::Page>(result->content).items;
    for (const auto &item : items) recordItem(item);
}

RuntimeIpcV2::CatalogueRouteState::CatalogueArtworkMeta
RuntimeIpcV2::CatalogueRouteState::artworkMeta(const QUuid &handle, bool detail) const
{
    if (handle.isNull()) return {};
    const auto &map = detail ? detailArtworkMeta : pageArtworkMeta;
    if (const auto it = map.constFind(handle); it != map.cend()) {
        return it.value();
    }
    const auto *item = artworkItem(handle, detail);
    if (!item || !item->artwork) return {};
    const auto &result = detail ? lastDetailResult : lastPageResult;
    const QString extId = (result && !result->session.extension.isEmpty()) ? result->session.extension : extensionId;
    const QString sessionConnId = result ? result->session.connection.id : QString{};
    CatalogueArtworkMeta meta;
    meta.subjectProvisional = item->artwork->provisional;
    if (item->isTrackLike() && !item->isBatchWrapper()) {
        const QString bareItem = (item->listing && !item->listing->source.ref.key.isEmpty())
            ? item->listing->source.ref.key
            : item->source.ref.key;
        if (!bareItem.isEmpty()) {
            const QString uri = MediaRef{extId, bareItem}.toUri();
            if (!uri.isEmpty()) {
                meta.subjectUri = uri;
                meta.mediaItem = bareItem;
            }
        }
    }
    const bool isPublic = item->source.reportedScope == ExtensionCatalogue::ReportedScope::Public
        && (!item->listing || item->listing->source.reportedScope == ExtensionCatalogue::ReportedScope::Public);
    meta.subjectConnectionId = isPublic ? QString{} : sessionConnId;
    return meta;
}

RuntimeIpcV2::Version RuntimeIpcV2::artworkVersion(
    const QString &extension, const QString &owner, const QString &subject,
    const QString &ref, const QString &sha, bool provisional, bool force)
{
    if (extension.isEmpty() || (subject.isEmpty() && ref.isEmpty())) return {};
    // Keep only live requests, including outstanding legacy resolve callbacks.
    auto &weak = m_artworkVersions[{extension, owner, subject, subject.isEmpty() ? ref : QString{}}];
    const auto previous = weak.lock();
    const bool same = previous && previous->ref == ref && previous->sha == sha
        && previous->provisional == provisional;
    if (!force && same) return previous;
    auto version = std::make_shared<ArtworkVersion>(ref, sha, provisional);
    if (previous) {
        previous->current = false;
        if (same) version->withdrawn = previous->withdrawn;
        else version->withdrawn.emplace(previous->ref, previous->sha, previous->provisional);
    }
    weak = version;
    return version;
}

QString RuntimeIpcV2::artworkTransport(const QString &extension) const
{
    if (const auto routing = m_core.serviceRouting()) {
        if (const auto entry = routing->extension(extension)) return entry->activeConnectionId;
    }
    return {};
}

bool RuntimeIpcV2::artworkConsumerCurrent(quint64 clientId, const ArtworkSyncItem &item) const
{
    if (item.isCurrentTrack && (!m_core.m_player
        || artworkKeyForTrack(m_core.m_player->currentTrack()) != item.currentTrackIdentity)) return false;
    if (item.source != QLatin1String("extension")) return true;
    if ((item.version && !item.version->current) || item.transport != artworkTransport(item.extensionId)) return false;
    if (item.routeId.isNull()) return true;
    const auto route = m_catalogueRoutes.constFind(item.routeId);
    if (route == m_catalogueRoutes.cend() || route->clientId != clientId || !route->lastSession
        || route->extensionId != item.extensionId || route->lastSession->connection.id != item.connectionId
        || !m_core.m_extensions || !m_core.m_extensions->hasCatalogueRoute(item.routeId)) return false;
    const auto *art = route->artwork(item.artworkHandle, item.catalogueDetail);
    if (!art || art->ref != item.artworkRef) return false;
    const auto meta = route->artworkMeta(item.artworkHandle, item.catalogueDetail);
    return meta.subjectConnectionId == item.subjectConnectionId && meta.subjectUri == item.subjectUri
        && meta.subjectProvisional == item.subjectProvisional;
}

bool RuntimeIpcV2::checkArtworkRequest(PendingExtensionArtworkRequest &req)
{
    if (req.flight && !req.flight->wanted) return false;
    if (req.flight) {
        bool live = false;
        for (auto client = m_artworkSyncClients.cbegin(); client != m_artworkSyncClients.cend() && !live; ++client) {
            live = std::ranges::any_of(client->desired, [&](const auto &entry) {
                return entry.flight == req.flight && artworkConsumerCurrent(client.key(), entry.item);
            });
        }
        if (!live) {
            req.reply(buildArtworkMissReply(QStringLiteral("superseded"), false, {}));
            return false;
        }
    }
    if (req.epoch != m_artworkEvidenceEpoch || (req.version && !req.version->current)
        || req.transport != artworkTransport(req.extensionId)
        || (req.isCurrentTrack && (!m_core.m_player
            || req.currentTrackIdentity != artworkKeyForTrack(m_core.m_player->currentTrack())))) {
        if (req.reply) req.reply(buildArtworkMissReply(QStringLiteral("superseded"), false, {}));
        return false;
    }
    return refreshCatalogueArtwork(req);
}

bool RuntimeIpcV2::refreshCatalogueArtwork(PendingExtensionArtworkRequest &req)
{
    if (req.routeId.isNull()) return true;
    const auto route = m_catalogueRoutes.constFind(req.routeId);
    const auto *art = route == m_catalogueRoutes.cend() ? nullptr
        : route->artwork(req.artworkHandle, req.catalogueDetail);
    if (art && route->lastSession && m_core.m_extensions
        && route->extensionId == req.extensionId && route->lastSession->connection.id == req.connectionId
        && m_core.m_extensions->hasCatalogueRoute(req.routeId) && art->ref == req.requestedRef) {
        req.catalogueSerial = req.catalogueDetail ? route->lastDetailSerial : route->lastPageSerial;
        return true;
    }
    if (req.reply) req.reply(buildArtworkMissReply(QStringLiteral("transient_missing"), false, {}));
    return false;
}

void RuntimeIpcV2::resolveExtensionArtworkViaCatalogueOrHelper(PendingExtensionArtworkRequest req)
{
    if (!m_shuttingDown && m_core.m_extensions != nullptr
        && !req.routeId.isNull() && !req.artworkHandle.isNull()
        && req.catalogueSerial > 0
        && m_catalogueRoutes.contains(req.routeId)
        && m_core.m_extensions->hasCatalogueRoute(req.routeId)) {
        m_queuedCatalogueArtwork.push_back(std::move(req));
        pumpQueuedCatalogueArtwork();
        return;
    }
    resolveExtensionArtworkViaHelper(std::move(req));
}

void RuntimeIpcV2::pumpQueuedCatalogueArtwork()
{
    if (m_shuttingDown || m_core.m_extensions == nullptr) return;
    constexpr int bulkLimit = std::max(1, ExtensionArtwork::maxPending - ExtensionArtwork::reservedPrioritySlots);
    std::stable_sort(m_queuedCatalogueArtwork.begin(), m_queuedCatalogueArtwork.end(),
                     [](const auto &a, const auto &b) { return a.priority < b.priority; });
    qsizetype idx = 0;
    while (idx < m_queuedCatalogueArtwork.size()
           && m_activeCatalogueArtwork.size() < ExtensionArtwork::maxPending) {
        const bool isPrefetch = (m_queuedCatalogueArtwork.at(idx).priority == muzaiten::artwork::Priority::Prefetch);
        if (isPrefetch && m_activeCatalogueArtwork.size() >= bulkLimit) {
            ++idx;
            continue;
        }
        PendingExtensionArtworkRequest req = std::move(m_queuedCatalogueArtwork[idx]);
        m_queuedCatalogueArtwork.removeAt(idx);
        if (!checkArtworkRequest(req)) continue;
        markArtworkDispatch(req.flight);
        const quint64 token = m_nextArtworkToken++;
        ExtensionArtwork::RouteRequest routeReq{
            req.routeId,
            req.artworkHandle,
            req.catalogueSerial,
            token,
            req.catalogueDetail,
            ExtensionArtwork::Size::Detail,
            std::nullopt,
            req.tier,
        };
        m_activeCatalogueArtwork.insert(token, std::move(req));
        m_core.m_extensions->requestCatalogueArtwork(std::move(routeReq));
    }
}

void RuntimeIpcV2::failCatalogueArtworkForRoute(const QUuid &routeId)
{
    if (routeId.isNull()) return;
    // If the dispatching route closes, unaffected peers retry on their own route.
    const auto retire = [&](PendingExtensionArtworkRequest &req) {
        if (req.flight) {
            for (auto &client : m_artworkSyncClients) {
                for (auto &entry : client.desired) {
                    if (entry.flight != req.flight || entry.item.routeId == routeId) continue;
                    entry.flight.reset();
                    entry.admitted = false;
                    entry.dispatchUs = 0;
                }
            }
        }
        if (req.reply) req.reply(buildArtworkMissReply(QStringLiteral("transient_missing"), false, {}));
    };
    QVector<PendingExtensionArtworkRequest> remaining;
    remaining.reserve(m_queuedCatalogueArtwork.size());
    for (auto &req : m_queuedCatalogueArtwork) {
        if (req.routeId == routeId) {
            retire(req);
        } else {
            remaining.push_back(std::move(req));
        }
    }
    m_queuedCatalogueArtwork = std::move(remaining);

    for (auto it = m_activeCatalogueArtwork.begin(); it != m_activeCatalogueArtwork.end(); ) {
        if (it.value().routeId == routeId) {
            auto req = std::move(it.value());
            it = m_activeCatalogueArtwork.erase(it);
            retire(req);
        } else {
            ++it;
        }
    }
    if (!m_queuedCatalogueArtwork.isEmpty()) {
        QTimer::singleShot(0, this, &RuntimeIpcV2::pumpQueuedCatalogueArtwork);
    }
}

void RuntimeIpcV2::ingestExtensionArtworkBytes(PendingExtensionArtworkRequest req,
                                               std::vector<std::uint8_t> encodedBytes,
                                               const QString &verifiedSha256Hex)
{
    if (m_shuttingDown || !req.reply) return;
    if (encodedBytes.empty()) {
        req.reply(buildArtworkMissReply(QStringLiteral("transient_missing"), false, {}));
        return;
    }

    const QPointer<RuntimeIpcV2> guard(this);
    const bool readBytes = (req.delivery == QLatin1String("base64"));
    auto sharedReq = std::make_shared<PendingExtensionArtworkRequest>(std::move(req));
    const std::string shaStd = verifiedSha256Hex.toUtf8().toStdString();
    const std::string ingestDedupKey = muzaiten::artwork::ArtworkStore::extensionIngestJobKey(shaStd, sharedReq->tier);
    const bool trackLegacy = (sharedReq->syncClientId == 0 && !ingestDedupKey.empty());
    if (trackLegacy) {
        trackLegacyArtworkDedupKey(ingestDedupKey);
    } else if (sharedReq->flight) {
        sharedReq->flight->ingestDedupKey = ingestDedupKey;
    }
    const auto rawForSigning = retainArtworkOriginal(*sharedReq, encodedBytes);
    const qint64 encodedSize = static_cast<qint64>(encodedBytes.size());
    const muzaiten::artwork::JobId ingestJobId = ensureArtworkStore()->ingestExtensionBytesAsync(
        // The worker may finish after its consumer has gone. Stage bytes only.
        {}, {}, {}, std::move(encodedBytes),
        shaStd,
        sharedReq->tier, sharedReq->allowNowPlaying1024, sharedReq->priority, readBytes,
        [guard, sharedReq, trackLegacy, ingestDedupKey, rawForSigning, encodedSize](muzaiten::artwork::ResolveResult res) mutable {
            if (!guard) return;
            QMetaObject::invokeMethod(
                guard.data(),
                [guard, sharedReq, trackLegacy, ingestDedupKey, rawForSigning, encodedSize, res = std::move(res)]() mutable {
                    if (!guard) return;
                    if (trackLegacy) guard->releaseLegacyArtworkDedupKey(ingestDedupKey);
                    if (guard->m_shuttingDown || !sharedReq->reply || !guard->checkArtworkRequest(*sharedReq)) return;
                    if (res.status == muzaiten::artwork::ResolveStatus::Ready) {
                        auto &accepted = *sharedReq;
                        if (accepted.version && accepted.version->publishedTier > accepted.tier) {
                            accepted.reply(guard->buildArtworkMissReply(QStringLiteral("superseded"), false, {}));
                            return;
                        }
                        if (accepted.version) accepted.version->publishedTier = accepted.tier;
                        guard->m_extensionArtworkMisses.remove(accepted.negativeCacheKey);
                        guard->ensureArtworkStore()->publishExtension(
                            {accepted.extensionId.toStdString(), accepted.subjectConnectionId.toStdString(),
                             accepted.subjectUri.toStdString(), accepted.artworkRef.toStdString(), {}, accepted.subjectProvisional},
                            res.contentId, std::clamp(accepted.tier, 256, 1200), accepted.forceCheck);
                        if (!accepted.subjectUri.isEmpty() && !accepted.artworkRef.isEmpty()
                            && (accepted.artworkRef != accepted.requestedRef || accepted.subjectProvisional != accepted.requestedProvisional)) {
                            guard->m_core.healExtensionTrackArtworkRef(
                                accepted.subjectUri, accepted.extensionId, accepted.subjectConnectionId, accepted.artworkRef,
                                {}, accepted.subjectProvisional, accepted.requestedRef, accepted.subjectConnectionId.isEmpty());
                        }
                        if (guard->m_telemetry.enabled()) {
                            muzaiten::runtime::ArtworkTelemetryEvent ev;
                            ev.event = QStringLiteral("ingest");
                            ev.subjectKey = !sharedReq->syncKey.isEmpty()
                                ? sharedReq->syncKey
                                : sharedReq->artworkRef;
                            ev.verdict = QStringLiteral("ready");
                            ev.reasonCode = QStringLiteral("ready_direct_ext_alias");
                            ev.source = QStringLiteral("extension");
                            ev.extensionId = sharedReq->extensionId;
                            ev.accountHash = guard->m_telemetry.hashAccountId(sharedReq->connectionId);
                            ev.tier = sharedReq->tier;
                            ev.deliveredTier = res.tier;
                            ev.forceCheck = sharedReq->forceCheck;
                            ev.bytes = encodedSize;
                            ev.clientId = static_cast<qint64>(sharedReq->syncClientId);
                            guard->m_telemetry.emitEvent(std::move(ev));
                        }
                        QString cacheKey;
                        QString materializedPath;
                        QJsonObject payload = guard->buildArtworkStoreReply(
                            res, sharedReq->delivery, sharedReq->isCurrentTrack,
                            sharedReq->currentTrackIdentity, &cacheKey, &materializedPath);
                        if (!sharedReq->corePaletteHex.isEmpty()) {
                            payload.insert(QStringLiteral("palette"), sharedReq->corePaletteHex);
                        }
                        if (!sharedReq->corePlaceholderHex.isEmpty()) {
                            payload.insert(QStringLiteral("placeholder"), sharedReq->corePlaceholderHex);
                        }
                        sharedReq->reply(payload);
                        if (sharedReq->syncClientId == 0 && !payload.contains(QStringLiteral("error")) && res.newlyMaterialized) {
                            guard->publishArtworkUpdatedEvent(
                                cacheKey, materializedPath, /*invalidated=*/false,
                                QString::fromStdString(res.contentId), res.tier);
                        }
                        guard->acceptExtensionArtwork(*sharedReq, res.contentId, rawForSigning);
                        return;
                    }
                    const QString missStatus = (res.status == muzaiten::artwork::ResolveStatus::Superseded)
                        ? QStringLiteral("superseded")
                        : QStringLiteral("transient_missing");
                    if (guard->m_telemetry.enabled()) {
                        muzaiten::runtime::ArtworkTelemetryEvent ev;
                        ev.event = QStringLiteral("ingest");
                        ev.subjectKey = !sharedReq->syncKey.isEmpty()
                            ? sharedReq->syncKey
                            : sharedReq->artworkRef;
                        ev.verdict = (res.status == muzaiten::artwork::ResolveStatus::Superseded)
                            ? QStringLiteral("superseded")
                            : QStringLiteral("fallback");
                        ev.reasonCode = QStringLiteral("miss_not_in_store_fetchable");
                        ev.source = QStringLiteral("extension");
                        ev.extensionId = sharedReq->extensionId;
                        ev.accountHash = guard->m_telemetry.hashAccountId(sharedReq->connectionId);
                        ev.tier = sharedReq->tier;
                        ev.forceCheck = sharedReq->forceCheck;
                        ev.bytes = encodedSize;
                        ev.clientId = static_cast<qint64>(sharedReq->syncClientId);
                        guard->m_telemetry.emitEvent(std::move(ev));
                    }
                    QJsonObject missPayload = guard->buildArtworkMissReply(missStatus, false, {});
                    if (!sharedReq->corePaletteHex.isEmpty()) {
                        missPayload.insert(QStringLiteral("palette"), sharedReq->corePaletteHex);
                    }
                    if (!sharedReq->corePlaceholderHex.isEmpty()) {
                        missPayload.insert(QStringLiteral("placeholder"), sharedReq->corePlaceholderHex);
                    }
                    sharedReq->reply(missPayload);
                },
                Qt::QueuedConnection);
        });
    if (sharedReq->flight) sharedReq->flight->storeJobId = ingestJobId;
}

void RuntimeIpcV2::onCatalogueArtworkUpdated(ExtensionArtwork::RouteImage update)
{
    if (update.token == 0) {
        failCatalogueArtworkForRoute(update.route);
        return;
    }
    auto it = m_activeCatalogueArtwork.find(update.token);
    if (it == m_activeCatalogueArtwork.end()) return;
    if (it->routeId != update.route) return;
    auto req = std::move(it.value());
    m_activeCatalogueArtwork.erase(it);
    if (!m_queuedCatalogueArtwork.isEmpty()) {
        QTimer::singleShot(0, this, &RuntimeIpcV2::pumpQueuedCatalogueArtwork);
    }
    if (m_shuttingDown || !req.reply || !checkArtworkRequest(req)) return;

    if (!req.evidenceDigest.empty()) {
        // A recovery is evidence-only. Never publish aliases, fall through
        // to a second fetch or sign a replacement for the displayed image.
        if (update.encoded.isEmpty() || update.provisional
            || (!update.resolvedRef.isEmpty() && update.resolvedRef != req.requestedRef)) return;
        const auto actual = QCryptographicHash::hash(update.encoded, QCryptographicHash::Sha256).toHex();
        if (actual.toStdString() != req.evidenceDigest) return;
        const auto *bytes = reinterpret_cast<const std::uint8_t *>(update.encoded.constData());
        const std::vector<std::uint8_t> original(bytes, bytes + update.encoded.size());
        acceptExtensionArtwork(req, req.evidenceDigest, retainArtworkOriginal(req, original));
        return;
    }
    if (update.encoded.isEmpty()) {
        const auto flight = req.flight;
        const auto request = resolveExtensionArtworkViaHelper(std::move(req));
        if (flight) flight->extTrackRequestId = request;
        return;
    }

    std::vector<std::uint8_t> raw(static_cast<std::size_t>(update.encoded.size()));
    std::memcpy(raw.data(), update.encoded.constData(), raw.size());
    const QString shaHex = (update.sha256.size() == 32)
        ? QString::fromLatin1(update.sha256.toHex())
        : (req.tier > 0 && req.tier < 1200 ? QString{} : req.sha256);
    const QString effectiveRef = !update.resolvedRef.isEmpty() ? update.resolvedRef : req.artworkRef;
    const bool effectiveProvisional = update.provisional
        || (req.subjectProvisional && effectiveRef == req.artworkRef);
    req.artworkRef = effectiveRef;
    req.subjectProvisional = effectiveProvisional;
    ingestExtensionArtworkBytes(std::move(req), std::move(raw), shaHex);
}

Async::RequestId RuntimeIpcV2::resolveExtensionArtworkViaHelper(PendingExtensionArtworkRequest req)
{
    if (m_shuttingDown || m_core.m_extensions == nullptr) {
        if (req.reply) {
            req.reply(buildArtworkMissReply(QStringLiteral("transient_missing"), false, {}));
        }
        return 0;
    }
    const QPointer<RuntimeIpcV2> guard(this);
    const quint64 generation = m_artworkGeneration;
    const QString extId = req.extensionId;
    const QString connId = req.connectionId;
    const QString artRef = req.artworkRef;
    const QString mediaItem = req.mediaItem;
    const QString sha256 = req.sha256;
    const int tier = req.tier;
    const bool highPriority = (req.priority == muzaiten::artwork::Priority::Critical || req.isCurrentTrack);
    markArtworkDispatch(req.flight);
    return m_core.m_extensions->requestTrackArtworkBytes(
        extId, connId, artRef,
        [guard, generation, req = std::move(req)](ExtensionArtwork::VerifiedBytes verified, QString errorCode) mutable {
            if (!guard || guard->m_shuttingDown || !req.reply) return;
            if (!guard->checkArtworkRequest(req)) return;
            if (verified.encoded.isEmpty()) {
                if (errorCode == QLatin1String("superseded")) {
                    req.reply(guard->buildArtworkMissReply(QStringLiteral("superseded"), false, {}));
                    return;
                }
                const bool deadRefError = (errorCode == QLatin1String("unknown_item")
                                           || errorCode == QLatin1String("not_found")
                                           || errorCode == QLatin1String("not-found")
                                           || errorCode == QLatin1String("no_artwork"));
                if (deadRefError && !req.subjectUri.isEmpty() && !req.artworkRef.isEmpty()
                    && generation == guard->m_artworkGeneration) {
                    guard->m_core.markExtensionTrackArtworkRefDead(
                        req.subjectUri, req.extensionId, req.subjectConnectionId, req.artworkRef);
                }
                const bool definitive = (errorCode == QLatin1String("not_found")
                                         || errorCode == QLatin1String("not-found")
                                         || errorCode == QLatin1String("no_artwork")
                                         || errorCode == QLatin1String("invalid_ref"));
                if (definitive && generation == guard->m_artworkGeneration) {
                    guard->rememberExtensionArtworkMiss(req.negativeCacheKey);
                }
                req.reply(guard->buildArtworkMissReply(
                    definitive ? QStringLiteral("definitive_missing") : QStringLiteral("transient_missing"),
                    req.isCurrentTrack && generation == guard->m_artworkGeneration,
                    req.currentTrackIdentity));
                return;
            }
            std::vector<std::uint8_t> raw(static_cast<std::size_t>(verified.encoded.size()));
            std::memcpy(raw.data(), verified.encoded.constData(), raw.size());
            const QString shaHex = (verified.sha256.size() == 32)
                ? QString::fromLatin1(verified.sha256.toHex())
                : (req.tier > 0 && req.tier < 1200 ? QString{} : req.sha256);
            const QString effectiveRef = !verified.resolvedRef.isEmpty() ? verified.resolvedRef : req.artworkRef;
            const bool effectiveProvisional = verified.provisional
                || (req.subjectProvisional && effectiveRef == req.artworkRef);
            req.artworkRef = effectiveRef;
            req.subjectProvisional = effectiveProvisional;
            guard->ingestExtensionArtworkBytes(std::move(req), std::move(raw), shaHex);
        },
        sha256, tier, highPriority, mediaItem);
}

void RuntimeIpcV2::trackLegacyArtworkDedupKey(const std::string &dedupKey)
{
    if (dedupKey.empty()) return;
    m_legacyArtworkDedupCounts[QString::fromStdString(dedupKey)] += 1;
}

void RuntimeIpcV2::releaseLegacyArtworkDedupKey(const std::string &dedupKey)
{
    if (dedupKey.empty()) return;
    const QString qk = QString::fromStdString(dedupKey);
    auto it = m_legacyArtworkDedupCounts.find(qk);
    if (it == m_legacyArtworkDedupCounts.end()) return;
    if (--it.value() <= 0) {
        m_legacyArtworkDedupCounts.erase(it);
    }
}

bool RuntimeIpcV2::DesiredArtworkEntry::sameDemand(const ArtworkSyncItem &next) const
{
    return item.source == next.source && item.tier == next.tier
        && item.directory == next.directory && item.filePath == next.filePath
        && item.extensionId == next.extensionId && item.connectionId == next.connectionId
        && item.transport == next.transport && item.version == next.version
        && item.subjectUri == next.subjectUri && item.subjectConnectionId == next.subjectConnectionId
        && item.mediaItem == next.mediaItem && item.artworkRef == next.artworkRef && item.sha256 == next.sha256
        && item.subjectProvisional == next.subjectProvisional
        && item.isCurrentTrack == next.isCurrentTrack && item.currentTrackIdentity == next.currentTrackIdentity
        && item.recordingId == next.recordingId && item.releaseId == next.releaseId
        && item.listingId == next.listingId && item.preferRelease == next.preferRelease
        && item.isCoreFallbackLocal == next.isCoreFallbackLocal && item.forceCheck == next.forceCheck;
}

bool RuntimeIpcV2::hasPendingOrActiveHighPriorityArtworkSync() const
{
    for (auto it = m_artworkSyncClients.cbegin(); it != m_artworkSyncClients.cend(); ++it) {
        for (auto eit = it->desired.cbegin(); eit != it->desired.cend(); ++eit) {
            if (eit->item.resident || eit->completed) continue;
            if (eit->item.priority == muzaiten::artwork::Priority::Critical
                || eit->item.priority == muzaiten::artwork::Priority::Viewport) {
                return true;
            }
        }
    }
    return false;
}

void RuntimeIpcV2::syncArtworkSyncDwellTimer(qint64 delayMs)
{
    if (m_shuttingDown || delayMs <= 0) {
        if (m_artworkSyncDwellTimer) m_artworkSyncDwellTimer->stop();
        return;
    }
    if (!m_artworkSyncDwellTimer) {
        m_artworkSyncDwellTimer = new QTimer(this);
        m_artworkSyncDwellTimer->setSingleShot(true);
        connect(m_artworkSyncDwellTimer, &QTimer::timeout, this, &RuntimeIpcV2::pumpArtworkSyncAdmissions);
    }
    m_artworkSyncDwellTimer->start(static_cast<int>(delayMs));
}

void RuntimeIpcV2::markArtworkDispatch(const Flight &flight)
{
    if (!flight || !m_telemetry.enabled()) return;
    const auto now = m_telemetry.monotonicUs();
    for (auto &client : m_artworkSyncClients) {
        for (auto &entry : client.desired) {
            if (entry.flight == flight && !entry.dispatchUs) entry.dispatchUs = now;
        }
    }
}

void RuntimeIpcV2::enqueueArtworkReadyItem(quint64 clientId, QJsonObject item)
{
    if (m_shuttingDown || clientId == 0) return;
    auto clientIt = m_artworkSyncClients.find(clientId);
    if (clientIt == m_artworkSyncClients.end()) return;

    const QString key = item.value(QStringLiteral("key")).toString();
    const auto entry = clientIt->desired.constFind(key);
    if (entry != clientIt->desired.cend() && entry->item.generation >= 0) {
        item.insert(QStringLiteral("generation"), entry->item.generation);
    }
    bool replaced = false;
    if (!key.isEmpty()) {
        for (auto &existing : clientIt->readyQueue) {
            if (existing.value(QStringLiteral("key")).toString() == key) {
                existing = std::move(item);
                replaced = true;
                break;
            }
        }
    }
    if (!replaced) {
        clientIt->readyQueue.push_back(std::move(item));
    }

    if (m_artworkReadyCoalesceTimer == nullptr) {
        m_artworkReadyCoalesceTimer = new QTimer(this);
        m_artworkReadyCoalesceTimer->setSingleShot(true);
        m_artworkReadyCoalesceTimer->setInterval(kArtworkReadyCoalesceMs);
        connect(m_artworkReadyCoalesceTimer, &QTimer::timeout, this, &RuntimeIpcV2::flushArtworkReadyQueues);
    }
    if (!m_artworkReadyCoalesceTimer->isActive()) {
        m_artworkReadyCoalesceTimer->start();
    }
}

void RuntimeIpcV2::flushArtworkReadyQueues()
{
    if (m_shuttingDown || m_core.m_ipc == nullptr) return;
    for (auto it = m_artworkSyncClients.begin(); it != m_artworkSyncClients.end(); ++it) {
        auto &queue = it->readyQueue;
        if (queue.isEmpty()) continue;
        qsizetype offset = 0;
        while (offset < queue.size()) {
            QJsonArray batch;
            const qsizetype end = std::min(queue.size(), offset + kArtworkReadyMaxBatch);
            for (qsizetype i = offset; i < end; ++i) {
                auto result = queue.at(i);
                const auto entry = it->desired.constFind(result.value(QStringLiteral("key")).toString());
                if (entry != it->desired.cend()) {
                    if (!entry->completed) continue;
                    // Recheck ownership at the coalescing boundary. A retired
                    // descriptor still needs a terminal reply without pixels.
                    if (!artworkConsumerCurrent(it.key(), entry->item)) {
                        result = buildArtworkSyncResultObject(entry->item.key, QStringLiteral("superseded"),
                                                              {}, {}, 0, true, std::nullopt);
                        if (entry->item.generation >= 0)
                            result.insert(QStringLiteral("generation"), entry->item.generation);
                    }
                    if (m_telemetry.enabled() && entry->demandUs > 0 && entry->admissionUs >= entry->demandUs
                        && entry->dispatchUs >= entry->admissionUs) {
                        const auto now = m_telemetry.monotonicUs();
                        if (now >= entry->dispatchUs) {
                            muzaiten::runtime::ArtworkTelemetryEvent timing;
                            timing.event = QStringLiteral("delivery");
                            timing.verdict = result.value(QStringLiteral("status")).toString();
                            timing.tier = entry->item.tier;
                            timing.waitUs = entry->admissionUs - entry->demandUs;
                            timing.dispatchUs = entry->dispatchUs - entry->admissionUs;
                            timing.readyUs = now - entry->dispatchUs;
                            m_telemetry.emitEvent(std::move(timing));
                        }
                    }
                } else if (result.value(QStringLiteral("status")) != QLatin1String("superseded")) {
                    continue;
                }
                batch.append(result);
            }
            offset = end;
            if (batch.isEmpty()) continue;
            if (m_telemetry.enabled()) {
                muzaiten::runtime::ArtworkTelemetryEvent ev;
                ev.event = QStringLiteral("ready_flush");
                ev.subjectKey = batch.size() == 1
                    ? batch.at(0).toObject().value(QStringLiteral("key")).toString()
                    : QStringLiteral("batch:%1").arg(batch.size());
                ev.verdict = QStringLiteral("ready");
                ev.reasonCode = QStringLiteral("ready_flush_batch");
                ev.batchCount = static_cast<int>(batch.size());
                ev.clientId = static_cast<qint64>(it.key());
                m_telemetry.emitEvent(std::move(ev));
            }
            m_core.m_ipc->sendEventToClient(it.key(), {
                {QStringLiteral("type"), QStringLiteral("artwork-ready")},
                {QStringLiteral("items"), batch},
            });
        }
        queue.clear();
    }
}

void RuntimeIpcV2::onArtworkSyncJobCompleted(const Flight &flight, const QJsonObject &resultItem)
{
    if (m_shuttingDown || !flight || !flight->wanted) return;
    flight->wanted = false;
    for (auto client = m_artworkSyncClients.begin(); client != m_artworkSyncClients.end(); ++client) {
        for (auto &entry : client->desired) {
            if (entry.flight != flight) continue;
            entry.admitted = false;
            entry.completed = true;
            entry.flight.reset();
            auto result = resultItem;
            result.insert(QStringLiteral("key"), entry.item.key);
            enqueueArtworkReadyItem(client.key(), std::move(result));
        }
    }
    // A route can fail synchronously inside the catalogue pump.
    QTimer::singleShot(0, this, &RuntimeIpcV2::pumpArtworkSyncAdmissions);
}

void RuntimeIpcV2::invalidateArtworkSync()
{
    QVector<Flight> dropped;
    for (auto &client : m_artworkSyncClients) {
        for (const auto &entry : std::as_const(client.desired)) {
            if (entry.flight) dropped.append(entry.flight);
        }
    }
    m_artworkSyncClients.clear();
    m_artworkVersions.clear();
    reconcileAllArtworkSyncQueues(dropped);
    syncArtworkSyncDwellTimer(0);
}

void RuntimeIpcV2::reconcileAllArtworkSyncQueues(const QVector<Flight> &droppedJobs)
{
    QSet<ArtworkFlight *> live;
    std::unordered_set<std::string> desiredStoreKeys;
    for (const auto &client : std::as_const(m_artworkSyncClients)) {
        for (const auto &entry : client.desired) {
            if (!entry.flight) continue;
            live.insert(entry.flight.get());
            if (!entry.item.storeDedupKey.empty()) desiredStoreKeys.insert(entry.item.storeDedupKey);
            if (!entry.flight->ingestDedupKey.empty()) desiredStoreKeys.insert(entry.flight->ingestDedupKey);
        }
    }
    for (auto it = m_legacyArtworkDedupCounts.cbegin(); it != m_legacyArtworkDedupCounts.cend(); ++it) {
        if (it.value() > 0) desiredStoreKeys.insert(it.key().toStdString());
    }
    for (const auto &flight : droppedJobs) {
        if (!flight || !flight->wanted || live.contains(flight.get())) continue;
        flight->wanted = false;
        if (flight->storeJobId && m_artworkStore) m_artworkStore->cancelJob(flight->storeJobId);
        if (flight->extTrackRequestId && m_core.m_extensions) {
            m_core.m_extensions->cancelQueuedTrackArtworkBytes(flight->extTrackRequestId);
        }
    }
    if (m_artworkStore) m_artworkStore->reconcileDesiredKeys(desiredStoreKeys, true);
    m_queuedCatalogueArtwork.removeIf([](const auto &req) { return req.flight && !req.flight->wanted; });
    for (auto &req : m_queuedCatalogueArtwork) {
        if (!req.flight) continue;
        req.priority = muzaiten::artwork::Priority::Prefetch;
        for (const auto &client : std::as_const(m_artworkSyncClients)) {
            for (const auto &entry : client.desired) {
                if (entry.flight == req.flight) req.priority = std::min(req.priority, entry.item.priority);
            }
        }
    }
    if (!m_queuedCatalogueArtwork.isEmpty()) pumpQueuedCatalogueArtwork();
}

void RuntimeIpcV2::admitArtworkSyncEntry(quint64 clientId, DesiredArtworkEntry &entry)
{
    if (m_shuttingDown || entry.item.resident || entry.admitted || entry.completed) return;

    auto *store = ensureArtworkStore();
    const ArtworkSyncItem item = entry.item;

    // Fast re-probe: another tile or client may have warmed this rendition during the dwell window.
    if (!item.forceCheck) {
        if (item.source == QLatin1String("local")) {
            const auto probe = store->probeLocal(
                QFile::encodeName(item.directory).toStdString(),
                QFile::encodeName(item.filePath).toStdString(),
                item.tier, item.allowNowPlaying1024);
            if (probe.hit) {
                const QString path = QFile::decodeName(QByteArray::fromStdString(probe.path));
                const QString contentId = QString::fromStdString(probe.contentId);
                if (item.isCurrentTrack && m_core.m_player
                    && item.currentTrackIdentity == artworkKeyForTrack(m_core.m_player->currentTrack())) {
                    m_currentArtworkTrackIdentity = item.currentTrackIdentity;
                    m_currentArtworkKey = contentId + QLatin1Char('-') + QString::number(probe.tier);
                    m_currentArtworkPath = path;
                }
                const std::pair<std::string, int> touchPair{probe.contentId, probe.tier};
                if (!item.isCoreFallbackLocal) reconcileLocalArtwork(item.directory, item.filePath, probe.contentId, item.tier);
                store->touchRenditions(std::span<const std::pair<std::string, int>>(&touchPair, 1), false);
                entry.completed = true;
                entry.admitted = false;
                enqueueArtworkReadyItem(
                    clientId,
                    buildArtworkSyncResultObject(item.key, QStringLiteral("ready"), path, contentId,
                                                 probe.tier, probe.opaque, probe.avgRgb,
                                                 item.corePaletteHex, item.corePlaceholderHex));
                return;
            }
        } else if (item.source == QLatin1String("extension") && !item.extensionId.isEmpty()) {
            const auto request = coverRequest(item.extensionId, item.subjectConnectionId, item.subjectUri,
                                              item.artworkRef, item.sha256, item.subjectProvisional);
            const auto choice = store->selectExtension(request, item.tier, item.allowNowPlaying1024);
            const auto &probe = choice.probe;
            if (probe.hit && !choice.needsValidation) {
                store->backfillExtension(request, choice);
                const QString path = QFile::decodeName(QByteArray::fromStdString(probe.path));
                const QString contentId = QString::fromStdString(probe.contentId);
                if (item.isCurrentTrack && m_core.m_player
                    && item.currentTrackIdentity == artworkKeyForTrack(m_core.m_player->currentTrack())) {
                    m_currentArtworkTrackIdentity = item.currentTrackIdentity;
                    m_currentArtworkKey = contentId + QLatin1Char('-') + QString::number(probe.tier);
                    m_currentArtworkPath = path;
                }
                const std::pair<std::string, int> touchPair{probe.contentId, probe.tier};
                reconcileExtensionArtwork(item.subjectUri, item.subjectConnectionId, probe.contentId);
                store->touchRenditions(std::span<const std::pair<std::string, int>>(&touchPair, 1), true);
                entry.completed = true;
                entry.admitted = false;
                enqueueArtworkReadyItem(
                    clientId,
                    buildArtworkSyncResultObject(item.key, QStringLiteral("ready"), path, contentId,
                                                 probe.tier, probe.opaque, probe.avgRgb,
                                                 item.corePaletteHex, item.corePlaceholderHex));
                return;
            }
        }
    }

    entry.admitted = true;
    const auto flight = entry.flight = std::make_shared<ArtworkFlight>();
    if (m_telemetry.enabled()) {
        entry.admissionUs = m_telemetry.monotonicUs();
        muzaiten::runtime::ArtworkTelemetryEvent ev;
        ev.event = QStringLiteral("admit");
        ev.subjectKey = item.key;
        ev.verdict = QStringLiteral("pending");
        ev.reasonCode = QStringLiteral("ready_in_flight_pending");
        ev.source = item.source;
        ev.extensionId = item.extensionId;
        ev.accountHash = m_telemetry.hashAccountId(item.connectionId);
        ev.tier = item.tier;
        ev.forceCheck = item.forceCheck;
        ev.metaCacheHit = item.metaCacheFilled;
        ev.coreFallback = item.isCoreFallbackLocal;
        ev.clientId = static_cast<qint64>(clientId);
        m_telemetry.emitEvent(std::move(ev));
    }
    const QPointer<RuntimeIpcV2> guard(this);
    const quint64 generation = m_artworkGeneration;

    if (item.source == QLatin1String("local")) {
        const QString key = item.key;
        const QString negKey = item.negativeCacheKey;
        const bool isCurrentTrack = item.isCurrentTrack;
        const QString currentIdentity = item.currentTrackIdentity;
        const QString originalFilePath = item.filePath;
        const std::string audioPathStd = QFile::encodeName(item.filePath).toStdString();
        const QString recordingId = item.recordingId;
        const QString releaseId = item.releaseId;
        const bool preferRelease = item.preferRelease;
        const int tier = item.tier;
        const bool allowNowPlaying1024 = item.allowNowPlaying1024;
        const auto priority = item.priority;
        const bool forceCheck = item.forceCheck;
        const bool isCoreFallbackLocal = item.isCoreFallbackLocal;
        const QString corePaletteHex = item.corePaletteHex;
        const QString corePlaceholderHex = item.corePlaceholderHex;
        markArtworkDispatch(flight);
        flight->storeJobId = store->resolveLocalAsync(
            QFile::encodeName(item.directory).toStdString(),
            audioPathStd,
            tier, allowNowPlaying1024, priority, forceCheck, /*readBytes=*/false,
            [guard, flight, key, negKey, isCurrentTrack, currentIdentity, generation,
             originalFilePath, audioPathStd, recordingId, releaseId, preferRelease, tier,
             allowNowPlaying1024, priority, forceCheck, isCoreFallbackLocal,
             corePaletteHex, corePlaceholderHex](
                muzaiten::artwork::ResolveResult res) mutable {
                if (!guard) return;
                QMetaObject::invokeMethod(
                    guard.data(),
                    [guard, flight, key, negKey, isCurrentTrack, currentIdentity, generation,
                     originalFilePath, audioPathStd, recordingId, releaseId, preferRelease, tier,
                     allowNowPlaying1024, priority, forceCheck, isCoreFallbackLocal,
                     corePaletteHex, corePlaceholderHex,
                     res = std::move(res)]() mutable {
                        if (!guard || guard->m_shuttingDown || !flight->wanted) return;
                        if (res.status == muzaiten::artwork::ResolveStatus::Ready) {
                            guard->m_localArtworkMisses.remove(negKey);
                            const QString path = QFile::decodeName(QByteArray::fromStdString(res.path));
                            const QString contentId = QString::fromStdString(res.contentId);
                            if (isCurrentTrack && generation == guard->m_artworkGeneration && guard->m_core.m_player
                                && currentIdentity == artworkKeyForTrack(guard->m_core.m_player->currentTrack())) {
                                guard->m_currentArtworkTrackIdentity = currentIdentity;
                                guard->m_currentArtworkKey = contentId + QLatin1Char('-') + QString::number(res.tier);
                                guard->m_currentArtworkPath = path;
                            }
                            guard->onArtworkSyncJobCompleted(
                                flight,
                                buildArtworkSyncResultObject(key, QStringLiteral("ready"), path, contentId,
                                                             res.tier, res.opaque, res.avgRgb,
                                                             corePaletteHex, corePlaceholderHex));
                            if (generation == guard->m_artworkGeneration && !isCoreFallbackLocal)
                                guard->reconcileLocalArtwork({}, originalFilePath, res.contentId, tier, &res);
                            return;
                        }
                        if (res.status == muzaiten::artwork::ResolveStatus::Superseded) {
                            guard->onArtworkSyncJobCompleted(
                                flight,
                                buildArtworkSyncResultObject(key, QStringLiteral("superseded"), {}, {}, 0, true, std::nullopt));
                            return;
                        }
                        const bool definitive = (res.status == muzaiten::artwork::ResolveStatus::DefinitiveMissing);
                        if (definitive && generation == guard->m_artworkGeneration) {
                            guard->rememberLocalArtworkMiss(negKey);
                        }
                        QString pal = corePaletteHex;
                        QString ph = corePlaceholderHex;
                        QString fallbackContentId;
                        // Only after local decode completes definitive-missing may we fall back to Core.
                        if (definitive && !isCoreFallbackLocal
                            && (!recordingId.isEmpty() || !releaseId.isEmpty())) {
                            const CoreArtworkLookup coreLookup = guard->resolveArtworkViaCore(
                                nullptr, recordingId, releaseId, preferRelease, tier, allowNowPlaying1024,
                                /*hintsOnly=*/false, /*allowLowerTierFallback=*/true);
                            if (!coreLookup.paletteHex.isEmpty()) pal = coreLookup.paletteHex;
                            if (!coreLookup.placeholderHex.isEmpty()) ph = coreLookup.placeholderHex;
                            if (!coreLookup.contentId.isEmpty()) fallbackContentId = coreLookup.contentId;
                            if (coreLookup.warmHit.hit) {
                                const std::pair<std::string, int> touchPair{
                                    coreLookup.warmHit.contentId, coreLookup.warmHit.tier};
                                guard->ensureArtworkStore()->touchRenditions(
                                    std::span<const std::pair<std::string, int>>(&touchPair, 1),
                                    coreLookup.warmHitIsExtension);
                                const QString path = QFile::decodeName(QByteArray::fromStdString(coreLookup.warmHit.path));
                                const QString contentId = QString::fromStdString(coreLookup.warmHit.contentId);
                                if (isCurrentTrack && generation == guard->m_artworkGeneration && guard->m_core.m_player
                                    && currentIdentity == artworkKeyForTrack(guard->m_core.m_player->currentTrack())) {
                                    guard->m_currentArtworkTrackIdentity = currentIdentity;
                                    guard->m_currentArtworkKey = contentId + QLatin1Char('-')
                                        + QString::number(coreLookup.warmHit.tier);
                                    guard->m_currentArtworkPath = path;
                                }
                                guard->onArtworkSyncJobCompleted(
                                    flight,
                                    buildArtworkSyncResultObject(key, QStringLiteral("ready"), path, contentId,
                                                                 coreLookup.warmHit.tier, coreLookup.warmHit.opaque,
                                                                 coreLookup.warmHit.avgRgb, pal, ph));
                                return;
                            }
                            if (!coreLookup.fallbackLocalPath.isEmpty()
                                && coreLookup.fallbackLocalPath != originalFilePath) {
                                const QString fbDir = QFileInfo(coreLookup.fallbackLocalPath).absolutePath();
                                const QString fbNegKey = localArtworkNegativeKey(
                                    fbDir, coreLookup.fallbackLocalPath, tier);
                                if (!guard->localArtworkMissCurrent(fbNegKey, fbDir, coreLookup.fallbackLocalPath)) {
                                    flight->ingestDedupKey = muzaiten::artwork::ArtworkStore::localJobKey(
                                        QFile::encodeName(fbDir).toStdString(),
                                        QFile::encodeName(coreLookup.fallbackLocalPath).toStdString(), tier);
                                    const auto jobId = guard->ensureArtworkStore()->resolveLocalAsync(
                                        QFile::encodeName(fbDir).toStdString(),
                                        QFile::encodeName(coreLookup.fallbackLocalPath).toStdString(),
                                        tier, allowNowPlaying1024, priority, /*forceCheck=*/false, /*readBytes=*/false,
                                        [guard, flight, key, fbNegKey, isCurrentTrack, currentIdentity,
                                         generation, pal, ph](muzaiten::artwork::ResolveResult fbRes) mutable {
                                            if (!guard) return;
                                            QMetaObject::invokeMethod(
                                                guard.data(),
                                                [guard, flight, key, fbNegKey, isCurrentTrack, currentIdentity,
                                                 generation, pal, ph, fbRes = std::move(fbRes)]() mutable {
                                                    if (!guard || guard->m_shuttingDown || !flight->wanted) return;
                                                    if (fbRes.status == muzaiten::artwork::ResolveStatus::Ready) {
                                                        guard->m_localArtworkMisses.remove(fbNegKey);
                                                        const QString path = QFile::decodeName(QByteArray::fromStdString(fbRes.path));
                                                        const QString contentId = QString::fromStdString(fbRes.contentId);
                                                        if (isCurrentTrack && generation == guard->m_artworkGeneration
                                                            && guard->m_core.m_player
                                                            && currentIdentity == artworkKeyForTrack(guard->m_core.m_player->currentTrack())) {
                                                            guard->m_currentArtworkTrackIdentity = currentIdentity;
                                                            guard->m_currentArtworkKey = contentId + QLatin1Char('-')
                                                                + QString::number(fbRes.tier);
                                                            guard->m_currentArtworkPath = path;
                                                        }
                                                        guard->onArtworkSyncJobCompleted(
                                                            flight,
                                                            buildArtworkSyncResultObject(
                                                                key, QStringLiteral("ready"), path, contentId,
                                                                fbRes.tier, fbRes.opaque, fbRes.avgRgb, pal, ph));
                                                        return;
                                                    }
                                                    if (fbRes.status == muzaiten::artwork::ResolveStatus::Superseded) {
                                                        guard->onArtworkSyncJobCompleted(
                                                            flight,
                                                            buildArtworkSyncResultObject(
                                                                key, QStringLiteral("superseded"), {}, {}, 0, true, std::nullopt));
                                                        return;
                                                    }
                                                    if (fbRes.status == muzaiten::artwork::ResolveStatus::DefinitiveMissing
                                                        && generation == guard->m_artworkGeneration) {
                                                        guard->rememberLocalArtworkMiss(fbNegKey);
                                                    }
                                                    guard->onArtworkSyncJobCompleted(
                                                        flight,
                                                        buildArtworkSyncResultObject(
                                                            key, QStringLiteral("definitive_missing"), {}, {}, 0, true, std::nullopt,
                                                            pal, ph));
                                                },
                                                Qt::QueuedConnection);
                                        });
                                    flight->storeJobId = jobId;
                                    return;
                                }
                            }
                        }
                        const QString status = definitive
                            ? QStringLiteral("definitive_missing")
                            : QStringLiteral("transient_missing");
                        guard->onArtworkSyncJobCompleted(
                            flight,
                            buildArtworkSyncResultObject(key, status, {}, fallbackContentId, 0, true, std::nullopt, pal, ph));
                    },
                    Qt::QueuedConnection);
            });
        return;
    }

    if (item.source == QLatin1String("extension")) {
        const QString key = item.key;
        const QString corePaletteHex = item.corePaletteHex;
        const QString corePlaceholderHex = item.corePlaceholderHex;
        IpcServer::Reply syncReply = [guard, flight, key, corePaletteHex, corePlaceholderHex](const QJsonObject &payload) {
            if (!guard || guard->m_shuttingDown || !flight->wanted) return;
            const QString status = payload.value(QStringLiteral("status")).toString(QStringLiteral("transient_missing"));
            const QString path = payload.value(QStringLiteral("path")).toString();
            const QString contentId = payload.value(QStringLiteral("content_id")).toString();
            const int tier = static_cast<int>(payload.value(QStringLiteral("tier")).toInteger(0));
            const bool opaque = payload.value(QStringLiteral("opaque")).toBool(true);
            std::optional<std::uint32_t> avgRgb;
            if (payload.contains(QStringLiteral("avg_rgb")) && payload.value(QStringLiteral("avg_rgb")).isDouble()) {
                const qint64 rawRgb = payload.value(QStringLiteral("avg_rgb")).toInteger(-1);
                if (rawRgb >= 0 && rawRgb <= 0xFFFFFFLL) {
                    avgRgb = static_cast<std::uint32_t>(rawRgb);
                }
            }
            const QString pal = payload.value(QStringLiteral("palette")).toString(corePaletteHex);
            const QString ph = payload.value(QStringLiteral("placeholder")).toString(corePlaceholderHex);
            guard->onArtworkSyncJobCompleted(
                flight,
                buildArtworkSyncResultObject(key, status, path, contentId, tier, opaque, avgRgb, pal, ph));
        };
        PendingExtensionArtworkRequest req{
            item.extensionId, item.connectionId, item.artworkRef, item.sha256,
            item.routeId, item.artworkHandle, item.catalogueSerial, item.catalogueDetail,
            item.tier, item.allowNowPlaying1024, item.priority, item.negativeCacheKey,
            QStringLiteral("path"), item.forceCheck, item.isCurrentTrack, item.currentTrackIdentity,
            std::move(syncReply), clientId, key,
            item.recordingId, item.releaseId, item.listingId, item.corePaletteHex, item.corePlaceholderHex,
            item.subjectUri, item.mediaItem, item.subjectConnectionId, item.subjectProvisional,
        };
        req.flight = flight;
        req.version = item.version;
        req.epoch = m_artworkEvidenceEpoch;
        req.transport = item.transport;
        req.requestedRef = item.artworkRef;
        req.requestedProvisional = item.subjectProvisional;
        if (!m_shuttingDown && m_core.m_extensions != nullptr
            && !req.routeId.isNull() && !req.artworkHandle.isNull()
            && req.catalogueSerial > 0
            && m_catalogueRoutes.contains(req.routeId)
            && m_core.m_extensions->hasCatalogueRoute(req.routeId)) {
            resolveExtensionArtworkViaCatalogueOrHelper(std::move(req));
        } else {
            flight->extTrackRequestId = resolveExtensionArtworkViaHelper(std::move(req));
        }
    }
}

void RuntimeIpcV2::pumpArtworkSyncAdmissions()
{
    if (m_shuttingDown || m_pumpingArtwork) return;
    m_pumpingArtwork = true;
    using muzaiten::artwork::Priority;
    struct Candidate {
        quint64 client;
        DesiredArtworkEntry *entry;
        int round;
        quint64 lastTurn;
    };
    const auto now = artworkSyncNowMs();
    const bool allowPrefetch = !hasPendingOrActiveHighPriorityArtworkSync();
    qint64 delay = 0;
    QVector<Candidate> candidates;
    QVector<DesiredArtworkEntry *> active;
    QSet<ArtworkFlight *> seen;
    int local = 0;
    int extension = 0;
    for (auto client = m_artworkSyncClients.begin(); client != m_artworkSyncClients.end(); ++client) {
        int rounds[3]{};
        for (const auto &key : std::as_const(client->rank)) {
            auto it = client->desired.find(key);
            if (it == client->desired.end() || it->item.resident || it->completed) continue;
            const auto &item = it->item;
            const bool ext = item.source == QLatin1String("extension");
            if (it->flight) {
                if (!seen.contains(it->flight.get())) {
                    seen.insert(it->flight.get());
                    active.append(&it.value());
                    ++(ext ? extension : local);
                }
                continue;
            }
            qint64 remaining = 0;
            if (item.priority == Priority::Prefetch) {
                if (!allowPrefetch) continue;
                remaining = kArtworkPrefetchIdleMs - client->reportedIdleMs - (now - client->lastSyncAtMs);
            } else if (item.priority == Priority::Viewport && client->reportedIdleMs < kArtworkDwellIdleOverrideMs) {
                remaining = (ext ? kArtworkDwellExtensionMs : kArtworkDwellLocalMs) - (now - it->firstSeenMs);
            }
            if (remaining > 0) {
                if (!delay || delay > remaining) delay = remaining;
                continue;
            }
            candidates.append({client.key(), &it.value(), rounds[static_cast<int>(item.priority)]++, client->lastTurn});
        }
    }
    // Serve one row per client per round. Rotate ties toward the least recently served client.
    std::sort(candidates.begin(), candidates.end(), [](const Candidate &a, const Candidate &b) {
        return std::tie(a.entry->item.priority, a.round, a.lastTurn, a.client)
             < std::tie(b.entry->item.priority, b.round, b.lastTurn, b.client);
    });
    for (const auto &candidate : candidates) {
        auto &entry = *candidate.entry;
        const auto &item = entry.item;
        if (!artworkConsumerCurrent(candidate.client, item)) {
            entry.completed = true;
            enqueueArtworkReadyItem(candidate.client, buildArtworkSyncResultObject(
                item.key, QStringLiteral("superseded"), {}, {}, 0, true, std::nullopt));
            continue;
        }
        const auto duplicate = std::ranges::find_if(active, [&](const auto *other) {
            return other->flight && other->sameDemand(item);
        });
        if (duplicate != active.end()) {
            entry.admitted = true;
            entry.flight = (*duplicate)->flight;
            if (m_telemetry.enabled()) {
                entry.admissionUs = m_telemetry.monotonicUs();
                if ((*duplicate)->dispatchUs) entry.dispatchUs = entry.admissionUs;
            }
            continue;
        }
        const bool ext = item.source == QLatin1String("extension");
        const bool bulk = item.priority == Priority::Prefetch
            || (item.routeId.isNull() && item.priority != Priority::Critical);
        const int limit = ext ? ExtensionArtwork::maxPending - (bulk ? ExtensionArtwork::reservedPrioritySlots : 0)
                              : kLocalArtworkLimit;
        auto &count = ext ? extension : local;
        if (count >= limit) continue;
        m_artworkSyncClients[candidate.client].lastTurn = ++m_artworkTurn;
        admitArtworkSyncEntry(candidate.client, entry);
        if (entry.flight) {
            ++count;
            active.append(&entry);
        }
    }
    if (!allowPrefetch && !hasPendingOrActiveHighPriorityArtworkSync()) delay = 1;
    m_pumpingArtwork = false;
    syncArtworkSyncDwellTimer(delay);
}

void RuntimeIpcV2::cleanupClientArtworkSync(quint64 clientId)
{
    if (clientId == 0) return;
    auto it = m_artworkSyncClients.find(clientId);
    if (it == m_artworkSyncClients.end()) return;

    QVector<Flight> droppedJobs;
    for (const auto &entry : std::as_const(it->desired)) {
        if (entry.flight) droppedJobs.append(entry.flight);
    }
    m_artworkSyncClients.erase(it);

    reconcileAllArtworkSyncQueues(droppedJobs);
    pumpArtworkSyncAdmissions();

    if (m_artworkReadyCoalesceTimer != nullptr && m_artworkReadyCoalesceTimer->isActive()) {
        bool anyQueued = false;
        for (auto cit = m_artworkSyncClients.cbegin(); cit != m_artworkSyncClients.cend(); ++cit) {
            if (!cit->readyQueue.isEmpty()) {
                anyQueued = true;
                break;
            }
        }
        if (!anyQueued) {
            m_artworkReadyCoalesceTimer->stop();
        }
    }
}

QJsonObject RuntimeIpcV2::handleArtworkSync(const QJsonObject &args)
{
    const quint64 clientId = m_core.m_ipc ? m_core.m_ipc->currentIpcClientId() : 0;
    if (clientId == 0) {
        return makeError(QStringLiteral("artwork-sync requires a connected IPC client"),
                         QStringLiteral("unavailable"));
    }
    if (args.contains(QStringLiteral("items")) && !args.value(QStringLiteral("items")).isArray()) {
        return makeError(QStringLiteral("artwork-sync \"items\" must be an array"),
                         QStringLiteral("invalid-request"));
    }

    const qint64 nowMs = artworkSyncNowMs();
    const qint64 idleMs = std::clamp<qint64>(args.value(QStringLiteral("idle_ms")).toInteger(0),
                                              0, kArtworkPrefetchIdleMs);
    const QJsonArray itemsArr = args.value(QStringLiteral("items")).toArray();
    const qsizetype itemCount = std::min(itemsArr.size(), kArtworkSyncMaxItems);

    auto &client = m_artworkSyncClients[clientId];
    client.clientId = clientId;
    client.lastSyncAtMs = nowMs;
    client.reportedIdleMs = idleMs;

    auto *store = ensureArtworkStore();
    if (m_artworkVersions.size() >= 256) {
        m_artworkVersions.removeIf([](auto it) { return it.value().expired(); });
    }
    QHash<QString, DesiredArtworkEntry> oldDesired = std::move(client.desired);
    QHash<QString, DesiredArtworkEntry> newDesired;
    newDesired.reserve(static_cast<int>(itemCount));

    QJsonArray syncResults;
    std::vector<std::pair<std::string, int>> localTouches;
    std::vector<std::pair<std::string, int>> extTouches;
    QVector<Flight> droppedJobs;
    const auto demandUs = m_telemetry.enabled() ? m_telemetry.monotonicUs() : 0;
    client.rank.clear();
    client.readyQueue.clear();
    auto getCoreReader = [&]() -> muzaiten::domain::CoreStore * {
        return ensureArtworkSyncCoreReader();
    };

    struct ParsedSyncEntry {
        ArtworkSyncItem item;
        bool isCoreKey = false;
        bool invalidCurrent = false;
        bool staleCatalogueHandle = false;
        bool subjectConnectionKnown = false;
    };
    QVector<ParsedSyncEntry> mergedEntries;
    mergedEntries.reserve(static_cast<int>(itemCount));
    QHash<QString, qsizetype> mergedIndexByKey;
    mergedIndexByKey.reserve(static_cast<int>(itemCount));

    for (qsizetype i = 0; i < itemCount; ++i) {
        if (!itemsArr.at(i).isObject()) continue;
        const QJsonObject obj = itemsArr.at(i).toObject();
        const QString key = obj.value(QStringLiteral("key")).toString();
        if (key.isEmpty()) continue;

        ParsedSyncEntry parsed;
        ArtworkSyncItem &item = parsed.item;
        item.key = key;
        item.generation = obj.value(QStringLiteral("generation")).toInteger(-1);
        item.source = obj.value(QStringLiteral("source")).toString().trimmed().toLower();
        item.resident = obj.value(QStringLiteral("resident")).toBool(false);
        item.forceCheck = obj.value(QStringLiteral("force_check")).toBool(false);
        item.contentId = obj.value(QStringLiteral("content_id")).toString().trimmed().toLower();
        item.filePath = obj.value(QStringLiteral("file_path")).toString();
        if (item.filePath.isEmpty()) item.filePath = obj.value(QStringLiteral("path")).toString();
        item.directory = obj.value(QStringLiteral("directory")).toString();
        item.mediaUri = obj.value(QStringLiteral("media_uri")).toString().trimmed();
        if (item.mediaUri.isEmpty()) {
            if (key.startsWith(QLatin1String("muzaiten-ext:"))) item.mediaUri = key;
            else if (item.filePath.startsWith(QLatin1String("muzaiten-ext:"))) item.mediaUri = item.filePath;
        }
        item.extensionId = obj.value(QStringLiteral("extension_id")).toString();
        item.connectionId = obj.value(QStringLiteral("connection_id")).toString();
        item.artworkRef = obj.value(QStringLiteral("artwork_ref")).toString();
        item.subjectProvisional = obj.value(QStringLiteral("provisional")).toBool()
            || obj.value(QStringLiteral("ext_artwork_provisional")).toBool();
        item.sha256 = obj.value(QStringLiteral("artwork_sha256")).toString();
        if (item.sha256.isEmpty()) item.sha256 = obj.value(QStringLiteral("sha256")).toString();
        item.recordingId = obj.value(QStringLiteral("recording_id")).toString().trimmed();
        item.releaseId = obj.value(QStringLiteral("release_id")).toString().trimmed();
        item.listingId = obj.value(QStringLiteral("listing_id")).toString().trimmed();
        item.preferRelease = obj.value(QStringLiteral("prefer_release")).toBool(true);

        parsed.isCoreKey = key.startsWith(QLatin1String("core:"));
        if (parsed.isCoreKey) {
            const QString coreId = key.mid(5).trimmed();
            if (item.recordingId.isEmpty() && coreId.startsWith(QLatin1String("recording_"))) {
                item.recordingId = coreId;
            }
            if (item.releaseId.isEmpty() && coreId.startsWith(QLatin1String("release_"))) {
                item.releaseId = coreId;
            }
        }

        const QUuid routeId = QUuid::fromString(obj.value(QStringLiteral("route_id")).toString());
        const QUuid artworkHandle = QUuid::fromString(obj.value(QStringLiteral("artwork_handle")).toString());

        if (item.source == QLatin1String("current")) {
            item.isCurrentTrack = true;
            const Track cur = m_core.m_player ? m_core.m_player->currentTrack() : Track{};
            if (cur.path.isEmpty()) {
                parsed.invalidCurrent = true;
            } else {
                item.currentTrackIdentity = artworkKeyForTrack(cur);
                if (cur.localCatalogue) {
                    if (item.recordingId.isEmpty()) {
                        item.recordingId = !cur.localCatalogue->canonicalRecording.isEmpty()
                            ? cur.localCatalogue->canonicalRecording
                            : cur.localCatalogue->recording;
                    }
                    if (item.releaseId.isEmpty()) item.releaseId = cur.localCatalogue->release;
                }
                if (item.listingId.isEmpty()) item.listingId = cur.extensionListingId;
                if (cur.hasServiceSource()) {
                    item.source = QStringLiteral("extension");
                    if (item.mediaUri.isEmpty()) item.mediaUri = cur.path;
                    if (const auto media = MediaRef::fromUri(cur.path)) {
                        item.extensionId = media->extensionId;
                        item.subjectUri = media->toUri();
                        item.mediaItem = media->item;
                    } else if (cur.extensionListing) {
                        item.extensionId = cur.extensionListing->ownerExtension;
                    }
                    item.connectionId = cur.extensionConnectionId;
                    item.artworkRef = cur.extensionArtworkRef;
                    item.sha256 = cur.extensionArtworkSha256;
                    item.subjectProvisional = cur.extensionArtworkProvisional;
                    item.subjectConnectionId = (cur.isPublicExtensionListing() || cur.extensionArtworkPublicFallback)
                        ? QString{}
                        : cur.extensionConnectionId;
                    parsed.subjectConnectionKnown = true;
                } else {
                    item.source = QStringLiteral("local");
                    item.filePath = cur.path;
                    item.directory = !cur.parentDir.isEmpty() ? cur.parentDir : QFileInfo(cur.path).absolutePath();
                }
            }
        } else if (item.source.isEmpty()) {
            if (parsed.isCoreKey) {
                item.source = QStringLiteral("core");
            } else {
                item.source = (!item.extensionId.isEmpty() || !item.artworkRef.isEmpty()
                               || !artworkHandle.isNull() || isExtensionMedia(item.mediaUri))
                    ? QStringLiteral("extension")
                    : QStringLiteral("local");
            }
        }

        item.priority = parseArtworkPriority(obj, item.isCurrentTrack);
        const int requestedPx = obj.contains(QStringLiteral("tier"))
            ? parseClampedInt(obj, QStringLiteral("tier"), 256, 16, ArtworkSizing::kMaxCoverSize)
            : parseClampedInt(obj, QStringLiteral("size"), 256, 16, ArtworkSizing::kMaxCoverSize);
        item.allowNowPlaying1024 = item.isCurrentTrack
            || item.priority == muzaiten::artwork::Priority::Critical
            || obj.value(QStringLiteral("now_playing")).toBool(false);
        item.tier = ArtworkSizing::canonicalTier(requestedPx, item.allowNowPlaying1024);

        if (item.source == QLatin1String("local")) {
            if (!item.directory.isEmpty() && item.filePath == item.directory) {
                item.filePath.clear();
            } else if (item.directory.isEmpty() && !item.filePath.isEmpty()) {
                const QFileInfo fi(item.filePath);
                if (fi.isDir()) {
                    item.directory = item.filePath;
                    item.filePath.clear();
                } else {
                    item.directory = fi.absolutePath();
                }
            }
        }

        // Resolve catalogue handle metadata when provided for extension items.
        if (item.source == QLatin1String("extension") && !artworkHandle.isNull()) {
            const auto route = m_catalogueRoutes.constFind(routeId);
            const bool hasExplicitDetail = obj.contains(QStringLiteral("detail"));
            const bool explicitDetail = obj.value(QStringLiteral("detail")).toBool(false);
            const quint64 explicitSerial = obj.contains(QStringLiteral("serial"))
                ? static_cast<quint64>(std::max<qint64>(0, obj.value(QStringLiteral("serial")).toInteger(0)))
                : 0;
            if (route == m_catalogueRoutes.cend() || !route->lastSession || route->clientId != clientId) {
                parsed.staleCatalogueHandle = true;
            } else {
                const auto *found = (hasExplicitDetail && !explicitDetail) ? nullptr : route->artwork(artworkHandle, true);
                const bool matchedDetail = (found != nullptr);
                if (!found && (!hasExplicitDetail || !explicitDetail)) found = route->artwork(artworkHandle, false);
                const quint64 matchedSerial = matchedDetail ? route->lastDetailSerial : route->lastPageSerial;
                if (!found || !matchedSerial || (explicitSerial && explicitSerial != matchedSerial)) {
                    parsed.staleCatalogueHandle = true;
                } else {
                    item.routeId = routeId;
                    item.artworkHandle = artworkHandle;
                    item.catalogueSerial = matchedSerial;
                    item.catalogueDetail = matchedDetail;
                    item.extensionId = route->extensionId;
                    item.connectionId = route->lastSession->connection.id;
                    item.artworkRef = found->ref;
                    item.sha256 = found->sha256 ? QString::fromLatin1(found->sha256->toHex()) : QString{};
                    const auto meta = route->artworkMeta(artworkHandle, matchedDetail);
                    item.subjectUri = meta.subjectUri;
                    item.mediaItem = meta.mediaItem;
                    item.subjectConnectionId = meta.subjectConnectionId;
                    item.subjectProvisional = meta.subjectProvisional;
                    parsed.subjectConnectionKnown = true;
                }
            }
        }

        if (item.subjectUri.isEmpty() && !item.mediaUri.isEmpty()) {
            if (const auto media = MediaRef::fromUri(item.mediaUri)) {
                if (item.extensionId.isEmpty()) item.extensionId = media->extensionId;
                item.subjectUri = media->toUri();
                item.mediaItem = media->item;
            }
        }
        if (!parsed.subjectConnectionKnown) {
            item.subjectConnectionId = item.connectionId;
        }

        if (const auto existingIt = mergedIndexByKey.constFind(key); existingIt != mergedIndexByKey.cend()) {
            auto &existing = mergedEntries[existingIt.value()];
            if (item.generation != existing.item.generation
                || (item.source == QLatin1String("extension") && existing.item.source == item.source
                    && (item.extensionId != existing.item.extensionId || item.connectionId != existing.item.connectionId
                        || item.subjectUri != existing.item.subjectUri
                        || item.subjectConnectionId != existing.item.subjectConnectionId
                        || item.artworkRef != existing.item.artworkRef || item.sha256 != existing.item.sha256))) {
                if (item.generation >= existing.item.generation) existing = std::move(parsed);
                continue;
            }
            existing.item.tier = std::max(existing.item.tier, item.tier);
            existing.item.allowNowPlaying1024 = existing.item.allowNowPlaying1024 || item.allowNowPlaying1024;
            if (static_cast<std::uint8_t>(item.priority) < static_cast<std::uint8_t>(existing.item.priority)) {
                existing.item.priority = item.priority;
            }
            existing.item.isCurrentTrack = existing.item.isCurrentTrack || item.isCurrentTrack;
            if (existing.item.currentTrackIdentity.isEmpty() && !item.currentTrackIdentity.isEmpty()) {
                existing.item.currentTrackIdentity = item.currentTrackIdentity;
            }
            existing.item.forceCheck = existing.item.forceCheck || item.forceCheck;
            existing.item.resident = existing.item.resident && item.resident;
            if (existing.item.recordingId.isEmpty() && !item.recordingId.isEmpty()) {
                existing.item.recordingId = item.recordingId;
            }
            if (existing.item.releaseId.isEmpty() && !item.releaseId.isEmpty()) {
                existing.item.releaseId = item.releaseId;
            }
            if (existing.item.listingId.isEmpty() && !item.listingId.isEmpty()) {
                existing.item.listingId = item.listingId;
            }
            if (existing.item.filePath.isEmpty() && !item.filePath.isEmpty()) {
                existing.item.filePath = item.filePath;
            }
            if (existing.item.directory.isEmpty() && !item.directory.isEmpty()) {
                existing.item.directory = item.directory;
            }
            if (existing.item.mediaUri.isEmpty() && !item.mediaUri.isEmpty()) {
                existing.item.mediaUri = item.mediaUri;
            }
            if (existing.item.contentId.isEmpty() && !item.contentId.isEmpty()) {
                existing.item.contentId = item.contentId;
            }
            if (existing.item.extensionId.isEmpty() && !item.extensionId.isEmpty()) {
                existing.item.extensionId = item.extensionId;
            }
            if (existing.item.connectionId.isEmpty() && !item.connectionId.isEmpty()) {
                existing.item.connectionId = item.connectionId;
            }
            if (existing.item.artworkRef.isEmpty() && !item.artworkRef.isEmpty()) {
                existing.item.artworkRef = item.artworkRef;
                existing.item.subjectProvisional = item.subjectProvisional;
            } else if (existing.item.subjectProvisional && !item.subjectProvisional && !item.artworkRef.isEmpty()) {
                existing.item.artworkRef = item.artworkRef;
                existing.item.subjectProvisional = false;
            }
            if (existing.item.sha256.isEmpty() && !item.sha256.isEmpty()) {
                existing.item.sha256 = item.sha256;
            }
            if (existing.item.subjectUri.isEmpty() && !item.subjectUri.isEmpty()) {
                existing.item.subjectUri = item.subjectUri;
            }
            if (existing.item.mediaItem.isEmpty() && !item.mediaItem.isEmpty()) {
                existing.item.mediaItem = item.mediaItem;
            }
            if (!existing.subjectConnectionKnown && parsed.subjectConnectionKnown) {
                existing.item.subjectConnectionId = item.subjectConnectionId;
                existing.subjectConnectionKnown = true;
            } else if (existing.item.subjectConnectionId.isEmpty() && !existing.subjectConnectionKnown
                       && !item.subjectConnectionId.isEmpty()) {
                existing.item.subjectConnectionId = item.subjectConnectionId;
            }
            if (existing.item.artworkHandle.isNull() && !item.artworkHandle.isNull()) {
                existing.item.routeId = item.routeId;
                existing.item.artworkHandle = item.artworkHandle;
                existing.item.catalogueSerial = item.catalogueSerial;
                existing.item.catalogueDetail = item.catalogueDetail;
                existing.staleCatalogueHandle = parsed.staleCatalogueHandle;
            }
            if ((existing.item.source == QLatin1String("core") || existing.invalidCurrent)
                && !parsed.invalidCurrent
                && (item.source == QLatin1String("local") || item.source == QLatin1String("extension"))) {
                existing.item.source = item.source;
                existing.invalidCurrent = false;
                existing.staleCatalogueHandle = parsed.staleCatalogueHandle;
            }
            continue;
        }

        mergedIndexByKey.insert(key, mergedEntries.size());
        mergedEntries.push_back(std::move(parsed));
    }

    for (ParsedSyncEntry &parsed : mergedEntries) {
        ArtworkSyncItem item = std::move(parsed.item);
        const QString key = item.key;
        client.rank.append(key);
        const bool isCoreKey = parsed.isCoreKey;
        const bool invalidCurrent = parsed.invalidCurrent;
        const bool staleCatalogueHandle = parsed.staleCatalogueHandle;

        // Preserve firstSeenMs from previous desired entry so smooth scrolling never resets dwell.
        const auto prevIt = oldDesired.find(key);
        const bool hadPrev = (prevIt != oldDesired.end());
        const qint64 firstSeenMs = hadPrev ? prevIt->firstSeenMs : nowMs;

        // Fill missing extension artworkRef from AppCore's extension metadata cache (respecting public->any pin rule)
        // before computing dedup keys or falling back to Core.
        if (item.artworkRef.isEmpty() && !item.mediaUri.isEmpty()
            && (item.source == QLatin1String("extension")
                || (item.source == QLatin1String("local")
                    && item.mediaUri.startsWith(QLatin1String("muzaiten-ext:"))))) {
            if (const auto hint = m_core.lookupCachedExtensionArtwork(
                    item.mediaUri, item.connectionId, &item.metaCacheBlockedByPin)) {
                item.source = QStringLiteral("extension");
                if (item.extensionId.isEmpty()) item.extensionId = hint->extensionId;
                item.artworkRef = hint->artworkRef;
                item.subjectProvisional = hint->provisional;
                item.subjectConnectionId = hint->isPublic
                    ? QString{}
                    : (!hint->connectionId.isEmpty() ? hint->connectionId : item.connectionId);
                parsed.subjectConnectionKnown = true;
                if (item.sha256.isEmpty() && !hint->artworkSha256.isEmpty()) item.sha256 = hint->artworkSha256;
                if (item.listingId.isEmpty() && !hint->listingId.isEmpty()) item.listingId = hint->listingId;
                if (item.recordingId.isEmpty() && !hint->recordingId.isEmpty()) item.recordingId = hint->recordingId;
                if (item.releaseId.isEmpty() && !hint->releaseId.isEmpty()) item.releaseId = hint->releaseId;
                item.metaCacheFilled = true;
            }
        }
        if (item.source == QLatin1String("local") && item.directory.isEmpty() && item.filePath.isEmpty()
            && !item.subjectUri.isEmpty() && !item.extensionId.isEmpty()) {
            item.source = QStringLiteral("extension");
        }

        if (item.source == QLatin1String("extension") && !staleCatalogueHandle && !item.resident) {
            item.transport = artworkTransport(item.extensionId);
            const bool refresh = item.forceCheck && (!hadPrev || !prevIt->item.forceCheck
                || item.generation < 0 || item.generation != prevIt->item.generation);
            // Umber may change both the request key and generation on a
            // timed retry. Supersession belongs to the scoped subject.
            const auto live = item.subjectUri.isEmpty() ? Version{} :
                m_artworkVersions.value({item.extensionId, item.subjectConnectionId, item.subjectUri, QString{}}).lock();
            if (live && live->withdrawn && live->withdrawn->ref == item.artworkRef
                && live->withdrawn->sha == item.sha256 && live->withdrawn->provisional == item.subjectProvisional) {
                // A withdrawn descriptor cannot revoke the newer image. Use
                // the current scoped subject, or pause while it is in flight.
                const auto hit = store->probeExtensionSubject(item.extensionId.toStdString(),
                    item.subjectConnectionId.toStdString(), item.subjectUri.toStdString(),
                    item.tier, item.allowNowPlaying1024);
                auto result = live->publishedTier && hit.hit && !hit.provisional
                    ? buildArtworkSyncResultObject(key, QStringLiteral("ready"),
                        QFile::decodeName(QByteArray::fromStdString(hit.path)),
                        QString::fromStdString(hit.contentId), hit.tier, hit.opaque, hit.avgRgb)
                    : buildArtworkSyncResultObject(key, QStringLiteral("transient_missing"),
                        {}, {}, 0, true, std::nullopt);
                if (item.generation >= 0) result.insert(QStringLiteral("generation"), item.generation);
                syncResults.append(result);
                DesiredArtworkEntry entry;
                entry.item = std::move(item);
                entry.completed = true;
                newDesired.insert(key, std::move(entry));
                continue;
            }
            item.version = artworkVersion(item.extensionId, item.subjectConnectionId, item.subjectUri,
                                          item.artworkRef, item.sha256, item.subjectProvisional, refresh);
        }

        const auto emitSyncTelemetry = [&](const QString &verdict, const QString &reasonCode,
                                           int deliveredTier = 0, bool viaCore = false) {
            if (!m_telemetry.enabled()) return;
            muzaiten::runtime::ArtworkTelemetryEvent ev;
            ev.event = QStringLiteral("sync_item");
            ev.subjectKey = key;
            ev.verdict = verdict;
            ev.reasonCode = reasonCode;
            ev.source = item.source;
            ev.extensionId = item.extensionId;
            ev.accountHash = m_telemetry.hashAccountId(item.connectionId);
            ev.tier = item.tier;
            ev.deliveredTier = deliveredTier;
            ev.forceCheck = item.forceCheck;
            ev.metaCacheHit = item.metaCacheFilled;
            ev.metaCacheBlockedByPin = item.metaCacheBlockedByPin;
            ev.coreFallback = viaCore;
            ev.clientId = static_cast<qint64>(clientId);
            m_telemetry.emitEvent(std::move(ev));
        };

        if (item.source == QLatin1String("local")) {
            // Keep recent misses eligible for a file-created notification even
            // after the client has withdrawn them from active demand.
            if (client.localDirectories.size() >= 2 * kArtworkSyncMaxItems
                && !client.localDirectories.contains(key))
                client.localDirectories.clear();
            client.localDirectories.insert(key, QFile::encodeName(item.directory));
            item.negativeCacheKey = localArtworkNegativeKey(item.directory, item.filePath, item.tier);
            item.storeDedupKey = muzaiten::artwork::ArtworkStore::localJobKey(
                QFile::encodeName(item.directory).toStdString(),
                QFile::encodeName(item.filePath).toStdString(),
                item.tier);
        } else if (item.source == QLatin1String("extension")) {
            const QString effectiveDedupRef = !item.artworkRef.isEmpty()
                ? item.artworkRef
                : (!item.mediaItem.isEmpty() ? (QStringLiteral("item:") + item.mediaItem) : QString{});
            item.negativeCacheKey = extensionArtworkNegativeKey(
                item.extensionId, item.connectionId, effectiveDedupRef, item.sha256, item.tier);
            item.storeDedupKey = muzaiten::artwork::ArtworkStore::extensionLookupJobKey(
                item.extensionId.toUtf8().toStdString(),
                item.connectionId.toUtf8().toStdString(),
                effectiveDedupRef.toUtf8().toStdString(),
                item.sha256.toUtf8().toStdString(),
                item.tier);
        }

        // Resident items need no display delivery. Evidence can still be incomplete.
        if (item.resident) {
            if (isValidSha256HexString(item.contentId)) {
                if (item.source == QLatin1String("extension")) {
                    reconcileExtensionArtwork(item.subjectUri, item.subjectConnectionId, item.contentId.toStdString());
                    extTouches.emplace_back(item.contentId.toStdString(), item.tier);
                } else {
                    if (item.source == QLatin1String("local") && !item.isCoreFallbackLocal)
                        reconcileLocalArtwork(item.directory, item.filePath, item.contentId.toStdString(), item.tier);
                    localTouches.emplace_back(item.contentId.toStdString(), item.tier);
                }
            } else if (item.source == QLatin1String("local") && (!item.directory.isEmpty() || !item.filePath.isEmpty())) {
                const auto probe = store->probeLocal(
                    QFile::encodeName(item.directory).toStdString(),
                    QFile::encodeName(item.filePath).toStdString(),
                    item.tier, item.allowNowPlaying1024);
                if (probe.hit) {
                    if (!item.isCoreFallbackLocal) reconcileLocalArtwork(item.directory, item.filePath, probe.contentId, item.tier);
                    localTouches.emplace_back(probe.contentId, probe.tier);
                }
            } else if (item.source == QLatin1String("extension") && !item.extensionId.isEmpty()) {
                const auto request = coverRequest(item.extensionId, item.subjectConnectionId, item.subjectUri,
                                                  item.artworkRef, item.sha256, item.subjectProvisional);
                const auto probe = store->selectExtension(request, item.tier, item.allowNowPlaying1024).probe;
                if (probe.hit) {
                    reconcileExtensionArtwork(item.subjectUri, item.subjectConnectionId, probe.contentId);
                    extTouches.emplace_back(probe.contentId, probe.tier);
                }
            }
            DesiredArtworkEntry entry;
            entry.item = std::move(item);
            entry.firstSeenMs = firstSeenMs;
            entry.admitted = false;
            entry.completed = true;
            newDesired.insert(key, std::move(entry));
            continue;
        }

        if (invalidCurrent) {
            syncResults.append(buildArtworkSyncResultObject(
                key, QStringLiteral("definitive_missing"), {}, {}, 0, true, std::nullopt));
            DesiredArtworkEntry entry;
            entry.item = std::move(item);
            entry.firstSeenMs = firstSeenMs;
            entry.completed = true;
            newDesired.insert(key, std::move(entry));
            continue;
        }

        auto emitWarmReady = [&](const muzaiten::artwork::ProbeResult &probe, bool isExtTouch,
                                 const QString &pal, const QString &ph,
                                 const QString &reasonCode, bool viaCore = false) {
            if (!viaCore && isExtTouch) {
                reconcileExtensionArtwork(item.subjectUri, item.subjectConnectionId, probe.contentId);
                if (!probe.provisional) recoverArtworkOriginal(item, probe);
            } else if (!viaCore && !item.isCoreFallbackLocal)
                reconcileLocalArtwork(item.directory, item.filePath, probe.contentId, item.tier);
            emitSyncTelemetry(QStringLiteral("ready"), reasonCode, probe.tier, viaCore);
            const QString path = QFile::decodeName(QByteArray::fromStdString(probe.path));
            const QString contentId = QString::fromStdString(probe.contentId);
            if (isExtTouch) {
                extTouches.emplace_back(probe.contentId, probe.tier);
            } else {
                localTouches.emplace_back(probe.contentId, probe.tier);
            }
            if (item.isCurrentTrack && m_core.m_player
                && item.currentTrackIdentity == artworkKeyForTrack(m_core.m_player->currentTrack())) {
                m_currentArtworkTrackIdentity = item.currentTrackIdentity;
                m_currentArtworkKey = contentId + QLatin1Char('-') + QString::number(probe.tier);
                m_currentArtworkPath = path;
            }
            syncResults.append(buildArtworkSyncResultObject(
                key, QStringLiteral("ready"), path, contentId, probe.tier, probe.opaque, probe.avgRgb, pal, ph));
            DesiredArtworkEntry entry;
            entry.item = std::move(item);
            entry.firstSeenMs = firstSeenMs;
            entry.completed = true;
            newDesired.insert(key, std::move(entry));
        };

        auto tryCoreFallback = [&](CoreArtworkLookup &lookupOut, bool allowLowerTierFallback) -> bool {
            if (item.recordingId.isEmpty() && item.releaseId.isEmpty()) {
                return false;
            }
            auto *core = getCoreReader();
            if (core == nullptr) return false;
            lookupOut = resolveArtworkViaCore(
                core, item.recordingId, item.releaseId, item.preferRelease, item.tier,
                item.allowNowPlaying1024, /*hintsOnly=*/false, allowLowerTierFallback);
            item.corePaletteHex = lookupOut.paletteHex;
            item.corePlaceholderHex = lookupOut.placeholderHex;
            if (!lookupOut.contentId.isEmpty()) item.coreContentId = lookupOut.contentId;
            if (lookupOut.warmHit.hit) {
                const QString coreReason = (lookupOut.warmHit.tier >= item.tier)
                    ? QStringLiteral("ready_core_exact")
                    : QStringLiteral("ready_core_lower_tier");
                emitWarmReady(lookupOut.warmHit, lookupOut.warmHitIsExtension,
                              lookupOut.paletteHex, lookupOut.placeholderHex,
                              coreReason, /*viaCore=*/true);
                return true;
            }
            return false;
        };

        // Non-resident items:
        // 1. Direct alias warm hit in ArtworkStore (local file's own art ALWAYS wins over Core).
        // 2. Core cross-service resolution (direct depicted-by -> localFilePaths -> 1-hop similar-cover).
        // 3. Dwell-gated cold work (returning immediate "pending" with palette/placeholder if Core knew them).
        if (item.source == QLatin1String("core")
            || (item.source == QLatin1String("local") && item.directory.isEmpty() && item.filePath.isEmpty())) {
            CoreArtworkLookup coreLookup;
            if (tryCoreFallback(coreLookup, /*allowLowerTierFallback=*/true)) {
                continue;
            }
            if (!coreLookup.fallbackLocalPath.isEmpty()) {
                item.source = QStringLiteral("local");
                item.filePath = coreLookup.fallbackLocalPath;
                item.directory = QFileInfo(item.filePath).absolutePath();
                item.isCoreFallbackLocal = true;
                item.negativeCacheKey = localArtworkNegativeKey(item.directory, item.filePath, item.tier);
                item.storeDedupKey = muzaiten::artwork::ArtworkStore::localJobKey(
                    QFile::encodeName(item.directory).toStdString(),
                    QFile::encodeName(item.filePath).toStdString(),
                    item.tier);
                if (!item.corePaletteHex.isEmpty() || !item.corePlaceholderHex.isEmpty() || !item.coreContentId.isEmpty()) {
                    syncResults.append(buildArtworkSyncResultObject(
                        key, QStringLiteral("pending"), {}, item.coreContentId, 0, true, std::nullopt,
                        item.corePaletteHex, item.corePlaceholderHex));
                }
            } else {
                const bool isExtensionKey = key.startsWith(QLatin1String("muzaiten-ext:"));
                const QString missStatus = isExtensionKey
                    ? QStringLiteral("transient_missing")
                    : (isCoreKey || item.source == QLatin1String("core")
                        ? QStringLiteral("missing")
                        : QStringLiteral("definitive_missing"));
                const bool hasPh = !item.corePlaceholderHex.isEmpty() || !item.corePaletteHex.isEmpty();
                emitSyncTelemetry(
                    hasPh ? QStringLiteral("thumbhash_only") : QStringLiteral("fallback"),
                    item.metaCacheBlockedByPin
                        ? QStringLiteral("miss_meta_cache_pin_mismatch")
                        : (isExtensionKey
                            ? QStringLiteral("miss_empty_ext_ref_and_no_cache")
                            : QStringLiteral("miss_local_file_missing")),
                    0, /*viaCore=*/true);
                syncResults.append(buildArtworkSyncResultObject(
                    key, missStatus, {}, item.coreContentId, 0, true, std::nullopt,
                    item.corePaletteHex, item.corePlaceholderHex));
                DesiredArtworkEntry entry;
                entry.item = std::move(item);
                entry.firstSeenMs = firstSeenMs;
                entry.completed = true;
                newDesired.insert(key, std::move(entry));
                continue;
            }
        } else if (item.source == QLatin1String("local")) {
            if (item.forceCheck) {
                m_localArtworkMisses.remove(item.negativeCacheKey);
            } else {
                // 1. Direct alias hit in ArtworkStore (local file's own art ALWAYS wins over Core).
                const auto probe = store->probeLocal(
                    QFile::encodeName(item.directory).toStdString(),
                    QFile::encodeName(item.filePath).toStdString(),
                    item.tier, item.allowNowPlaying1024);
                if (probe.hit) {
                    m_localArtworkMisses.remove(item.negativeCacheKey);
                    emitWarmReady(probe, /*isExtTouch=*/false, {}, {}, QStringLiteral("ready_local_probe"));
                    continue;
                }
                if (localArtworkMissCurrent(item.negativeCacheKey, item.directory, item.filePath)) {
                    // Local file was already confirmed missing: Core fallback may now supply art.
                    CoreArtworkLookup coreLookup;
                    if (tryCoreFallback(coreLookup, /*allowLowerTierFallback=*/true)) {
                        continue;
                    }
                    bool switchedToFallbackLocal = false;
                    if (!coreLookup.fallbackLocalPath.isEmpty()
                        && coreLookup.fallbackLocalPath != item.filePath) {
                        const QString fbDir = QFileInfo(coreLookup.fallbackLocalPath).absolutePath();
                        const QString fbNegKey = localArtworkNegativeKey(
                            fbDir, coreLookup.fallbackLocalPath, item.tier);
                        if (!localArtworkMissCurrent(fbNegKey, fbDir, coreLookup.fallbackLocalPath)) {
                            item.filePath = coreLookup.fallbackLocalPath;
                            item.directory = fbDir;
                            item.isCoreFallbackLocal = true;
                            item.negativeCacheKey = fbNegKey;
                            item.storeDedupKey = muzaiten::artwork::ArtworkStore::localJobKey(
                                QFile::encodeName(item.directory).toStdString(),
                                QFile::encodeName(item.filePath).toStdString(),
                                item.tier);
                            if (!item.corePaletteHex.isEmpty() || !item.corePlaceholderHex.isEmpty() || !item.coreContentId.isEmpty()) {
                                syncResults.append(buildArtworkSyncResultObject(
                                    key, QStringLiteral("pending"), {}, item.coreContentId, 0, true, std::nullopt,
                                    item.corePaletteHex, item.corePlaceholderHex));
                            }
                            switchedToFallbackLocal = true;
                        }
                    }
                    if (!switchedToFallbackLocal) {
                        const bool hasPh = !item.corePlaceholderHex.isEmpty() || !item.corePaletteHex.isEmpty();
                        emitSyncTelemetry(
                            hasPh ? QStringLiteral("thumbhash_only") : QStringLiteral("fallback"),
                            QStringLiteral("miss_negative_cached"));
                        syncResults.append(buildArtworkSyncResultObject(
                            key, QStringLiteral("definitive_missing"), {}, item.coreContentId, 0, true, std::nullopt,
                            item.corePaletteHex, item.corePlaceholderHex));
                        DesiredArtworkEntry entry;
                        entry.item = std::move(item);
                        entry.firstSeenMs = firstSeenMs;
                        entry.completed = true;
                        newDesired.insert(key, std::move(entry));
                        continue;
                    }
                } else {
                    // Cold local file: NEVER let warm Core art pre-empt decoding the file's own art.
                    // Fetch Core palette/placeholder hints only for instant pending previews.
                    if (!item.recordingId.isEmpty() || !item.releaseId.isEmpty()) {
                        if (auto *core = getCoreReader()) {
                            const CoreArtworkLookup hints = resolveArtworkViaCore(
                                core, item.recordingId, item.releaseId, item.preferRelease,
                                item.tier, item.allowNowPlaying1024, /*hintsOnly=*/true);
                            item.corePaletteHex = hints.paletteHex;
                            item.corePlaceholderHex = hints.placeholderHex;
                        }
                    }
                    if (!item.corePaletteHex.isEmpty() || !item.corePlaceholderHex.isEmpty()) {
                        syncResults.append(buildArtworkSyncResultObject(
                            key, QStringLiteral("pending"), {}, {}, 0, true, std::nullopt,
                            item.corePaletteHex, item.corePlaceholderHex));
                    }
                }
            }
        } else if (item.source == QLatin1String("extension")) {
            const bool hasLiveCatalogueHandle = !staleCatalogueHandle && m_core.m_extensions != nullptr
                && !item.routeId.isNull() && !item.artworkHandle.isNull()
                && item.catalogueSerial > 0
                && m_catalogueRoutes.contains(item.routeId)
                && m_core.m_extensions->hasCatalogueRoute(item.routeId);
            const bool canFetchByRefOrItem = !staleCatalogueHandle && m_core.m_extensions != nullptr
                && !item.extensionId.isEmpty()
                && (!item.artworkRef.isEmpty() || (!item.mediaItem.isEmpty() && !item.metaCacheBlockedByPin))
                && m_core.m_extensions->canFetchTrackArtwork(item.extensionId, item.connectionId);
            const bool extFetchable = hasLiveCatalogueHandle || canFetchByRefOrItem;
            if (item.forceCheck) {
                m_extensionArtworkMisses.remove(item.negativeCacheKey);
                if (!extFetchable) {
                    // Cause 4 fix: forceCheck must NEVER disable Core fallback when extension fetch is unavailable.
                    CoreArtworkLookup coreLookup;
                    if (tryCoreFallback(coreLookup, /*allowLowerTierFallback=*/true)) {
                        continue;
                    }
                    if (!coreLookup.fallbackLocalPath.isEmpty()) {
                        item.source = QStringLiteral("local");
                        item.filePath = coreLookup.fallbackLocalPath;
                        item.directory = QFileInfo(item.filePath).absolutePath();
                        item.isCoreFallbackLocal = true;
                        item.negativeCacheKey = localArtworkNegativeKey(item.directory, item.filePath, item.tier);
                        item.storeDedupKey = muzaiten::artwork::ArtworkStore::localJobKey(
                            QFile::encodeName(item.directory).toStdString(),
                            QFile::encodeName(item.filePath).toStdString(),
                            item.tier);
                        if (!item.corePaletteHex.isEmpty() || !item.corePlaceholderHex.isEmpty() || !item.coreContentId.isEmpty()) {
                            syncResults.append(buildArtworkSyncResultObject(
                                key, QStringLiteral("pending"), {}, item.coreContentId, 0, true, std::nullopt,
                                item.corePaletteHex, item.corePlaceholderHex));
                        }
                    }
                }
            } else {
                const auto request = coverRequest(item.extensionId, item.subjectConnectionId, item.subjectUri,
                                                  item.artworkRef, item.sha256, item.subjectProvisional);
                const auto choice = store->selectExtension(request, item.tier, item.allowNowPlaying1024);
                if (choice.probe.hit && (!choice.needsValidation || !extFetchable)) {
                    store->backfillExtension(request, choice);
                    m_extensionArtworkMisses.remove(item.negativeCacheKey);
                    const auto reason = choice.fromSubject ? QStringLiteral("ready_ext_subject_alias")
                        : item.metaCacheFilled ? QStringLiteral("ready_via_meta_cache_alias")
                                               : QStringLiteral("ready_direct_ext_alias");
                    emitWarmReady(choice.probe, /*isExtTouch=*/true, {}, {}, reason);
                    continue;
                }
                CoreArtworkLookup coreLookup;
                if (tryCoreFallback(coreLookup, /*allowLowerTierFallback=*/!extFetchable)) {
                    continue;
                }
                if (!extFetchable && !coreLookup.fallbackLocalPath.isEmpty()) {
                    item.source = QStringLiteral("local");
                    item.filePath = coreLookup.fallbackLocalPath;
                    item.directory = QFileInfo(item.filePath).absolutePath();
                    item.isCoreFallbackLocal = true;
                    item.negativeCacheKey = localArtworkNegativeKey(item.directory, item.filePath, item.tier);
                    item.storeDedupKey = muzaiten::artwork::ArtworkStore::localJobKey(
                        QFile::encodeName(item.directory).toStdString(),
                        QFile::encodeName(item.filePath).toStdString(),
                        item.tier);
                    if (!item.corePaletteHex.isEmpty() || !item.corePlaceholderHex.isEmpty() || !item.coreContentId.isEmpty()) {
                        syncResults.append(buildArtworkSyncResultObject(
                            key, QStringLiteral("pending"), {}, item.coreContentId, 0, true, std::nullopt,
                            item.corePaletteHex, item.corePlaceholderHex));
                    }
                } else if (!extFetchable) {
                    const bool hasPh = !item.corePlaceholderHex.isEmpty() || !item.corePaletteHex.isEmpty();
                    const QString missReason = (m_core.m_extensions == nullptr)
                        ? QStringLiteral("miss_helper_unavailable")
                        : (item.metaCacheBlockedByPin
                            ? QStringLiteral("miss_meta_cache_pin_mismatch")
                            : QStringLiteral("miss_empty_ext_ref_and_no_cache"));
                    emitSyncTelemetry(
                        hasPh ? QStringLiteral("thumbhash_only") : QStringLiteral("fallback"),
                        missReason);
                    syncResults.append(buildArtworkSyncResultObject(
                        key, QStringLiteral("transient_missing"), {}, item.coreContentId, 0, true, std::nullopt,
                        item.corePaletteHex, item.corePlaceholderHex));
                    DesiredArtworkEntry entry;
                    entry.item = std::move(item);
                    entry.firstSeenMs = firstSeenMs;
                    entry.completed = true;
                    newDesired.insert(key, std::move(entry));
                    continue;
                } else if (m_extensionArtworkMisses.contains(item.negativeCacheKey)) {
                    const bool hasPh = !item.corePlaceholderHex.isEmpty() || !item.corePaletteHex.isEmpty();
                    emitSyncTelemetry(
                        hasPh ? QStringLiteral("thumbhash_only") : QStringLiteral("fallback"),
                        QStringLiteral("miss_negative_cached"));
                    syncResults.append(buildArtworkSyncResultObject(
                        key, QStringLiteral("definitive_missing"), {}, item.coreContentId, 0, true, std::nullopt,
                        item.corePaletteHex, item.corePlaceholderHex));
                    DesiredArtworkEntry entry;
                    entry.item = std::move(item);
                    entry.firstSeenMs = firstSeenMs;
                    entry.completed = true;
                    newDesired.insert(key, std::move(entry));
                    continue;
                } else if (!item.corePaletteHex.isEmpty() || !item.corePlaceholderHex.isEmpty() || !item.coreContentId.isEmpty()) {
                    syncResults.append(buildArtworkSyncResultObject(
                        key, QStringLiteral("pending"), {}, item.coreContentId, 0, true, std::nullopt,
                        item.corePaletteHex, item.corePlaceholderHex));
                }
            }
            if (item.source == QLatin1String("extension") && !extFetchable) {
                const bool hasPh = !item.corePlaceholderHex.isEmpty() || !item.corePaletteHex.isEmpty();
                const QString missReason = (m_core.m_extensions == nullptr)
                    ? QStringLiteral("miss_helper_unavailable")
                    : (item.metaCacheBlockedByPin
                        ? QStringLiteral("miss_meta_cache_pin_mismatch")
                        : QStringLiteral("miss_empty_ext_ref_and_no_cache"));
                emitSyncTelemetry(
                    hasPh ? QStringLiteral("thumbhash_only") : QStringLiteral("fallback"),
                    missReason);
                syncResults.append(buildArtworkSyncResultObject(
                    key, QStringLiteral("transient_missing"), {}, item.coreContentId, 0, true, std::nullopt,
                    item.corePaletteHex, item.corePlaceholderHex));
                DesiredArtworkEntry entry;
                entry.item = std::move(item);
                entry.firstSeenMs = firstSeenMs;
                entry.completed = true;
                newDesired.insert(key, std::move(entry));
                continue;
            }
        } else {
            continue;
        }
        emitSyncTelemetry(QStringLiteral("pending"), QStringLiteral("ready_in_flight_pending"));

        DesiredArtworkEntry entry;
        const bool unchanged = hadPrev && !prevIt->completed && prevIt->sameDemand(item)
            && prevIt->item.generation == item.generation
            && prevIt->item.routeId == item.routeId && prevIt->item.artworkHandle == item.artworkHandle
            && (!item.forceCheck || item.generation >= 0);
        if (unchanged) {
            entry = *prevIt;
        } else {
            entry.firstSeenMs = nowMs;
            entry.demandUs = demandUs;
        }
        entry.item = std::move(item);
        newDesired.insert(key, std::move(entry));
    }

    client.desired = std::move(newDesired);
    for (const auto &old : std::as_const(oldDesired)) {
        if (!old.flight) continue;
        droppedJobs.append(old.flight);
        if (!client.desired.contains(old.item.key)) {
            auto result = buildArtworkSyncResultObject(
                old.item.key, QStringLiteral("superseded"), {}, {}, 0, true, std::nullopt);
            if (old.item.generation >= 0) result.insert(QStringLiteral("generation"), old.item.generation);
            enqueueArtworkReadyItem(clientId, std::move(result));
        }
    }
    for (qsizetype i = 0; i < syncResults.size(); ++i) {
        auto result = syncResults.at(i).toObject();
        const auto entry = client.desired.constFind(result.value(QStringLiteral("key")).toString());
        if (entry != client.desired.cend() && entry->item.generation >= 0) {
            result.insert(QStringLiteral("generation"), entry->item.generation);
            syncResults[i] = result;
        }
    }

    // Batched LRU touches in one transaction per source kind.
    std::size_t touched = 0;
    if (!localTouches.empty()) {
        touched += store->touchRenditions(localTouches, /*isExtensionDelivery=*/false);
    }
    if (!extTouches.empty()) {
        touched += store->touchRenditions(extTouches, /*isExtensionDelivery=*/true);
    }

    // Reconcile pending ArtworkStore / Catalogue / ExtensionHost queues against the union of desired keys.
    reconcileAllArtworkSyncQueues(droppedJobs);

    // Immediately admit P0 critical items (and any P1/P2 items whose dwell/idle thresholds are already satisfied).
    pumpArtworkSyncAdmissions();

    int pendingCount = 0;
    for (auto it = client.desired.cbegin(); it != client.desired.cend(); ++it) {
        if (!it->item.resident && !it->completed) ++pendingCount;
    }

    return {
        {QStringLiteral("results"), syncResults},
        {QStringLiteral("pending"), pendingCount},
        {QStringLiteral("touched"), static_cast<qint64>(touched)},
    };
}

muzaiten::domain::CoreStore *RuntimeIpcV2::ensureArtworkSyncCoreReader()
{
    if (m_shuttingDown || !m_core.m_selectedHistory) {
        resetArtworkSyncCoreReader();
        return nullptr;
    }
    scheduleIdleMemoryTrim();
    const auto corePath = m_core.m_selectedHistory->corePath();
    const QString targetFile = corePath.filePath();
    const std::string targetGen = corePath.generationId().text();
    if (!m_artworkSyncCoreReader
        || m_artworkSyncCoreFilePath != targetFile
        || m_artworkSyncCoreGeneration != targetGen) {
        resetArtworkSyncCoreReader();
        if (auto opened = muzaiten::domain::CoreStore::openReusableReader(corePath)) {
            m_artworkSyncCoreReader.emplace(std::move(*opened));
            m_artworkSyncCoreFilePath = targetFile;
            m_artworkSyncCoreGeneration = targetGen;
        }
    }
    return m_artworkSyncCoreReader ? &*m_artworkSyncCoreReader : nullptr;
}

void RuntimeIpcV2::resetArtworkSyncCoreReader()
{
    m_artworkSyncCoreReader.reset();
    m_artworkSyncCoreFilePath.clear();
    m_artworkSyncCoreGeneration.clear();
}

RuntimeIpcV2::CoreArtworkLookup RuntimeIpcV2::resolveArtworkViaCore(
    muzaiten::domain::CoreStore *coreReader,
    const QString &recordingId,
    const QString &releaseId,
    bool preferRelease,
    int tier,
    bool allowNowPlaying1024,
    bool hintsOnly,
    bool allowLowerTierFallback)
{
    CoreArtworkLookup out;
    if ((recordingId.isEmpty() && releaseId.isEmpty()) || !m_core.m_selectedHistory) {
        return out;
    }

    muzaiten::domain::CoreStore *core = coreReader ? coreReader : ensureArtworkSyncCoreReader();
    if (core == nullptr) return out;

    const std::string recStd = recordingId.startsWith(QLatin1String("recording_"))
        ? recordingId.toStdString()
        : std::string{};
    std::string relStd = releaseId.startsWith(QLatin1String("release_"))
        ? releaseId.toStdString()
        : std::string{};
    if (recStd.empty() && relStd.empty()) return out;

    // When a caller (e.g. a playlist row or "core:<recording_id>") only knows
    // recording_id, also resolve its owning release_* from Core so release-first
    // depicted-by evidence, palettes, placeholders, and similar-cover links apply.
    if (relStd.empty() && !recStd.empty()) {
        if (const auto sources = core->recordingSources(recStd)) {
            for (const auto &src : *sources) {
                for (const auto &binding : src.bindings) {
                    if (binding.release && binding.release->starts_with("release_")) {
                        relStd = *binding.release;
                        break;
                    }
                }
                if (!relStd.empty()) break;
            }
        }
    }

    const auto res = core->resolveArtworkForSubject(recStd, relStd, preferRelease);
    if (!res) return out;
    out.resolved = true;

    const auto extractBestHints = [&](const std::vector<muzaiten::domain::CoreStore::ResolvedCoreArtwork> &list) {
        for (const auto &art : list) {
            if (out.paletteHex.isEmpty() && !art.paletteBytes.empty()) {
                out.paletteHex = bytesToLowerHexString(art.paletteBytes);
            }
            if (out.placeholderHex.isEmpty() && !art.placeholderBytes.empty()) {
                out.placeholderHex = bytesToLowerHexString(art.placeholderBytes);
            }
            if (!out.paletteHex.isEmpty() && !out.placeholderHex.isEmpty()) break;
        }
    };
    extractBestHints(res->direct);
    for (const auto &art : res->direct) {
        if (!art.sha256Hex.empty()) {
            out.contentId = QString::fromStdString(art.sha256Hex);
            break;
        }
    }
    if (out.paletteHex.isEmpty() || out.placeholderHex.isEmpty()) {
        extractBestHints(res->similarNeighbors);
    }
    if (hintsOnly) return out;

    auto *store = ensureArtworkStore();

    // 1. Direct depicted-by (already ordered release-first or recording-first by CoreStore).
    for (const auto &art : res->direct) {
        const auto probe = store->probeByContentId(
            art.sha256Hex, tier, allowNowPlaying1024, allowLowerTierFallback);
        if (probe.hit) {
            out.warmHit = probe;
            out.contentId = QString::fromStdString(probe.contentId);
            if (!art.paletteBytes.empty()) out.paletteHex = bytesToLowerHexString(art.paletteBytes);
            if (!art.placeholderBytes.empty()) out.placeholderHex = bytesToLowerHexString(art.placeholderBytes);
            return out;
        }
    }

    // 2. Local files linked to this recording via recordingSources().
    for (const std::string &localPath : res->localFilePaths) {
        if (localPath.empty()) continue;
        const auto probe = store->probeLocal("", localPath, tier, allowNowPlaying1024);
        if (probe.hit) {
            out.warmHit = probe;
            out.warmHitIsExtension = false;
            out.contentId = QString::fromStdString(probe.contentId);
            return out;
        }
        if (out.fallbackLocalPath.isEmpty()) {
            const QString qPath = QFile::decodeName(QByteArray::fromStdString(localPath));
            const QFileInfo fi(qPath);
            if (fi.exists() && fi.isFile() && fi.isReadable()) {
                out.fallbackLocalPath = qPath;
            }
        }
    }

    // 3. 1-hop accepted similar-cover neighbors.
    for (const auto &art : res->similarNeighbors) {
        const auto probe = store->probeByContentId(
            art.sha256Hex, tier, allowNowPlaying1024, allowLowerTierFallback);
        if (probe.hit) {
            out.warmHit = probe;
            out.contentId = QString::fromStdString(probe.contentId);
            if (!art.paletteBytes.empty()) out.paletteHex = bytesToLowerHexString(art.paletteBytes);
            if (!art.placeholderBytes.empty()) out.placeholderHex = bytesToLowerHexString(art.placeholderBytes);
            return out;
        }
    }

    return out;
}

RuntimeIpcV2::CoreArtworkLookup RuntimeIpcV2::resolveArtworkViaCoreReadOnly(
    muzaiten::domain::CoreStore *coreReader,
    const muzaiten::artwork::ArtworkStore *store,
    const QString &recordingId,
    const QString &releaseId,
    bool preferRelease,
    int tier,
    bool allowNowPlaying1024,
    bool allowLowerTierFallback) const
{
    CoreArtworkLookup out;
    if (coreReader == nullptr || (recordingId.isEmpty() && releaseId.isEmpty())) {
        return out;
    }

    const std::string recStd = recordingId.startsWith(QLatin1String("recording_"))
        ? recordingId.toStdString()
        : std::string{};
    std::string relStd = releaseId.startsWith(QLatin1String("release_"))
        ? releaseId.toStdString()
        : std::string{};
    if (recStd.empty() && relStd.empty()) return out;

    if (relStd.empty() && !recStd.empty()) {
        if (const auto sources = coreReader->recordingSources(recStd)) {
            for (const auto &src : *sources) {
                for (const auto &binding : src.bindings) {
                    if (binding.release && binding.release->starts_with("release_")) {
                        relStd = *binding.release;
                        break;
                    }
                }
                if (!relStd.empty()) break;
            }
        }
    }

    const auto res = coreReader->resolveArtworkForSubject(recStd, relStd, preferRelease);
    if (!res) return out;
    out.resolved = true;

    const auto extractBestHints = [&](const std::vector<muzaiten::domain::CoreStore::ResolvedCoreArtwork> &list) {
        for (const auto &art : list) {
            if (out.paletteHex.isEmpty() && !art.paletteBytes.empty()) {
                out.paletteHex = bytesToLowerHexString(art.paletteBytes);
            }
            if (out.placeholderHex.isEmpty() && !art.placeholderBytes.empty()) {
                out.placeholderHex = bytesToLowerHexString(art.placeholderBytes);
            }
            if (!out.paletteHex.isEmpty() && !out.placeholderHex.isEmpty()) break;
        }
    };
    extractBestHints(res->direct);
    for (const auto &art : res->direct) {
        if (!art.sha256Hex.empty()) {
            out.contentId = QString::fromStdString(art.sha256Hex);
            break;
        }
    }
    if (out.paletteHex.isEmpty() || out.placeholderHex.isEmpty()) {
        extractBestHints(res->similarNeighbors);
    }
    if (store == nullptr) return out;

    for (const auto &art : res->direct) {
        const auto probe = store->probeByContentId(
            art.sha256Hex, tier, allowNowPlaying1024, allowLowerTierFallback);
        if (probe.hit) {
            out.warmHit = probe;
            out.contentId = QString::fromStdString(probe.contentId);
            if (!art.paletteBytes.empty()) out.paletteHex = bytesToLowerHexString(art.paletteBytes);
            if (!art.placeholderBytes.empty()) out.placeholderHex = bytesToLowerHexString(art.placeholderBytes);
            return out;
        }
    }

    for (const std::string &localPath : res->localFilePaths) {
        if (localPath.empty()) continue;
        const auto probe = store->probeLocal("", localPath, tier, allowNowPlaying1024);
        if (probe.hit) {
            out.warmHit = probe;
            out.warmHitIsExtension = false;
            out.contentId = QString::fromStdString(probe.contentId);
            return out;
        }
        if (out.fallbackLocalPath.isEmpty()) {
            const QString qPath = QFile::decodeName(QByteArray::fromStdString(localPath));
            const QFileInfo fi(qPath);
            if (fi.exists() && fi.isFile() && fi.isReadable()) {
                out.fallbackLocalPath = qPath;
            }
        }
    }

    for (const auto &art : res->similarNeighbors) {
        const auto probe = store->probeByContentId(
            art.sha256Hex, tier, allowNowPlaying1024, allowLowerTierFallback);
        if (probe.hit) {
            out.warmHit = probe;
            out.contentId = QString::fromStdString(probe.contentId);
            if (!art.paletteBytes.empty()) out.paletteHex = bytesToLowerHexString(art.paletteBytes);
            if (!art.placeholderBytes.empty()) out.placeholderHex = bytesToLowerHexString(art.placeholderBytes);
            return out;
        }
    }

    return out;
}

QJsonObject RuntimeIpcV2::handleDebugTelemetryStatus()
{
    const auto st = m_telemetry.status();
    int reportingClients = 0;
    for (auto it = m_clientTelemetryStates.cbegin(); it != m_clientTelemetryStates.cend(); ++it) {
        if (it->reporting) ++reportingClients;
    }
    return {
        {QStringLiteral("enabled"), st.enabled},
        {QStringLiteral("session_id"), st.sessionId},
        {QStringLiteral("trace_path"), st.tracePath},
        {QStringLiteral("events_written"), static_cast<qint64>(st.eventsWritten)},
        {QStringLiteral("events_dropped"), static_cast<qint64>(st.eventsDropped)},
        {QStringLiteral("umber_clients_reporting"), reportingClients},
    };
}

QJsonObject RuntimeIpcV2::handleDebugTelemetrySet(const QJsonObject &args)
{
    if (!args.contains(QStringLiteral("enabled")) || !args.value(QStringLiteral("enabled")).isBool()) {
        return makeError(QStringLiteral("debug-telemetry-set requires boolean \"enabled\""),
                         QStringLiteral("invalid-request"));
    }
    const bool enable = args.value(QStringLiteral("enabled")).toBool();
    const QString pathOverride = args.value(QStringLiteral("path")).toString().trimmed();
    m_telemetry.setEnabled(enable, pathOverride);

    const auto st = m_telemetry.status();
    publishDomainEvent(
        QStringLiteral("telemetry"),
        {QStringLiteral("debug_telemetry")},
        {
            {QStringLiteral("enabled"), st.enabled},
            {QStringLiteral("session_id"), st.sessionId},
            {QStringLiteral("trace_path"), st.tracePath},
        });
    return handleDebugTelemetryStatus();
}

QJsonObject RuntimeIpcV2::handleDebugTelemetryClientState(const QJsonObject &args)
{
    const quint64 clientId = m_core.m_ipc ? m_core.m_ipc->currentIpcClientId() : 0;
    if (clientId == 0) {
        return makeError(QStringLiteral("debug-telemetry-client-state requires a connected IPC client"),
                         QStringLiteral("unavailable"));
    }
    ClientTelemetryState state;
    state.clientId = clientId;
    state.reporting = args.value(QStringLiteral("reporting")).toBool(true);
    state.view = args.value(QStringLiteral("view")).toString().trimmed();
    state.updatedMs = QDateTime::currentMSecsSinceEpoch();

    const QJsonArray rowsArr = args.value(QStringLiteral("rows")).toArray();
    constexpr qsizetype kMaxClientRows = 256;
    const qsizetype count = std::min(rowsArr.size(), kMaxClientRows);
    state.rows.reserve(static_cast<int>(count));
    for (qsizetype i = 0; i < count; ++i) {
        if (!rowsArr.at(i).isObject()) continue;
        const QJsonObject obj = rowsArr.at(i).toObject();
        ClientTelemetryRowState row;
        row.index = obj.value(QStringLiteral("index")).toInt(-1);
        row.artKey = obj.value(QStringLiteral("art_key")).toString().trimmed();
        if (row.artKey.isEmpty()) row.artKey = obj.value(QStringLiteral("key")).toString().trimmed();
        row.mediaUri = obj.value(QStringLiteral("media_uri")).toString().trimmed();
        if (row.mediaUri.isEmpty()) row.mediaUri = obj.value(QStringLiteral("path")).toString().trimmed();
        row.clientStatus = obj.value(QStringLiteral("client_status")).toString().trimmed().toLower();
        row.clientFallbackKind = obj.value(QStringLiteral("client_fallback_kind")).toString().trimmed().toLower();
        row.retryFrozen = obj.value(QStringLiteral("retry_frozen")).toBool(
            row.clientFallbackKind == QLatin1String("retry_frozen"));
        row.skippedEmptyRef = obj.value(QStringLiteral("skipped_empty_ref")).toBool(
            row.clientFallbackKind == QLatin1String("skipped_empty_ref"));
        state.rows.push_back(std::move(row));
    }
    const int acceptedRows = static_cast<int>(state.rows.size());
    if (!state.reporting && state.rows.isEmpty()) {
        m_clientTelemetryStates.remove(clientId);
    } else {
        m_clientTelemetryStates.insert(clientId, std::move(state));
    }

    int reportingClients = 0;
    for (auto it = m_clientTelemetryStates.cbegin(); it != m_clientTelemetryStates.cend(); ++it) {
        if (it->reporting) ++reportingClients;
    }
    return {
        {QStringLiteral("session_id"), m_telemetry.sessionId()},
        {QStringLiteral("accepted_rows"), acceptedRows},
        {QStringLiteral("umber_clients_reporting"), reportingClients},
    };
}

QJsonObject RuntimeIpcV2::handleDebugTelemetryExplainArtwork(const QJsonObject &args)
{
    const QString view = args.value(QStringLiteral("view")).toString(QStringLiteral("queue")).trimmed().toLower();
    const bool onlyMissing = args.value(QStringLiteral("only_missing")).toBool(false);
    const int offset = parseClampedInt(args, QStringLiteral("offset"), 0, 0, kMaxCollectionLimit);
    const int limit = parseClampedInt(args, QStringLiteral("limit"), 100, 1, 500);
    const int viewDefaultPx = (view == QLatin1String("queue"))
        ? 64
        : (view == QLatin1String("current") ? 512 : 256);
    const int requestedDefaultPx = args.contains(QStringLiteral("tier"))
        ? parseClampedInt(args, QStringLiteral("tier"), viewDefaultPx, 16, ArtworkSizing::kMaxCoverSize)
        : (args.contains(QStringLiteral("requested_px"))
               ? parseClampedInt(args, QStringLiteral("requested_px"), viewDefaultPx, 16, ArtworkSizing::kMaxCoverSize)
               : viewDefaultPx);
    const int defaultTier = ArtworkSizing::canonicalTier(
        requestedDefaultPx, /*allowNowPlaying1024=*/view == QLatin1String("current"));

    struct ExplainInput {
        int index = -1;
        bool isCurrent = false;
        QString title;
        QString mediaUri;
        QString subjectUri;
        QString artKey;
        QString source;
        QString filePath;
        QString directory;
        QString extensionId;
        QString connectionId;
        QString subjectConnectionId;
        QString artworkRef;
        QString sha256;
        bool artworkProvisional = false;
        QString listingId;
        QString recordingId;
        QString releaseId;
        int tier = 256;
        bool allowNowPlaying1024 = false;
        bool hasClientState = false;
        QString clientStatus;
        QString clientFallbackKind;
        bool clientRetryFrozen = false;
        bool clientSkippedEmptyRef = false;
    };

    const auto inputFromTrack = [&](const Track &track, int idx, bool isCur) -> ExplainInput {
        ExplainInput in;
        in.index = idx;
        in.isCurrent = isCur;
        in.title = track.title.isEmpty() ? track.filename : track.title;
        in.mediaUri = TrackJson::publicPath(track.path);
        in.artKey = artworkKeyForTrack(track);
        in.listingId = track.extensionListingId;
        if (track.localCatalogue) {
            in.recordingId = !track.localCatalogue->canonicalRecording.isEmpty()
                ? track.localCatalogue->canonicalRecording
                : (!track.localCatalogue->recording.isEmpty()
                       ? track.localCatalogue->recording
                       : track.localCatalogue->observedRecording);
            in.releaseId = track.localCatalogue->release;
        }
        in.allowNowPlaying1024 = isCur;
        in.tier = ArtworkSizing::canonicalTier(requestedDefaultPx, isCur);
        const bool isService = track.hasServiceSource() || isExtensionMedia(in.mediaUri);
        if (isService) {
            in.source = QStringLiteral("extension");
            if (const auto media = MediaRef::fromUri(track.path)) {
                in.extensionId = media->extensionId;
                in.subjectUri = media->toUri();
            } else if (track.extensionListing) {
                in.extensionId = track.extensionListing->ownerExtension;
            }
            in.connectionId = track.extensionConnectionId;
            in.subjectConnectionId = (track.isPublicExtensionListing() || track.extensionArtworkPublicFallback)
                ? QString{}
                : track.extensionConnectionId;
            in.artworkRef = track.extensionArtworkRef;
            in.sha256 = track.extensionArtworkSha256;
            in.artworkProvisional = track.extensionArtworkProvisional;
        } else {
            in.source = QStringLiteral("local");
            in.filePath = in.mediaUri;
            in.directory = !track.parentDir.isEmpty()
                ? TrackJson::publicPath(track.parentDir)
                : (!in.filePath.isEmpty() ? QFileInfo(in.filePath).absolutePath() : QString{});
        }
        return in;
    };

    QVector<ExplainInput> inputs;
    if (args.contains(QStringLiteral("rows")) && args.value(QStringLiteral("rows")).isArray()) {
        const QJsonArray rowsArr = args.value(QStringLiteral("rows")).toArray();
        const qsizetype count = std::min<qsizetype>(rowsArr.size(), limit);
        inputs.reserve(static_cast<int>(count));
        for (qsizetype i = 0; i < count; ++i) {
            if (!rowsArr.at(i).isObject()) continue;
            const QJsonObject obj = rowsArr.at(i).toObject();
            ExplainInput in;
            in.index = obj.value(QStringLiteral("index")).toInt(static_cast<int>(i));
            in.isCurrent = obj.value(QStringLiteral("is_current")).toBool(false);
            in.title = obj.value(QStringLiteral("title")).toString();
            in.mediaUri = obj.value(QStringLiteral("media_uri")).toString().trimmed();
            if (in.mediaUri.isEmpty()) in.mediaUri = obj.value(QStringLiteral("path")).toString().trimmed();
            in.artKey = obj.value(QStringLiteral("art_key")).toString().trimmed();
            if (in.artKey.isEmpty()) in.artKey = obj.value(QStringLiteral("key")).toString().trimmed();
            in.source = obj.value(QStringLiteral("source")).toString().trimmed().toLower();
            in.extensionId = obj.value(QStringLiteral("extension_id")).toString().trimmed();
            in.connectionId = obj.value(QStringLiteral("connection_id")).toString().trimmed();
            if (in.connectionId.isEmpty()) {
                in.connectionId = obj.value(QStringLiteral("extension_connection_id")).toString().trimmed();
            }
            in.subjectConnectionId = obj.value(QStringLiteral("is_public")).toBool(false)
                ? QString{}
                : obj.value(QStringLiteral("subject_connection_id")).toString(in.connectionId).trimmed();
            in.artworkRef = obj.value(QStringLiteral("artwork_ref")).toString().trimmed();
            if (in.artworkRef.isEmpty()) {
                in.artworkRef = obj.value(QStringLiteral("extension_artwork_ref")).toString().trimmed();
            }
            in.sha256 = obj.value(QStringLiteral("artwork_sha256")).toString().trimmed();
            if (in.sha256.isEmpty()) in.sha256 = obj.value(QStringLiteral("sha256")).toString().trimmed();
            if (in.sha256.isEmpty()) {
                in.sha256 = obj.value(QStringLiteral("extension_artwork_sha256")).toString().trimmed();
            }
            in.artworkProvisional = obj.value(QStringLiteral("ext_artwork_provisional")).toBool(
                obj.value(QStringLiteral("provisional")).toBool(false));
            in.listingId = obj.value(QStringLiteral("listing_id")).toString().trimmed();
            in.recordingId = obj.value(QStringLiteral("recording_id")).toString().trimmed();
            in.releaseId = obj.value(QStringLiteral("release_id")).toString().trimmed();
            in.filePath = obj.value(QStringLiteral("file_path")).toString();
            in.directory = obj.value(QStringLiteral("directory")).toString();
            in.allowNowPlaying1024 = in.isCurrent || obj.value(QStringLiteral("now_playing")).toBool(false);
            const int rowRequestedPx = obj.contains(QStringLiteral("tier"))
                ? parseClampedInt(obj, QStringLiteral("tier"), requestedDefaultPx, 16, ArtworkSizing::kMaxCoverSize)
                : (obj.contains(QStringLiteral("requested_px"))
                       ? parseClampedInt(obj, QStringLiteral("requested_px"), requestedDefaultPx, 16, ArtworkSizing::kMaxCoverSize)
                       : requestedDefaultPx);
            in.tier = ArtworkSizing::canonicalTier(rowRequestedPx, in.allowNowPlaying1024);

            if (in.artKey.startsWith(QLatin1String("core:"))) {
                const QString coreId = in.artKey.mid(5).trimmed();
                if (in.recordingId.isEmpty() && coreId.startsWith(QLatin1String("recording_"))) {
                    in.recordingId = coreId;
                }
                if (in.releaseId.isEmpty() && coreId.startsWith(QLatin1String("release_"))) {
                    in.releaseId = coreId;
                }
            }
            if (in.mediaUri.isEmpty() && in.artKey.startsWith(QLatin1String("muzaiten-ext:"))) {
                in.mediaUri = in.artKey;
            }
            if (!in.mediaUri.isEmpty()) {
                if (const auto media = MediaRef::fromUri(in.mediaUri)) {
                    if (in.extensionId.isEmpty()) in.extensionId = media->extensionId;
                    in.subjectUri = media->toUri();
                }
            }
            if (in.source.isEmpty()) {
                if (in.artKey.startsWith(QLatin1String("core:"))) {
                    in.source = QStringLiteral("core");
                } else if (!in.extensionId.isEmpty() || !in.artworkRef.isEmpty()
                           || isExtensionMedia(in.mediaUri)) {
                    in.source = QStringLiteral("extension");
                } else {
                    in.source = QStringLiteral("local");
                }
            }
            if (in.source == QLatin1String("local")) {
                if (in.filePath.isEmpty() && !isExtensionMedia(in.mediaUri)) in.filePath = in.mediaUri;
                if (in.directory.isEmpty() && !in.filePath.isEmpty()) {
                    const QFileInfo fi(in.filePath);
                    in.directory = fi.isDir() ? in.filePath : fi.absolutePath();
                }
            }
            if (obj.contains(QStringLiteral("client_status"))
                || obj.contains(QStringLiteral("client_fallback_kind"))
                || obj.contains(QStringLiteral("retry_frozen"))
                || obj.contains(QStringLiteral("skipped_empty_ref"))) {
                in.hasClientState = true;
                in.clientStatus = obj.value(QStringLiteral("client_status")).toString().trimmed().toLower();
                in.clientFallbackKind = obj.value(QStringLiteral("client_fallback_kind")).toString().trimmed().toLower();
                in.clientRetryFrozen = obj.value(QStringLiteral("retry_frozen")).toBool(
                    in.clientFallbackKind == QLatin1String("retry_frozen"));
                in.clientSkippedEmptyRef = obj.value(QStringLiteral("skipped_empty_ref")).toBool(
                    in.clientFallbackKind == QLatin1String("skipped_empty_ref"));
            }
            inputs.push_back(std::move(in));
        }
    } else if (m_core.m_player != nullptr) {
        const Track cur = m_core.m_player->currentTrack();
        const int curIdx = m_core.m_player->queueIndex();
        if (view == QLatin1String("current")) {
            if (!cur.path.isEmpty()) {
                inputs.push_back(inputFromTrack(cur, curIdx, /*isCur=*/true));
            }
        } else {
            const auto &queue = m_core.m_player->queue();
            const int total = static_cast<int>(queue.size());
            const int start = std::clamp(offset, 0, total);
            const int end = std::min(total, start + limit);
            inputs.reserve((end - start) + 1);
            const bool curInWindow = !cur.path.isEmpty() && curIdx >= start && curIdx < end;
            if (!cur.path.isEmpty() && !curInWindow) {
                inputs.push_back(inputFromTrack(cur, curIdx, /*isCur=*/true));
            }
            for (int i = start; i < end; ++i) {
                inputs.push_back(inputFromTrack(queue.at(i), i, i == curIdx));
            }
        }
    }

    // Attach latest reported client state snapshot (read-only lookup) when caller did not supply inline client state.
    const ClientTelemetryState *latestClient = nullptr;
    for (auto it = m_clientTelemetryStates.cbegin(); it != m_clientTelemetryStates.cend(); ++it) {
        if (it->rows.isEmpty()) continue;
        if (latestClient == nullptr || it->updatedMs > latestClient->updatedMs) {
            latestClient = &it.value();
        }
    }
    if (latestClient != nullptr) {
        for (auto &in : inputs) {
            if (in.hasClientState) continue;
            for (const auto &crow : latestClient->rows) {
                const bool matchKey = !in.artKey.isEmpty() && !crow.artKey.isEmpty() && crow.artKey == in.artKey;
                const bool matchUri = !in.mediaUri.isEmpty() && !crow.mediaUri.isEmpty() && crow.mediaUri == in.mediaUri;
                const bool matchIdx = in.index >= 0 && crow.index == in.index
                    && (latestClient->view.isEmpty() || latestClient->view == view);
                if (matchKey || matchUri || matchIdx) {
                    in.hasClientState = true;
                    in.clientStatus = crow.clientStatus;
                    in.clientFallbackKind = crow.clientFallbackKind;
                    in.clientRetryFrozen = crow.retryFrozen;
                    in.clientSkippedEmptyRef = crow.skippedEmptyRef;
                    break;
                }
            }
        }
    }

    // Strictly side-effect-free handles: NEVER create ArtworkStore or mutate m_artworkSyncCoreReader.
    const muzaiten::artwork::ArtworkStore *store = m_artworkStore.get();
    std::optional<muzaiten::domain::CoreStore> tempCore;
    muzaiten::domain::CoreStore *corePtr = m_artworkSyncCoreReader ? &*m_artworkSyncCoreReader : nullptr;
    if (corePtr == nullptr && m_core.m_selectedHistory) {
        if (auto opened = muzaiten::domain::CoreStore::openReusableReader(m_core.m_selectedHistory->corePath())) {
            tempCore.emplace(std::move(*opened));
            corePtr = &*tempCore;
        }
    }

    const auto isKeyOrDedupInFlight = [&](const QString &artKey, const QString &mediaUri,
                                          const std::string &dedupKey) -> bool {
        for (auto cit = m_artworkSyncClients.cbegin(); cit != m_artworkSyncClients.cend(); ++cit) {
            for (auto eit = cit->desired.cbegin(); eit != cit->desired.cend(); ++eit) {
                if (eit->item.resident || eit->completed) continue;
                if (!artKey.isEmpty() && eit.key() == artKey) return true;
                if (!mediaUri.isEmpty() && eit.key() == mediaUri) return true;
                if (!dedupKey.empty() && eit->item.storeDedupKey == dedupKey) return true;
            }
        }
        return false;
    };

    QJsonArray outRows;
    QHash<QString, int> reasonCounts;
    int readyCount = 0;
    int pendingCount = 0;
    int thumbhashOnlyCount = 0;
    int fallbackCount = 0;

    for (const auto &in : inputs) {
        const bool isService = (in.source == QLatin1String("extension")) || isExtensionMedia(in.mediaUri);
        const bool hasDirectExtRef = !in.artworkRef.isEmpty();

        bool metaCacheHit = false;
        bool metaCacheBlockedByPin = false;
        QString effectiveExtId = in.extensionId;
        QString effectiveRef = in.artworkRef;
        QString effectiveSha = in.sha256;
        bool effectiveProvisional = in.artworkProvisional;
        QString effectiveOwner = in.subjectConnectionId;
        QString effectiveListingId = in.listingId;
        QString effectiveRecordingId = in.recordingId;
        QString effectiveReleaseId = in.releaseId;

        if (isService && !hasDirectExtRef && !in.mediaUri.isEmpty()) {
            if (const auto hint = m_core.lookupCachedExtensionArtwork(
                    in.mediaUri, in.connectionId, &metaCacheBlockedByPin)) {
                metaCacheHit = true;
                if (effectiveExtId.isEmpty()) effectiveExtId = hint->extensionId;
                effectiveRef = hint->artworkRef;
                effectiveProvisional = hint->provisional;
                effectiveOwner = hint->isPublic ? QString{}
                    : (hint->connectionId.isEmpty() ? in.connectionId : hint->connectionId);
                if (effectiveSha.isEmpty()) effectiveSha = hint->artworkSha256;
                if (effectiveListingId.isEmpty()) effectiveListingId = hint->listingId;
                if (effectiveRecordingId.isEmpty()) effectiveRecordingId = hint->recordingId;
                if (effectiveReleaseId.isEmpty()) effectiveReleaseId = hint->releaseId;
            }
        }

        QString effectiveArtKey = in.artKey;
        if (effectiveArtKey.isEmpty() && isService && (!effectiveRef.isEmpty() || !effectiveSha.isEmpty())) {
            effectiveArtKey = QStringLiteral("ext:") + hashHexShort(
                effectiveExtId + QLatin1Char('|') + in.connectionId + QLatin1Char('|')
                + effectiveRef + QLatin1Char('|') + effectiveSha);
        }

        bool extAliasHit = false;
        int extAliasTier = 0;
        bool extSubjectExactHit = false;
        bool extSubjectHit = false;
        int extSubjectTier = 0;
        int highestDiskTier = 0;
        bool localProbeHit = false;
        std::string dedupKey;
        bool negativeCached = false;

        if (isService) {
            const std::string extStd = effectiveExtId.toUtf8().toStdString();
            const std::string connStd = in.connectionId.toUtf8().toStdString();
            const auto request = coverRequest(effectiveExtId, effectiveOwner, in.subjectUri,
                                              effectiveRef, effectiveSha, effectiveProvisional);
            if (!effectiveExtId.isEmpty() && !effectiveRef.isEmpty()) {
                dedupKey = muzaiten::artwork::ArtworkStore::extensionLookupJobKey(
                    extStd, connStd, request.artworkRef, request.sha256Hex, in.tier);
                negativeCached = m_extensionArtworkMisses.contains(extensionArtworkNegativeKey(
                    effectiveExtId, in.connectionId, effectiveRef, effectiveSha, in.tier));
            }
            if (store && !extStd.empty()) {
                const auto choice = store->selectExtension(request, in.tier, in.allowNowPlaying1024);
                const auto best = store->selectExtension(request, ArtworkSizing::kNowPlayingTier, true, true);
                const auto &hit = choice.probe.hit ? choice : best;
                if (hit.probe.hit) {
                    highestDiskTier = std::max(hit.probe.tier, best.probe.tier);
                    if (hit.fromSubject) {
                        extSubjectHit = true;
                        extSubjectTier = hit.probe.tier;
                        extSubjectExactHit = choice.probe.hit && !choice.needsValidation;
                    } else if (choice.probe.hit && !choice.needsValidation) {
                        extAliasHit = true;
                        extAliasTier = hit.probe.tier;
                    }
                }
            }
        } else if (in.source == QLatin1String("local")) {
            if (!in.directory.isEmpty() || !in.filePath.isEmpty()) {
                const std::string dirStd = QFile::encodeName(in.directory).toStdString();
                const std::string fileStd = QFile::encodeName(in.filePath).toStdString();
                dedupKey = muzaiten::artwork::ArtworkStore::localJobKey(dirStd, fileStd, in.tier);
                const QString negKey = localArtworkNegativeKey(in.directory, in.filePath, in.tier);
                negativeCached = localArtworkMissCurrent(negKey, in.directory, in.filePath);
                if (store != nullptr) {
                    const auto probe = store->probeLocal(dirStd, fileStd, in.tier, in.allowNowPlaying1024);
                    localProbeHit = probe.hit;
                    if (probe.hit && !probe.contentId.empty()) {
                        highestDiskTier = std::max(highestDiskTier, probe.tier);
                        const auto maxProbe = store->probeByContentId(
                            probe.contentId, ArtworkSizing::kNowPlayingTier, true, true);
                        if (maxProbe.hit) highestDiskTier = std::max(highestDiskTier, maxProbe.tier);
                    } else {
                        for (const int t : {1024, 512, 256, 128, 64}) {
                            const auto p = store->probeLocal(dirStd, fileStd, t, t == 1024);
                            if (p.hit) {
                                highestDiskTier = std::max(highestDiskTier, p.tier);
                                break;
                            }
                        }
                    }
                }
            }
        }

        CoreArtworkLookup coreLookup;
        if (!effectiveRecordingId.isEmpty() || !effectiveReleaseId.isEmpty()) {
            coreLookup = resolveArtworkViaCoreReadOnly(
                corePtr, store, effectiveRecordingId, effectiveReleaseId,
                /*preferRelease=*/true, in.tier, in.allowNowPlaying1024, /*allowLowerTierFallback=*/true);
        }
        const bool coreDepictedHit = coreLookup.warmHit.hit;
        const int coreTier = coreDepictedHit ? coreLookup.warmHit.tier : 0;
        if (coreDepictedHit) {
            highestDiskTier = std::max(highestDiskTier, coreTier);
        }
        if (store != nullptr && !coreLookup.contentId.isEmpty()) {
            const auto maxCore = store->probeByContentId(
                coreLookup.contentId.toStdString(), ArtworkSizing::kNowPlayingTier, true, true);
            if (maxCore.hit) {
                highestDiskTier = std::max(highestDiskTier, maxCore.tier);
            }
        }
        const bool coreHasPlaceholder = !coreLookup.placeholderHex.isEmpty() || !coreLookup.paletteHex.isEmpty();
        const bool inFlight = isKeyOrDedupInFlight(effectiveArtKey, in.mediaUri, dedupKey);

        QString verdict;
        QString reasonCode;
        const auto missVerdict = [&]() -> QString {
            return coreHasPlaceholder ? QStringLiteral("thumbhash_only") : QStringLiteral("fallback");
        };

        if (in.hasClientState && in.clientStatus != QLatin1String("ready") && in.clientRetryFrozen) {
            verdict = missVerdict();
            reasonCode = QStringLiteral("miss_client_retry_frozen");
        } else if (in.hasClientState && in.clientStatus != QLatin1String("ready")
                   && in.clientSkippedEmptyRef && !hasDirectExtRef) {
            verdict = missVerdict();
            reasonCode = QStringLiteral("miss_client_skipped_empty_ref");
        } else if (isService) {
            if (hasDirectExtRef && extAliasHit) {
                verdict = QStringLiteral("ready");
                reasonCode = QStringLiteral("ready_direct_ext_alias");
            } else if (!hasDirectExtRef && metaCacheHit && extAliasHit) {
                verdict = QStringLiteral("ready");
                reasonCode = QStringLiteral("ready_via_meta_cache_alias");
            } else if (extSubjectExactHit) {
                verdict = QStringLiteral("ready");
                reasonCode = QStringLiteral("ready_ext_subject_alias");
            } else if (coreDepictedHit) {
                verdict = QStringLiteral("ready");
                reasonCode = (coreTier >= in.tier)
                    ? QStringLiteral("ready_core_exact")
                    : QStringLiteral("ready_core_lower_tier");
            } else if (inFlight) {
                verdict = QStringLiteral("pending");
                reasonCode = QStringLiteral("ready_in_flight_pending");
            } else if (!hasDirectExtRef && !metaCacheHit) {
                verdict = missVerdict();
                reasonCode = metaCacheBlockedByPin
                    ? QStringLiteral("miss_meta_cache_pin_mismatch")
                    : QStringLiteral("miss_empty_ext_ref_and_no_cache");
            } else if (negativeCached) {
                verdict = missVerdict();
                reasonCode = QStringLiteral("miss_negative_cached");
            } else if (m_core.m_extensions == nullptr) {
                verdict = missVerdict();
                reasonCode = QStringLiteral("miss_helper_unavailable");
            } else {
                verdict = missVerdict();
                reasonCode = QStringLiteral("miss_not_in_store_fetchable");
            }
        } else if (in.source == QLatin1String("local")) {
            if (localProbeHit) {
                verdict = QStringLiteral("ready");
                reasonCode = QStringLiteral("ready_local_probe");
            } else if (coreDepictedHit) {
                verdict = QStringLiteral("ready");
                reasonCode = (coreTier >= in.tier)
                    ? QStringLiteral("ready_core_exact")
                    : QStringLiteral("ready_core_lower_tier");
            } else if (inFlight) {
                verdict = QStringLiteral("pending");
                reasonCode = QStringLiteral("ready_in_flight_pending");
            } else if (negativeCached) {
                verdict = missVerdict();
                reasonCode = QStringLiteral("miss_negative_cached");
            } else if ((in.filePath.isEmpty() || !QFileInfo::exists(in.filePath))
                       && (in.directory.isEmpty() || !QFileInfo::exists(in.directory))) {
                verdict = missVerdict();
                reasonCode = QStringLiteral("miss_local_file_missing");
            } else {
                verdict = missVerdict();
                reasonCode = QStringLiteral("miss_not_in_store_fetchable");
            }
        } else {
            if (coreDepictedHit) {
                verdict = QStringLiteral("ready");
                reasonCode = (coreTier >= in.tier)
                    ? QStringLiteral("ready_core_exact")
                    : QStringLiteral("ready_core_lower_tier");
            } else if (inFlight) {
                verdict = QStringLiteral("pending");
                reasonCode = QStringLiteral("ready_in_flight_pending");
            } else if (!coreLookup.fallbackLocalPath.isEmpty()) {
                verdict = missVerdict();
                reasonCode = QStringLiteral("miss_not_in_store_fetchable");
            } else {
                verdict = missVerdict();
                reasonCode = QStringLiteral("miss_empty_ext_ref_and_no_cache");
            }
        }

        if (verdict == QLatin1String("ready")) ++readyCount;
        else if (verdict == QLatin1String("pending")) ++pendingCount;
        else if (verdict == QLatin1String("thumbhash_only")) ++thumbhashOnlyCount;
        else ++fallbackCount;
        reasonCounts[reasonCode] = reasonCounts.value(reasonCode, 0) + 1;

        if (onlyMissing && verdict == QLatin1String("ready")) {
            continue;
        }

        QJsonObject rowObj{
            {QStringLiteral("index"), in.index},
            {QStringLiteral("is_current"), in.isCurrent},
            {QStringLiteral("title"), in.title},
            {QStringLiteral("media_uri"), in.mediaUri},
            {QStringLiteral("art_key"), effectiveArtKey},
            {QStringLiteral("listing_id"), effectiveListingId},
            {QStringLiteral("recording_id"), effectiveRecordingId},
            {QStringLiteral("release_id"), effectiveReleaseId},
            {QStringLiteral("requested_tier"), in.tier},
            {QStringLiteral("highest_disk_tier"), highestDiskTier},
            {QStringLiteral("has_ext_ref"), hasDirectExtRef},
            {QStringLiteral("meta_cache_hit"), metaCacheHit},
            {QStringLiteral("meta_cache_blocked_by_pin"), metaCacheBlockedByPin},
            {QStringLiteral("ext_alias_hit"), extAliasHit},
            {QStringLiteral("ext_alias_tier"), extAliasTier},
            {QStringLiteral("ext_subject_hit"), extSubjectHit},
            {QStringLiteral("ext_subject_tier"), extSubjectTier},
            {QStringLiteral("ext_subject_uri"), in.subjectUri},
            {QStringLiteral("ext_artwork_provisional"), effectiveProvisional},
            {QStringLiteral("core_depicted_hit"), coreDepictedHit},
            {QStringLiteral("core_tier"), coreTier},
            {QStringLiteral("core_has_placeholder"), coreHasPlaceholder},
            {QStringLiteral("negative_cached"), negativeCached},
            {QStringLiteral("in_flight"), inFlight},
            {QStringLiteral("verdict"), verdict},
            {QStringLiteral("reason_code"), reasonCode},
        };
        if (in.hasClientState) {
            if (!in.clientStatus.isEmpty()) {
                rowObj.insert(QStringLiteral("client_status"), in.clientStatus);
            }
            if (!in.clientFallbackKind.isEmpty()) {
                rowObj.insert(QStringLiteral("client_fallback_kind"), in.clientFallbackKind);
            }
        }
        outRows.append(std::move(rowObj));
    }

    QJsonObject reasonCountsObj;
    for (auto it = reasonCounts.cbegin(); it != reasonCounts.cend(); ++it) {
        reasonCountsObj.insert(it.key(), it.value());
    }

    return {
        {QStringLiteral("session_id"), m_telemetry.sessionId()},
        {QStringLiteral("debug_telemetry"), m_telemetry.enabled()},
        {QStringLiteral("view"), view},
        {QStringLiteral("requested_tier"), defaultTier},
        {QStringLiteral("only_missing"), onlyMissing},
        {QStringLiteral("total_inspected"), static_cast<int>(inputs.size())},
        {QStringLiteral("ready_count"), readyCount},
        {QStringLiteral("pending_count"), pendingCount},
        {QStringLiteral("thumbhash_only_count"), thumbhashOnlyCount},
        {QStringLiteral("fallback_count"), fallbackCount},
        {QStringLiteral("reason_counts"), reasonCountsObj},
        {QStringLiteral("rows"), outRows},
    };
}

bool RuntimeIpcV2::isLibraryScanActive() const
{
    return m_artworkScanHoldbackOverride
        || (m_core.m_scanService != nullptr && m_core.m_scanService->running());
}

void RuntimeIpcV2::resetArtworkEvidence()
{
    ++m_artworkEvidenceEpoch;
    m_artworkOriginals.clear();
    m_artworkEvidenceSources.clear();
    m_originalRecoveryAttempts.clear();
    m_localArtworkSources.clear();
    m_localArtworkEvidenceLookups.clear();
    m_deferredArtworkSigns.clear();
    m_submittedArtworkSignKeys.clear();
}

quint64 RuntimeIpcV2::retainArtworkOriginal(const PendingExtensionArtworkRequest &req,
                                            const std::vector<std::uint8_t> &bytes)
{
    if (req.subjectProvisional || req.subjectUri.isEmpty() || !m_core.m_selectedHistory
        || bytes.empty() || bytes.size() > kMaxArtworkSignBytes) return 0;
    // Charge staged originals before intake. A token alone cannot pin memory in a delayed callback.
    const auto token = ++m_nextArtworkOriginal;
    const auto charge = std::max<qsizetype>(64 * 1024, static_cast<qsizetype>(bytes.size()));
    m_artworkOriginals.insert(token, new std::vector<std::uint8_t>(bytes), charge);
    return token;
}

void RuntimeIpcV2::acceptExtensionArtwork(const PendingExtensionArtworkRequest &req,
                                           const std::string &digest, quint64 original)
{
    if (req.subjectUri.isEmpty() || req.subjectProvisional || digest.empty()) return;
    if (!original || !m_artworkOriginals.contains(original)) return;
    const auto ref = MediaRef::fromUri(req.subjectUri);
    if (!ref || ref->extensionId != req.extensionId) return;
    bool declaredPublic = false;
    if (!req.routeId.isNull()) {
        const auto route = m_catalogueRoutes.constFind(req.routeId);
        if (route == m_catalogueRoutes.cend() || route->extensionId != req.extensionId
            || req.catalogueSerial != (req.catalogueDetail ? route->lastDetailSerial : route->lastPageSerial)) return;
        const auto *item = route->artworkItem(req.artworkHandle, req.catalogueDetail);
        if (!item || !item->artwork) return;
        const auto meta = route->artworkMeta(req.artworkHandle, req.catalogueDetail);
        if (meta.subjectUri != req.subjectUri || meta.subjectConnectionId != req.subjectConnectionId) return;
        declaredPublic = req.subjectConnectionId.isEmpty() && item->artwork->ref == req.artworkRef
            && item->source.reportedScope == ExtensionCatalogue::ReportedScope::Public
            && item->listing && item->listing->source.reportedScope == ExtensionCatalogue::ReportedScope::Public;
    }
    const ArtworkSubject key{req.subjectUri, req.subjectConnectionId};
    if (const auto *prior = m_artworkEvidenceSources.object(key); prior && prior->original != original)
        m_artworkOriginals.remove(prior->original);
    m_artworkEvidenceSources.insert(key, new ArtworkEvidenceSource{original, digest, req.artworkRef, declaredPublic});
    reconcileExtensionArtwork(req.subjectUri, req.subjectConnectionId, digest);
}

void RuntimeIpcV2::recoverArtworkOriginal(const ArtworkSyncItem &item, const muzaiten::artwork::ProbeResult &probe)
{
    using namespace muzaiten::artwork;
    const auto &digest = probe.contentId;
    // Only a live, foreground catalogue read authorizes reacquisition.
    // Binding, export, prefetch and a bare on-disk alias cannot send requests.
    if (!m_core.m_selectedHistory || !m_core.m_extensions || m_shuttingDown
        || item.routeId.isNull() || item.artworkHandle.isNull() || !item.catalogueSerial
        || item.priority == Priority::Prefetch || item.subjectProvisional || item.subjectUri.isEmpty()
        || item.artworkRef.isEmpty() || !item.version || !item.version->current || digest.empty()) return;
    const ArtworkSubject key{item.subjectUri, item.subjectConnectionId};
    if (const auto *source = m_artworkEvidenceSources.object(key);
        source && source->digest == digest && m_artworkOriginals.contains(source->original)) return;
    if (const auto *attempt = m_originalRecoveryAttempts.object(key); attempt && *attempt == digest) return;
    using Scope = ExtensionCatalogue::ObservationScope;
    const ExtensionTrackOwnerKey owner{key.first, key.second.isEmpty() ? Scope::Public : Scope::Account,
                                      item.extensionId, key.second};
    const auto binding = m_core.m_extensionTrackMetaCache.constFind(owner.cacheKey());
    if (binding == m_core.m_extensionTrackMetaCache.cend() || binding->recordingId.isEmpty()
        || binding->artworkProvisional || binding->artworkRefDead
        || (!binding->artworkRef.isEmpty() && binding->artworkRef != item.artworkRef)) return;
    // Permit one evidence-only request during idle bulk capacity.
    if (!m_queuedCatalogueArtwork.isEmpty()
        || m_activeCatalogueArtwork.size() >= ExtensionArtwork::maxPending - ExtensionArtwork::reservedPrioritySlots
        || std::ranges::any_of(m_activeCatalogueArtwork,
            [](const auto &req) { return !req.evidenceDigest.empty(); })) return;
    auto *core = ensureArtworkSyncCoreReader();
    if (!core) return;
    const auto recording = binding->recordingId.toStdString();
    const auto record = core->find(recording);
    if (!record || !*record) return;
    const auto held = core->resolveArtworkForSubject(recording, "", true);
    if (!held) return;
    m_originalRecoveryAttempts.insert(key, new std::string(digest));
    if (std::ranges::any_of(held->direct, [&](const auto &art) {
            return art.sha256Hex == digest && !art.placeholderBytes.empty() && !art.paletteBytes.empty();
        })) return;
    PendingExtensionArtworkRequest req;
    req.extensionId = item.extensionId;
    req.connectionId = item.connectionId;
    req.subjectUri = key.first;
    req.subjectConnectionId = key.second;
    req.routeId = item.routeId;
    req.artworkHandle = item.artworkHandle;
    req.catalogueSerial = item.catalogueSerial;
    req.catalogueDetail = item.catalogueDetail;
    req.artworkRef = req.requestedRef = item.artworkRef;
    req.epoch = m_artworkEvidenceEpoch;
    req.version = item.version;
    req.transport = artworkTransport(item.extensionId);
    req.priority = Priority::Prefetch;
    // The provider can serve different bytes for different requested sides.
    req.tier = probe.representationPx > 0 ? probe.representationPx : item.tier;
    req.evidenceDigest = digest;
    req.reply = [](const QJsonObject &) {};
    m_queuedCatalogueArtwork.push_back(std::move(req));
    pumpQueuedCatalogueArtwork();
}

void RuntimeIpcV2::notifyExtensionArtworkBound(const QString &uri, const QString &owner)
{
    if (const auto *source = m_artworkEvidenceSources.object({uri, owner}))
        reconcileExtensionArtwork(uri, owner, source->digest);
}

void RuntimeIpcV2::reconcileExtensionArtwork(const QString &uri, const QString &owner,
                                            const std::string &digest)
{
    if (m_shuttingDown || uri.isEmpty() || digest.empty()) return;
    const ArtworkSubject subject{uri, owner};
    auto *source = m_artworkEvidenceSources.object(subject);
    if (!source || source->digest != digest || !source->original) return;
    if (!m_artworkOriginals.object(source->original)) {
        // Unavailable until another authorized delivery. A rendition is never an original.
        source->original = 0;
        return;
    }
    const auto media = MediaRef::fromUri(uri);
    if (!media) return;
    ArtworkSignJob job;
    job.origin = ArtworkSignJob::Origin::Extension;
    job.expectedSha256Hex = digest;
    job.extensionId = media->extensionId.toStdString();
    job.connectionId = owner.toStdString();
    job.artworkRef = source->ref.toStdString();
    job.subject = subject;
    job.declaredPublic = source->declaredPublic;
    job.routing = m_core.serviceRouting();
    if (!owner.isEmpty() && (!job.routing || !job.routing->connectionForAccountPin(media->extensionId, owner))) return;
    // Core IDs from a display request are hints. Only the exact metadata owner may supply a late binding.
    using Scope = ExtensionCatalogue::ObservationScope;
    const ExtensionTrackOwnerKey key{uri, owner.isEmpty() ? Scope::Public : Scope::Account, media->extensionId, owner};
    const auto binding = m_core.m_extensionTrackMetaCache.constFind(key.cacheKey());
    if (binding != m_core.m_extensionTrackMetaCache.cend()) {
        if (binding->artworkProvisional && binding->artworkRef == source->ref) return;
        job.recordingId = binding->recordingId.toStdString();
        job.listingId = binding->listingId.toStdString();
    }
    enqueuePostDeliveryArtworkSigning(std::move(job));
}

void RuntimeIpcV2::reconcileLocalArtwork(const QString &directory, const QString &path, const std::string &digest,
                                         int tier, const muzaiten::artwork::ResolveResult *source)
{
    if (m_shuttingDown || path.isEmpty() || digest.empty() || !m_core.m_selectedHistory) return;
    if (source) {
        using Kind = muzaiten::artwork::LocalArtSourceKind;
        if (source->localSourceKind == Kind::None || source->localSourcePath.empty()) return;
        ArtworkSignJob job;
        job.origin = source->localSourceKind == Kind::Embedded
            ? ArtworkSignJob::Origin::LocalEmbedded : ArtworkSignJob::Origin::LocalSidecar;
        job.expectedSha256Hex = digest;
        job.localSourcePath = source->localSourcePath;
        job.audioFilePath = QFile::encodeName(path).toStdString();
        m_localArtworkSources.insert(path, new ArtworkSignJob(job));
        enqueuePostDeliveryArtworkSigning(std::move(job));
        return;
    }
    if (const auto *cached = m_localArtworkSources.object(path); cached && cached->expectedSha256Hex == digest) {
        enqueuePostDeliveryArtworkSigning(*cached);
        return;
    }
    // A warm alias can outlive its source receipt. Recover only through the ordinary local worker.
    if (m_localArtworkEvidenceLookups.size() >= 64 || m_localArtworkEvidenceLookups.contains(path)) return;
    m_localArtworkEvidenceLookups.insert(path);
    const QPointer<RuntimeIpcV2> guard(this);
    const auto epoch = m_artworkEvidenceEpoch;
    const auto generation = m_artworkGeneration;
    ensureArtworkStore()->resolveLocalAsync(
        QFile::encodeName(directory).toStdString(), QFile::encodeName(path).toStdString(), tier, tier == 1024,
        muzaiten::artwork::Priority::Prefetch, false, false,
        [guard, directory, path, digest, tier, epoch, generation](muzaiten::artwork::ResolveResult result) {
            if (!guard) return;
            QMetaObject::invokeMethod(guard.data(), [guard, directory, path, digest, tier, epoch, generation,
                                                      result = std::move(result)] {
                if (!guard || guard->m_artworkEvidenceEpoch != epoch) return;
                guard->m_localArtworkEvidenceLookups.remove(path);
                if (generation == guard->m_artworkGeneration && result.contentId == digest
                    && result.status == muzaiten::artwork::ResolveStatus::Ready)
                    guard->reconcileLocalArtwork(directory, path, digest, tier, &result);
            }, Qt::QueuedConnection);
        });
}

bool RuntimeIpcV2::artworkProofCurrent(const PendingArtworkObservation &pending)
{
    if (!pending.proof) return true;
    const auto &job = *pending.proof;
    if (job.epoch != m_artworkEvidenceEpoch || !m_core.m_selectedHistory) return false;
    const auto &current = m_core.m_selectedHistory->corePath();
    if (job.corePath->filePath() != current.filePath()
        || job.corePath->generationId().text() != current.generationId().text()) return false;
    if (job.origin != ArtworkSignJob::Origin::Extension) {
        if (!job.sourceWitness || scanPathWitness(job.localSourcePath) != job.sourceWitness) return false;
        if (job.audioFilePath.empty()) return true;
        if (!job.audioWitness || scanPathWitness(job.audioFilePath) != job.audioWitness) return false;
        const auto *latest = m_localArtworkSources.object(QFile::decodeName(QByteArray::fromStdString(job.audioFilePath)));
        if (!latest || latest->localSourcePath != job.localSourcePath
            || latest->expectedSha256Hex != job.expectedSha256Hex) return false;
        if (job.generation == m_artworkGeneration) return true;
        // A library notification can cross the scan holdback. Resolve the current membership afresh.
        enqueuePostDeliveryArtworkSigning(*latest);
        return false;
    }
    if (job.subject.first.isEmpty()) return true;
    const auto *source = m_artworkEvidenceSources.object(job.subject);
    if (!source || source->digest != job.expectedSha256Hex || source->ref.toStdString() != job.artworkRef
        || source->declaredPublic != job.declaredPublic) return false;
    const auto &owner = job.subject.second;
    const auto ext = QString::fromStdString(job.extensionId);
    const auto routing = m_core.serviceRouting();
    if (!owner.isEmpty() && (!routing || !routing->connectionForAccountPin(ext, owner))) return false;
    using Scope = ExtensionCatalogue::ObservationScope;
    const ExtensionTrackOwnerKey key{job.subject.first, owner.isEmpty() ? Scope::Public : Scope::Account, ext, owner};
    const auto binding = m_core.m_extensionTrackMetaCache.constFind(key.cacheKey());
    if (binding == m_core.m_extensionTrackMetaCache.cend())
        return job.recordingId.empty() && job.listingId.empty();
    return !(binding->artworkProvisional && binding->artworkRef == source->ref)
        && (binding->recordingId.isEmpty() || binding->recordingId.toStdString() == pending.observation.recording)
        && (binding->listingId.isEmpty() || binding->listingId.toStdString() == pending.observation.listing);
}

void RuntimeIpcV2::releaseArtworkSignKey(const QString &dedupKey, bool markAccepted)
{
    if (dedupKey.isEmpty()) return;
    m_inFlightArtworkSignKeys.remove(dedupKey);
    if (markAccepted) {
        if (m_submittedArtworkSignKeys.size() > 8192) {
            m_submittedArtworkSignKeys.clear();
        }
        m_submittedArtworkSignKeys.insert(dedupKey);
        m_deferredArtworkSigns.remove(dedupKey);
    } else {
        m_deferredArtworkSigns.insert(dedupKey, new qint64(QDateTime::currentMSecsSinceEpoch() + 1000));
    }
}

void RuntimeIpcV2::enqueuePostDeliveryArtworkSigning(ArtworkSignJob job)
{
    if (m_shuttingDown || !m_core.m_selectedHistory || !m_core.m_catalogueOwner) return;
    if (job.expectedSha256Hex.empty()) return;

    job.epoch = m_artworkEvidenceEpoch;
    job.generation = m_artworkGeneration;
    job.corePath = std::make_shared<const muzaiten::domain::CorePath>(m_core.m_selectedHistory->corePath());
    // Link work includes the source and owner. Measurement work depends only on the exact input.
    const QJsonArray identity{
        QString::number(job.epoch), QString::number(job.generation), job.corePath->filePath(),
        QString::fromStdString(job.corePath->generationId().text()), static_cast<int>(job.origin),
        job.subject.first, job.subject.second, job.declaredPublic,
        QString::fromStdString(job.extensionId), QString::fromStdString(job.connectionId),
        QString::fromStdString(job.artworkRef),
        QString::fromStdString(job.recordingId), QString::fromStdString(job.releaseId),
        QString::fromStdString(job.listingId), QString::fromStdString(job.expectedSha256Hex),
        QString::fromLatin1(job.audioFilePath.data(), static_cast<qsizetype>(job.audioFilePath.size())),
        QString::fromLatin1(job.localSourcePath.data(), static_cast<qsizetype>(job.localSourcePath.size()))
    };
    const auto dedupKey = QString::fromLatin1(QCryptographicHash::hash(
        QJsonDocument(identity).toJson(QJsonDocument::Compact), QCryptographicHash::Sha256).toHex());
    if (m_submittedArtworkSignKeys.contains(dedupKey) || m_inFlightArtworkSignKeys.contains(dedupKey)) return;
    if (const auto *retry = m_deferredArtworkSigns.object(dedupKey);
        retry && *retry > QDateTime::currentMSecsSinceEpoch()) return;
    job.dedupKey = dedupKey.toStdString();

    const std::vector<std::uint8_t> *original = nullptr;
    if (!job.subject.first.isEmpty()) {
        const auto *source = m_artworkEvidenceSources.object(job.subject);
        if (!source || !(original = m_artworkOriginals.object(source->original))) return;
    }
    const auto bytes = original ? original->size() : job.rawBytes.size();
    const QPointer<RuntimeIpcV2> guard(this);
    {
        std::scoped_lock lock(m_artworkSignMutex);
        if (m_artworkSignStopping || m_artworkSignQueue.size() >= kMaxArtworkSignQueue
            || bytes > kMaxArtworkSignBytes - m_artworkSignQueuedBytes
            || m_inFlightArtworkSignKeys.size() >= static_cast<qsizetype>(kMaxArtworkSignQueue) + 512) return;
        if (original) job.rawBytes = *original;
        m_artworkSignQueuedBytes += bytes;
        m_inFlightArtworkSignKeys.insert(dedupKey);
        if (!m_artworkSignWorker.joinable()) {
            m_artworkSignWorker = std::thread([this, guard] {
                artworkSignWorkerLoop(guard);
            });
        }
        m_artworkSignQueue.push_back(std::move(job));
    }
    m_artworkSignCv.notify_one();
}

void RuntimeIpcV2::artworkSignWorkerLoop(QPointer<RuntimeIpcV2> guard)
{
    // Best-effort low-priority scheduling so signing never competes with playback or UI.
#ifdef SCHED_BATCH
    struct sched_param sp{};
    (void)::pthread_setschedparam(::pthread_self(), SCHED_BATCH, &sp);
#endif
    (void)::setpriority(PRIO_PROCESS, 0, 10);

    std::shared_ptr<muzaiten::artwork::ArtworkSignerClient> signer;
    QCache<QByteArray, muzaiten::artwork::ArtworkSignResult> measurements(512);
    std::optional<muzaiten::domain::CoreStore> coreReader;
    QString openCoreFilePath;
    std::string openCoreGeneration;

    const auto postReleaseKey = [&guard](const std::string &dedupKey, bool markAccepted) {
        if (!guard || dedupKey.empty()) return;
        const QString qKey = QString::fromStdString(dedupKey);
        QMetaObject::invokeMethod(
            guard.data(),
            [guard, qKey, markAccepted]() {
                if (!guard || guard->m_shuttingDown) return;
                guard->releaseArtworkSignKey(qKey, markAccepted);
            },
            Qt::QueuedConnection);
    };

    bool coreReaderDirty = false;
    for (;;) {
        ArtworkSignJob job;
        std::string signerBinOverride;
        {
            std::unique_lock lock(m_artworkSignMutex);
            if (!m_artworkSignStopping && m_artworkSignQueue.empty() && coreReaderDirty) {
                coreReaderDirty = false;
                lock.unlock();
                if (coreReader) coreReader->shrinkMemory();
                muzaiten::AllocatorTuning::reclaimUnusedMemory();
                lock.lock();
            }
            m_artworkSignCv.wait(lock, [this] {
                return m_artworkSignStopping || !m_artworkSignQueue.empty();
            });
            if (m_artworkSignStopping) break;
            job = std::move(m_artworkSignQueue.front());
            m_artworkSignQueue.pop_front();
            m_artworkSignQueuedBytes -= job.rawBytes.size();
            signerBinOverride = m_artworkSignerBinOverride;
            coreReaderDirty = true;
        }

        if (!job.corePath) {
            postReleaseKey(job.dedupKey, false);
            continue;
        }
        const QString targetCoreFile = job.corePath->filePath();
        const std::string targetCoreGen = job.corePath->generationId().text();
        if (!coreReader || openCoreFilePath != targetCoreFile || openCoreGeneration != targetCoreGen) {
            coreReader.reset();
            openCoreFilePath.clear();
            openCoreGeneration.clear();
            if (auto opened = muzaiten::domain::CoreStore::openReusableReader(*job.corePath)) {
                coreReader.emplace(std::move(*opened));
                openCoreFilePath = targetCoreFile;
                openCoreGeneration = targetCoreGen;
            }
        }
        if (!coreReader) {
            postReleaseKey(job.dedupKey, false);
            continue;
        }

        auto isHeld = [&](const std::string &id, std::string_view prefix) -> bool {
            if (id.empty() || !id.starts_with(prefix)) return false;
            const auto found = coreReader->find(id);
            return found && found->has_value();
        };

        std::string heldRelease = job.releaseId;
        std::string heldRecording = job.recordingId;
        std::string heldListing = job.listingId;
        std::string heldFile;
        bool publicListing = false;
        if (job.origin != ArtworkSignJob::Origin::Extension) {
            job.sourceWitness = scanPathWitness(job.localSourcePath);
            if (!job.audioFilePath.empty()) {
                job.audioWitness = scanPathWitness(job.audioFilePath);
                const auto audioDir = std::filesystem::path(job.audioFilePath).parent_path();
                const auto artDir = std::filesystem::path(job.localSourcePath).parent_path();
                const bool sameAlbum = job.origin == ArtworkSignJob::Origin::LocalEmbedded
                    ? job.localSourcePath == job.audioFilePath
                    : (audioDir == artDir || audioDir == artDir.parent_path());
                if (!sameAlbum || !job.audioWitness) {
                    postReleaseKey(job.dedupKey, false);
                    continue;
                }
                // A path is only a locator. Require the current captured file and a single matching membership.
                bool ambiguous = false;
                const auto lookup = coreReader->visitLocalCatalogueFile(job.audioFilePath, std::nullopt,
                    [&](const muzaiten::domain::LocalDirectoryFile &file,
                        const std::vector<muzaiten::domain::LocalCatalogueFile::Membership> &memberships) {
                        if (file.pending || file.observed != *job.audioWitness) return;
                        for (const auto &m : memberships) {
                            const auto &recording = m.canonicalRecording.empty() ? m.recording : m.canonicalRecording;
                            const auto release = m.source.release.value_or("");
                            if (recording.empty() || (!job.recordingId.empty() && job.recordingId != recording)
                                || (!job.releaseId.empty() && job.releaseId != release)) continue;
                            // The same file can bind a recording directly and through an edition.
                            if (!heldFile.empty() && (recording != heldRecording
                                || (!release.empty() && !heldRelease.empty() && release != heldRelease)))
                                ambiguous = true;
                            heldFile = file.id;
                            heldRecording = recording;
                            if (!release.empty()) heldRelease = release;
                        }
                    });
                if (!lookup || ambiguous || heldFile.empty()) {
                    postReleaseKey(job.dedupKey, false);
                    continue;
                }
            }
            if (!job.sourceWitness) {
                postReleaseKey(job.dedupKey, false);
                continue;
            }
        } else if (!job.subject.first.isEmpty() && job.routing) {
            const auto ref = MediaRef::fromUri(job.subject.first);
            if (!ref) {
                postReleaseKey(job.dedupKey, false);
                continue;
            }
            const auto match = resolveExtensionObservation(*coreReader, *job.routing, *ref, job.subject.second);
            using Scope = ExtensionCatalogue::ObservationScope;
            const auto scope = job.subject.second.isEmpty() ? Scope::Public : Scope::Account;
            if (match.collisionRefused || match.pairConflict
                || (match.found() && (match.scope != scope
                    || (!heldRecording.empty() && heldRecording != match.recordingId)
                    || (!heldListing.empty() && heldListing != match.listingId)))) {
                postReleaseKey(job.dedupKey, false);
                continue;
            }
            if (match.found()) {
                heldRecording = match.recordingId;
                heldListing = match.listingId;
                publicListing = match.fromHeldListing && match.scope == Scope::Public;
            }
        }
        if (job.origin == ArtworkSignJob::Origin::Extension && !heldListing.empty()) {
            const auto rec = coreReader->recordingForHeldListing(heldListing);
            if (!rec || !*rec || (*rec)->empty() || (!heldRecording.empty() && heldRecording != **rec)) {
                postReleaseKey(job.dedupKey, false);
                continue;
            }
            heldRecording = **rec;
        }
        if (!isHeld(heldRelease, "release_")) heldRelease.clear();
        if (!isHeld(heldRecording, "recording_")) heldRecording.clear();
        if (heldRelease.empty() && heldRecording.empty()) {
            postReleaseKey(job.dedupKey, false);
            continue;
        }

        // Obtain untouched original raw bytes off the display path.
        std::vector<std::uint8_t> rawBytes;
        if (job.origin == ArtworkSignJob::Origin::Extension) {
            rawBytes = std::move(job.rawBytes);
        } else {
            const auto srcKind = (job.origin == ArtworkSignJob::Origin::LocalEmbedded)
                ? muzaiten::artwork::LocalArtSourceKind::Embedded
                : muzaiten::artwork::LocalArtSourceKind::Sidecar;
            rawBytes = muzaiten::artwork::ArtworkStore::readLocalArtworkSourceBytes(srcKind, job.localSourcePath);
        }
        if (rawBytes.empty()) {
            postReleaseKey(job.dedupKey, false);
            continue;
        }

        const auto hash = QCryptographicHash::hash(
            QByteArrayView(reinterpret_cast<const char *>(rawBytes.data()), static_cast<qsizetype>(rawBytes.size())),
            QCryptographicHash::Sha256).toHex();
        if (hash.toStdString() != job.expectedSha256Hex) {
            postReleaseKey(job.dedupKey, false);
            continue;
        }
        // A completed result also records negative PDQ eligibility (shape, balance or quality).
        const auto measurement = QByteArrayLiteral("pdq/2:placeholder/1:palette/1:") + hash;
        auto *measured = measurements.object(measurement);
        if (!measured) {
            if (!signer) {
                muzaiten::artwork::ArtworkSignerClient::Options opts;
                opts.binaryOverride = signerBinOverride;
                auto created = std::make_shared<muzaiten::artwork::ArtworkSignerClient>(std::move(opts));
                std::scoped_lock lock(m_artworkSignMutex);
                if (m_artworkSignStopping) break;
                m_artworkSigner = created;
                signer = std::move(created);
            }
            auto result = signer->sign(rawBytes);
            if (!result.ok || result.sha256Hex != job.expectedSha256Hex
                || result.placeholder.empty() || result.palette.empty()) {
                signer->shutdown();
                signer.reset();
                postReleaseKey(job.dedupKey, false);
                continue;
            }
            measured = new muzaiten::artwork::ArtworkSignResult(std::move(result));
            measurements.insert(measurement, measured);
        }
        const auto &signedArt = *measured;

        muzaiten::domain::AdmitArtworkObservation obs;
        obs.recording = heldRecording;
        obs.release = heldRelease;
        obs.sha256 = signedArt.sha256;
        obs.width = signedArt.width;
        obs.height = signedArt.height;
        obs.format = signedArt.format;
        obs.pdq = signedArt.pdq2;
        obs.hasPdq = signedArt.hasPdq && signedArt.pdqBalanced;
        obs.placeholder = signedArt.placeholder;
        obs.palette = signedArt.palette;
        obs.at = QDateTime::currentMSecsSinceEpoch();

        bool sourceValid = false;
        switch (job.origin) {
        case ArtworkSignJob::Origin::LocalEmbedded:
            if (!heldFile.empty()) {
                obs.sourceKind = muzaiten::domain::AdmitArtworkObservation::SourceKind::Embedded;
                obs.embeddedFile = heldFile;
                obs.embeddedPicture = 0;
                sourceValid = true;
            }
            break;
        case ArtworkSignJob::Origin::LocalSidecar:
            if (!job.localSourcePath.empty()) {
                obs.sourceKind = muzaiten::domain::AdmitArtworkObservation::SourceKind::Sidecar;
                obs.sidecarLocator = job.localSourcePath;
                sourceValid = true;
            }
            break;
        case ArtworkSignJob::Origin::Extension:
            if (!job.extensionId.empty()) {
                obs.service = job.extensionId;
                obs.listing = heldListing;
                const bool catalogue = publicListing && job.declaredPublic && job.connectionId.empty()
                    && !heldListing.empty() && !job.artworkRef.empty()
                    && job.artworkRef.find("://") == std::string::npos;
                if (catalogue) {
                    obs.sourceKind = muzaiten::domain::AdmitArtworkObservation::SourceKind::Catalogue;
                    obs.artworkKey = "sha256:" + signedArt.sha256Hex;
                } else {
                    obs.sourceKind = muzaiten::domain::AdmitArtworkObservation::SourceKind::Account;
                    const QJsonArray source{QString::fromStdString(job.extensionId), job.subject.first,
                        QString::fromStdString(job.connectionId), QString::fromStdString(job.artworkRef),
                        QString::fromStdString(job.expectedSha256Hex)};
                    obs.artworkKey = "sha256:" + QCryptographicHash::hash(
                        QJsonDocument(source).toJson(QJsonDocument::Compact), QCryptographicHash::Sha256).toHex().toStdString();
                }
                sourceValid = true;
            }
            break;
        }
        if (!sourceValid) {
            postReleaseKey(job.dedupKey, false);
            continue;
        }

        if (!guard) break;
        const QString qDedupKey = QString::fromStdString(job.dedupKey);
        QMetaObject::invokeMethod(
            guard.data(),
            [guard, obs = std::move(obs), qDedupKey, proof = std::make_shared<ArtworkSignJob>(std::move(job))]() mutable {
                if (!guard || guard->m_shuttingDown) return;
                guard->onSignedArtworkObservationReady(std::move(obs), qDedupKey, std::move(proof));
            },
            Qt::QueuedConnection);
    }

    if (signer) {
        signer->shutdown();
    }
}

void RuntimeIpcV2::onSignedArtworkObservationReady(muzaiten::domain::AdmitArtworkObservation obs,
                                                   QString dedupKey,
                                                   std::shared_ptr<const ArtworkSignJob> proof)
{
    if (m_shuttingDown) return;
    if (m_pendingArtworkObservations.size() >= 512) {
        releaseArtworkSignKey(m_pendingArtworkObservations.front().dedupKey, false);
        m_pendingArtworkObservations.pop_front();
    }
    m_pendingArtworkObservations.push_back(PendingArtworkObservation{std::move(obs), std::move(dedupKey), false, std::move(proof)});
    maybeFlushSignedArtworkObservations();
}

void RuntimeIpcV2::maybeFlushSignedArtworkObservations()
{
    if (m_shuttingDown || m_pendingArtworkObservations.empty() || !m_core.m_catalogueOwner) {
        return;
    }
    // Hold back Core crystallization while an active library scan is running.
    if (isLibraryScanActive()) {
        if (m_artworkObservationFlushTimer != nullptr && m_artworkObservationFlushTimer->isActive()) {
            m_artworkObservationFlushTimer->stop();
        }
        return;
    }
    if (m_artworkObservationSubmitInFlight) {
        return;
    }
    if (m_pendingArtworkObservations.front().singleRetry
        || m_pendingArtworkObservations.size() >= kArtworkObservationImmediateThreshold) {
        if (m_artworkObservationFlushTimer != nullptr && m_artworkObservationFlushTimer->isActive()) {
            m_artworkObservationFlushTimer->stop();
        }
        flushSignedArtworkObservationsNow();
        return;
    }
    if (m_artworkObservationFlushTimer == nullptr) {
        m_artworkObservationFlushTimer = new QTimer(this);
        m_artworkObservationFlushTimer->setSingleShot(true);
        m_artworkObservationFlushTimer->setInterval(kArtworkObservationFlushDelayMs);
        connect(m_artworkObservationFlushTimer, &QTimer::timeout, this, &RuntimeIpcV2::flushSignedArtworkObservationsNow);
    }
    if (!m_artworkObservationFlushTimer->isActive()) {
        m_artworkObservationFlushTimer->start();
    }
}

void RuntimeIpcV2::flushSignedArtworkObservationsNow()
{
    if (m_shuttingDown || m_artworkObservationSubmitInFlight || m_pendingArtworkObservations.empty()
        || !m_core.m_catalogueOwner || isLibraryScanActive()) {
        return;
    }

    std::vector<PendingArtworkObservation> submitted;
    muzaiten::domain::AdmitArtworkObservations batch;

    while (!m_pendingArtworkObservations.empty()
           && batch.observations.size() < muzaiten::domain::AdmitArtworkObservations::maxBatchSize) {
        if (!submitted.empty() && m_pendingArtworkObservations.front().singleRetry) break;
        auto pending = std::move(m_pendingArtworkObservations.front());
        m_pendingArtworkObservations.pop_front();
        if (!artworkProofCurrent(pending)) {
            releaseArtworkSignKey(pending.dedupKey, false);
            continue;
        }
        batch.observations.push_back(pending.observation);
        submitted.push_back(std::move(pending));
        if (submitted.back().singleRetry) break;
    }

    if (batch.observations.empty()) {
        if (!m_pendingArtworkObservations.empty()) maybeFlushSignedArtworkObservations();
        return;
    }

    m_artworkObservationSubmitInFlight = true;
    const QPointer<RuntimeIpcV2> guard(this);
    (void)m_core.m_catalogueOwner->submit(
        this,
        muzaiten::domain::CoreCommand{
            QUuid::createUuid().toString(QUuid::WithoutBraces).toStdString(),
            std::move(batch),
            {},
        },
        [guard, submitted = std::move(submitted)](
            muzaiten::domain::CoreResult<muzaiten::domain::CoreCommandOutcome> res) mutable {
            if (!guard) return;
            guard->m_artworkObservationSubmitInFlight = false;
            if (res.has_value()) {
                for (const auto &item : submitted) {
                    guard->releaseArtworkSignKey(item.dedupKey, /*markAccepted=*/true);
                }
            } else if (submitted.size() > 1 && !guard->m_shuttingDown) {
                // One bad or stale observation must not drop the rest of the batch:
                // split and retry each observation individually.
                for (auto it = submitted.rbegin(); it != submitted.rend(); ++it) {
                    it->singleRetry = true;
                    guard->m_pendingArtworkObservations.push_front(std::move(*it));
                }
            } else {
                for (const auto &item : submitted) {
                    guard->releaseArtworkSignKey(item.dedupKey, /*markAccepted=*/false);
                }
            }
            if (!guard->m_shuttingDown && !guard->m_pendingArtworkObservations.empty()) {
                guard->maybeFlushSignedArtworkObservations();
            } else if (!guard->m_shuttingDown) {
                guard->scheduleIdleMemoryTrim();
            }
        });
}

void RuntimeIpcV2::shutdownArtworkSigning()
{
    if (m_artworkObservationFlushTimer != nullptr) {
        m_artworkObservationFlushTimer->stop();
    }
    if (!m_core.m_shutdownStarted && !m_artworkObservationSubmitInFlight
        && !m_pendingArtworkObservations.empty() && m_core.m_catalogueOwner && !isLibraryScanActive()) {
        // Best-effort final flush if Core is still open and idle.
        muzaiten::domain::AdmitArtworkObservations batch;
        while (!m_pendingArtworkObservations.empty()
               && batch.observations.size() < muzaiten::domain::AdmitArtworkObservations::maxBatchSize) {
            if (artworkProofCurrent(m_pendingArtworkObservations.front()))
                batch.observations.push_back(std::move(m_pendingArtworkObservations.front().observation));
            m_pendingArtworkObservations.pop_front();
        }
        if (!batch.observations.empty()) {
            (void)m_core.m_catalogueOwner->submit(
                this,
                muzaiten::domain::CoreCommand{
                    QUuid::createUuid().toString(QUuid::WithoutBraces).toStdString(),
                    std::move(batch),
                    {},
                },
                {});
        }
    }
    m_pendingArtworkObservations.clear();
    m_inFlightArtworkSignKeys.clear();

    std::thread worker;
    std::shared_ptr<muzaiten::artwork::ArtworkSignerClient> signer;
    {
        std::scoped_lock lock(m_artworkSignMutex);
        m_artworkSignStopping = true;
        m_artworkSignQueue.clear();
        m_artworkSignQueuedBytes = 0;
        worker = std::move(m_artworkSignWorker);
        signer = m_artworkSigner;
    }
    m_artworkSignCv.notify_all();
    if (signer) {
        signer->cancelActive();
    }
    if (worker.joinable()) {
        worker.join();
    }
    {
        std::scoped_lock lock(m_artworkSignMutex);
        m_artworkSigner.reset();
    }
}

QJsonObject RuntimeIpcV2::handleArtworkCacheStatus()
{
    const auto st = ensureArtworkStore()->status();
    const QJsonObject payload = buildArtworkStatusJson(st);
    publishDomainEvent(QStringLiteral("artwork"), {QStringLiteral("cache_usage")}, payload);
    return payload;
}

QJsonObject RuntimeIpcV2::handleArtworkCacheSetBudget(const QJsonObject &args)
{
    const QString mode = args.value(QStringLiteral("budget_mode")).toString().trimmed().toLower();
    const bool hasBudget = args.contains(QStringLiteral("budget_bytes"))
        || args.contains(QStringLiteral("fixed_budget_bytes"));
    if (!hasBudget && mode != QLatin1String("auto")) {
        return makeError(QStringLiteral("artwork-cache-set-budget needs \"budget_bytes\" or \"budget_mode\":\"auto\""),
                         QStringLiteral("invalid-request"));
    }
    qint64 requestedBudget = 0;
    if (mode != QLatin1String("auto")) {
        const QJsonValue val = args.contains(QStringLiteral("fixed_budget_bytes"))
            ? args.value(QStringLiteral("fixed_budget_bytes"))
            : args.value(QStringLiteral("budget_bytes"));
        requestedBudget = std::max<qint64>(0, val.toInteger(-1));
    }
    const qint64 storedBudget = requestedBudget > 0
        ? std::max<qint64>(requestedBudget, ArtworkSizing::kMinFixedBudgetBytes)
        : 0;
    if (m_core.m_state != nullptr) {
        m_core.m_state->setSetting(QStringLiteral("artwork.cacheBudgetBytes"), QString::number(storedBudget));
    }
    const auto st = ensureArtworkStore()->setFixedBudgetBytes(storedBudget);
    const QString budgetMode = st.isFixedBudget ? QStringLiteral("fixed") : QStringLiteral("auto");
    publishDomainEvent(QStringLiteral("artwork"), {QStringLiteral("cache_budget")}, {
        {QStringLiteral("budget_mode"), budgetMode},
        {QStringLiteral("fixed_budget_bytes"), static_cast<qint64>(st.fixedBudgetBytes)},
        {QStringLiteral("effective_budget_bytes"), static_cast<qint64>(st.effectiveBudgetBytes)},
        {QStringLiteral("budget_bytes"), static_cast<qint64>(st.fixedBudgetBytes)},
    });
    return {
        {QStringLiteral("budget_mode"), budgetMode},
        {QStringLiteral("fixed_budget_bytes"), static_cast<qint64>(st.fixedBudgetBytes)},
        {QStringLiteral("effective_budget_bytes"), static_cast<qint64>(st.effectiveBudgetBytes)},
        {QStringLiteral("auto_ceiling_bytes"), static_cast<qint64>(st.autoCeilingBytes)},
        {QStringLiteral("budget_bytes"), static_cast<qint64>(st.fixedBudgetBytes)},
        {QStringLiteral("automatic"), !st.isFixedBudget},
    };
}

QJsonObject RuntimeIpcV2::handleArtworkCacheClear()
{
    resetArtworkEvidence();
    m_localArtworkMisses.clear();
    m_extensionArtworkMisses.clear();
    m_currentArtworkPath.clear();
    m_currentArtworkKey.clear();
    ++m_artworkGeneration;
    invalidateArtworkSync();

    // Preserve valid extensionArtworkRef values on metadata caches and live Queue while
    // resetting dead-ref flags and cached sha256 hints so open surfaces re-fetch cleanly.
    m_core.clearExtensionArtworkCacheHints();

    const int removedFiles = ensureArtworkStore()->clear();
    const auto helpers = m_core.m_extensions ? m_core.m_extensions->clearArtworkBlobCaches()
                                              : ExtensionHost::ArtworkClearRequests{};
    publishArtworkUpdatedEvent({}, {}, /*invalidated=*/true);
    QString message = QStringLiteral("Artwork cache cleared.");
    if (helpers.unavailable)
        message = QStringLiteral("Local artwork cleared. Some extension requests could not be saved.");
    else if (helpers.deferred)
        message = QStringLiteral("Local artwork cleared. Idle extensions will be asked on next use.");
    else if (helpers.sent)
        message = QStringLiteral("Local artwork cleared. Extension cleanup requested.");
    return {
        {QStringLiteral("message"), message},
        {QStringLiteral("extension_requests_sent"), helpers.sent},
        {QStringLiteral("extension_requests_deferred"), helpers.deferred},
        {QStringLiteral("extension_requests_unavailable"), helpers.unavailable},
        {QStringLiteral("cleared"), true},
        {QStringLiteral("removed_files"), removedFiles},
    };
}

// ============================================================================
// 4. Queue & Transport Extras
// ============================================================================

bool RuntimeIpcV2::parseTracksOrPathsArg(const QJsonObject &args, QVector<Track> &out, QString &errOut) const
{
    if (args.contains(QStringLiteral("tracks")) && args.value(QStringLiteral("tracks")).isArray()) {
        for (const auto &item : args.value(QStringLiteral("tracks")).toArray()) {
            if (!item.isObject()) {
                errOut = QStringLiteral("Each track entry must be an object");
                return false;
            }
            const QJsonObject tObj = item.toObject();
            Track t;
            t.path = tObj.value(QStringLiteral("path")).toString();
            if (t.path.isEmpty()) {
                errOut = QStringLiteral("Track entry requires a non-empty \"path\"");
                return false;
            }
            t.title = tObj.value(QStringLiteral("title")).toString();
            if (t.title.isEmpty()) t.title = QFileInfo(t.path).completeBaseName();
            t.artistName = tObj.value(QStringLiteral("artist")).toString();
            t.albumTitle = tObj.value(QStringLiteral("album")).toString();
            t.durationMs = static_cast<qint64>(tObj.value(QStringLiteral("duration_ms")).toDouble(0));
            t.queueOccurrenceId = tObj.value(QStringLiteral("occurrence_id")).toString();
            t.extensionConnectionId = tObj.value(QStringLiteral("extension_connection_id")).toString();
            out.push_back(std::move(t));
        }
        return true;
    }
    if (args.contains(QStringLiteral("paths")) && args.value(QStringLiteral("paths")).isArray()) {
        const auto sources = m_core.radioSources();
        for (const auto &item : args.value(QStringLiteral("paths")).toArray()) {
            const QString p = item.toString();
            if (p.isEmpty()) continue;
            Track t = m_core.ipcPathTrack(sources, p);
            if (t.path.isEmpty() && QFileInfo::exists(p)) {
                t.path = QFileInfo(p).absoluteFilePath();
                t.title = QFileInfo(t.path).completeBaseName();
            }
            if (!t.path.isEmpty()) out.push_back(std::move(t));
        }
        return true;
    }
    errOut = QStringLiteral("Expected \"tracks\" or \"paths\" array");
    return false;
}

QJsonObject RuntimeIpcV2::handleQueuePlayNext(const QJsonObject &args, const QString &effectiveActor)
{
    const auto ephemeralArg = args.value(QStringLiteral("ephemeral"));
    if (!ephemeralArg.isUndefined() && !ephemeralArg.isBool()) {
        return makeError(QStringLiteral("ephemeral must be a boolean"), QStringLiteral("invalid-request"));
    }
    QVector<Track> tracks;
    QString err;
    if (!parseTracksOrPathsArg(args, tracks, err)) return makeError(err);
    if (tracks.isEmpty()) return makeError(QStringLiteral("No tracks supplied"));
    m_core.hydrateExtensionTracks(tracks);
    const int insertPos = std::clamp(
        m_core.m_player->playNextInsertIndex() >= 0
            ? m_core.m_player->playNextInsertIndex()
            : (m_core.m_player->queueIndex() >= 0 ? m_core.m_player->queueIndex() + 1
                                                  : static_cast<int>(m_core.m_player->queue().size())),
        0, static_cast<int>(m_core.m_player->queue().size()));
    QJsonArray addedIds;
    if (ephemeralArg.toBool() && m_core.m_queueSession) {
        addedIds = QJsonArray::fromStringList(m_core.m_queueSession->enqueueEphemeral(tracks, true, effectiveActor));
    } else {
        m_core.m_player->playTracksNext(tracks, effectiveActor);
        const auto &q = m_core.m_player->queue();
        for (int i = insertPos; i < std::min<int>(insertPos + static_cast<int>(tracks.size()), static_cast<int>(q.size())); ++i) {
            addedIds.append(q.at(i).queueOccurrenceId);
        }
    }
    m_core.scheduleExtensionQueueBackfill();
    return {
        {QStringLiteral("status"), m_core.ipcStatus()},
        {QStringLiteral("revision"), static_cast<qint64>(m_core.m_player->queueRevision())},
        {QStringLiteral("added"), static_cast<int>(ephemeralArg.toBool() ? addedIds.size() : tracks.size())},
        {QStringLiteral("occurrence_ids"), addedIds},
        {QStringLiteral("play_next_insert_index"), m_core.m_player->playNextInsertIndex()},
        {QStringLiteral("undo_depth"), m_core.m_player->undoDepthForActor(effectiveActor)},
    };
}

QJsonObject RuntimeIpcV2::handleQueueDeduplicate(const QString &effectiveActor)
{
    const int removed = m_core.m_player->deduplicateQueue(effectiveActor);
    return {
        {QStringLiteral("status"), m_core.ipcStatus()},
        {QStringLiteral("revision"), static_cast<qint64>(m_core.m_player->queueRevision())},
        {QStringLiteral("removed"), removed},
        {QStringLiteral("undo_depth"), m_core.m_player->undoDepthForActor(effectiveActor)},
    };
}

QJsonObject RuntimeIpcV2::handleQueueCollapsePlayNext()
{
    m_core.m_player->collapsePlayNext();
    return {
        {QStringLiteral("status"), m_core.ipcStatus()},
        {QStringLiteral("revision"), static_cast<qint64>(m_core.m_player->queueRevision())},
        {QStringLiteral("play_next_insert_index"), m_core.m_player->playNextInsertIndex()},
    };
}

QJsonObject RuntimeIpcV2::handleQueueSetAutoplay(const QJsonObject &args)
{
    if (!args.value(QStringLiteral("enabled")).isBool()) {
        return makeError(QStringLiteral("queue-set-autoplay needs boolean \"enabled\""),
                         QStringLiteral("invalid-request"));
    }
    m_core.setQueueAutoplay(args.value(QStringLiteral("enabled")).toBool());
    return {
        {QStringLiteral("enabled"), m_core.queueAutoplay()},
        {QStringLiteral("status"), m_core.ipcStatus()},
    };
}

QJsonObject RuntimeIpcV2::handleQueuePlayConfig(const QJsonObject &args)
{
    if (!m_core.m_state) return makeError(QStringLiteral("Runtime settings are unavailable"));
    const auto itemsVal = args.value(QStringLiteral("items"));
    const auto collectionsVal = args.value(QStringLiteral("collections"));
    const auto parseMode = [](const QJsonValue &val, QString &out) -> bool {
        if (!val.isString()) return false;
        const QString norm = val.toString().trimmed().toLower();
        if (norm != QLatin1String("append") && norm != QLatin1String("replace")) return false;
        out = norm;
        return true;
    };
    QString newItems;
    QString newCollections;
    if (!itemsVal.isUndefined() && !parseMode(itemsVal, newItems)) {
        return makeError(QStringLiteral("items must be \"append\" or \"replace\""),
                         QStringLiteral("invalid-request"));
    }
    if (!collectionsVal.isUndefined() && !parseMode(collectionsVal, newCollections)) {
        return makeError(QStringLiteral("collections must be \"append\" or \"replace\""),
                         QStringLiteral("invalid-request"));
    }
    if (!itemsVal.isUndefined()) {
        m_core.m_state->setSetting(QStringLiteral("queue.play.items"), newItems);
    }
    if (!collectionsVal.isUndefined()) {
        m_core.m_state->setSetting(QStringLiteral("queue.play.collections"), newCollections);
    }
    const QJsonObject cfg = m_core.queuePlayConfigJson();
    if (!itemsVal.isUndefined() || !collectionsVal.isUndefined()) {
        publishDomainEvent(QStringLiteral("queue"), {QStringLiteral("queue_play_config")},
                           {{QStringLiteral("queue_play_config"), cfg}});
    }
    return {
        {QStringLiteral("queue_play_config"), cfg},
        {QStringLiteral("items"), cfg.value(QStringLiteral("items"))},
        {QStringLiteral("collections"), cfg.value(QStringLiteral("collections"))},
    };
}

QJsonObject RuntimeIpcV2::handleQueueSetLiveMirror(const QJsonObject &args)
{
    if (m_core.m_queueSession == nullptr) {
        return makeError(QStringLiteral("Queue session is unavailable"));
    }
    if (!args.value(QStringLiteral("enabled")).isBool()) {
        return makeError(QStringLiteral("queue-set-live-mirror needs boolean \"enabled\""),
                         QStringLiteral("invalid-request"));
    }
    const bool enabled = args.value(QStringLiteral("enabled")).toBool();
    m_core.m_queueSession->setPlaylistSyncMode(enabled ? PlaylistSyncMode::LiveMirror : PlaylistSyncMode::Staged);
    return {
        {QStringLiteral("enabled"), m_core.m_queueSession->playlistSyncMode() == PlaylistSyncMode::LiveMirror},
        {QStringLiteral("status"), m_core.ipcStatus()},
    };
}

QJsonObject RuntimeIpcV2::handleQueueLoadMore(const QJsonObject &args)
{
    if (args.contains(QStringLiteral("paging")) && !args.value(QStringLiteral("paging")).isBool())
        return makeError(QStringLiteral("paging must be a boolean"), QStringLiteral("invalid-request"));
    if (!args.value(QStringLiteral("paging")).toBool() || m_core.queueContinuationKind() == QLatin1String("finite")) {
        m_core.requestMoreDynamicQueueTracks();
    }
    return {
        {QStringLiteral("queue_continuation_kind"), m_core.queueContinuationKind()},
        {QStringLiteral("queue_can_generate"), m_core.queueCanGenerate()},
        {QStringLiteral("queue_autoplay_source"), m_core.queueAutoplaySource()},
        {QStringLiteral("queue_autoplay_run"), m_core.queueAutoplayRun()},
        {QStringLiteral("queue_generated_start_index"), m_core.queueGeneratedStartIndex()},
        {QStringLiteral("has_more"), m_core.dynamicQueueHasMore()},
        {QStringLiteral("loading"), m_core.dynamicQueueLoading()},
        {QStringLiteral("generated"), m_core.dynamicQueueIsGenerated()},
        {QStringLiteral("status"), m_core.ipcStatus()},
    };
}

QJsonObject RuntimeIpcV2::handleObservedDiff(const QJsonObject &args, const QString &actor)
{
    if (!m_core.m_queueSession) return makeError(QStringLiteral("Queue is unavailable"));
    return m_core.m_queueSession->observedDiff(ObservedPlaylists(m_core.m_stores.profile()), args, actor);
}

QJsonObject RuntimeIpcV2::handleQueuePlaylistDiff(const QJsonObject &args, const QString &actor, bool edit)
{
    qint64 playlistId = args.value(QStringLiteral("playlist_id")).toInteger(0);
    QString coreId = args.value(QStringLiteral("core_id")).toString().trimmed();
    const bool includeEphemeral = args.value(QStringLiteral("include_ephemeral")).toBool(false);

    const bool hasLinked = m_core.m_queueSession != nullptr
        && m_core.m_queueSession->sourceKind() == QLatin1String("playlist");
    if (playlistId <= 0 && coreId.isEmpty() && hasLinked) {
        playlistId = m_core.m_queueSession->sourcePlaylistId();
        coreId = m_core.m_queueSession->sourcePlaylistCoreId();
    }
    if (playlistId <= 0 && coreId.isEmpty()) {
        return {
            {QStringLiteral("error"), QStringLiteral("no-linked-playlist")},
            {QStringLiteral("code"), QStringLiteral("no-linked-playlist")},
            {QStringLiteral("message"),
             QStringLiteral("Queue is not linked to a playlist and no playlist_id was provided")},
        };
    }

    const QVector<Track> liveQueue = m_core.m_player != nullptr ? m_core.m_player->queue() : QVector<Track>{};
    const bool isLinkedTarget = hasLinked
        && ((!coreId.isEmpty() && coreId == m_core.m_queueSession->sourcePlaylistCoreId())
            || (playlistId > 0 && playlistId == m_core.m_queueSession->sourcePlaylistId()));
    const QSet<QString> ephemeralIds = isLinkedTarget
        ? m_core.m_queueSession->ephemeralOccurrenceIds()
        : QSet<QString>{};
    const int playNextBegin = (isLinkedTarget && m_core.m_player != nullptr && m_core.m_player->queueIndex() >= 0)
        ? m_core.m_player->queueIndex() + 1
        : -1;
    const int playNextEnd = (isLinkedTarget && m_core.m_player != nullptr)
        ? m_core.m_player->playNextInsertIndex()
        : -1;

    const quint64 queueRevision = m_core.m_player ? m_core.m_player->queueRevision() : 0;
    const Async::Revision playlistRevision = hasLinked ? m_core.m_queueSession->playlistRevision() : 0;
    const auto action = args.value(QStringLiteral("action")).toString();
    const auto token = args.value(QStringLiteral("diff_token")).toString();
    const auto selected = args.value(QStringLiteral("hunk_ids")).toArray();
    const auto name = args.value(QStringLiteral("name")).toString().trimmed();
    if (edit && (!isLinkedTarget || token.isEmpty()
        || (action != QLatin1String("apply") && action != QLatin1String("revert") && action != QLatin1String("fork")
            && action != QLatin1String("reset"))
        || ((action == QLatin1String("apply") || action == QLatin1String("revert")) && selected.isEmpty())
        || (action == QLatin1String("fork") && name.isEmpty()))) {
        return makeError(QStringLiteral("Choose a linked playlist diff and a valid action"), QStringLiteral("invalid-request"));
    }
    const bool argsRemote = args.value(QStringLiteral("remote_options")).toBool();
    const auto complete = [this, liveQueue, ephemeralIds, playNextBegin, playNextEnd, includeEphemeral, argsRemote,
                           queueRevision, playlistRevision, isLinkedTarget, edit, action, token, selected, name, actor]
        (const Playlist &pl, QVector<Track> baseTracks) -> QJsonObject {
        QJsonArray basis{pl.id, pl.coreId, static_cast<qint64>(queueRevision), static_cast<qint64>(playlistRevision),
                         includeEphemeral, playNextBegin, playNextEnd};
        for (const auto &track : baseTracks) {
            basis.append(QJsonArray{track.queueOccurrenceId, queuePlaylistCanonicalKey(track)});
        }
        const auto diffToken = QString::fromLatin1(QCryptographicHash::hash(
            QJsonDocument(basis).toJson(QJsonDocument::Compact), QCryptographicHash::Sha256).toHex());
        auto *session = m_core.m_queueSession;
        const bool linked = isLinkedTarget && session && pl.coreId == session->sourcePlaylistCoreId()
            && (!pl.coreId.isEmpty() || !session->playlistLinks().isEmpty());
        QueueSession::PlaylistLinks links;
        if (linked) links = projectPlaylistRows(baseTracks, session->playlistLinks(), liveQueue);
        const auto diff = computeQueuePlaylistDiff(baseTracks, liveQueue, ephemeralIds, playNextBegin,
                                                  playNextEnd, includeEphemeral, linked);
        if (!edit) {
            auto out = buildQueuePlaylistDiffReply(pl.id, pl.coreId, pl.name, liveQueue, diff);
            if (isLinkedTarget) {
                out.insert(QStringLiteral("diff_token"), diffToken);
                if (argsRemote) out.insert(QStringLiteral("can_push_remote"), !queueRemoteDestinations(liveQueue).isEmpty());
            }
            return out;
        }
        auto *player = m_core.m_player;
        if (!session || !player || session->sourceKind() != QLatin1String("playlist")
            || (pl.coreId.isEmpty() ? session->sourcePlaylistId() != pl.id : session->sourcePlaylistCoreId() != pl.coreId)
            || token != diffToken || queueRevision != player->queueRevision()
            || playlistRevision != session->playlistRevision()) {
            return makeError(QStringLiteral("The queue or backing playlist changed. Reopen the diff."),
                             QStringLiteral("stale-precondition"));
        }
        if (action == QLatin1String("fork")) {
            if (!session->forkQueueAsNewPlaylist(name, liveQueue)) {
                return makeError(QStringLiteral("Could not fork the queue"), QStringLiteral("playlist-error"));
            }
            return {{QStringLiteral("accepted"), true}};
        }
        QSet<int> hunks, valid;
        for (const auto &hunk : diff.hunks) {
            if (includeEphemeral || !hunk.ephemeralDetour) valid.insert(hunk.id);
        }
        for (const auto &id : selected) {
            if (!id.isDouble() || !valid.contains(id.toInt(-1))) {
                return makeError(QStringLiteral("A selected change is no longer in the diff"),
                                 QStringLiteral("stale-precondition"));
            }
            hunks.insert(id.toInt());
        }
        if (linked && session->playlistLinks().isEmpty() && !baseTracks.isEmpty() && !liveQueue.isEmpty())
            return makeError(QStringLiteral("Reopen the playlist to identify its queue rows"), QStringLiteral("stale-precondition"));
        if (action == QLatin1String("apply")) {
            const auto priorLinks = session->playlistLinks();
            if (linked) session->setPlaylistLinks(std::move(links));
            const auto target = applySelectedDiffHunks(baseTracks, liveQueue, diff, hunks);
            if (session->applyTracksToBackingPlaylistFenced(target, {queueRevision, playlistRevision})
                != QueueSession::PreconditionStatus::Ok) {
                if (linked) session->setPlaylistLinks(priorLinks);
                return makeError(QStringLiteral("Could not apply the selected queue changes"), QStringLiteral("playlist-error"));
            }
        } else {
            if (linked) session->setPlaylistLinks(std::move(links));
            auto target = action == QLatin1String("reset") ? baseTracks : revertSelectedDiffHunks(baseTracks, liveQueue, diff, hunks);
            const auto current = player->currentOccurrenceId();
            int index = -1;
            if (!current.isEmpty()) {
                for (int row = 0; row < target.size(); ++row) {
                    if (target.at(row).queueOccurrenceId == current) { index = row; break; }
                }
            }
            player->resetQueue(target, index, -1, PlayerCore::QueueResetIntent::DerivedEdit, actor, /*recordUndo=*/true);
            player->prepareNext();
            session->scheduleQueueStateSave();
        }
        return {{QStringLiteral("applied"), true}, {QStringLiteral("status"), m_core.ipcStatus()}};
    };

    if (m_core.m_selectedHistory) {
        auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
        if (!reply) {
            if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return {};
            return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
        }
        const std::optional<QString> targetCore = coreId.isEmpty() ? std::nullopt : std::optional<QString>(coreId);
        auto *ctx = new QObject(this);
        ensureLibraryReader()->corePlaylists(
            ctx, 1, targetCore, /*includeItems=*/true,
            [ctx, playlistId, coreId, complete, reply = std::move(reply)](Async::Result<LibraryReader::PlaylistSnapshot> res) mutable {
                ctx->deleteLater();
                if (!res.ok() || !res.value) {
                    reply(makeError(res.error.message.isEmpty() ? QStringLiteral("Playlist read failed") : res.error.message));
                    return;
                }
                const Playlist *found = nullptr;
                for (const Playlist &pl : res.value->playlists) {
                    if ((!coreId.isEmpty() && pl.coreId == coreId) || (playlistId > 0 && pl.id == playlistId)) {
                        found = &pl;
                        break;
                    }
                }
                if (!found) {
                    reply(makeError(QStringLiteral("Playlist not found"), QStringLiteral("not-found")));
                    return;
                }
                QVector<Track> baseTracks;
                const auto items = res.value->items.value(found->id);
                baseTracks.reserve(items.size());
                for (const PlaylistItem &it : items) {
                    Track track = res.value->tracks.value(it.occurrenceId);
                    if (track.path.isEmpty()) {
                        track.path = it.trackPath;
                        track.title = it.titleSnapshot;
                        track.artistName = it.artistSnapshot;
                        track.albumTitle = it.albumSnapshot;
                        track.durationMs = it.durationMs;
                    }
                    track.queueOccurrenceId = it.occurrenceId;
                    baseTracks.push_back(std::move(track));
                }
                reply(complete(*found, baseTracks));
            });
        return {};
    }

    if (m_core.m_playlistDb == nullptr) {
        return makeError(QStringLiteral("Playlist store is unavailable"));
    }
    const Playlist pl = m_core.m_playlistDb->playlist(playlistId);
    if (pl.id == 0) {
        return makeError(QStringLiteral("Playlist not found"), QStringLiteral("not-found"));
    }
    const QVector<PlaylistItem> items = m_core.m_playlistDb->items(playlistId);
    QStringList paths;
    paths.reserve(items.size());
    for (const PlaylistItem &it : items) {
        paths.push_back(it.trackPath);
    }
    const QVector<Track> resolved = m_core.m_database != nullptr ? m_core.m_database->tracksForPaths(paths) : QVector<Track>{};
    QVector<Track> baseTracks;
    baseTracks.reserve(items.size());
    for (qsizetype i = 0; i < items.size(); ++i) {
        const PlaylistItem &it = items.at(i);
        Track track = (i < resolved.size() && !resolved.at(i).path.isEmpty()) ? resolved.at(i) : Track{};
        if (track.path.isEmpty()) {
            track.path = it.trackPath;
            track.title = it.titleSnapshot;
            track.artistName = it.artistSnapshot;
            track.albumTitle = it.albumSnapshot;
            track.durationMs = it.durationMs;
        }
        track.queueOccurrenceId = QString::number(it.id);
        baseTracks.push_back(std::move(track));
    }
    return complete(pl, baseTracks);
}

namespace {
using namespace Qt::StringLiterals;

struct PlaylistAccount {
    QString extension, service, account;
    ExtensionConnectionRef connection;
    QByteArray fingerprint;
    bool operator==(const PlaylistAccount &) const = default;
};

std::optional<PlaylistAccount> playlistAccount(const ExtensionStatus &status, const ServiceRoutingTable &routing)
{
    const auto route = ObservedPlayback::activeProvider(routing, status.id);
    if (!route || !extensionCanInvokeActions(status.state) || !status.granted.contains(u"playlists.write"_s)
        || status.currentFingerprint.isEmpty() || status.currentFingerprint != status.approvedFingerprint)
        return {};
    const auto playlist = status.serviceItemFor(u"playlist");
    for (const auto &readiness : status.readiness) {
        if (readiness.capability == u"playlists.write" && readiness.state != ExtensionReadiness::State::Ready
            && (!readiness.connection || readiness.connection->id == route->activeConnectionId)) return {};
    }
    const auto service = playlist ? playlist->service : status.primaryService();
    if (service.isEmpty()) return {};
    std::optional<PlaylistAccount> result;
    for (const auto &conn : status.connections) {
        if (conn.ref.id != route->activeConnectionId || conn.retired) continue;
        if (conn.ref.generation <= 0 || result) return {};
        result = PlaylistAccount{status.id, service, route->activeAccountId, conn.ref, status.currentFingerprint};
    }
    return result;
}

std::optional<PlaylistAccount> playlistAccount(ExtensionHost *host, const QString &extension)
{
    const auto routing = host->serviceRouting();
    for (const auto &status : host->extensions())
        if (status.id == extension) return playlistAccount(status, *routing);
    return {};
}

QJsonObject playlistDestination(const PlaylistAccount &account, const ExtensionStatus &status)
{
    QString label = status.name;
    for (const auto &conn : status.connections) {
        if (conn.ref == account.connection && !conn.accountLabel.isEmpty())
            label += u" (%1)"_s.arg(conn.accountLabel);
    }
    return {{u"extension"_s, account.extension}, {u"connection"_s, account.connection.id}, {u"label"_s, label}};
}

struct PlaylistRead : std::enable_shared_from_this<PlaylistRead> {
    QPointer<ExtensionHost> host;
    PlaylistAccount account;
    QString playlist;
    ExtensionPlaylistDetail full;
    QSet<QString> cursors;
    std::function<void(ExtensionPlaylistDetail, Async::Error)> done;

    void next(const QString &cursor)
    {
        if (!host || playlistAccount(host, account.extension) != account || cursors.contains(cursor)
            || cursors.size() >= 500) {
            return done({}, {u"stale-precondition"_s, u"The account or page sequence changed."_s});
        }
        cursors.insert(cursor);
        host->readExtensionPlaylist(account.extension, playlist, cursor,
            [self = shared_from_this()](Async::Result<ExtensionPlaylistDetail> reply) {
                if (!reply.ok() || !reply.value) return self->done({}, reply.error);
                self->accept(std::move(*reply.value));
            }, account.connection.id);
    }

    void accept(ExtensionPlaylistDetail page)
    {
        if (page.playlistId != playlist || page.collectionKind != u"finite"
            || (!page.nextCursor.isEmpty() && (page.items.isEmpty() || page.complete))
            || (!full.playlistId.isEmpty() && (page.revision != full.revision || page.title != full.title
                || page.editable != full.editable || page.ordering != full.ordering
                || page.availableOrderings != full.availableOrderings
                || (page.totalCount >= 0 && full.totalCount >= 0 && page.totalCount != full.totalCount)))) {
            return done({}, {u"stale-precondition"_s, u"Inconsistent playlist pages. Read the playlist again."_s});
        }
        if (full.playlistId.isEmpty()) full = std::move(page);
        else {
            full.items.append(std::move(page.items));
            full.nextCursor = page.nextCursor;
            full.complete = page.complete;
            if (page.totalCount >= 0) full.totalCount = page.totalCount;
        }
        if (full.items.size() > 50000 || (full.totalCount >= 0 && full.items.size() > full.totalCount))
            return done({}, {u"invalid_playlist_detail"_s, u"Playlist exceeds the review limit or reported size."_s});
        if (!full.nextCursor.isEmpty()) return next(full.nextCursor);
        if (!RemotePlaylist::complete(full))
            return done({}, {u"incomplete-playlist"_s, u"A complete playlist with exact entry keys is required."_s});
        done(std::move(full), {});
    }
};

void readRemotePlaylist(ExtensionHost *host, const PlaylistAccount &account, const QString &playlist,
                        std::function<void(ExtensionPlaylistDetail, Async::Error)> done)
{
    auto read = std::make_shared<PlaylistRead>();
    read->host = host;
    read->account = account;
    read->playlist = playlist;
    read->done = std::move(done);
    read->next({});
}
} // namespace

struct RuntimeIpcV2::RemoteReview {
    QString id, queue, playlist, mode;
    quint64 revision = 0, playlistRevision = 0;
    PlaylistAccount account;
    bool includeRecommendations = false;
    QJsonObject preview;
    QJsonObject basis, projection;
    QVector<RemotePlaylist::Row> rows;
    int skipped = 0;
    ExtensionPlaylistDetail before;
    RemotePlaylist::Plan plan;
};

QJsonArray RuntimeIpcV2::queueRemoteDestinations(const QVector<Track> &tracks) const
{
    QJsonArray result;
    if (!m_core.m_extensions) return result;
    const auto routing = m_core.m_extensions->serviceRouting();
    QSet<QString> eligible;
    for (const auto &track : tracks) {
        if (!track.hasServiceSource()) continue;
        const auto route = routing->routeTrack(track, ServiceRoutingTable::TrackUse::ExtensionAction);
        if (route.status == ServiceRouteResult::Status::Routed) eligible.insert(route.extensionId);
    }
    for (const auto &status : m_core.m_extensions->extensions()) {
        if (!eligible.contains(status.id)) continue;
        if (const auto account = playlistAccount(status, *routing)) result.append(playlistDestination(*account, status));
    }
    return result;
}

QJsonObject RuntimeIpcV2::handleQueuePlaylistRemote(const QJsonObject &args)
{
    using namespace Qt::StringLiterals;
    auto *host = m_core.m_extensions;
    auto *session = m_core.m_queueSession;
    auto *player = m_core.m_player;
    if (!host || !session || !player) return makeError(u"Queue is unavailable."_s, u"not-found"_s);
    const auto action = args.value(u"action"_s).toString(u"destinations"_s);
    const bool commit = action == u"commit";
    const auto stale = makeError(u"The queue, playlist or account changed. Review again."_s, u"stale-precondition"_s);
    const auto invalid = makeError(u"Choose and confirm an editable remote playlist."_s, u"invalid-request"_s);
    if (action != u"destinations" && action != u"list" && action != u"review" && !commit) return invalid;
    if (!m_remoteRequest.expired()) return makeError(u"A playlist request is in progress."_s, u"busy"_s);

    const auto revision = player->queueRevision();
    const auto store = ObservedPlaylists(m_core.m_stores.profile());
    const auto observedId = args.value(u"observed_id"_s).toString();
    if (observedId.isEmpty() && (args.contains(u"observed_id"_s) || args.contains(u"diff_token"_s)
        || args.contains(u"hunk_ids"_s))) return invalid;
    QJsonArray destinations;
    QString only;
    if (!commit && !observedId.isEmpty()) {
        const auto source = store.read(observedId);
        only = source.value(u"key"_s).toString();
        if (source.isEmpty() || only.isEmpty() || source.value(u"collection_kind"_s) != u"finite"_s) return stale;
        const auto routing = host->serviceRouting();
        for (const auto &status : host->extensions()) {
            if (source.value(u"extension"_s) != status.id) continue;
            const auto account = playlistAccount(status, *routing);
            if (account && source.value(u"account"_s) == account->account
                && source.value(u"service"_s) == account->service)
                destinations.append(playlistDestination(*account, status));
        }
    } else if (!commit) {
        destinations = queueRemoteDestinations(player->queue());
    }
    if (action == u"destinations")
        return {{u"destinations"_s, destinations}, {u"queue_revision"_s, static_cast<qint64>(revision)}};

    auto review = std::make_shared<RemoteReview>();
    if (commit) {
        if (!m_remoteReview || args.value(u"review_id"_s) != m_remoteReview->id) return stale;
        if (!m_remoteReview->plan.confirmed(args)) return invalid;
        review = std::exchange(m_remoteReview, {});
    } else {
        const auto extension = args.value(u"extension"_s).toString();
        const auto account = playlistAccount(host, extension);
        if (!account || args.value(u"connection"_s) != account->connection.id
            || args.value(u"expected_queue_revision"_s).toInteger(-1) != static_cast<qint64>(revision)
            || !std::ranges::any_of(destinations, [&](const QJsonValue &row) {
                return row.toObject().value(u"extension"_s) == extension;
            })) return stale;
        review->account = *account;
        review->queue = session->queueId();
        review->revision = revision;
        review->playlistRevision = session->playlistRevision();
        review->mode = args.value(u"mode"_s).toString(u"add"_s);
        review->playlist = args.value(u"remote_playlist"_s).toString();
        review->includeRecommendations = args.value(u"include_ephemeral"_s).toBool();
        if (action == u"review") {
            if (review->mode == u"selected" && (observedId.isEmpty() || review->includeRecommendations
                || args.value(u"hunk_ids"_s).toArray().isEmpty())) return invalid;
            if (review->playlist.trimmed().isEmpty() || review->playlist.contains(QChar::Null)
                || review->playlist.toUtf8().size() > 512 || (!only.isEmpty() && only != review->playlist)) return invalid;
            if (!observedId.isEmpty()) {
                if (!args.value(u"hunk_ids"_s).isArray() || args.value(u"diff_token"_s).toString().isEmpty()) return invalid;
                review->preview = {{u"action"_s, u"preview"_s}, {u"id"_s, observedId},
                    {u"diff_token"_s, args.value(u"diff_token"_s)}, {u"hunk_ids"_s, args.value(u"hunk_ids"_s)}};
            }
            m_remoteReview.reset();
        }
    }

    const QPointer<RuntimeIpcV2> self(this);
    const auto bound = [self, host, review] {
        return self && self->m_core.m_extensions == host && playlistAccount(host, review->account.extension) == review->account;
    };
    const auto current = [bound, self, session, player, review, store](bool capture) {
        if (!bound() || self->m_core.m_queueSession != session || self->m_core.m_player != player
            || session->queueId() != review->queue || player->queueRevision() != review->revision
            || session->playlistRevision() != review->playlistRevision) return false;
        QVector<RemotePlaylist::Row> rows;
        int skipped = 0;
        const auto &account = review->account;
        if (!review->preview.isEmpty()) {
            const auto sameSource = [&](const QJsonObject &source) {
                return source.value(u"complete"_s).toBool() && source.value(u"id"_s) == review->preview.value(u"id"_s)
                    && source.value(u"extension"_s) == account.extension && source.value(u"account"_s) == account.account
                    && source.value(u"service"_s) == account.service && source.value(u"key"_s) == review->playlist;
            };
            auto projection = self->handleObservedDiff(review->preview);
            if (projection.contains(u"error"_s) || projection.value(u"stale"_s).toBool() || !sameSource(projection))
                return false;
            if (review->mode == u"selected") {
                const auto id = review->preview.value(u"id"_s).toString();
                const auto basis = store.read(id);
                if (basis.isEmpty() || projection.value(u"diff_token"_s) != review->preview.value(u"diff_token"_s))
                    return false;
                // A partial refresh cannot revoke an intact saved basis. The
                // full independent service read must match every occurrence.
                projection.remove(u"latest_observation"_s);
                if (capture) {
                    if (!sameSource(basis) || basis.value(u"collection_kind"_s) != u"finite"_s
                        || basis.value(u"latest_observation"_s).toString().isEmpty()) return false;
                    review->basis = basis;
                    review->projection = projection;
                }
                return basis == review->basis && projection == review->projection;
            }
            for (const auto &value : projection.value(u"items"_s).toArray()) {
                const auto row = value.toObject();
                const auto listing = row.value(u"listing"_s).toObject();
                const auto source = listing.isEmpty() ? row.value(u"source"_s).toObject() : listing;
                if (source.value(u"service"_s) != account.service) {
                    if (!row.value(u"occurrence_key"_s).toString().isEmpty()) return false;
                    ++skipped;
                    continue;
                }
                rows.append({source.value(u"key"_s).toString(), row.value(u"occurrence_key"_s).toString(),
                             row.value(u"title"_s).toString(), {}});
            }
        } else {
            const auto routing = self->m_core.m_extensions->serviceRouting();
            const auto &queue = player->queue();
            for (qsizetype i = 0; i < queue.size(); ++i) {
                const auto &track = queue[i];
                const bool generated = session->generatedOccurrenceIds().contains(track.queueOccurrenceId);
                const bool temporary = session->ephemeralOccurrenceIds().contains(track.queueOccurrenceId)
                    || (i > player->queueIndex() && i < player->playNextInsertIndex());
                if (!track.hasServiceSource() || (generated ? !review->includeRecommendations : temporary)) {
                    ++skipped;
                    continue;
                }
                const auto route = routing->routeTrack(track, ServiceRoutingTable::TrackUse::ExtensionAction);
                const auto ref = MediaRef::fromUri(route.uri);
                if (route.status != ServiceRouteResult::Status::Routed || !ref || ref->extensionId != account.extension
                    || route.extensionId != account.extension || route.service != account.service
                    || (!route.connectionId.isEmpty() && route.connectionId != account.connection.id)) {
                    ++skipped;
                    continue;
                }
                rows.append({ref->item, {}, track.title, {}});
            }
        }
        if (capture) {
            review->rows = rows;
            review->skipped = skipped;
        }
        return rows == review->rows && skipped == review->skipped;
    };
    if (action != u"list" && !current(!commit)) return stale;
    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return {};
        return makeError(u"Deferred IPC reply is unavailable."_s);
    }
    auto send = std::make_shared<IpcServer::Reply>(std::move(reply));
    m_remoteRequest = send;
    const auto &account = review->account;
    if (action == u"list") {
        const auto cursor = args.value(u"cursor"_s).toString();
        host->listExtensionPlaylists(account.extension, cursor, [send, bound, only, cursor, stale, review, self]
            (Async::Result<ExtensionPlaylistList> result) {
                if (!bound() || !self->m_core.m_player || self->m_core.m_player->queueRevision() != review->revision)
                    return (*send)(stale);
                if (!result.ok() || !result.value) return (*send)(makeError(result.error.message, result.error.code));
                if (!cursor.isEmpty() && result.value->nextCursor == cursor) return (*send)(stale);
                (*send)({{u"playlists"_s, RemotePlaylist::editableTargets(*result.value, only)},
                         {u"next_cursor"_s, result.value->nextCursor}});
            }, account.connection.id);
        return {};
    }

    readRemotePlaylist(host, account, review->playlist,
        [self, host, review, current, bound, send, stale, commit, store](ExtensionPlaylistDetail full, Async::Error error) {
            if (!current(false)) return (*send)(stale);
            if (!error.isEmpty()) return (*send)(makeError(error.message, error.code));
            if (!commit) {
                review->plan = review->mode == u"selected"
                    ? RemotePlaylist::planSelected(full, review->basis, review->projection,
                                                   review->preview.value(u"hunk_ids"_s).toArray())
                    : RemotePlaylist::plan(full, review->rows, review->mode);
                if (!review->plan.error.isEmpty()) return (*send)(makeError(review->plan.error, u"unsafe-playlist-edit"_s));
                if (!review->preview.isEmpty() && (review->mode == u"manual" || review->mode == u"readd")
                    && review->rows.size() != review->plan.expected.size())
                    return (*send)(makeError(u"Some upstream entries are outside the selection. Review the full membership before reordering."_s,
                                             u"unsafe-playlist-edit"_s));
                auto out = review->plan.preview(full);
                if (!review->plan.ops.isEmpty()) {
                    review->id = QUuid::createUuid().toString(QUuid::WithoutBraces);
                    review->before = std::move(full);
                    self->m_remoteReview = review;
                }
                out.insert(u"review_id"_s, review->id);
                out.insert(u"queue_revision"_s, static_cast<qint64>(review->revision));
                out.insert(u"skipped"_s, review->skipped);
                return (*send)(out);
            }
            if (!RemotePlaylist::sameSnapshot(review->before, full)) return (*send)(stale);
            const auto &target = review->account;
            // Pass only dates supplied by this read. The archive distinguishes
            // new date evidence from dates retained on earlier occurrences.
            const auto saved = store.preserveRemote(target.extension, target.account, target.connection.generation,
                                                    target.service, full);
            const auto recoveryId = saved.value(u"id"_s).toString();
            const auto recoveryRevision = saved.value(u"revision"_s).toString();
            if (recoveryId.isEmpty() || recoveryRevision.isEmpty() || !saved.value(u"complete"_s).toBool()
                || (review->mode == u"selected" && recoveryId != review->basis.value(u"id"_s).toString()))
                return (*send)(makeError(u"Could not save a full recovery copy. No changes sent."_s, u"recovery-failed"_s));
            if (review->mode == u"selected") review->basis.insert(u"latest_observation"_s, recoveryRevision);
            if (!current(false) || host->activeConnectionId(target.extension) != target.connection.id) return (*send)(stale);
            host->applyExtensionPlaylistDiff(target.extension, review->playlist, full.revision, review->plan.ops,
                [self, host, review, current, store, bound, send, recoveryId, recoveryRevision](Async::Result<ExtensionPlaylistApplyResult> applied) {
                    auto uncertain = makeError(u"Could not verify the remote edit. Check the playlist and local recovery copy before reviewing again."_s,
                                               u"playlist_edit_uncertain"_s);
                    uncertain.insert(u"recovery_id"_s, recoveryId);
                    uncertain.insert(u"recovery_revision"_s, recoveryRevision);
                    if (!bound()) return (*send)(uncertain);
                    readRemotePlaylist(host, review->account, review->playlist,
                        [self, review, current, store, bound, send, applied = std::move(applied), uncertain, recoveryId, recoveryRevision]
                        (ExtensionPlaylistDetail after, Async::Error failure) {
                            if (!bound() || !failure.isEmpty()) return (*send)(uncertain);
                            const auto &plan = review->plan;
                            if (!applied.ok() || !applied.value
                                || !RemotePlaylist::verified(review->before, plan, *applied.value, after)) {
                                if (applied.error.code == u"revision_conflict")
                                    return (*send)(makeError(u"Playlist revision changed. Review again."_s, applied.error.code));
                                auto outcome = uncertain;
                                outcome.insert(u"revision"_s, after.revision);
                                if (RemotePlaylist::matchesEffects(review->before, plan, after))
                                    outcome.insert(u"error"_s, u"The service now shows the requested changes, but acknowledgement failed. Do not resend."_s);
                                else if (RemotePlaylist::sameSnapshot(review->before, after))
                                    outcome.insert(u"error"_s, u"The playlist still looks unchanged. Check the service before reviewing again."_s);
                                else
                                    outcome.insert(u"error"_s, u"The playlist changed, but differs from the plan. Check the service and local recovery copy."_s);
                                return (*send)(outcome);
                            }
                            // The service write has succeeded. A subsequent local failure
                            // must never invite a second submission of the same operations.
                            const bool selected = plan.mode == u"selected";
                            bool reconciled = false;
                            if (selected && current(false)) {
                                auto local = review->preview;
                                local.insert(u"action"_s, u"apply"_s);
                                const auto savedDraft = self->handleObservedDiff(local);
                                reconciled = !savedDraft.contains(u"error"_s) && savedDraft.contains(u"diff_token"_s);
                            }
                            const auto &owner = review->account;
                            const auto verified = store.preserveRemote(owner.extension, owner.account,
                                owner.connection.generation, owner.service, after, nullptr, owner.connection.id);
                            if (!verified.isEmpty()) self->notifyPlaylistsChanged();
                            const auto summary = verified.isEmpty()
                                ? u"Verified on the service. Reload to save the service version. Do not resend."_s
                                : selected && !reconciled
                                ? u"Verified on the service. The local draft needs review. Do not resend."_s
                                : plan.switchOnly() ? u"Verified Manual order. Review again to plan moves."_s
                                : selected ? u"Verified and saved the selected changes locally."_s
                                : u"Verified the updated playlist on the service."_s;
                            (*send)({{u"verified"_s, true}, {u"revision"_s, after.revision}, {u"ordering"_s, after.ordering},
                                {u"remote_playlist"_s, review->playlist}, {u"remote_revision"_s, review->before.revision},
                                {u"queue_revision"_s, static_cast<qint64>(review->revision)}, {u"review_id"_s, review->id},
                                {u"extension"_s, review->account.extension}, {u"connection"_s, review->account.connection.id},
                                {u"generation"_s, review->account.connection.generation}, {u"service"_s, review->account.service},
                                {u"complete"_s, true}, {u"count"_s, after.items.size()},
                                {u"added"_s, plan.added}, {u"moved"_s, plan.moved}, {u"readded"_s, plan.readded},
                                {u"removed"_s, plan.removed}, {u"title"_s, after.title},
                                {u"recovery_id"_s, recoveryId}, {u"recovery_revision"_s, recoveryRevision},
                                {u"replan_required"_s, plan.switchOnly()},
                                {u"verified_observation"_s, verified.value(u"revision"_s)},
                                {u"draft_reconciled"_s, reconciled}, {u"summary"_s, summary}});
                        });
                }, target.connection.id, review->plan.readded > 0);
        });
    return {};
}

QJsonObject RuntimeIpcV2::handleQueuePlaylistSync(const QJsonObject &args, const QString &effectiveActor)
{
    const QString direction = args.value(QStringLiteral("direction")).toString().trimmed().toLower();
    if (direction != QLatin1String("queue_to_playlist") && direction != QLatin1String("playlist_to_queue")) {
        return makeError(
            QStringLiteral("queue-playlist-sync \"direction\" must be queue_to_playlist or playlist_to_queue"),
            QStringLiteral("invalid-request"));
    }

    qint64 playlistId = args.value(QStringLiteral("playlist_id")).toInteger(0);
    QString coreId = args.value(QStringLiteral("core_id")).toString().trimmed();
    const bool hasLinked = m_core.m_queueSession != nullptr
        && m_core.m_queueSession->sourceKind() == QLatin1String("playlist");
    if (playlistId <= 0 && coreId.isEmpty() && hasLinked) {
        playlistId = m_core.m_queueSession->sourcePlaylistId();
        coreId = m_core.m_queueSession->sourcePlaylistCoreId();
    }
    if (playlistId <= 0 && coreId.isEmpty()) {
        return {
            {QStringLiteral("error"), QStringLiteral("no-linked-playlist")},
            {QStringLiteral("code"), QStringLiteral("no-linked-playlist")},
            {QStringLiteral("message"),
             QStringLiteral("Queue is not linked to a playlist and no playlist_id was provided")},
        };
    }

    const auto queueRevision = m_core.m_player ? m_core.m_player->queueRevision() : 0;
    const auto playlistRevision = m_core.m_queueSession ? m_core.m_queueSession->playlistRevision() : 0;
    const auto stale = [this, queueRevision, playlistRevision, revision = m_playlistsRevision] {
        return !m_core.m_player || !m_core.m_queueSession || revision != m_playlistsRevision
            || m_core.m_player->queueRevision() != queueRevision
            || m_core.m_queueSession->playlistRevision() != playlistRevision;
    };
    if (args.contains(QStringLiteral("expected_playlist_revision"))
        && args.value(QStringLiteral("expected_playlist_revision")).toInteger(-1) != static_cast<qint64>(m_playlistsRevision))
        return makeError(QStringLiteral("The playlist changed"), QStringLiteral("stale-precondition"));
    if (args.contains(QStringLiteral("expected_queue_revision"))
        && args.value(QStringLiteral("expected_queue_revision")).toInteger(-1) != static_cast<qint64>(queueRevision))
        return makeError(QStringLiteral("The queue changed"), QStringLiteral("stale-precondition"));

    auto applyPlaylistToQueue = [this, effectiveActor, stale](const Playlist &pl, QVector<Track> tracks,
                                                       bool deferred) -> QJsonObject {
        if (m_core.m_queueSession == nullptr || m_core.m_player == nullptr) {
            return makeError(QStringLiteral("Queue session is unavailable"));
        }
        if (pl.itemCount > 0 && tracks.isEmpty()) {
            return makeError(QStringLiteral("No playlist tracks are available. Queue unchanged."),
                             QStringLiteral("unplayable-playlist"));
        }
        m_core.hydrateExtensionTracks(tracks);
        if (stale()) return makeError(QStringLiteral("The queue or playlist changed"), QStringLiteral("stale-precondition"));
        const bool alreadyLinked = m_core.m_queueSession->sourceKind() == QLatin1String("playlist")
            && (pl.coreId.isEmpty() ? m_core.m_queueSession->sourcePlaylistId() == pl.id
                                    : m_core.m_queueSession->sourcePlaylistCoreId() == pl.coreId);
        if (!alreadyLinked) {
            m_core.m_queueSession->setQueueIdentity(
                QUuid::createUuid().toString(QUuid::WithoutBraces),
                QStringLiteral("playlist"), pl.id, pl.name, pl.coreId);
        }
        if (alreadyLinked && !pl.coreId.isEmpty() && m_core.m_queueSession->playlistLinks().isEmpty()
            && !tracks.isEmpty() && !m_core.m_player->queue().isEmpty())
            return makeError(QStringLiteral("Reopen the playlist to identify its queue rows"), QStringLiteral("stale-precondition"));
        m_core.m_queueSession->setPlaylistLinks(projectPlaylistRows(
            tracks, m_core.m_queueSession->playlistLinks(), m_core.m_player->queue()));
        m_core.m_queueSession->setBasePlaylistTracks(tracks);
        const quint64 revBefore = m_core.m_player->queueRevision();
        m_core.m_queueSession->resetQueueToBasePlaylistFenced({}, effectiveActor);
        if (!tracks.isEmpty()) {
            m_core.m_queueSession->setBasePlaylistTracks(m_core.m_player->queue());
        }
        if (deferred && !m_core.m_inIpcCommand && m_core.m_player->queueRevision() == revBefore) {
            ++m_core.m_ipcEffectWatermark;
            m_core.publishIpcCoveringDelta(
                QStringLiteral("queue"),
                {QStringLiteral("queue-playlist-sync"), QStringLiteral("queue")},
                effectiveActor);
        }
        QJsonObject out{
            {QStringLiteral("playlist_id"), pl.id},
            {QStringLiteral("direction"), QStringLiteral("playlist_to_queue")},
            {QStringLiteral("track_count"), static_cast<int>(tracks.size())},
            {QStringLiteral("status"), m_core.ipcStatus()},
        };
        if (!pl.coreId.isEmpty()) out.insert(QStringLiteral("core_id"), pl.coreId);
        return out;
    };

    if (m_core.m_selectedHistory && m_core.m_catalogueOwner) {
        auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
        if (!reply) {
            if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return {};
            return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
        }
        auto sharedReply = std::make_shared<IpcServer::Reply>(std::move(reply));
        const std::optional<QString> targetCore = coreId.isEmpty() ? std::nullopt : std::optional<QString>(coreId);
        auto *ctx = new QObject(this);
        ensureLibraryReader()->corePlaylists(
            ctx, 1, targetCore, /*includeItems=*/true,
            [this, ctx, playlistId, coreId, direction, stale, applyPlaylistToQueue = std::move(applyPlaylistToQueue),
             sharedReply](Async::Result<LibraryReader::PlaylistSnapshot> res) mutable {
                ctx->deleteLater();
                if (!*sharedReply) return;
                if (!res.ok() || !res.value) {
                    (*sharedReply)(makeError(res.error.message.isEmpty() ? QStringLiteral("Playlist read failed") : res.error.message));
                    return;
                }
                const Playlist *found = nullptr;
                for (const Playlist &pl : res.value->playlists) {
                    if ((!coreId.isEmpty() && pl.coreId == coreId) || (playlistId > 0 && pl.id == playlistId)) {
                        found = &pl;
                        break;
                    }
                }
                if (!found) {
                    (*sharedReply)(makeError(QStringLiteral("Playlist not found"), QStringLiteral("not-found")));
                    return;
                }
                const Playlist targetPlaylist = *found;
                const QVector<PlaylistItem> existingItems = res.value->items.value(found->id);

                if (direction == QLatin1String("playlist_to_queue")) {
                    QVector<Track> tracks;
                    tracks.reserve(existingItems.size());
                    for (const PlaylistItem &it : existingItems) {
                        Track track = res.value->tracks.value(it.occurrenceId);
                        if (track.path.isEmpty()) {
                            track.path = it.trackPath;
                            track.title = it.titleSnapshot;
                            track.artistName = it.artistSnapshot;
                            track.albumTitle = it.albumSnapshot;
                            track.durationMs = it.durationMs;
                        }
                        if (!track.path.isEmpty()) {
                            track.queueOccurrenceId = it.occurrenceId;
                            tracks.push_back(std::move(track));
                        }
                    }
                    (*sharedReply)(applyPlaylistToQueue(targetPlaylist, std::move(tracks), /*deferred=*/true));
                    return;
                }

                // queue_to_playlist on Core store.
                QVector<Track> liveQueue = m_core.m_player != nullptr ? m_core.m_player->queue() : QVector<Track>{};
                auto runCoreSync = [this, targetPlaylist, existingItems, sharedReply, stale](QVector<Track> tracks) mutable {
                    if (stale()) {
                        (*sharedReply)(makeError(QStringLiteral("The queue or playlist changed"), QStringLiteral("stale-precondition")));
                        return;
                    }
                    using namespace muzaiten::domain;
                    const bool linked = m_core.m_queueSession->sourcePlaylistCoreId() == targetPlaylist.coreId;
                    if (linked && !existingItems.isEmpty() && m_core.m_queueSession->playlistLinks().isEmpty()) {
                        (*sharedReply)(makeError(QStringLiteral("Reopen the playlist to identify its queue rows"), QStringLiteral("stale-precondition")));
                        return;
                    }
                    const std::string playlistCore = targetPlaylist.coreId.toStdString();

                    QHash<QString, std::string> existingByOcc;
                    QHash<QString, QVector<std::string>> existingByRec;
                    QHash<QString, QVector<std::string>> existingByBound;
                    QHash<QString, QVector<std::string>> existingByPath;
                    std::vector<std::string> allExistingOrder;
                    allExistingOrder.reserve(static_cast<std::size_t>(existingItems.size()));
                    for (const PlaylistItem &it : existingItems) {
                        if (it.occurrenceId.isEmpty()) continue;
                        const std::string occ = it.occurrenceId.toStdString();
                        allExistingOrder.push_back(occ);
                        existingByOcc.insert(it.occurrenceId, occ);
                        if (!it.recordingId.isEmpty()) existingByRec[it.recordingId].push_back(occ);
                        if (!it.boundSourceId.isEmpty()) existingByBound[it.boundSourceId].push_back(occ);
                        if (!it.trackPath.isEmpty()) existingByPath[it.trackPath].push_back(occ);
                    }

                    struct SyncState {
                        Playlist targetPlaylist;
                        QVector<Track> liveTracks;
                        std::vector<std::string> toRemove;
                        std::vector<PlaylistOccurrenceInput> newInputs;
                        QVector<int> newTrackIndices;
                        QVector<std::string> resolvedOrder;
                        std::vector<std::string> initialOrder;
                        std::shared_ptr<IpcServer::Reply> reply;
                    };
                    auto state = std::make_shared<SyncState>();
                    state->targetPlaylist = targetPlaylist;
                    state->liveTracks = tracks;
                    state->initialOrder = std::move(allExistingOrder);
                    state->resolvedOrder.reserve(tracks.size());
                    state->reply = sharedReply;

                    QSet<QString> usedOccs;
                    const auto takeUnused = [&](const QHash<QString, QVector<std::string>> &table, const QString &key) -> std::string {
                        if (key.isEmpty()) return {};
                        const auto it = table.constFind(key);
                        if (it == table.cend()) return {};
                        for (const std::string &cand : it.value()) {
                            const QString qCand = QString::fromStdString(cand);
                            if (!usedOccs.contains(qCand)) return cand;
                        }
                        return {};
                    };

                    for (int i = 0; i < static_cast<int>(tracks.size()); ++i) {
                        const Track &t = tracks.at(i);
                        std::string matched;
                        const auto id = linked ? m_core.m_queueSession->playlistLinks().value(t.queueOccurrenceId)
                                               : t.queueOccurrenceId;
                        if (existingByOcc.contains(id) && !usedOccs.contains(id)) matched = existingByOcc.value(id);
                        if (!linked && matched.empty() && t.localCatalogue && !t.localCatalogue->recording.isEmpty()) {
                            matched = takeUnused(existingByRec, t.localCatalogue->recording);
                        }
                        if (!linked && matched.empty()) {
                            const QString boundKey = t.localFile ? t.localFile->id : t.extensionListingId;
                            matched = takeUnused(existingByBound, boundKey);
                        }
                        if (!linked && matched.empty() && !t.path.isEmpty()) {
                            matched = takeUnused(existingByPath, t.path);
                        }
                        if (!matched.empty()) {
                            usedOccs.insert(QString::fromStdString(matched));
                            state->resolvedOrder.push_back(std::move(matched));
                        } else {
                            state->newTrackIndices.push_back(static_cast<int>(state->resolvedOrder.size()));
                            state->resolvedOrder.push_back({});
                            state->newInputs.push_back(LocalCatalogue::playlistInput(playlistItemFromTrack(t)));
                        }
                    }

                    for (const std::string &existingId : state->initialOrder) {
                        if (!usedOccs.contains(QString::fromStdString(existingId))) {
                            state->toRemove.push_back(existingId);
                        }
                    }

                    // Committing playlist commands advances the playlist revision.
                    auto finish = [this, state, queue = m_core.m_queueSession->queueId()]() {
                        if (m_core.m_queueSession && m_core.m_queueSession->queueId() == queue
                            && m_core.m_queueSession->sourceKind() == QLatin1String("playlist")
                            && m_core.m_queueSession->sourcePlaylistCoreId() == state->targetPlaylist.coreId) {
                            QueueSession::PlaylistLinks links;
                            for (qsizetype i = 0; i < state->liveTracks.size(); ++i)
                                links.insert(state->liveTracks.at(i).queueOccurrenceId, QString::fromStdString(state->resolvedOrder.at(i)));
                            m_core.m_queueSession->setPlaylistLinks(std::move(links));
                            m_core.m_queueSession->setBasePlaylistTracks(state->liveTracks);
                            m_core.m_queueSession->bumpPlaylistRevision();
                        }
                        notifyPlaylistsChanged();
                        if (*state->reply) {
                            (*state->reply)({
                                {QStringLiteral("playlist_id"), state->targetPlaylist.id},
                                {QStringLiteral("core_id"), state->targetPlaylist.coreId},
                                {QStringLiteral("direction"), QStringLiteral("queue_to_playlist")},
                                {QStringLiteral("track_count"), static_cast<int>(state->liveTracks.size())},
                                {QStringLiteral("status"), m_core.ipcStatus()},
                            });
                        }
                    };

                    auto runReorder = [this, state, playlistCore, finish]() mutable {
                        std::vector<std::string> finalOrder;
                        finalOrder.reserve(static_cast<std::size_t>(state->resolvedOrder.size()));
                        for (const std::string &id : state->resolvedOrder) {
                            if (!id.empty()) finalOrder.push_back(id);
                        }
                        if (finalOrder.empty() || finalOrder == state->initialOrder) {
                            finish();
                            return;
                        }
                        const auto cmdId = QUuid::createUuid().toString(QUuid::WithoutBraces).toStdString();
                        const auto sent = m_core.m_catalogueOwner->submit(
                            this, CoreCommand{cmdId, PlaylistCommand{ReorderPlaylistOccurrences{playlistCore, std::move(finalOrder)}}, {}},
                            [state, finish](CoreResult<CoreCommandOutcome> out) mutable {
                                if (!out) {
                                    if (*state->reply) (*state->reply)(makeError(QString::fromStdString(out.error().detail)));
                                    return;
                                }
                                finish();
                            });
                        if (!sent && *state->reply) {
                            (*state->reply)(makeError(QString::fromStdString(sent.error().detail)));
                        }
                    };

                    auto runAppend = [this, state, playlistCore, runReorder]() mutable {
                        if (state->newInputs.empty()) {
                            runReorder();
                            return;
                        }
                        AppendPlaylistOccurrences cmd;
                        cmd.playlist = playlistCore;
                        cmd.occurrences = std::move(state->newInputs);
                        const auto cmdId = QUuid::createUuid().toString(QUuid::WithoutBraces).toStdString();
                        const auto sent = m_core.m_catalogueOwner->submit(
                            this, CoreCommand{cmdId, PlaylistCommand{std::move(cmd)}, {}},
                            [state, runReorder](CoreResult<CoreCommandOutcome> out) mutable {
                                if (!out) {
                                    if (*state->reply) (*state->reply)(makeError(QString::fromStdString(out.error().detail)));
                                    return;
                                }
                                std::size_t cursor = 0;
                                for (const int slot : state->newTrackIndices) {
                                    if (cursor < out->occurrenceIds.size() && slot >= 0 && slot < state->resolvedOrder.size()) {
                                        state->resolvedOrder[slot] = out->occurrenceIds[cursor++];
                                    }
                                }
                                runReorder();
                            });
                        if (!sent && *state->reply) {
                            (*state->reply)(makeError(QString::fromStdString(sent.error().detail)));
                        }
                    };

                    if (!state->toRemove.empty()) {
                        RemovePlaylistOccurrences cmd{playlistCore, std::move(state->toRemove)};
                        const auto cmdId = QUuid::createUuid().toString(QUuid::WithoutBraces).toStdString();
                        const auto sent = m_core.m_catalogueOwner->submit(
                            this, CoreCommand{cmdId, PlaylistCommand{std::move(cmd)}, {}},
                            [state, runAppend](CoreResult<CoreCommandOutcome> out) mutable {
                                if (!out) {
                                    if (*state->reply) (*state->reply)(makeError(QString::fromStdString(out.error().detail)));
                                    return;
                                }
                                runAppend();
                            });
                        if (!sent && *state->reply) {
                            (*state->reply)(makeError(QString::fromStdString(sent.error().detail)));
                        }
                    } else {
                        runAppend();
                    }
                };

                QStringList missingLocalPaths;
                QVector<int> missingLocalIndices;
                for (int i = 0; i < static_cast<int>(liveQueue.size()); ++i) {
                    const Track &t = liveQueue.at(i);
                    if (!t.hasServiceSource() && !isExtensionMedia(t.path) && !t.path.isEmpty()
                        && (!t.localFile || !t.localCatalogue)) {
                        missingLocalPaths.push_back(t.path);
                        missingLocalIndices.push_back(i);
                    }
                }
                if (missingLocalPaths.isEmpty()) {
                    runCoreSync(std::move(liveQueue));
                } else {
                    auto *candCtx = new QObject(this);
                    ensureLibraryReader()->localPlaylistCandidates(
                        candCtx, 1, missingLocalPaths,
                        [candCtx, liveQueue = std::move(liveQueue), missingLocalIndices = std::move(missingLocalIndices),
                         runCoreSync = std::move(runCoreSync)](Async::Result<QVector<Track>> candRes) mutable {
                            candCtx->deleteLater();
                            if (candRes.ok() && candRes.value) {
                                QHash<QString, Track> byPath;
                                for (const Track &t : *candRes.value) {
                                    if (!t.path.isEmpty()) byPath.insert(t.path, t);
                                }
                                for (const int idx : missingLocalIndices) {
                                    auto it = byPath.constFind(liveQueue.at(idx).path);
                                    if (it != byPath.cend()) {
                                        if (!liveQueue[idx].localFile) liveQueue[idx].localFile = it->localFile;
                                        if (!liveQueue[idx].localCatalogue) liveQueue[idx].localCatalogue = it->localCatalogue;
                                    }
                                }
                            }
                            runCoreSync(std::move(liveQueue));
                        });
                }
            });
        return {};
    }

    if (m_core.m_playlistDb == nullptr) {
        return makeError(QStringLiteral("Playlist store is unavailable"));
    }
    const Playlist pl = m_core.m_playlistDb->playlist(playlistId);
    if (pl.id == 0) {
        return makeError(QStringLiteral("Playlist not found"), QStringLiteral("not-found"));
    }

    if (direction == QLatin1String("playlist_to_queue")) {
        const QVector<PlaylistItem> items = m_core.m_playlistDb->items(playlistId);
        QStringList paths;
        paths.reserve(items.size());
        for (const PlaylistItem &it : items) {
            if (!it.trackPath.isEmpty()) paths.push_back(it.trackPath);
        }
        const QVector<Track> resolved = m_core.m_database != nullptr
            ? m_core.m_database->tracksForPaths(paths)
            : QVector<Track>{};
        QVector<Track> tracks;
        tracks.reserve(items.size());
        for (qsizetype i = 0; i < items.size(); ++i) {
            const PlaylistItem &it = items.at(i);
            Track t = (i < resolved.size() && !resolved.at(i).path.isEmpty()) ? resolved.at(i) : Track{};
            if (t.path.isEmpty()) {
                t.path = it.trackPath;
                t.title = it.titleSnapshot;
                t.artistName = it.artistSnapshot;
                t.albumTitle = it.albumSnapshot;
                t.durationMs = it.durationMs;
            }
            t.queueOccurrenceId = QString::number(it.id);
            if (!t.path.isEmpty()) tracks.push_back(std::move(t));
        }
        return applyPlaylistToQueue(pl, std::move(tracks), /*deferred=*/false);
    }

    // queue_to_playlist on Legacy store.
    const QVector<Track> liveQueue = m_core.m_player != nullptr ? m_core.m_player->queue() : QVector<Track>{};
    const bool isLinkedTarget = hasLinked && m_core.m_queueSession->sourcePlaylistId() == playlistId;
    if (isLinkedTarget) {
        if (!m_core.m_queueSession->applyTracksToBackingPlaylist(liveQueue, QStringLiteral("IPC sync"))) {
            return makeError(QStringLiteral("Failed to update playlist from queue"));
        }
    } else {
        const QVector<PlaylistItem> currentItems = m_core.m_playlistDb->items(playlistId);
        QHash<QString, QVector<qint64>> idsByPath;
        QSet<qint64> allCurrentIds;
        for (const PlaylistItem &item : currentItems) {
            allCurrentIds.insert(item.id);
            idsByPath[item.trackPath].push_back(item.id);
        }
        QHash<QString, int> cursorByPath;
        QSet<qint64> keptIds;
        QVector<qint64> desiredIds;
        desiredIds.reserve(liveQueue.size());
        for (const Track &t : liveQueue) {
            if (t.path.isEmpty()) continue;
            qint64 itemId = 0;
            const auto it = idsByPath.constFind(t.path);
            if (it != idsByPath.cend()) {
                int &cursor = cursorByPath[t.path];
                if (cursor < it.value().size()) {
                    itemId = it.value().at(cursor++);
                }
            }
            if (itemId <= 0) {
                itemId = m_core.m_playlistDb->addItem(playlistId, playlistItemFromTrack(t));
                if (itemId <= 0) {
                    return makeError(m_core.m_playlistDb->lastError());
                }
            }
            keptIds.insert(itemId);
            desiredIds.push_back(itemId);
        }
        for (const qint64 existingId : allCurrentIds) {
            if (!keptIds.contains(existingId)) {
                if (!m_core.m_playlistDb->removeItem(existingId)) {
                    return makeError(m_core.m_playlistDb->lastError());
                }
            }
        }
        if (!desiredIds.isEmpty() && !m_core.m_playlistDb->reorderItems(playlistId, desiredIds)) {
            return makeError(m_core.m_playlistDb->lastError());
        }
        notifyPlaylistsChanged();
    }
    return {
        {QStringLiteral("playlist_id"), pl.id},
        {QStringLiteral("direction"), QStringLiteral("queue_to_playlist")},
        {QStringLiteral("track_count"), static_cast<int>(liveQueue.size())},
        {QStringLiteral("status"), m_core.ipcStatus()},
    };
}

QJsonObject RuntimeIpcV2::stopAfterStatusJson() const
{
    if (m_core.m_player == nullptr) {
        return {
            {QStringLiteral("active"), false},
            {QStringLiteral("mode"), QStringLiteral("off")},
            {QStringLiteral("kind"), QStringLiteral("none")},
            {QStringLiteral("remaining"), 0},
            {QStringLiteral("remaining_tracks"), 0},
            {QStringLiteral("remaining_ms"), 0},
            {QStringLiteral("status"), m_core.ipcStatus()},
        };
    }
    const auto sa = m_core.m_player->stopAfterStatus();
    QString kind = QStringLiteral("none");
    QString mode = QStringLiteral("off");
    int remaining = 0;
    if (sa.mode == PlayerCore::StopAfterMode::Deadline) {
        kind = QStringLiteral("minutes");
        mode = QStringLiteral("minutes");
        remaining = static_cast<int>((std::max<qint64>(0, sa.remainingMs) + 59999) / 60000);
    } else if (sa.mode == PlayerCore::StopAfterMode::NaturalCompletions) {
        kind = QStringLiteral("completions");
        remaining = sa.remainingCompletions;
        if (m_stopAfterModeLabel == QLatin1String("current")
            || m_stopAfterModeLabel == QLatin1String("count")
            || m_stopAfterModeLabel == QLatin1String("album")
            || m_stopAfterModeLabel == QLatin1String("end")) {
            mode = m_stopAfterModeLabel;
        } else {
            mode = sa.remainingCompletions == 1 ? QStringLiteral("current") : QStringLiteral("count");
        }
    }
    return {
        {QStringLiteral("active"), sa.mode != PlayerCore::StopAfterMode::None},
        {QStringLiteral("mode"), mode},
        {QStringLiteral("kind"), kind},
        {QStringLiteral("remaining"), remaining},
        {QStringLiteral("remaining_tracks"), sa.remainingCompletions},
        {QStringLiteral("remaining_ms"), sa.remainingMs},
        {QStringLiteral("status"), m_core.ipcStatus()},
    };
}

QJsonObject RuntimeIpcV2::handleStopAfterStatus()
{
    return stopAfterStatusJson();
}

QJsonObject RuntimeIpcV2::handleStopAfterSet(const QJsonObject &args)
{
    if (m_core.m_player == nullptr) {
        return makeError(QStringLiteral("Player is unavailable"), QStringLiteral("unavailable"));
    }
    const bool hasMode = args.contains(QStringLiteral("mode")) && !args.value(QStringLiteral("mode")).toString().trimmed().isEmpty();
    const QString mode = hasMode
        ? args.value(QStringLiteral("mode")).toString().trimmed().toLower()
        : args.value(QStringLiteral("kind")).toString().trimmed().toLower();

    if (mode.isEmpty() || mode == QLatin1String("off") || mode == QLatin1String("none")) {
        m_core.m_player->cancelStopAfter();
        m_stopAfterModeLabel = QStringLiteral("off");
    } else if (mode == QLatin1String("current")) {
        m_core.m_player->armStopAfterCompletions(1);
        m_stopAfterModeLabel = QStringLiteral("current");
    } else if (mode == QLatin1String("count") || mode == QLatin1String("completions")) {
        const int value = args.contains(QStringLiteral("count"))
            ? args.value(QStringLiteral("count")).toInt(0)
            : args.value(QStringLiteral("value")).toInt(0);
        if (value <= 0) {
            return makeError(QStringLiteral("stop-after-set requires a positive \"count\" or \"value\""),
                             QStringLiteral("invalid-request"));
        }
        m_core.m_player->armStopAfterCompletions(value);
        m_stopAfterModeLabel = QStringLiteral("count");
    } else if (mode == QLatin1String("album")) {
        const QVector<Track> &queue = m_core.m_player->queue();
        const int idx = m_core.m_player->queueIndex();
        int remainingInAlbum = 1;
        if (idx >= 0 && idx < queue.size()) {
            const Track &cur = queue.at(idx);
            remainingInAlbum = 1;
            for (int i = idx + 1; i < queue.size(); ++i) {
                const Track &next = queue.at(i);
                if (next.albumTitle == cur.albumTitle && next.albumArtistName == cur.albumArtistName) {
                    ++remainingInAlbum;
                } else {
                    break;
                }
            }
        }
        m_core.m_player->armStopAfterCompletions(remainingInAlbum);
        m_stopAfterModeLabel = QStringLiteral("album");
    } else if (mode == QLatin1String("end")) {
        const QVector<Track> &queue = m_core.m_player->queue();
        const int idx = m_core.m_player->queueIndex();
        int remainingToEnd = 1;
        if (!queue.isEmpty()) {
            remainingToEnd = idx >= 0 && idx < queue.size()
                ? static_cast<int>(queue.size()) - idx
                : static_cast<int>(queue.size());
        }
        m_core.m_player->armStopAfterCompletions(std::max(1, remainingToEnd));
        m_stopAfterModeLabel = QStringLiteral("end");
    } else if (mode == QLatin1String("minutes")) {
        const int value = args.contains(QStringLiteral("minutes"))
            ? args.value(QStringLiteral("minutes")).toInt(0)
            : (args.contains(QStringLiteral("value"))
                   ? args.value(QStringLiteral("value")).toInt(0)
                   : args.value(QStringLiteral("count")).toInt(0));
        if (value <= 0) {
            return makeError(QStringLiteral("stop-after-set minutes needs a positive \"value\" or \"minutes\""),
                             QStringLiteral("invalid-request"));
        }
        m_core.m_player->armStopAfterMinutes(value);
        m_stopAfterModeLabel = QStringLiteral("minutes");
    } else {
        return makeError(QStringLiteral("stop-after-set \"mode\" must be off, current, count, album, end, or minutes"),
                         QStringLiteral("invalid-request"));
    }
    return stopAfterStatusJson();
}

QJsonObject RuntimeIpcV2::audioProfileJson(const QVector<AudioDeviceControl::DeviceState> &directDevices) const
{
    const PlaybackProfile profile = m_core.m_output != nullptr
        ? m_core.m_output->profile()
        : m_core.activePlaybackProfile();
    const bool exclusive = profile.mode == QLatin1String("bit-perfect");

    const QString sharedSink = profile.mode == QLatin1String("bit-perfect")
        ? (profile.sharedSink.isEmpty() ? QStringLiteral("auto") : profile.sharedSink)
        : (profile.sink.isEmpty() ? QStringLiteral("auto") : profile.sink);
    const QVector<OutputEndpoint> endpoints = m_core.m_playback != nullptr
        ? m_core.m_playback->sharedEndpoints(sharedSink)
        : QVector<OutputEndpoint>{};

    QJsonArray devicesArr;
    QSet<QString> seenIds;

    const bool defaultActive = !exclusive && profile.sharedEndpoint.isEmpty();
    devicesArr.append(QJsonObject{
        {QStringLiteral("id"), QStringLiteral("default")},
        {QStringLiteral("name"), QStringLiteral("System default")},
        {QStringLiteral("active"), defaultActive},
        {QStringLiteral("description"), QStringLiteral("Follow desktop audio session manager")},
        {QStringLiteral("kind"), QStringLiteral("shared")},
    });
    seenIds.insert(QStringLiteral("default"));

    for (const OutputEndpoint &ep : endpoints) {
        if (ep.name.isEmpty() || seenIds.contains(ep.name)) continue;
        seenIds.insert(ep.name);
        devicesArr.append(QJsonObject{
            {QStringLiteral("id"), ep.name},
            {QStringLiteral("name"), ep.label.isEmpty() ? ep.name : ep.label},
            {QStringLiteral("active"), !exclusive && profile.sharedEndpoint == ep.name},
            {QStringLiteral("description"), ep.name},
            {QStringLiteral("kind"), QStringLiteral("shared")},
        });
    }

    if (!directDevices.isEmpty()) {
        for (const AudioDeviceControl::DeviceState &dev : directDevices) {
            const QString id = !dev.stableId.isEmpty() ? dev.stableId : dev.hwPath;
            if (id.isEmpty() || seenIds.contains(id)) continue;
            seenIds.insert(id);
            const bool isActive = exclusive
                && ((!profile.deviceId.isEmpty() && profile.deviceId == dev.stableId)
                    || (!profile.device.isEmpty() && profile.device == dev.hwPath));
            const QString label = !dev.description.isEmpty() ? dev.description : dev.hwPath;
            QString desc = dev.hwPath;
            if (dev.heldByPipeWire()) {
                desc += QStringLiteral(" (held by PipeWire)");
            }
            devicesArr.append(QJsonObject{
                {QStringLiteral("id"), id},
                {QStringLiteral("hw_path"), dev.hwPath},
                {QStringLiteral("name"), label},
                {QStringLiteral("active"), isActive},
                {QStringLiteral("description"), desc},
                {QStringLiteral("kind"), QStringLiteral("direct")},
                {QStringLiteral("held_by_pipewire"), dev.heldByPipeWire()},
            });
        }
    } else {
        for (const auto &[name, hw] : enumerateAlsaCardsFallback()) {
            if (hw.isEmpty() || seenIds.contains(hw)) continue;
            seenIds.insert(hw);
            const bool isActive = exclusive && profile.device == hw;
            devicesArr.append(QJsonObject{
                {QStringLiteral("id"), hw},
                {QStringLiteral("hw_path"), hw},
                {QStringLiteral("name"), name.isEmpty() ? hw : name},
                {QStringLiteral("active"), isActive},
                {QStringLiteral("description"), QStringLiteral("ALSA direct (%1)").arg(hw)},
                {QStringLiteral("kind"), QStringLiteral("direct")},
            });
        }
    }

    QString activeDevice = QStringLiteral("default");
    if (exclusive) {
        if (!profile.deviceId.isEmpty()) activeDevice = profile.deviceId;
        else if (!profile.device.isEmpty()) activeDevice = profile.device;
    } else if (!profile.sharedEndpoint.isEmpty()) {
        activeDevice = profile.sharedEndpoint;
    }

    const int resampleRate = m_core.m_database != nullptr
        ? std::max(0, m_core.m_database->setting(QStringLiteral("playback.resampleRate"), QStringLiteral("0")).toInt())
        : 0;
    const int bufferMs = m_core.m_database != nullptr
        ? std::max(10, m_core.m_database->setting(QStringLiteral("playback.bufferMs"), QStringLiteral("200")).toInt())
        : 200;
    QString replayGainMode = m_core.m_database != nullptr
        ? m_core.m_database->setting(QStringLiteral("playback.replayGainMode")).trimmed().toLower()
        : QString{};
    if (replayGainMode.isEmpty()) {
        replayGainMode = profile.replayGain ? QStringLiteral("track") : QStringLiteral("off");
    }
    const double replayGainPreampDb = m_core.m_database != nullptr
        ? m_core.m_database->setting(QStringLiteral("playback.replayGainPreampDb"), QStringLiteral("0.0")).toDouble()
        : 0.0;
    const int crossfadeMs = m_core.m_database != nullptr
        ? std::max(0, m_core.m_database->setting(QStringLiteral("playback.crossfadeMs"), QStringLiteral("0")).toInt())
        : 0;
    const bool gapless = m_core.m_database == nullptr
        || m_core.m_database->setting(QStringLiteral("playback.gapless"), QStringLiteral("1")) != QLatin1String("0");
    QString dsdMode = m_core.m_database != nullptr
        ? m_core.m_database->setting(QStringLiteral("playback.dsdMode"), QStringLiteral("pcm")).trimmed().toLower()
        : QStringLiteral("pcm");
    if (dsdMode.isEmpty()) dsdMode = QStringLiteral("pcm");

    const OutputStatus outStatus = m_core.m_playback != nullptr ? m_core.m_playback->outputStatus() : OutputStatus{};
    const auto dsdCap = m_core.m_playback != nullptr ? m_core.m_playback->dsdSupport() : PlaybackBackend::DsdSupport{};
    const bool endpointsSupported = m_core.m_playback != nullptr && m_core.m_playback->supportsSharedEndpoint();
    const bool canReleaseDevice = m_core.m_output != nullptr && m_core.m_output->canReleaseOutputDevice();

    const auto namedEndpoint = [](const QString &label, const QString &name) {
        return label.isEmpty() ? name : label;
    };
    QStringList statusLines;
    if (outStatus.route == OutputStatus::Route::Direct) {
        statusLines << QStringLiteral("Playing directly to an ALSA device.");
    } else {
        QString tr = QStringLiteral("Using %1").arg(outStatus.transport.isEmpty()
                                                        ? QStringLiteral("no transport")
                                                        : outStatus.transport);
        if (!outStatus.transportNote.isEmpty()) {
            tr += QStringLiteral(" (%1)").arg(outStatus.transportNote);
        }
        statusLines << tr + QLatin1Char('.');
        const QString preferred = namedEndpoint(outStatus.preferredLabel, outStatus.preferredEndpoint);
        switch (outStatus.route) {
        case OutputStatus::Route::Waiting:
            statusLines << QStringLiteral("Waiting for %1 to return.").arg(preferred);
            break;
        case OutputStatus::Route::Fallback:
            statusLines << QStringLiteral("%1 is missing; playing through the system output.").arg(preferred);
            break;
        case OutputStatus::Route::Unsupported:
            statusLines << QStringLiteral("This transport cannot choose an output; the system decides.");
            break;
        default:
            break;
        }
        if (!outStatus.currentEndpoint.isEmpty()) {
            statusLines << QStringLiteral("Now playing to %1.").arg(namedEndpoint(outStatus.currentLabel, outStatus.currentEndpoint));
        }
    }

    return {
        {QStringLiteral("backend"), profile.backend},
        {QStringLiteral("mode"), profile.mode},
        {QStringLiteral("sink"), profile.sink},
        {QStringLiteral("shared_sink"), sharedSink},
        {QStringLiteral("shared_endpoint"), profile.sharedEndpoint},
        {QStringLiteral("shared_endpoint_label"), profile.sharedEndpointLabel},
        {QStringLiteral("shared_software_volume"), profile.sharedSoftwareVolume},
        {QStringLiteral("shared_allow_resample"), profile.sharedAllowResample},
        {QStringLiteral("shared_release_sink_on_pause"), profile.sharedReleaseSinkOnPause},
        {QStringLiteral("device"), profile.device},
        {QStringLiteral("device_id"), profile.deviceId},
        {QStringLiteral("device_label"), profile.deviceLabel},
        {QStringLiteral("devices"), devicesArr},
        {QStringLiteral("active_device"), activeDevice},
        {QStringLiteral("exclusive"), exclusive},
        {QStringLiteral("resample_rate"), resampleRate},
        {QStringLiteral("buffer_ms"), bufferMs},
        {QStringLiteral("replaygain_mode"), replayGainMode},
        {QStringLiteral("replaygain_preamp_db"), replayGainPreampDb},
        {QStringLiteral("crossfade_ms"), crossfadeMs},
        {QStringLiteral("gapless"), gapless},
        {QStringLiteral("dsd_mode"), dsdMode},
        {QStringLiteral("software_volume"), profile.softwareVolume},
        {QStringLiteral("allow_resample"), profile.allowResample},
        {QStringLiteral("release_sink_on_pause"), profile.releaseSinkOnPause},
        {QStringLiteral("read_ahead_mb"), profile.readAheadMb},
        {QStringLiteral("stream_buffer_mb"), profile.streamBufferMb},
        {QStringLiteral("auto_release_exclusive"), profile.autoReleaseExclusiveDevice},
        {QStringLiteral("auto_release_timeout_sec"), profile.autoReleaseTimeoutSec},
        {QStringLiteral("shared_endpoint_fallback"), profile.sharedEndpointFallback},
        {QStringLiteral("endpoints_supported"), endpointsSupported},
        {QStringLiteral("tooling_available"), AudioDeviceControl::toolingAvailable()},
        {QStringLiteral("can_release_output_device"), canReleaseDevice},
        {QStringLiteral("route"), outputRouteName(outStatus.route)},
        {QStringLiteral("output_transport"), outStatus.transport},
        {QStringLiteral("output_transport_note"), outStatus.transportNote},
        {QStringLiteral("output_preferred_endpoint"), outStatus.preferredEndpoint},
        {QStringLiteral("output_preferred_label"), outStatus.preferredLabel},
        {QStringLiteral("output_current_endpoint"), outStatus.currentEndpoint},
        {QStringLiteral("output_current_label"), outStatus.currentLabel},
        {QStringLiteral("output_status_text"), statusLines.join(QLatin1Char(' '))},
        {QStringLiteral("dsd_native_supported"), dsdCap.nativePassthrough},
        {QStringLiteral("dsd_pcm_supported"), dsdCap.pcmDecode},
    };
}

QJsonObject RuntimeIpcV2::handleAudioProfileStatus()
{
    if (!AudioDeviceControl::toolingAvailable()) {
        return audioProfileJson({});
    }
    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return {};
        return audioProfileJson({});
    }
    auto sharedReply = std::make_shared<IpcServer::Reply>(std::move(reply));
    auto *ctx = new QObject(this);
    AudioDeviceControl::readSnapshot(ctx, [this, ctx, sharedReply](const AudioDeviceControl::Snapshot &snap) mutable {
        ctx->deleteLater();
        if (*sharedReply) {
            (*sharedReply)(audioProfileJson(AudioDeviceControl::enumerate(snap)));
        }
    });
    return {};
}

QJsonObject RuntimeIpcV2::handleAudioProfileSet(const QJsonObject &args)
{
    PlaybackProfile profile = m_core.m_output != nullptr
        ? m_core.m_output->profile()
        : m_core.activePlaybackProfile();

    bool exclusive = profile.mode == QLatin1String("bit-perfect");
    if (args.contains(QStringLiteral("exclusive"))) {
        exclusive = args.value(QStringLiteral("exclusive")).toBool(exclusive);
    } else if (args.contains(QStringLiteral("mode"))) {
        const QString mode = args.value(QStringLiteral("mode")).toString().trimmed().toLower();
        if (mode == QLatin1String("bit-perfect") || mode == QLatin1String("exclusive")) {
            exclusive = true;
        } else if (mode == QLatin1String("shared")) {
            exclusive = false;
        } else {
            return makeError(QStringLiteral("audio-profile-set \"mode\" must be shared or bit-perfect"),
                             QStringLiteral("invalid-request"));
        }
    }

    if (args.contains(QStringLiteral("shared_sink")) || args.contains(QStringLiteral("sink"))) {
        const QString sink = (args.contains(QStringLiteral("shared_sink"))
            ? args.value(QStringLiteral("shared_sink"))
            : args.value(QStringLiteral("sink"))).toString().trimmed().toLower();
        if (!sink.isEmpty()) {
            profile.sharedSink = sink;
            if (!exclusive) profile.sink = sink;
        }
    }
    if (args.contains(QStringLiteral("shared_software_volume")) || args.contains(QStringLiteral("software_volume"))) {
        const bool swVol = (args.contains(QStringLiteral("shared_software_volume"))
            ? args.value(QStringLiteral("shared_software_volume"))
            : args.value(QStringLiteral("software_volume"))).toBool(true);
        profile.sharedSoftwareVolume = swVol;
        if (!exclusive) profile.softwareVolume = swVol;
    }
    if (args.contains(QStringLiteral("shared_allow_resample")) || args.contains(QStringLiteral("allow_resample"))) {
        const bool allowRes = (args.contains(QStringLiteral("shared_allow_resample"))
            ? args.value(QStringLiteral("shared_allow_resample"))
            : args.value(QStringLiteral("allow_resample"))).toBool(false);
        profile.sharedAllowResample = allowRes;
        if (!exclusive) profile.allowResample = allowRes;
    }
    if (args.contains(QStringLiteral("shared_release_sink_on_pause")) || args.contains(QStringLiteral("release_sink_on_pause"))) {
        const bool rel = (args.contains(QStringLiteral("shared_release_sink_on_pause"))
            ? args.value(QStringLiteral("shared_release_sink_on_pause"))
            : args.value(QStringLiteral("release_sink_on_pause"))).toBool(true);
        profile.sharedReleaseSinkOnPause = rel;
        if (!exclusive) profile.releaseSinkOnPause = rel;
    }
    if (args.contains(QStringLiteral("read_ahead_mb"))) {
        profile.readAheadMb = std::clamp(args.value(QStringLiteral("read_ahead_mb")).toInt(profile.readAheadMb), 0, 1024);
    }
    if (args.contains(QStringLiteral("stream_buffer_mb"))) {
        profile.streamBufferMb = std::clamp(args.value(QStringLiteral("stream_buffer_mb")).toInt(profile.streamBufferMb), 4, 512);
    }
    if (args.contains(QStringLiteral("auto_release_exclusive"))) {
        profile.autoReleaseExclusiveDevice = args.value(QStringLiteral("auto_release_exclusive")).toBool(false);
    }
    if (args.contains(QStringLiteral("auto_release_timeout_sec"))) {
        profile.autoReleaseTimeoutSec = std::clamp(args.value(QStringLiteral("auto_release_timeout_sec")).toInt(15), 1, 600);
    }
    if (args.contains(QStringLiteral("shared_endpoint_fallback"))) {
        profile.sharedEndpointFallback = args.value(QStringLiteral("shared_endpoint_fallback")).toBool(false);
    }
    if (args.contains(QStringLiteral("shared_endpoint"))) {
        const QString ep = args.value(QStringLiteral("shared_endpoint")).toString().trimmed();
        if (ep.isEmpty() || ep == QLatin1String("default")) {
            profile.sharedEndpoint.clear();
            profile.sharedEndpointLabel.clear();
        } else {
            profile.sharedEndpoint = ep;
            profile.sharedEndpointLabel = ep;
            if (m_core.m_playback != nullptr) {
                const QString qsink = profile.sharedSink.isEmpty() ? QStringLiteral("auto") : profile.sharedSink;
                for (const OutputEndpoint &oep : m_core.m_playback->sharedEndpoints(qsink)) {
                    if (oep.name == ep && !oep.label.isEmpty()) {
                        profile.sharedEndpointLabel = oep.label;
                        break;
                    }
                }
            }
        }
    }

    if (args.contains(QStringLiteral("resample_rate"))) {
        const int rate = args.value(QStringLiteral("resample_rate")).toInt(-1);
        if (rate < 0 || rate > 768000) {
            return makeError(QStringLiteral("audio-profile-set \"resample_rate\" must be between 0 and 768000"),
                             QStringLiteral("invalid-request"));
        }
        profile.sharedAllowResample = rate > 0;
        if (!exclusive) profile.allowResample = rate > 0;
        if (m_core.m_database != nullptr) {
            m_core.m_database->setSetting(QStringLiteral("playback.resampleRate"), QString::number(rate));
        }
    }
    if (args.contains(QStringLiteral("buffer_ms"))) {
        const int bufferMs = args.value(QStringLiteral("buffer_ms")).toInt(0);
        if (bufferMs < 10 || bufferMs > 30000) {
            return makeError(QStringLiteral("audio-profile-set \"buffer_ms\" must be between 10 and 30000"),
                             QStringLiteral("invalid-request"));
        }
        if (m_core.m_database != nullptr) {
            m_core.m_database->setSetting(QStringLiteral("playback.bufferMs"), QString::number(bufferMs));
        }
    }
    if (args.contains(QStringLiteral("replaygain_mode"))) {
        const QString rg = args.value(QStringLiteral("replaygain_mode")).toString().trimmed().toLower();
        if (rg != QLatin1String("off") && rg != QLatin1String("track")
            && rg != QLatin1String("album") && rg != QLatin1String("auto")) {
            return makeError(QStringLiteral("audio-profile-set \"replaygain_mode\" must be off, track, album, or auto"),
                             QStringLiteral("invalid-request"));
        }
        profile.replayGain = (rg != QLatin1String("off"));
        if (m_core.m_database != nullptr) {
            m_core.m_database->setSetting(QStringLiteral("playback.replayGainMode"), rg);
        }
    }
    if (args.contains(QStringLiteral("replaygain_preamp_db"))) {
        const double preamp = args.value(QStringLiteral("replaygain_preamp_db")).toDouble(0.0);
        if (!std::isfinite(preamp) || preamp < -24.0 || preamp > 24.0) {
            return makeError(QStringLiteral("audio-profile-set \"replaygain_preamp_db\" must be between -24 and 24"),
                             QStringLiteral("invalid-request"));
        }
        if (m_core.m_database != nullptr) {
            m_core.m_database->setSetting(QStringLiteral("playback.replayGainPreampDb"), QString::number(preamp, 'f', 2));
        }
    }
    if (args.contains(QStringLiteral("crossfade_ms"))) {
        const int xfade = args.value(QStringLiteral("crossfade_ms")).toInt(-1);
        if (xfade < 0 || xfade > 30000) {
            return makeError(QStringLiteral("audio-profile-set \"crossfade_ms\" must be between 0 and 30000"),
                             QStringLiteral("invalid-request"));
        }
        if (m_core.m_database != nullptr) {
            m_core.m_database->setSetting(QStringLiteral("playback.crossfadeMs"), QString::number(xfade));
        }
    }
    if (args.contains(QStringLiteral("gapless"))) {
        const bool gapless = args.value(QStringLiteral("gapless")).toBool(true);
        if (m_core.m_database != nullptr) {
            m_core.m_database->setSetting(QStringLiteral("playback.gapless"), gapless ? QStringLiteral("1") : QStringLiteral("0"));
        }
    }
    if (args.contains(QStringLiteral("dsd_mode"))) {
        const QString dsd = args.value(QStringLiteral("dsd_mode")).toString().trimmed().toLower();
        if (dsd != QLatin1String("pcm") && dsd != QLatin1String("native")
            && dsd != QLatin1String("dop") && dsd != QLatin1String("auto")) {
            return makeError(QStringLiteral("audio-profile-set \"dsd_mode\" must be pcm, native, dop, or auto"),
                             QStringLiteral("invalid-request"));
        }
        if (m_core.m_database != nullptr) {
            m_core.m_database->setSetting(QStringLiteral("playback.dsdMode"), dsd);
        }
    }

    const QString requestedDevice = args.contains(QStringLiteral("device"))
        ? args.value(QStringLiteral("device")).toString().trimmed()
        : (args.contains(QStringLiteral("active_device"))
               ? args.value(QStringLiteral("active_device")).toString().trimmed()
               : QString{});
    const QString requestedDirectDevice = args.contains(QStringLiteral("direct_device"))
        ? args.value(QStringLiteral("direct_device")).toString().trimmed()
        : QString{};

    auto applyAndRespond = [this, profile, exclusive, requestedDevice, requestedDirectDevice](
                               const QVector<AudioDeviceControl::DeviceState> &directDevices) mutable -> QJsonObject {
        const QString directTarget = !requestedDirectDevice.isEmpty()
            ? requestedDirectDevice
            : (exclusive ? requestedDevice : QString{});
        if (!directTarget.isEmpty() && directTarget != QLatin1String("default")) {
            bool matched = false;
            for (const AudioDeviceControl::DeviceState &dev : directDevices) {
                if ((!dev.stableId.isEmpty() && dev.stableId == directTarget)
                    || dev.hwPath == directTarget) {
                    profile.deviceId = dev.stableId;
                    profile.device = dev.hwPath;
                    profile.deviceLabel = dev.description;
                    matched = true;
                    break;
                }
            }
            if (!matched) {
                profile.device = directTarget;
                profile.deviceId = directTarget.startsWith(QLatin1String("hw:")) ? QString{} : directTarget;
                profile.deviceLabel = directTarget;
            }
        }
        if (exclusive) {
            profile.mode = QStringLiteral("bit-perfect");
            profile.sink = QStringLiteral("alsa");
            profile.softwareVolume = false;
            profile.allowResample = false;
            profile.releaseSinkOnPause = true;
        } else {
            profile = profile.toSharedMode();
            if (requestedDevice == QLatin1String("default")) {
                profile.sharedEndpoint.clear();
                profile.sharedEndpointLabel.clear();
            } else if (!requestedDevice.isEmpty()) {
                profile.sharedEndpoint = requestedDevice;
                profile.sharedEndpointLabel = requestedDevice;
                if (m_core.m_playback != nullptr) {
                    for (const OutputEndpoint &ep : m_core.m_playback->sharedEndpoints(profile.sink)) {
                        if (ep.name == requestedDevice && !ep.label.isEmpty()) {
                            profile.sharedEndpointLabel = ep.label;
                            break;
                        }
                    }
                }
            }
        }

        if (m_core.m_output != nullptr) {
            m_core.m_output->applyProfile(profile);
        } else {
            m_core.setActivePlaybackProfile(profile);
            m_core.saveActivePlaybackProfile(profile);
        }
        publishDomainEvent(QStringLiteral("playback"), {QStringLiteral("audio_profile")});
        return audioProfileJson(directDevices);
    };

    if (!AudioDeviceControl::toolingAvailable()) {
        return applyAndRespond({});
    }
    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return {};
        return applyAndRespond({});
    }
    auto sharedReply = std::make_shared<IpcServer::Reply>(std::move(reply));
    auto *ctx = new QObject(this);
    AudioDeviceControl::readSnapshot(
        ctx, [ctx, sharedReply, applyAndRespond = std::move(applyAndRespond)](
                 const AudioDeviceControl::Snapshot &snap) mutable {
            ctx->deleteLater();
            const QJsonObject out = applyAndRespond(AudioDeviceControl::enumerate(snap));
            if (*sharedReply) (*sharedReply)(out);
        });
    return {};
}

QJsonObject RuntimeIpcV2::handleAudioDeviceTakeover(const QJsonObject &args)
{
    const QString target = args.value(QStringLiteral("device")).toString().trimmed();
    if (target.isEmpty()) {
        return makeError(QStringLiteral("audio-device-takeover requires a \"device\" id or hw path"),
                         QStringLiteral("invalid-request"));
    }
    if (!AudioDeviceControl::toolingAvailable()) {
        return makeError(QStringLiteral("PipeWire device takeover tooling is unavailable."),
                         QStringLiteral("unavailable"));
    }
    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return {};
        return makeError(QStringLiteral("Audio device takeover cannot run synchronously."),
                         QStringLiteral("busy"));
    }
    auto sharedReply = std::make_shared<IpcServer::Reply>(std::move(reply));
    auto *ctx = new QObject(this);
    AudioDeviceControl::readSnapshot(ctx, [this, ctx, sharedReply, target](const AudioDeviceControl::Snapshot &snap) mutable {
        ctx->deleteLater();
        const auto dev = AudioDeviceControl::findSelected(snap, target, target);
        if (!dev) {
            if (*sharedReply) (*sharedReply)(makeError(QStringLiteral("The selected audio device is unavailable."), QStringLiteral("not-found")));
            return;
        }
        QString err;
        if (!AudioDeviceControl::takeOver(*dev, &err)) {
            if (*sharedReply) (*sharedReply)(makeError(err.isEmpty() ? QStringLiteral("Could not take over audio device.") : err, QStringLiteral("device-error")));
            return;
        }
        publishDomainEvent(QStringLiteral("playback"), {QStringLiteral("audio_profile")});
        auto *ctx2 = new QObject(this);
        AudioDeviceControl::readSnapshot(ctx2, [this, ctx2, sharedReply](const AudioDeviceControl::Snapshot &snap2) mutable {
            ctx2->deleteLater();
            if (*sharedReply) (*sharedReply)(audioProfileJson(AudioDeviceControl::enumerate(snap2)));
        });
    });
    return {};
}

QJsonObject RuntimeIpcV2::handleAudioDeviceRelease(const QJsonObject &args)
{
    const QString target = args.value(QStringLiteral("device")).toString().trimmed();
    if (target.isEmpty()) {
        if (m_core.m_output != nullptr) {
            m_core.m_output->releaseHeldOutputDevice();
        }
        publishDomainEvent(QStringLiteral("playback"), {QStringLiteral("audio_profile")});
        return handleAudioProfileStatus();
    }
    if (!AudioDeviceControl::toolingAvailable()) {
        return makeError(QStringLiteral("PipeWire device release tooling is unavailable."),
                         QStringLiteral("unavailable"));
    }
    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return {};
        return makeError(QStringLiteral("Audio device release cannot run synchronously."),
                         QStringLiteral("busy"));
    }
    auto sharedReply = std::make_shared<IpcServer::Reply>(std::move(reply));
    auto *ctx = new QObject(this);
    AudioDeviceControl::readSnapshot(ctx, [this, ctx, sharedReply, target](const AudioDeviceControl::Snapshot &snap) mutable {
        ctx->deleteLater();
        const auto dev = AudioDeviceControl::findSelected(snap, target, target);
        if (!dev) {
            if (*sharedReply) (*sharedReply)(makeError(QStringLiteral("The selected audio device is unavailable."), QStringLiteral("not-found")));
            return;
        }
        QString err;
        if (!AudioDeviceControl::release(*dev, -1, &err)) {
            if (*sharedReply) (*sharedReply)(makeError(err.isEmpty() ? QStringLiteral("Could not release audio device.") : err, QStringLiteral("device-error")));
            return;
        }
        publishDomainEvent(QStringLiteral("playback"), {QStringLiteral("audio_profile")});
        auto *ctx2 = new QObject(this);
        AudioDeviceControl::readSnapshot(ctx2, [this, ctx2, sharedReply](const AudioDeviceControl::Snapshot &snap2) mutable {
            ctx2->deleteLater();
            if (*sharedReply) (*sharedReply)(audioProfileJson(AudioDeviceControl::enumerate(snap2)));
        });
    });
    return {};
}

QJsonObject RuntimeIpcV2::handlePlaybackResumeStatus()
{
    QJsonObject saved;
    if (m_core.m_state != nullptr) {
        saved = QJsonDocument::fromJson(m_core.m_state->setting(QStringLiteral("playback.state")).toUtf8()).object();
    }
    const int queueIndex = saved.value(QStringLiteral("queueIndex")).toInt(-1);
    const QString trackPath = saved.value(QStringLiteral("trackPath")).toString();
    const QString state = saved.value(QStringLiteral("state")).toString();
    const qint64 positionMs = saved.value(QStringLiteral("positionMs")).isString()
        ? saved.value(QStringLiteral("positionMs")).toString().toLongLong()
        : saved.value(QStringLiteral("positionMs")).toInteger(0);
    const qint64 savedAt = saved.value(QStringLiteral("savedAt")).toInteger(0);
    const bool available = !trackPath.isEmpty()
        && (state == QLatin1String("playing") || state == QLatin1String("paused"));

    Track resolved;
    if (!trackPath.isEmpty()) {
        if (m_core.m_player != nullptr) {
            const QVector<Track> &q = m_core.m_player->queue();
            if (queueIndex >= 0 && queueIndex < q.size() && q.at(queueIndex).path == trackPath) {
                resolved = q.at(queueIndex);
            } else {
                for (const Track &t : q) {
                    if (t.path == trackPath) {
                        resolved = t;
                        break;
                    }
                }
            }
        }
        if (resolved.path.isEmpty() && m_core.m_database != nullptr) {
            resolved = m_core.m_database->trackForPath(trackPath);
        }
        if (resolved.path.isEmpty()) {
            resolved.path = trackPath;
            resolved.filename = QFileInfo(trackPath).fileName();
            resolved.title = QFileInfo(trackPath).completeBaseName();
        }
    }

    const QString titleDisplay = resolved.title.isEmpty() && !resolved.path.isEmpty()
        ? resolved.filename
        : resolved.title;
    return {
        {QStringLiteral("available"), available},
        {QStringLiteral("path"), TrackJson::publicPath(trackPath)},
        {QStringLiteral("title"), titleDisplay},
        {QStringLiteral("artist"), resolved.artistName},
        {QStringLiteral("album"), resolved.albumTitle},
        {QStringLiteral("position_sec"), static_cast<double>(std::max<qint64>(0, positionMs)) / 1000.0},
        {QStringLiteral("duration_sec"), static_cast<double>(std::max<qint64>(0, resolved.durationMs)) / 1000.0},
        {QStringLiteral("position_ms"), std::max<qint64>(0, positionMs)},
        {QStringLiteral("duration_ms"), std::max<qint64>(0, resolved.durationMs)},
        {QStringLiteral("queue_index"), queueIndex},
        {QStringLiteral("state"), state},
        {QStringLiteral("saved_at"), savedAt},
        {QStringLiteral("save_position"), m_core.m_playbackStateKeeper == nullptr || m_core.m_playbackStateKeeper->savePositionEnabled()},
        {QStringLiteral("restore_state"), m_core.m_playbackStateKeeper == nullptr || m_core.m_playbackStateKeeper->restoreStateEnabled()},
        {QStringLiteral("saved_queue_unlimited"), m_core.m_queueSession && m_core.m_queueSession->savedQueueUnlimitedSetting()},
        {QStringLiteral("radio_saved_queue_unlimited"), m_core.m_queueSession && m_core.m_queueSession->radioSavedQueueUnlimitedSetting()},
        {QStringLiteral("saved_queue_limit"), m_core.m_state ? m_core.m_state->setting(
            QStringLiteral("queue.savedQueueLimit"), QStringLiteral("15")).toInt() : 15},
        {QStringLiteral("radio_saved_queue_limit"), m_core.m_state ? m_core.m_state->setting(
            QStringLiteral("queue.radioSavedQueueLimit"), QStringLiteral("15")).toInt() : 15},
    };
}

QJsonObject RuntimeIpcV2::handlePlaybackResumeApply(const QJsonObject &args)
{
    const QString action = args.value(QStringLiteral("action")).toString().trimmed().toLower();
    if (action != QLatin1String("resume") && action != QLatin1String("dismiss") && action != QLatin1String("settings")) {
        return makeError(QStringLiteral("playback-resume-apply requires \"action\" of resume, dismiss, or settings"),
                         QStringLiteral("invalid-request"));
    }

    const auto applyLimit = [&](const QString &key, const QJsonObject &current) {
        return args.value(key).toInt(current.value(key).toInt());
    };
    const auto regularLimit = QStringLiteral("saved_queue_limit");
    const auto radioLimit = QStringLiteral("radio_saved_queue_limit");
    const auto regularUnlimited = QStringLiteral("saved_queue_unlimited");
    const auto radioUnlimited = QStringLiteral("radio_saved_queue_unlimited");
    const bool changesLimits = args.contains(regularLimit) || args.contains(radioLimit)
        || args.contains(regularUnlimited) || args.contains(radioUnlimited);
    if (changesLimits) {
        for (const auto &key : {regularLimit, radioLimit}) {
            if (args.contains(key) && (args.value(key).toInt(-1) < 1 || args.value(key).toInt(-1) > 10000)) {
                return makeError(QStringLiteral("Queue snapshot limits must be integers from 1 to 10000"),
                                 QStringLiteral("invalid-request"));
            }
        }
        for (const auto &key : {regularUnlimited, radioUnlimited}) {
            if (args.contains(key) && !args.value(key).isBool()) {
                return makeError(QStringLiteral("Unlimited queue snapshot flags must be booleans"),
                                 QStringLiteral("invalid-request"));
            }
        }
        if (action != QLatin1String("settings") || !m_core.m_queueSession) {
            return makeError(QStringLiteral("Queue snapshot limits require the settings action"),
                             QStringLiteral("invalid-request"));
        }
        const auto current = handlePlaybackResumeStatus();
        m_core.m_queueSession->applySavedQueueLimits(
            args.value(regularUnlimited).toBool(current.value(regularUnlimited).toBool()),
            args.value(radioUnlimited).toBool(current.value(radioUnlimited).toBool()),
            applyLimit(regularLimit, current), applyLimit(radioLimit, current));
    }
    if (m_core.m_playbackStateKeeper != nullptr
        && (args.contains(QStringLiteral("save_position")) || args.contains(QStringLiteral("restore_state")))) {
        const bool savePos = args.contains(QStringLiteral("save_position"))
            ? args.value(QStringLiteral("save_position")).toBool(m_core.m_playbackStateKeeper->savePositionEnabled())
            : m_core.m_playbackStateKeeper->savePositionEnabled();
        const bool restoreState = args.contains(QStringLiteral("restore_state"))
            ? args.value(QStringLiteral("restore_state")).toBool(m_core.m_playbackStateKeeper->restoreStateEnabled())
            : m_core.m_playbackStateKeeper->restoreStateEnabled();
        m_core.m_playbackStateKeeper->setResumeSettings(savePos, restoreState);
    }

    if (action == QLatin1String("settings")) {
        publishDomainEvent(QStringLiteral("playback"), {QStringLiteral("resume")});
        QJsonObject out = handlePlaybackResumeStatus();
        out.insert(QStringLiteral("action"), QStringLiteral("settings"));
        out.insert(QStringLiteral("message"), QStringLiteral("Playback resume settings saved."));
        return out;
    }

    if (action == QLatin1String("dismiss")) {
        if (m_core.m_playbackStateKeeper != nullptr) {
            m_core.m_playbackStateKeeper->invalidateResume();
        }
        if (m_core.m_state != nullptr) {
            m_core.m_state->removeSetting(QStringLiteral("playback.state"));
        }
        publishDomainEvent(QStringLiteral("playback"), {QStringLiteral("resume")});
        return {
            {QStringLiteral("action"), QStringLiteral("dismiss")},
            {QStringLiteral("available"), false},
        };
    }

    // action == "resume"
    QJsonObject saved;
    if (m_core.m_state != nullptr) {
        saved = QJsonDocument::fromJson(m_core.m_state->setting(QStringLiteral("playback.state")).toUtf8()).object();
    }
    const QString trackPath = saved.value(QStringLiteral("trackPath")).toString();
    const QString state = saved.value(QStringLiteral("state")).toString();
    const int savedIdx = saved.value(QStringLiteral("queueIndex")).toInt(-1);
    const qint64 positionMs = saved.value(QStringLiteral("positionMs")).isString()
        ? saved.value(QStringLiteral("positionMs")).toString().toLongLong()
        : saved.value(QStringLiteral("positionMs")).toInteger(0);
    if (trackPath.isEmpty() || (state != QLatin1String("playing") && state != QLatin1String("paused"))) {
        return makeError(QStringLiteral("No saved playback state is available to resume"), QStringLiteral("unavailable"));
    }
    if (m_core.m_player == nullptr) {
        return makeError(QStringLiteral("Player is unavailable"), QStringLiteral("unavailable"));
    }

    int targetIdx = -1;
    const QVector<Track> &q = m_core.m_player->queue();
    if (savedIdx >= 0 && savedIdx < q.size() && q.at(savedIdx).path == trackPath) {
        targetIdx = savedIdx;
    } else {
        for (int i = 0; i < q.size(); ++i) {
            if (q.at(i).path == trackPath) {
                targetIdx = i;
                break;
            }
        }
    }
    if (targetIdx < 0) {
        Track track = m_core.m_database != nullptr ? m_core.m_database->trackForPath(trackPath) : Track{};
        if (track.path.isEmpty() && QFileInfo::exists(trackPath)) {
            track.path = trackPath;
            track.filename = QFileInfo(trackPath).fileName();
            track.title = QFileInfo(trackPath).completeBaseName();
        }
        if (track.path.isEmpty()) {
            return makeError(QStringLiteral("Saved track is no longer available"), QStringLiteral("not-found"));
        }
        m_core.m_player->appendTracks({track});
        targetIdx = static_cast<int>(m_core.m_player->queue().size()) - 1;
    }

    const bool playing = state == QLatin1String("playing")
        && !m_core.m_player->queue().at(targetIdx).hasServiceSource();
    if (m_core.m_playbackStateKeeper != nullptr) {
        m_core.m_playbackStateKeeper->resumeAt(targetIdx, std::max<qint64>(0, positionMs), playing, 0);
    } else {
        m_core.m_player->playAt(targetIdx, false, !playing);
        if (positionMs > 0) m_core.m_player->seekTo(positionMs);
    }
    publishDomainEvent(QStringLiteral("playback"), {QStringLiteral("resume")});
    return {
        {QStringLiteral("action"), QStringLiteral("resume")},
        {QStringLiteral("resumed"), true},
        {QStringLiteral("path"), TrackJson::publicPath(trackPath)},
        {QStringLiteral("position_sec"), static_cast<double>(std::max<qint64>(0, positionMs)) / 1000.0},
        {QStringLiteral("status"), m_core.ipcStatus()},
    };
}

QJsonObject RuntimeIpcV2::handleShufflePercent(const QJsonObject &args)
{
    if (!args.contains(QStringLiteral("library_percent")) && !args.contains(QStringLiteral("radio_percent"))) {
        return makeError(QStringLiteral("shuffle-percent needs \"library_percent\" and/or \"radio_percent\""),
                         QStringLiteral("invalid-request"));
    }
    if (args.contains(QStringLiteral("library_percent"))) {
        const int pct = std::clamp(args.value(QStringLiteral("library_percent")).toInt(20), 0, 100);
        m_core.m_player->setLibraryShufflePercent(pct);
    }
    if (args.contains(QStringLiteral("radio_percent"))) {
        const int pct = std::clamp(args.value(QStringLiteral("radio_percent")).toInt(80), 0, 100);
        m_core.m_player->setRadioShufflePercent(pct);
    }
    return {
        {QStringLiteral("status"), m_core.ipcStatus()},
        {QStringLiteral("library_shuffle_percent"), m_core.m_player->libraryShufflePercent()},
        {QStringLiteral("radio_shuffle_percent"), m_core.m_player->radioShufflePercent()},
    };
}

// ============================================================================
// 5. Playlists & Auto-saved Queue Snapshots
// ============================================================================

QJsonObject AppCore::catalogueObservation(const ExtensionCatalogue::Result &result)
{
    return catalogueResultToJson({}, 0, result);
}

void RuntimeIpcV2::observeCatalogueResult(const QJsonObject &result)
{
    if (result.value(QStringLiteral("item")).toObject().value(QStringLiteral("kind")) != QLatin1String("playlist"))
        return;
    QString error;
    auto route = m_catalogueRoutes.find(QUuid::fromString(result.value(QStringLiteral("route_id")).toString()));
    if (route == m_catalogueRoutes.end()) return;
    const auto previous = route->detailQuery.cursor.isNull() ? QString{} : route->observedRevision;
    auto observation = result;
    if (!ObservedPlayback::bindObservation(observation, *m_core.serviceRouting())) {
        route->observedRevision.clear();
        return;
    }
    const auto services = m_core.serviceRouting()->declaredServices(
        observation.value(QStringLiteral("session")).toObject().value(QStringLiteral("extension_id")).toString());
    auto items = observation.value(QStringLiteral("items")).toArray();
    for (qsizetype i = 0; i < items.size(); ++i) {
        auto row = items.at(i).toObject();
        const auto source = row.value(QStringLiteral("source")).toObject();
        const auto listing = row.value(QStringLiteral("listing")).toObject();
        if (services.contains(source.value(QStringLiteral("service")).toString())
            && (listing.isEmpty() || services.contains(listing.value(QStringLiteral("service")).toString()))) continue;
        row.insert(QStringLiteral("exclude_artwork"), true);
        items.replace(i, row);
    }
    observation.insert(QStringLiteral("items"), items);
    const auto record = ObservedPlaylists(m_core.m_stores.profile()).observe(observation, &error, previous);
    route->observedRevision = record.value(QStringLiteral("revision")).toString();
    if (record.isEmpty()) {
        qWarning() << "Could not save playlist observation:" << error;
        return;
    }
    notifyPlaylistsChanged();
}

QJsonObject RuntimeIpcV2::handleObservedPlaylists(const QJsonObject &args, const QString &actor)
{
    using namespace Qt::StringLiterals;
    const ObservedPlaylists store(m_core.m_stores.profile());
    const auto withConnection = [routing = m_core.serviceRouting()](QJsonObject record) {
        const auto provider = ObservedPlayback::activeProvider(*routing, record.value("extension"_L1).toString());
        if (provider && record.value("account"_L1) == provider->activeAccountId
            && provider->services.contains(record.value("service"_L1).toString()))
            record.insert("live_connection"_L1, provider->activeConnectionId);
        return record;
    };
    const auto action = args.value(QStringLiteral("action")).toString();
    const auto id = args.value(QStringLiteral("id")).toString();
    const auto revision = args.value(QStringLiteral("revision")).toString();
    QString error;
    QJsonObject result;
    if (action == QLatin1String("list")) {
        QJsonArray playlists;
        for (const auto &entry : store.list(&error)) playlists.append(withConnection(entry.toObject()));
        result.insert(QStringLiteral("playlists"), playlists);
    } else if (action == QLatin1String("history") && !id.isEmpty()) {
        result.insert(QStringLiteral("playlists"), store.history(id, &error));
    } else if (action == QLatin1String("read")) {
        if (!id.isEmpty()) result = store.read(id, revision, &error);
        else if (revision.isEmpty()) {
            result = store.lookup(args.value(QStringLiteral("service")).toString(),
                                  args.value(QStringLiteral("account")).toString(),
                                  args.value(QStringLiteral("key")).toString(), &error);
        }
        result = withConnection(result);
    } else if (action == QLatin1String("recover") && !id.isEmpty() && !revision.isEmpty()) {
        const auto selected = store.read(id, revision, &error);
        if (!selected.isEmpty()) {
            result = store.fork(args.value(QStringLiteral("title")).toString(),
                                selected.value(QStringLiteral("items")).toArray(), &error);
            if (!result.isEmpty()) notifyPlaylistsChanged();
        }
    } else if (action == QLatin1String("export") && !id.isEmpty()) {
        const auto file = args["file"_L1].toString();
        if (args.contains("file"_L1) && (file.isEmpty() || revision.isEmpty()))
            return makeError(u"Choose a new .mzt file and a saved revision."_s);
        const auto profile = args.value("profile"_L1).toString();
        if (args.contains("profile"_L1) && profile != "private"_L1 && profile != "sharing"_L1)
            return makeError(u"Choose a private or sharing profile."_s);
        if (args.contains("include_personal"_L1) && (!args.value("include_personal"_L1).isBool()
            || profile != "sharing"_L1)) return makeError(u"Personal inclusion requires the sharing profile."_s);
        result = store.exportMzt(id, revision, &error, profile == "sharing"_L1,
                                 args.value("include_personal"_L1).toBool(), file);
    } else if (action == "play"_L1 && !id.isEmpty() && !revision.isEmpty()) {
        const auto occurrence = args["occurrence_id"_L1].toString();
        if (args.contains("occurrence_id"_L1) && occurrence.isEmpty()) return makeError(u"Invalid saved track."_s);
        if (m_core.m_shutdownStarted || !m_core.m_extensions || !m_core.m_queueSession || !m_core.m_player)
            return makeError(u"Playback is unavailable."_s);
        const auto current = store.read(id, {}, &error);
        if (current["revision"_L1] != revision)
            return makeError(u"Saved playlist changed. Reload it and try again."_s, u"stale-precondition"_s);
        const auto draft = handleObservedDiff({{"id"_L1, id}, {"action"_L1, "read"_L1}}, actor);
        if (draft["stale"_L1].toBool(true) || draft["revision"_L1] != revision)
            return makeError(u"Review the existing playlist draft before playing."_s, u"stale-precondition"_s);
        const auto selection = ObservedPlayback::select(draft, revision, occurrence, *m_core.serviceRouting(),
            [this](const Track &track) {
                return m_core.m_extensions->readyTrackSession(track, u"media.resolve"_s);
            });
        if (!selection)
            return makeError(u"Track or account unavailable. Open the matching provider and refresh the playlist."_s,
                             u"unplayable-playlist-item"_s);
        // Unavailable source rows can stay outside the projection. Never
        // silently skip a draft addition without an admitted playback route.
        const QSet<qsizetype> playable(selection->rows.cbegin(), selection->rows.cend());
        for (const auto &value : draft["hunks"_L1].toArray()) {
            const auto change = value.toObject();
            if (change["kind"_L1] == "add"_L1 && !playable.contains(change["to"_L1].toInt(-1)))
                return makeError(u"Review unavailable additions before playing this draft."_s,
                                 u"unplayable-playlist-item"_s);
        }
        if (!m_core.m_queueSession->detachObservedQueue())
            return makeError(u"Could not save the playlist draft."_s, u"playlist-error"_s);
        auto receipt = m_core.submitQueueTracks(selection->tracks, AppCore::QueuePlacement::Replace,
                                                true, selection->start, actor);
        if (!receipt.contains("error"_L1)) {
            m_core.m_queueSession->linkObserved(current, selection->occurrences, selection->rows, true);
            receipt.insert("status"_L1, m_core.ipcStatus());
        }
        return receipt;
    } else {
        return makeError(QStringLiteral("Invalid observed playlist request"), QStringLiteral("invalid-request"));
    }
    if (!error.isEmpty()) return makeError(error, QStringLiteral("playlist-archive"));
    if (result.isEmpty()) return makeError(QStringLiteral("Playlist revision unavailable"), QStringLiteral("not-found"));
    return result;
}

QJsonObject RuntimeIpcV2::handlePlaylistsList()
{
    if (m_core.m_selectedHistory) {
        auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
        if (!reply) {
            if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return {};
            return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
        }
        auto *ctx = new QObject(this);
        ensureLibraryReader()->corePlaylists(
            ctx, 1, std::nullopt, /*includeItems=*/false,
            [revision = m_playlistsRevision, ctx, reply = std::move(reply)](Async::Result<LibraryReader::PlaylistSnapshot> res) mutable {
                ctx->deleteLater();
                if (!res.ok() || !res.value) {
                    reply(makeError(res.error.message.isEmpty() ? QStringLiteral("Playlists read failed") : res.error.message));
                    return;
                }
                QJsonArray arr;
                for (const Playlist &pl : res.value->playlists) {
                    arr.append(playlistSummaryToJson(pl, 0, /*isCore=*/true));
                }
                reply({
                    {QStringLiteral("revision"), static_cast<qint64>(revision)},
                    {QStringLiteral("playlists"), arr},
                });
            });
        return {};
    }

    QJsonArray arr;
    if (m_core.m_playlistDb != nullptr) {
        const QVector<Playlist> pls = m_core.m_playlistDb->playlists();
        QVector<qint64> ids;
        ids.reserve(pls.size());
        for (const Playlist &p : pls) ids.push_back(p.id);
        const auto itemsMap = m_core.m_playlistDb->itemsForPlaylists(ids);
        for (const Playlist &pl : pls) {
            qint64 totalMs = 0;
            for (const PlaylistItem &item : itemsMap.value(pl.id)) {
                totalMs += std::max<qint64>(0, item.durationMs);
            }
            arr.append(playlistSummaryToJson(pl, totalMs, /*isCore=*/false));
        }
    }
    return {
        {QStringLiteral("revision"), static_cast<qint64>(m_playlistsRevision)},
        {QStringLiteral("playlists"), arr},
    };
}

// A collection revision alone cannot distinguish two orders returned across an
// asynchronous read. Bind the displayed playlist and its complete ordered IDs.
static QString playlistBasis(const Playlist &playlist, const QVector<PlaylistItem> &items)
{
    QJsonArray order{playlist.id, playlist.coreId};
    for (const auto &item : items)
        order.append(playlist.coreId.isEmpty() ? QJsonValue(item.id) : QJsonValue(item.occurrenceId));
    return QString::fromLatin1(QCryptographicHash::hash(
        QJsonDocument(order).toJson(QJsonDocument::Compact), QCryptographicHash::Sha256).toHex());
}

QJsonObject RuntimeIpcV2::handlePlaylistTracks(const QJsonObject &args)
{
    const qint64 id = args.value(QStringLiteral("id")).toInteger(0);
    const QString coreId = args.value(QStringLiteral("core_id")).toString();
    if (id <= 0 && coreId.isEmpty()) {
        return makeError(QStringLiteral("playlist-tracks requires \"id\" or \"core_id\""), QStringLiteral("invalid-request"));
    }
    const int offset = parseClampedInt(args, QStringLiteral("offset"), 0, 0, kMaxCollectionLimit);
    const int limit = parseClampedInt(args, QStringLiteral("limit"), kDefaultListLimit, 0, kMaxCollectionLimit);

    if (m_core.m_selectedHistory) {
        auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
        if (!reply) {
            if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return {};
            return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
        }
        const std::optional<QString> targetCore = coreId.isEmpty() ? std::nullopt : std::optional<QString>(coreId);
        auto *ctx = new QObject(this);
        ensureLibraryReader()->corePlaylists(
            ctx, 1, targetCore, /*includeItems=*/true,
            [this, ctx, id, coreId, offset, limit, revision = m_playlistsRevision,
             reply = std::move(reply)](Async::Result<LibraryReader::PlaylistSnapshot> res) mutable {
                ctx->deleteLater();
                if (!res.ok() || !res.value) {
                    reply(makeError(res.error.message.isEmpty() ? QStringLiteral("Playlist read failed") : res.error.message));
                    return;
                }
                const Playlist *found = nullptr;
                for (const Playlist &pl : res.value->playlists) {
                    if ((!coreId.isEmpty() && pl.coreId == coreId) || (id > 0 && pl.id == id)) {
                        found = &pl;
                        break;
                    }
                }
                if (!found) {
                    reply(makeError(QStringLiteral("Playlist not found"), QStringLiteral("not-found")));
                    return;
                }
                const auto items = res.value->items.value(found->id);
                qint64 totalMs = 0;
                for (const PlaylistItem &it : items) totalMs += std::max<qint64>(0, it.durationMs);
                const int total = static_cast<int>(items.size());
                const auto [start, end] = computeCollectionSlice(total, offset, limit);
                QJsonArray arr;
                for (int i = start; i < end; ++i) {
                    const PlaylistItem &it = items.at(i);
                    Track track = res.value->tracks.value(it.occurrenceId);
                    if (track.path.isEmpty()) {
                        track.path = it.trackPath;
                        track.title = it.titleSnapshot;
                        track.artistName = it.artistSnapshot;
                        track.albumTitle = it.albumSnapshot;
                        track.durationMs = it.durationMs;
                        track.rating0To100 = it.fileRating0To100;
                        track.effectiveRating0To100 = it.effectiveRating0To100;
                    }
                    arr.append(playlistTrackJson(it, serializeTrack(track)));
                }
                reply({
                    {QStringLiteral("revision"), static_cast<qint64>(revision)},
                    {QStringLiteral("playlist_basis"), playlistBasis(*found, items)},
                    {QStringLiteral("playlist"), playlistSummaryToJson(*found, totalMs, /*isCore=*/true)},
                    {QStringLiteral("total_count"), total},
                    {QStringLiteral("offset"), start},
                    {QStringLiteral("limit"), limit},
                    {QStringLiteral("has_more"), end < total},
                    {QStringLiteral("items"), arr},
                });
            });
        return {};
    }

    if (m_core.m_playlistDb == nullptr) {
        return makeError(QStringLiteral("Playlist store is unavailable"));
    }
    const Playlist pl = m_core.m_playlistDb->playlist(id);
    if (pl.id == 0) {
        return makeError(QStringLiteral("Playlist not found"), QStringLiteral("not-found"));
    }
    const QVector<PlaylistItem> items = m_core.m_playlistDb->items(id);
    qint64 totalMs = 0;
    QStringList paths;
    paths.reserve(items.size());
    for (const PlaylistItem &it : items) {
        totalMs += std::max<qint64>(0, it.durationMs);
        paths.push_back(it.trackPath);
    }
    const QVector<Track> resolved = m_core.m_database ? m_core.m_database->tracksForPaths(paths) : QVector<Track>{};
    const int total = static_cast<int>(items.size());
    const auto [start, end] = computeCollectionSlice(total, offset, limit);
    QJsonArray arr;
    for (int i = start; i < end; ++i) {
        const PlaylistItem &it = items.at(i);
        Track track = (i < resolved.size() && !resolved.at(i).path.isEmpty()) ? resolved.at(i) : Track{};
        if (track.path.isEmpty()) {
            track.path = it.trackPath;
            track.title = it.titleSnapshot;
            track.artistName = it.artistSnapshot;
            track.albumTitle = it.albumSnapshot;
            track.durationMs = it.durationMs;
            track.rating0To100 = it.fileRating0To100;
            track.effectiveRating0To100 = it.effectiveRating0To100;
        }
        arr.append(playlistTrackJson(it, serializeTrack(track)));
    }
    Playlist summary = pl;
    summary.itemCount = total;
    return {
        {QStringLiteral("revision"), static_cast<qint64>(m_playlistsRevision)},
        {QStringLiteral("playlist_basis"), playlistBasis(pl, items)},
        {QStringLiteral("playlist"), playlistSummaryToJson(summary, totalMs, /*isCore=*/false)},
        {QStringLiteral("total_count"), total},
        {QStringLiteral("offset"), start},
        {QStringLiteral("limit"), limit},
        {QStringLiteral("has_more"), end < total},
        {QStringLiteral("items"), arr},
    };
}

void RuntimeIpcV2::readPlaylistAlbums(const QJsonObject &args, bool create,
    std::function<void(const QVector<Track> &, std::optional<std::uint64_t>)> apply, IpcServer::Reply reject)
{
    using namespace Qt::StringLiterals;
    const auto current = [this, args, create] {
        return args.value(u"store_generation"_s) == QJsonValue(m_core.ipcStoreGeneration())
            && args.value(u"library_revision"_s).toInteger(-1) == static_cast<qint64>(m_libraryRevision)
            && (create || args.value(u"playlists_revision"_s).toInteger(-1) == static_cast<qint64>(m_playlistsRevision));
    };
    const auto keys = args.value(u"albums"_s).toArray();
    const auto artists = args.value(u"album_artists"_s).toArray();
    if (keys.isEmpty() || keys.size() != artists.size() || args.contains(u"paths"_s) || args.contains(u"tracks"_s)) {
        reject(makeError(u"Supply complete album selections"_s, u"invalid-request"_s));
        return;
    }
    const bool core = bool(m_core.m_selectedHistory);
    QStringList albums;
    QSet<QPair<QString, QString>> seen;
    for (qsizetype i = 0; i < keys.size(); ++i) {
        const auto key = keys.at(i).toString();
        const auto artist = artists.at(i).toString();
        const auto identity = qMakePair(key, core ? QString{} : artist);
        if (key.isEmpty() || key.contains(QChar::Null) || !artists.at(i).isString() || artist.contains(QChar::Null)
            || seen.contains(identity)) {
            reject(makeError(u"Invalid or duplicate album selection"_s, u"invalid-request"_s));
            return;
        }
        seen.insert(identity);
        albums.append(key);
    }
    if (!current()) {
        reject(makeError(u"Library or playlist changed. Select again."_s, u"stale-selection"_s));
        return;
    }
    auto *ctx = new QObject(this);
    auto finish = [ctx, current, apply, reject](Async::Result<LibraryReader::CatalogueRows> result) {
        ctx->deleteLater();
        if (!result.ok() || !result.value || result.value->tracks.isEmpty() || !current()) {
            reject(makeError(u"Album selection is incomplete or changed. Select again."_s, u"stale-selection"_s));
            return;
        }
        apply(result.value->tracks, result.value->frontier);
    };
    auto *reader = ensureLibraryReader();
    if (core) {
        LibraryReader::CatalogueQuery query;
        query.page = LibraryReader::CatalogueQuery::Page::PlaylistEditions;
        query.albums = albums;
        query.oneFilePerSlot = true;
        query.showPlaceholders = m_core.m_state->setting(u"scan.guessedPlaceholders"_s, u"0"_s) == u"1"_s;
        reader->localCatalogue(ctx, 1, std::move(query), std::move(finish));
        return;
    }
    reader->read(ctx, 1, [albums, artists](LibraryReader::Stores &stores) {
        LibraryReader::CatalogueRows rows;
        QHash<QPair<QString, QString>, QVector<Track>> groups;
        for (const auto &track : stores.library.allTracks(albums)) {
            if (track.path.isEmpty()) return LibraryReader::CatalogueRows{};
            groups[{track.albumTitle, track.albumArtistName}].append(track);
        }
        for (qsizetype i = 0; i < albums.size(); ++i) {
            const auto group = groups.constFind({albums.at(i), artists.at(i).toString()});
            if (group == groups.cend()) return LibraryReader::CatalogueRows{};
            rows.tracks += *group;
        }
        return rows;
    }, std::move(finish));
}

static bool corePlaylistPaths(const QJsonObject &args, QStringList &paths)
{
    const auto input = args.value(QStringLiteral("paths"));
    if (args.contains(QStringLiteral("tracks")) || (!input.isUndefined() && !input.isArray())) return false;
    for (const auto &value : input.toArray()) {
        const auto path = value.toString();
        if (path.isEmpty() || path.contains(QChar::Null)) return false;
        paths.push_back(path);
    }
    return true;
}

QJsonObject RuntimeIpcV2::handlePlaylistCreate(const QJsonObject &args)
{
    const QString name = args.value(QStringLiteral("name")).toString().trimmed();
    if (name.isEmpty()) {
        return makeError(QStringLiteral("playlist-create needs a non-empty \"name\""), QStringLiteral("invalid-request"));
    }
    const QString comment = args.value(QStringLiteral("comment")).toString();
    const bool editions = args.contains(QStringLiteral("albums")) || args.contains(QStringLiteral("album_artists"));
    if (editions && !m_core.m_selectedHistory) {
        if (!m_core.m_playlistDb) return makeError(QStringLiteral("Playlist store is unavailable"));
        auto permit = std::make_shared<bool>(true);
        auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply([permit] { *permit = false; }) : IpcServer::Reply{};
        if (!reply) {
            if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return {};
            return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
        }
        readPlaylistAlbums(args, true, [this, permit, name, comment, reply](const QVector<Track> &tracks, auto) {
            if (!*permit) return;
            auto &db = *m_core.m_playlistDb;
            QVector<PlaylistItem> items;
            for (const auto &track : tracks) items.append(playlistItemFromTrack(track));
            if (!db.beginBatch()) {
                reply(makeError(db.lastError()));
                return;
            }
            const auto id = db.createPlaylist(name, comment);
            if (!id || db.appendItems(id, items).size() != items.size() || !db.commitBatch()) {
                const auto error = db.lastError();
                db.rollbackBatch();
                reply(makeError(error));
                return;
            }
            notifyPlaylistsChanged();
            reply({{QStringLiteral("id"), id}, {QStringLiteral("name"), name}, {QStringLiteral("comment"), comment},
                   {QStringLiteral("added"), tracks.size()}, {QStringLiteral("is_core"), false}});
        }, reply);
        return {};
    }
    if (m_core.m_selectedHistory) {
        if (!m_core.m_catalogueOwner) return makeError(QStringLiteral("Playlist store is unavailable"));
        QStringList paths;
        if (!corePlaylistPaths(args, paths))
            return makeError(QStringLiteral("Invalid playlist paths"), QStringLiteral("invalid-request"));
        auto permit = std::make_shared<bool>(true);
        auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply([permit] { *permit = false; }) : IpcServer::Reply{};
        if (!reply) {
            if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return {};
            return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
        }
        auto sharedReply = std::make_shared<IpcServer::Reply>(std::move(reply));
        auto submitCreate = [this, name, comment, sharedReply, permit](const QVector<Track> &tracks, std::optional<std::uint64_t> frontier) mutable {
            using namespace muzaiten::domain;
            if (!*permit) return;
            CreatePlaylist cmd;
            cmd.name = name.toStdString();
            cmd.description = comment.toStdString();
            for (const Track &t : tracks) {
                cmd.occurrences.push_back(LocalCatalogue::playlistInput(playlistItemFromTrack(t)));
            }
            const auto cmdId = QUuid::createUuid().toString(QUuid::WithoutBraces).toStdString();
            const auto sent = m_core.m_catalogueOwner->submit(
                this, CoreCommand{cmdId, PlaylistCommand{std::move(cmd)}, frontier},
                [this, name, comment, sharedReply](CoreResult<CoreCommandOutcome> out) mutable {
                    if (!*sharedReply) return;
                    if (!out) {
                        (*sharedReply)(makeError(QString::fromStdString(out.error().detail)));
                        return;
                    }
                    notifyPlaylistsChanged();
                    (*sharedReply)({
                        {QStringLiteral("core_id"), QString::fromStdString(out->playlistId.value_or(""))},
                        {QStringLiteral("name"), name},
                        {QStringLiteral("comment"), comment},
                        {QStringLiteral("added"), static_cast<int>(out->occurrenceIds.size())},
                        {QStringLiteral("is_core"), true},
                    });
                });
            if (!sent && *sharedReply) (*sharedReply)(makeError(QString::fromStdString(sent.error().detail)));
        };
        if (editions) {
            readPlaylistAlbums(args, true, std::move(submitCreate), *sharedReply);
        } else if (paths.isEmpty()) {
            submitCreate({}, std::nullopt);
        } else {
            auto *ctx = new QObject(this);
            ensureLibraryReader()->localPlaylistFiles(
                ctx, 1, paths, LibraryReader::PlaylistLookup::Occurrences,
                [ctx, sharedReply, submitCreate = std::move(submitCreate)](auto res, auto frontier) mutable {
                    ctx->deleteLater();
                    if (!res.ok() || !res.value) (*sharedReply)(makeError(res.error.message));
                    else submitCreate(*res.value, frontier);
                });
        }
        return {};
    }

    QStringList paths;
    if (args.contains(QStringLiteral("paths")) && args.value(QStringLiteral("paths")).isArray()) {
        for (const auto &v : args.value(QStringLiteral("paths")).toArray()) {
            if (v.isString() && !v.toString().isEmpty()) paths.append(v.toString());
        }
    }

    if (m_core.m_playlistDb == nullptr) {
        return makeError(QStringLiteral("Playlist store is unavailable"));
    }
    const qint64 id = m_core.m_playlistDb->createPlaylist(name, comment);
    if (id == 0) {
        return makeError(m_core.m_playlistDb->lastError());
    }
    int added = 0;
    if (!paths.isEmpty()) {
        const QVector<Track> resolved = m_core.m_database ? m_core.m_database->tracksForPaths(paths) : QVector<Track>{};
        QVector<PlaylistItem> items;
        items.reserve(paths.size());
        for (qsizetype i = 0; i < paths.size(); ++i) {
            Track t = (i < resolved.size() && !resolved.at(i).path.isEmpty()) ? resolved.at(i) : Track{};
            if (t.path.isEmpty()) {
                t.path = QFileInfo(paths.at(i)).absoluteFilePath();
                t.title = QFileInfo(t.path).completeBaseName();
            }
            items.push_back(playlistItemFromTrack(t));
        }
        added = static_cast<int>(m_core.m_playlistDb->appendItems(id, items).size());
    }
    notifyPlaylistsChanged();
    return {
        {QStringLiteral("id"), id},
        {QStringLiteral("name"), name},
        {QStringLiteral("comment"), comment},
        {QStringLiteral("added"), added},
        {QStringLiteral("is_core"), false},
    };
}

QJsonObject RuntimeIpcV2::handlePlaylistRename(const QJsonObject &args)
{
    const qint64 id = args.value(QStringLiteral("id")).toInteger(0);
    const QString coreId = args.value(QStringLiteral("core_id")).toString();
    const QString name = args.value(QStringLiteral("name")).toString().trimmed();
    if (name.isEmpty()) {
        return makeError(QStringLiteral("playlist-rename needs a non-empty \"name\""), QStringLiteral("invalid-request"));
    }
    if (args.contains(QStringLiteral("comment")) && args.value(QStringLiteral("truncated")).toBool(false)) {
        return makeError(QStringLiteral("Refusing to overwrite a comment from a truncated copy"),
                         QStringLiteral("truncated-comment"));
    }

    if (m_core.m_selectedHistory && m_core.m_catalogueOwner) {
        if (coreId.isEmpty()) {
            return makeError(QStringLiteral("playlist-rename in Core mode requires \"core_id\""),
                             QStringLiteral("invalid-request"));
        }
        auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
        if (!reply) {
            if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return {};
            return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
        }
        using namespace muzaiten::domain;
        UpdatePlaylist cmd;
        cmd.playlist = coreId.toStdString();
        cmd.name = name.toStdString();
        if (args.contains(QStringLiteral("comment"))) {
            cmd.description = args.value(QStringLiteral("comment")).toString().toStdString();
        }
        const auto cmdId = QUuid::createUuid().toString(QUuid::WithoutBraces).toStdString();
        auto sharedReply = std::make_shared<IpcServer::Reply>(std::move(reply));
        const auto sent = m_core.m_catalogueOwner->submit(
            this, CoreCommand{cmdId, PlaylistCommand{std::move(cmd)}, {}},
            [this, coreId, name, sharedReply](CoreResult<CoreCommandOutcome> out) mutable {
                if (!*sharedReply) return;
                if (!out) {
                    (*sharedReply)(makeError(QString::fromStdString(out.error().detail)));
                    return;
                }
                notifyPlaylistsChanged();
                (*sharedReply)({
                    {QStringLiteral("core_id"), coreId},
                    {QStringLiteral("name"), name},
                    {QStringLiteral("renamed"), true},
                });
            });
        if (!sent && *sharedReply) (*sharedReply)(makeError(QString::fromStdString(sent.error().detail)));
        return {};
    }

    if (m_core.m_playlistDb == nullptr || id <= 0) {
        return makeError(QStringLiteral("playlist-rename requires a valid \"id\""), QStringLiteral("invalid-request"));
    }
    if (!m_core.m_playlistDb->renamePlaylist(id, name)) {
        return makeError(m_core.m_playlistDb->lastError());
    }
    if (args.contains(QStringLiteral("comment"))) {
        m_core.m_playlistDb->setPlaylistComment(id, args.value(QStringLiteral("comment")).toString());
    }
    notifyPlaylistsChanged();
    return {
        {QStringLiteral("id"), id},
        {QStringLiteral("name"), name},
        {QStringLiteral("renamed"), true},
    };
}

QJsonObject RuntimeIpcV2::handlePlaylistDelete(const QJsonObject &args)
{
    const qint64 id = args.value(QStringLiteral("id")).toInteger(0);
    const QString coreId = args.value(QStringLiteral("core_id")).toString();

    if (m_core.m_selectedHistory && m_core.m_catalogueOwner) {
        if (coreId.isEmpty()) {
            return makeError(QStringLiteral("playlist-delete in Core mode requires \"core_id\""),
                             QStringLiteral("invalid-request"));
        }
        auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
        if (!reply) {
            if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return {};
            return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
        }
        using namespace muzaiten::domain;
        UpdatePlaylist cmd;
        cmd.playlist = coreId.toStdString();
        cmd.retire = true;
        const auto cmdId = QUuid::createUuid().toString(QUuid::WithoutBraces).toStdString();
        auto sharedReply = std::make_shared<IpcServer::Reply>(std::move(reply));
        const auto sent = m_core.m_catalogueOwner->submit(
            this, CoreCommand{cmdId, PlaylistCommand{std::move(cmd)}, {}},
            [this, coreId, sharedReply](CoreResult<CoreCommandOutcome> out) mutable {
                if (!*sharedReply) return;
                if (!out) {
                    (*sharedReply)(makeError(QString::fromStdString(out.error().detail)));
                    return;
                }
                notifyPlaylistsChanged();
                (*sharedReply)({
                    {QStringLiteral("core_id"), coreId},
                    {QStringLiteral("deleted"), true},
                });
            });
        if (!sent && *sharedReply) (*sharedReply)(makeError(QString::fromStdString(sent.error().detail)));
        return {};
    }

    if (m_core.m_playlistDb == nullptr || id <= 0) {
        return makeError(QStringLiteral("playlist-delete requires a valid \"id\""), QStringLiteral("invalid-request"));
    }
    if (!m_core.m_playlistDb->deletePlaylist(id)) {
        return makeError(m_core.m_playlistDb->lastError());
    }
    notifyPlaylistsChanged();
    return {
        {QStringLiteral("id"), id},
        {QStringLiteral("deleted"), true},
    };
}

QJsonObject RuntimeIpcV2::handlePlaylistEdit(const QString &command, const QJsonObject &args, const QString &actor)
{
    using namespace muzaiten::domain;
    enum class Action { Add, Remove, Reorder, Match, Comment, Resolve, Missing, Dedupe, Undo, Redo, Export };
    static const QHash<QString, Action> actions{
        {QStringLiteral("playlist-add-items"), Action::Add},
        {QStringLiteral("playlist-remove-items"), Action::Remove},
        {QStringLiteral("playlist-reorder-items"), Action::Reorder},
        {QStringLiteral("playlist-move-items"), Action::Reorder},
        {QStringLiteral("playlist-insert-items"), Action::Add},
        {QStringLiteral("playlist-edit-match"), Action::Match},
        {QStringLiteral("playlist-edit-comment"), Action::Comment},
        {QStringLiteral("playlist-resolve-multi-matches"), Action::Resolve},
        {QStringLiteral("playlist-remove-missing"), Action::Missing},
        {QStringLiteral("playlist-remove-duplicates"), Action::Dedupe},
        {QStringLiteral("playlist-undo"), Action::Undo},
        {QStringLiteral("playlist-redo"), Action::Redo},
        {QStringLiteral("playlist-export"), Action::Export},
    };
    const auto action = actions.value(command);
    const auto id = args.value(QStringLiteral("id")).toInteger();
    const auto coreId = args.value(QStringLiteral("core_id")).toString();
    const bool core = bool(m_core.m_selectedHistory);
    if ((core && !m_core.m_catalogueOwner) || (!core && !m_core.m_playlistDb))
        return makeError(QStringLiteral("Playlist store is unavailable"));
    if (id <= 0 && (!core || coreId.isEmpty()))
        return makeError(QStringLiteral("A playlist id is required"), QStringLiteral("invalid-request"));

    const auto itemId = args.value(QStringLiteral("item_id")).toInteger(-1);
    const auto occurrence = args.value(QStringLiteral("occurrence_id")).toString();
    const auto index = args.value(QStringLiteral("index")).toInteger(-1);
    const auto path = args.value(QStringLiteral("path")).toString();
    const bool clear = args.value(QStringLiteral("clear")).toBool();
    const auto comment = args.value(QStringLiteral("comment"));
    const bool hasItem = args.contains(QStringLiteral("item_id")) || args.contains(QStringLiteral("occurrence_id"))
        || args.contains(QStringLiteral("index"));
    if ((action == Action::Match && (!hasItem || clear == !path.isEmpty()))
        || (action == Action::Comment && !comment.isString()))
        return makeError(QStringLiteral("Supply an item and a replacement or clear flag, or a comment to edit"), QStringLiteral("invalid-request"));
    if (action == Action::Comment && args.value(QStringLiteral("truncated")).toBool(false))
        return makeError(QStringLiteral("Refusing to overwrite a comment from a truncated copy"),
                         QStringLiteral("truncated-comment"));

    const bool editions = action == Action::Add
        && (args.contains(QStringLiteral("albums")) || args.contains(QStringLiteral("album_artists")));
    using namespace Qt::StringLiterals;
    const bool insert = command == u"playlist-insert-items"_s;
    const bool guarded = insert || command == u"playlist-move-items"_s;
    const auto anchorKey = core ? u"after_occurrence_id"_s : u"after_item_id"_s;
    const auto otherAnchor = core ? u"after_item_id"_s : u"after_occurrence_id"_s;
    if (args.contains(otherAnchor) || args.contains(anchorKey) != insert ||
        (guarded && (editions || hasItem || core != !coreId.isEmpty() ||
                     args.contains(core ? u"item_ids"_s : u"occurrence_ids"_s))))
        return makeError(u"Invalid playlist edit target"_s, u"invalid-request"_s);
    const auto current = [this, args, guarded] {
        const auto revision = static_cast<qint64>(m_playlistsRevision);
        return ((!guarded && !args.contains(u"expected_playlist_revision"_s)) ||
                args.value(u"expected_playlist_revision"_s).toInteger(-1) == revision)
            && (!args.contains(u"revision"_s) || args.value(u"revision"_s).toInteger(-1) == revision)
            && ((!guarded && !args.contains(u"store_generation"_s)) ||
                args.value(u"store_generation"_s) == QJsonValue(m_core.ipcStoreGeneration()));
    };
    if (editions && (id <= 0 || core != !coreId.isEmpty()))
        return makeError(QStringLiteral("Invalid playlist selection"), QStringLiteral("invalid-request"));
    auto permit = std::make_shared<bool>(true);
    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply([permit] { *permit = false; }) : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return {};
        return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
    }
    auto edit = [=, this](PlaylistUndoState before, std::optional<std::uint64_t> frontier) mutable {
        const auto &playlist = before.playlist;
        if (!*permit || !current() || ((editions || (guarded && args.contains(u"id"_s))) && playlist.id != id)
            || ((guarded || args.contains(u"playlist_basis"_s))
                && args.value(u"playlist_basis"_s).toString() != playlistBasis(playlist, before.items))) {
            reply(makeError(QStringLiteral("Playlist changed"), QStringLiteral("stale-playlist")));
            return;
        }
        const QString key = core ? playlist.coreId : QString::number(playlist.id);
        if (action == Action::Export) {
            auto format = args.value(QStringLiteral("format")).toString().toLower();
            if (format.isEmpty()) format = QFileInfo(path).suffix().toLower();
            if (!QDir::isAbsolutePath(path) || path.contains(QChar::Null)
                || (format != QLatin1String("csv") && format != QLatin1String("m3u8"))) {
                reply(makeError(QStringLiteral("Choose an absolute path and CSV or M3U8"), QStringLiteral("invalid-request")));
                return;
            }
            const auto encoding = format == QLatin1String("csv") ? PlaylistExport::Format::Csv : PlaylistExport::Format::M3u8;
            auto *watcher = new QFutureWatcher<QString>(this);
            connect(watcher, &QFutureWatcher<QString>::finished, this, [watcher, reply] {
                const auto error = watcher->result();
                watcher->deleteLater();
                reply(error.isEmpty() ? QJsonObject{{QStringLiteral("written"), true}} : makeError(error));
            });
            watcher->setFuture(QtConcurrent::run([path, items = std::move(before.items), encoding] {
                return PlaylistExport::write(path, items, encoding);
            }));
            return;
        }

        if (m_playlistEditsPending.contains(key)) {
            reply(makeError(QStringLiteral("Another edit to this playlist is in progress"), QStringLiteral("busy")));
            return;
        }
        const auto target = std::ranges::find_if(before.items, [&](const auto &item) {
            if (!occurrence.isEmpty()) return occurrence == item.occurrenceId;
            if (itemId > 0) return itemId == item.id;
            return index == item.ordinal;
        });
        if (hasItem && target == before.items.end()) {
            reply(makeError(QStringLiteral("Playlist item not found"), QStringLiteral("not-found")));
            return;
        }
        const auto targetIndex = target - before.items.begin();
        qsizetype insertion = before.items.size();
        if (insert) {
            const auto anchor = args.value(anchorKey);
            if (before.items.isEmpty()) {
                if (!anchor.isNull()) {
                    reply(makeError(u"Playlist anchor is unavailable"_s, u"stale-playlist"_s));
                    return;
                }
            } else {
                qsizetype matches = 0;
                for (qsizetype i = 0; i < before.items.size(); ++i) {
                    const auto &item = before.items.at(i);
                    if (core ? (!item.occurrenceId.isEmpty() && anchor == QJsonValue(item.occurrenceId))
                             : (item.id > 0 && anchor == QJsonValue(item.id))) {
                        insertion = i + 1;
                        ++matches;
                    }
                }
                if (matches != 1) {
                    reply(makeError(u"Playlist anchor is unavailable"_s, u"stale-playlist"_s));
                    return;
                }
            }
        }
        QStringList paths;
        QVector<Track> legacyAdd;
        if (action == Action::Add && !editions) {
            if (core) {
                if (!corePlaylistPaths(args, paths)) {
                    reply(makeError(QStringLiteral("Invalid playlist paths"), QStringLiteral("invalid-request")));
                    return;
                }
            } else {
                QString error;
                if (insert) {
                    QStringList requested;
                    if (!corePlaylistPaths(args, requested) || requested.isEmpty() ||
                        !parseTracksOrPathsArg(args, legacyAdd, error) || legacyAdd.size() != requested.size()) {
                        reply(makeError(u"Playlist tracks are unavailable"_s, u"not-found"_s));
                        return;
                    }
                    for (qsizetype i = 0; i < requested.size(); ++i) {
                        const QFileInfo file(requested.at(i));
                        if (!file.isAbsolute() || !file.isFile() || !file.isReadable() ||
                            legacyAdd.at(i).path != requested.at(i)) {
                            reply(makeError(u"Playlist track is unavailable"_s, u"not-found"_s));
                            return;
                        }
                    }
                } else if (!parseTracksOrPathsArg(args, legacyAdd, error)) {
                    reply(makeError(error));
                    return;
                }
            }
            if (paths.isEmpty() && legacyAdd.isEmpty()) {
                reply(makeError(QStringLiteral("No playlist tracks supplied"), QStringLiteral("invalid-request")));
                return;
            }
        } else if (action == Action::Match && !clear) {
            paths.push_back(path);
        } else if (action == Action::Resolve) {
            for (const auto &item : before.items)
                if (item.status == PlaylistItemStatus::MultiMatch && !item.candidatePaths.isEmpty())
                    paths.push_back(item.candidatePaths.first());
        }

        m_playlistEditsPending.insert(key);
        auto finish = [this, key, reply](const QJsonObject &response) {
            m_playlistEditsPending.remove(key);
            reply(response);
        };
        auto apply = [=, this, before = std::move(before)](const QVector<Track> &tracks) mutable {
            if (!*permit || !current()) {
                finish(makeError(u"Playlist changed"_s, u"stale-playlist"_s));
                return;
            }
            const auto &pl = before.playlist;
            const auto nativeId = pl.coreId.toStdString();
            const auto legacyId = pl.id;
            QHash<QString, Track> found;
            if (action == Action::Match || action == Action::Resolve) {
                for (const auto &track : tracks)
                    if (!track.path.isEmpty()) found.insert(track.path, track);
            }
            PlaylistUndoState after = before;
            QJsonObject response = core ? QJsonObject{{QStringLiteral("core_id"), pl.coreId}}
                                        : QJsonObject{{QStringLiteral("id"), legacyId}};
            const bool undo = action == Action::Undo;
            const bool redo = action == Action::Redo;
            const auto order = [](const PlaylistUndoState &state) {
                std::vector<std::string> ids;
                for (const auto &item : state.items) ids.push_back(item.occurrenceId.toStdString());
                return ids;
            };
            const auto sameMatch = [](const PlaylistItem &a, const PlaylistItem &b) {
                return a.trackPath == b.trackPath && a.recordingId == b.recordingId && a.boundSourceId == b.boundSourceId
                    && a.status == b.status && a.candidatePaths == b.candidatePaths && a.titleSnapshot == b.titleSnapshot
                    && a.artistSnapshot == b.artistSnapshot && a.albumSnapshot == b.albumSnapshot
                    && a.durationMs == b.durationMs;
            };
            const auto sameItems = [&](const PlaylistUndoState &a, const PlaylistUndoState &b) {
                if (a.items.size() != b.items.size() || a.playlist.comment != b.playlist.comment) return false;
                for (qsizetype i = 0; i < a.items.size(); ++i) {
                    const auto &x = a.items.at(i);
                    const auto &y = b.items.at(i);
                    if (x.id != y.id || x.occurrenceId != y.occurrenceId || x.comment != y.comment || !sameMatch(x, y))
                        return false;
                }
                return true;
            };
            std::optional<PlaylistCommand> operation;
            if (undo || redo) {
                const auto history = m_playlistHistory.constFind({key, actor});
                if (history == m_playlistHistory.cend() || (undo ? history->undo : history->redo).isEmpty()) {
                    finish(makeError(undo ? QStringLiteral("Nothing to undo") : QStringLiteral("Nothing to redo"), QStringLiteral("empty-history")));
                    return;
                }
                const auto &entry = (undo ? history->undo : history->redo).last();
                const auto &expected = undo ? entry.after : entry.before;
                const auto &desired = undo ? entry.before : entry.after;
                const bool coreStructural = core && order(entry.before) != order(entry.after);
                if (coreStructural ? order(before) != order(expected) : !sameItems(before, expected)) {
                    finish(makeError(QStringLiteral("Playlist changed since this edit"), QStringLiteral("stale-playlist")));
                    return;
                }
                after = desired;
                if (coreStructural) operation = PlaylistCommand{RestorePlaylistOccurrences{nativeId, order(after)}};
            } else if (action == Action::Add) {
                AppendPlaylistOccurrences append{nativeId, {}};
                const auto &added = tracks;
                if (added.isEmpty()) {
                    finish(makeError(QStringLiteral("No valid library tracks found for supplied paths")));
                    return;
                }
                if (core && insert) append.afterOccurrence = args.value(anchorKey).toString().toStdString();
                after.items.reserve(before.items.size() + added.size());
                for (const auto &track : added) {
                    auto item = playlistItemFromTrack(track);
                    if (core) append.occurrences.push_back(LocalCatalogue::playlistInput(item));
                    after.items.push_back(std::move(item));
                }
                if (insertion < before.items.size())
                    std::rotate(after.items.begin() + insertion, after.items.begin() + before.items.size(), after.items.end());
                if (core) operation = PlaylistCommand{std::move(append)};
                response.insert(QStringLiteral("added"), added.size());
            } else if (action == Action::Match) {
                if (!clear && !found.contains(path)) {
                    finish(makeError(QStringLiteral("Replacement track is unavailable"), QStringLiteral("not-found")));
                    return;
                }
                assignPlaylistMatch(after.items[targetIndex], found.value(path),
                    clear ? PlaylistItemStatus::Pending : PlaylistItemStatus::Matched);
                response.insert(QStringLiteral("updated"), 1);
            } else if (action == Action::Comment) {
                if (hasItem) after.items[targetIndex].comment = comment.toString();
                else after.playlist.comment = comment.toString();
                response.insert(QStringLiteral("updated"), 1);
            } else if (action == Action::Resolve) {
                int resolved = 0;
                for (auto &item : after.items) {
                    const auto chosen = found.constFind(item.candidatePaths.value(0));
                    if (item.status == PlaylistItemStatus::MultiMatch && chosen != found.cend()) {
                        assignPlaylistMatch(item, *chosen, PlaylistItemStatus::Approximate);
                        ++resolved;
                    }
                }
                response.insert(QStringLiteral("resolved"), resolved);
            } else {
                const auto requested = args.value(core ? QStringLiteral("occurrence_ids") : QStringLiteral("item_ids")).toArray();
                const auto identity = [&](const PlaylistItem &item) {
                    return core ? item.occurrenceId : QString::number(item.id);
                };
                QHash<QString, PlaylistItem> byId;
                for (const auto &item : before.items) byId.insert(identity(item), item);
                QSet<QString> selected;
                QVector<PlaylistItem> reordered;
                if (action == Action::Reorder || action == Action::Remove) {
                    for (const auto &value : requested) {
                        const auto itemKey = core ? value.toString() : QString::number(value.toInteger());
                        if (selected.contains(itemKey) || !byId.contains(itemKey)) {
                            finish(makeError(QStringLiteral("Invalid playlist item order or selection"), QStringLiteral("invalid-request")));
                            return;
                        }
                        selected.insert(itemKey);
                        if (action == Action::Reorder) reordered.push_back(byId.value(itemKey));
                    }
                    if (selected.isEmpty() || (action == Action::Reorder && selected.size() != before.items.size())) {
                        finish(makeError(QStringLiteral("Supply a valid playlist item selection or full order"), QStringLiteral("invalid-request")));
                        return;
                    }
                }
                if (action == Action::Reorder) {
                    after.items = std::move(reordered);
                    if (core) operation = PlaylistCommand{ReorderPlaylistOccurrences{nativeId, order(after)}};
                    response.insert(QStringLiteral("reordered"), true);
                } else {
                    QSet<QString> seen;
                    std::vector<std::string> removed;
                    after.items.removeIf([&](const auto &item) {
                        bool remove = false;
                        if (action == Action::Remove) {
                            remove = selected.contains(identity(item));
                        } else if (action == Action::Missing) {
                            remove = item.status == PlaylistItemStatus::Missing;
                        } else {
                            const auto duplicateKey = !item.recordingId.isEmpty()
                                ? QStringLiteral("rec:") + item.recordingId
                                : !item.trackPath.isEmpty() ? QStringLiteral("path:") + item.trackPath
                                  : QStringLiteral("meta:") + item.titleSnapshot + QLatin1Char('|') + item.artistSnapshot;
                            remove = seen.contains(duplicateKey);
                            seen.insert(duplicateKey);
                        }
                        if (remove) removed.push_back(item.occurrenceId.toStdString());
                        return remove;
                    });
                    response.insert(QStringLiteral("removed"), static_cast<qint64>(removed.size()));
                    if (core && !removed.empty()) operation = PlaylistCommand{RemovePlaylistOccurrences{nativeId, std::move(removed)}};
                }
            }
            if (sameItems(before, after)) {
                finish(response);
                return;
            }

            auto record = [this, key, actor, undo, redo](PlaylistUndoState oldState, PlaylistUndoState newState) {
                auto &history = m_playlistHistory[{key, actor}];
                if (undo) history.redo.push_back(history.undo.takeLast());
                else if (redo) history.undo.push_back(history.redo.takeLast());
                else {
                    history.redo.clear();
                    history.undo.push_back({std::move(oldState), std::move(newState)});
                }
                constexpr int historyLimit = 50;
                if (history.undo.size() > historyLimit) history.undo.removeFirst();
                if (history.redo.size() > historyLimit) history.redo.removeFirst();
            };
            if (undo || redo) response.insert(undo ? QStringLiteral("undone") : QStringLiteral("redone"), true);
            if (core) {
                if (!operation && before.playlist.comment != after.playlist.comment) {
                    operation = PlaylistCommand{UpdatePlaylist{nativeId, {}, after.playlist.comment.toStdString(), false}};
                }
                if (!operation) {
                    UpdatePlaylistOccurrences updates{nativeId, {}};
                    for (qsizetype i = 0; i < before.items.size(); ++i) {
                        const auto &old = before.items.at(i);
                        auto &item = after.items[i];
                        const bool replace = !sameMatch(old, item);
                        if (!replace && old.comment == item.comment) continue;
                        auto input = replace ? reviewedPlaylistInput(item, !undo && !redo)
                                             : LocalCatalogue::playlistInput(item);
                        if (replace && (undo || redo)) input.privateMetadata->clearExtensionOrigin = true;
                        if (replace) item.coreBody = QByteArray(reinterpret_cast<const char *>(input.body.data()),
                                                               static_cast<qsizetype>(input.body.size()));
                        updates.updates.push_back({nativeId, item.occurrenceId.toStdString(), std::move(input)});
                    }
                    operation = PlaylistCommand{std::move(updates)};
                }
                const auto sent = m_core.m_catalogueOwner->submit(
                    this, CoreCommand{QUuid::createUuid().toString(QUuid::WithoutBraces).toStdString(),
                        std::move(*operation), frontier},
                    [=, this, before = std::move(before), after = std::move(after)](CoreResult<CoreCommandOutcome> outcome) mutable {
                        if (!outcome) {
                            finish(makeError(QString::fromStdString(outcome.error().detail)));
                            return;
                        }
                        if (action == Action::Add) {
                            QJsonArray ids;
                            qsizetype row = insertion;
                            for (const auto &value : outcome->occurrenceIds) {
                                if (row < after.items.size()) after.items[row++].occurrenceId = QString::fromStdString(value);
                                ids.append(QString::fromStdString(value));
                            }
                            response.insert(QStringLiteral("occurrence_ids"), ids);
                        }
                        record(std::move(before), std::move(after));
                        notifyPlaylistsChanged();
                        finish(response);
                    });
                if (!sent) finish(makeError(QString::fromStdString(sent.error().detail)));
                return;
            }

            auto &db = *m_core.m_playlistDb;
            if (!db.beginBatch()) {
                finish(makeError(db.lastError()));
                return;
            }
            if (!sameItems(before, {db.playlist(legacyId), db.items(legacyId)})) {
                db.rollbackBatch();
                finish(makeError(QStringLiteral("Playlist changed during the edit"), QStringLiteral("stale-playlist")));
                return;
            }
            QHash<qint64, PlaylistItem> oldItems;
            for (const auto &item : before.items) oldItems.insert(item.id, item);
            bool ok = true;
            QVector<qint64> desired;
            QJsonArray added;
            for (auto &item : after.items) {
                const auto old = oldItems.constFind(item.id);
                if (old == oldItems.cend()) {
                    const auto rows = db.appendItemsWithRows(legacyId, {item}, item.id > 0);
                    if (rows.isEmpty()) { ok = false; break; }
                    item = rows.first();
                    added.append(item.id);
                } else {
                    if ((!sameMatch(item, *old) || item.comment != old->comment) && !db.updateItem(item)) {
                        ok = false;
                        break;
                    }
                    oldItems.remove(item.id);
                }
                desired.push_back(item.id);
            }
            for (const auto &old : std::as_const(oldItems))
                if (ok) ok = db.removeItem(old.id);
            if (ok && before.playlist.comment != after.playlist.comment)
                ok = db.setPlaylistComment(legacyId, after.playlist.comment);
            if (ok) ok = db.reorderItems(legacyId, desired) && db.commitBatch();
            if (!ok) {
                const auto error = db.lastError();
                db.rollbackBatch();
                finish(makeError(error.isEmpty() ? QStringLiteral("Playlist edit failed") : error));
                return;
            }
            if (action == Action::Add) response.insert(QStringLiteral("item_ids"), added);
            record(std::move(before), std::move(after));
            notifyPlaylistsChanged();
            finish(response);
        };

        if (editions) {
            readPlaylistAlbums(args, false, [apply = std::move(apply), finish, permit, frontier]
                (const QVector<Track> &tracks, auto readFrontier) mutable {
                if (!*permit || frontier != readFrontier) {
                    finish(makeError(QStringLiteral("Playlist changed"), QStringLiteral("stale-playlist")));
                    return;
                }
                apply(tracks);
            }, finish);
        } else if (core && !paths.isEmpty()) {
            auto *ctx = new QObject(this);
            const auto lookup = action == Action::Add ? LibraryReader::PlaylistLookup::Occurrences
                                                      : LibraryReader::PlaylistLookup::Candidates;
            ensureLibraryReader()->localPlaylistFiles(ctx, 1, paths, lookup,
                [ctx, finish, apply = std::move(apply)](auto result, auto) mutable {
                    ctx->deleteLater();
                    if (!result.ok() || !result.value) finish(makeError(result.error.message));
                    else apply(*result.value);
                });
        } else {
            if (!paths.isEmpty() && m_core.m_database) legacyAdd = m_core.m_database->tracksForPaths(paths);
            apply(legacyAdd);
        }
    };

    if (core) {
        auto *ctx = new QObject(this);
        ensureLibraryReader()->corePlaylists(ctx, 1, coreId.isEmpty() ? std::nullopt : std::optional(coreId), true,
            [ctx, coreId, id, reply, edit = std::move(edit)](Async::Result<LibraryReader::PlaylistSnapshot> result) mutable {
                ctx->deleteLater();
                if (!result.ok() || !result.value) {
                    reply(makeError(result.error.message));
                    return;
                }
                const auto &playlists = result.value->playlists;
                const auto found = std::ranges::find_if(playlists, [&](const Playlist &item) {
                    return coreId.isEmpty() ? item.id == id : item.coreId == coreId;
                });
                if (found == playlists.end()) {
                    reply(makeError(QStringLiteral("Playlist not found"), QStringLiteral("not-found")));
                    return;
                }
                edit({*found, result.value->items.value(found->id)}, result.value->frontier);
            });
    } else {
        const auto playlist = m_core.m_playlistDb->playlist(id);
        if (playlist.id <= 0) reply(makeError(QStringLiteral("Playlist not found"), QStringLiteral("not-found")));
        else edit({playlist, m_core.m_playlistDb->items(id)}, std::nullopt);
    }
    return {};
}

QJsonObject RuntimeIpcV2::handlePlaylistPlayOrEnqueue(const QJsonObject &args, bool play, const QString &effectiveActor)
{
    const qint64 id = args.value(QStringLiteral("id")).toInteger(0);
    const QString coreId = args.value(QStringLiteral("core_id")).toString();
    const bool activateRow = play && args.contains(QStringLiteral("index"));
    const int ordinal = args.value(QStringLiteral("index")).toInt(-1);
    if (activateRow && ordinal < 0) {
        return makeError(QStringLiteral("Invalid playlist row"), QStringLiteral("invalid-request"));
    }
    const bool playNext = args.value(QStringLiteral("play_next")).toBool(false);
    AppCore::PlayIntent playIntent = AppCore::PlayIntent::Default;
    if (args.contains(QStringLiteral("placement"))) {
        if (!args.value(QStringLiteral("placement")).isString()) {
            return makeError(QStringLiteral("placement must be \"default\", \"append\", or \"replace\""),
                             QStringLiteral("invalid-request"));
        }
        const auto parsed = AppCore::parsePlayIntent(args.value(QStringLiteral("placement")).toString());
        if (!parsed) {
            return makeError(QStringLiteral("placement must be \"default\", \"append\", or \"replace\""),
                             QStringLiteral("invalid-request"));
        }
        playIntent = *parsed;
    }
    if (id <= 0 && coreId.isEmpty()) {
        return makeError(QStringLiteral("Playlist command requires \"id\" or \"core_id\""), QStringLiteral("invalid-request"));
    }

    auto applyTracks = [this, play, activateRow, playNext, playIntent, effectiveActor](
                           const Playlist &pl, QVector<Track> tracks, int startIndex) -> QJsonObject {
        if (activateRow && startIndex < 0) {
            return makeError(QStringLiteral("This playlist item is missing or unresolved"),
                             QStringLiteral("unplayable-playlist-item"));
        }
        if (tracks.isEmpty()) {
            return makeError(QStringLiteral("Playlist has no playable tracks"), QStringLiteral("empty-playlist"));
        }
        m_core.hydrateExtensionTracks(tracks);
        if (play) {
            const auto placement = m_core.resolvePlayPlacement(
                AppCore::PlayItemClass::Collection, playIntent, /*singleTrack=*/false);
            if (placement == AppCore::QueuePlacement::Replace) {
                const auto links = projectPlaylistRows(tracks);
                QJsonObject receipt = m_core.submitQueueTracks(
                    tracks, AppCore::QueuePlacement::Replace, true, activateRow ? startIndex : 0, effectiveActor);
                if (!receipt.contains(QStringLiteral("error")) && m_core.m_queueSession != nullptr) {
                    m_core.m_queueSession->setQueueIdentity(
                        QUuid::createUuid().toString(QUuid::WithoutBraces),
                        QStringLiteral("playlist"), pl.id, pl.name, pl.coreId);
                    m_core.m_queueSession->setPlaylistLinks(links);
                    m_core.m_queueSession->setBasePlaylistTracks(
                        m_core.m_player != nullptr ? m_core.m_player->queue() : tracks);
                    receipt.insert(QStringLiteral("status"), m_core.ipcStatus());
                }
                return receipt;
            }
            for (Track &track : tracks) {
                track.queueOccurrenceId.clear();
            }
            if (m_core.m_queueSession != nullptr) {
                if (!m_core.m_queueSession->hasObservedLink()) m_core.m_queueSession->markQueueAsSpontaneous();
                m_core.m_queueSession->setPlaylistMirrorSuppressed(true);
            }
            QJsonObject receipt = m_core.submitQueueTracks(
                tracks, placement, true, activateRow ? startIndex : 0, effectiveActor);
            if (m_core.m_queueSession != nullptr) {
                m_core.m_queueSession->setPlaylistMirrorSuppressed(false);
            }
            return receipt;
        }
        return m_core.submitQueueTracks(
            tracks, playNext ? AppCore::QueuePlacement::Next : AppCore::QueuePlacement::Append,
            false, 0, effectiveActor);
    };

    auto appendPlayable = [ordinal, play](const PlaylistItem &item, Track track, QVector<Track> &tracks, int &startIndex) {
        if (track.path.isEmpty()
            || (item.status != PlaylistItemStatus::Matched && item.status != PlaylistItemStatus::Approximate)) return;
        if (item.ordinal == ordinal) startIndex = static_cast<int>(tracks.size());
        if (play) track.queueOccurrenceId = item.occurrenceId.isEmpty() ? QString::number(item.id) : item.occurrenceId;
        tracks.push_back(std::move(track));
    };

    if (m_core.m_selectedHistory) {
        auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
        if (!reply) {
            if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return {};
            return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
        }
        const std::optional<QString> targetCore = coreId.isEmpty() ? std::nullopt : std::optional<QString>(coreId);
        auto *ctx = new QObject(this);
        ensureLibraryReader()->corePlaylists(
            ctx, 1, targetCore, /*includeItems=*/true,
            [ctx, id, coreId, appendPlayable, applyTracks = std::move(applyTracks), reply = std::move(reply)](
                Async::Result<LibraryReader::PlaylistSnapshot> res) mutable {
                ctx->deleteLater();
                if (!res.ok() || !res.value) {
                    reply(makeError(res.error.message.isEmpty() ? QStringLiteral("Playlist read failed") : res.error.message));
                    return;
                }
                const Playlist *found = nullptr;
                for (const Playlist &pl : res.value->playlists) {
                    if ((!coreId.isEmpty() && pl.coreId == coreId) || (id > 0 && pl.id == id)) {
                        found = &pl;
                        break;
                    }
                }
                if (!found) {
                    reply(makeError(QStringLiteral("Playlist not found"), QStringLiteral("not-found")));
                    return;
                }
                QVector<Track> tracks;
                int startIndex = -1;
                for (const PlaylistItem &it : res.value->items.value(found->id)) {
                    appendPlayable(it, res.value->tracks.value(it.occurrenceId), tracks, startIndex);
                }
                reply(applyTracks(*found, std::move(tracks), startIndex));
            });
        return {};
    }

    if (m_core.m_playlistDb == nullptr) return makeError(QStringLiteral("Playlist store is unavailable"));
    const Playlist pl = m_core.m_playlistDb->playlist(id);
    if (pl.id == 0) return makeError(QStringLiteral("Playlist not found"), QStringLiteral("not-found"));
    const QVector<PlaylistItem> items = m_core.m_playlistDb->items(id);
    QStringList paths;
    paths.reserve(items.size());
    for (const PlaylistItem &it : items) {
        paths.push_back(it.trackPath);
    }
    const QVector<Track> resolved = m_core.m_database ? m_core.m_database->tracksForPaths(paths) : QVector<Track>{};
    QVector<Track> playable;
    int startIndex = -1;
    for (qsizetype i = 0; i < items.size(); ++i) {
        Track t = (i < resolved.size() && !resolved.at(i).path.isEmpty()) ? resolved.at(i) : Track{};
        if (t.path.isEmpty() && QFileInfo::exists(paths.at(i))) {
            t.path = paths.at(i);
            t.title = QFileInfo(t.path).completeBaseName();
        }
        appendPlayable(items.at(i), std::move(t), playable, startIndex);
    }
    return applyTracks(pl, std::move(playable), startIndex);
}

QJsonObject RuntimeIpcV2::handlePlaylistImportFile(const QJsonObject &args)
{
    const QString path = args.value(QStringLiteral("path")).toString().trimmed();
    const QString text = args.value(QStringLiteral("text")).toString();
    const QString url = args.value(QStringLiteral("url")).toString().trimmed();
    const QString name = args.value(QStringLiteral("name")).toString().trimmed();
    const QString token = args.value(QStringLiteral("preview_token")).toString();
    const bool dryRun = args.value(QStringLiteral("dry_run")).toBool();
    const bool exactOnly = args.value(QStringLiteral("exact_only")).toBool();
    const auto overridesValue = args.value(QStringLiteral("overrides"));
    if (args.contains(QStringLiteral("overrides")) && (!overridesValue.isArray() || dryRun))
        return makeError(QStringLiteral("Overrides require an import commit"), QStringLiteral("invalid-request"));
    const QJsonArray overrides = overridesValue.toArray();
    if (token.isEmpty()
        && (int(!path.isEmpty()) + int(!text.trimmed().isEmpty()) + int(!url.isEmpty())) != 1)
        return makeError(QStringLiteral("Supply one playlist file, pasted tracklist, or URL"), QStringLiteral("invalid-request"));
    const QFileInfo input(path);
    if (token.isEmpty() && !path.isEmpty() && !input.isFile())
        return makeError(QStringLiteral("Playlist file does not exist"), QStringLiteral("not-found"));
    constexpr qint64 maxInputBytes = 8 * 1024 * 1024;
    if (text.size() > maxInputBytes || (!path.isEmpty() && input.size() > maxInputBytes))
        return makeError(QStringLiteral("Playlist input is too large"), QStringLiteral("invalid-request"));
    if (!url.isEmpty() && !YouTubePlaylistFetcher::looksLikePlaylistUrl(url))
        return makeError(QStringLiteral("Enter a YouTube or YouTube Music playlist URL"), QStringLiteral("invalid-request"));

    auto *requester = m_core.m_ipc ? m_core.m_ipc->requester() : nullptr;
    auto reply = requester ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return {};
        return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
    }
    if (!token.isEmpty()) {
        auto found = m_playlistImportPreviews.find(requester);
        if (dryRun || found == m_playlistImportPreviews.end() || found->token != token) {
            reply(makeError(QStringLiteral("Preview expired. Preview the playlist again."), QStringLiteral("stale-preview")));
        } else {
            auto preview = std::move(*found);
            m_playlistImportPreviews.remove(requester);
            commitPlaylistImport(std::move(preview), overrides, std::move(reply));
        }
        return {};
    }

    struct WorkResult {
        PlaylistImportPreview preview;
        QString error;
    };
    const QString filePath = path.isEmpty() ? QString{} : input.absoluteFilePath();
    const QPointer<QObject> owner(requester);
    auto start = [this, owner, reply, filePath, text, name, exactOnly, dryRun, overrides](
                     QVector<PlaylistImport::ImportEntry> fetched, QString fetchedName) {
        if (!owner) return;
        auto *ctx = new QObject(this);
        connect(owner, &QObject::destroyed, ctx, &QObject::deleteLater);
        ensureLibraryReader()->read(
            ctx, 1,
            [filePath, text, name, exactOnly, fetched = std::move(fetched), fetchedName](
                LibraryReader::Stores &stores) mutable -> WorkResult {
                WorkResult result;
                auto &out = result.preview;
                out.exactOnly = exactOnly;
                PlaylistImport::ImportHeader header;
                QString sourceName = fetchedName;
                auto entries = std::move(fetched);
                const QString ext = QFileInfo(filePath).suffix().toLower();
                if (!text.trimmed().isEmpty()) {
                    entries = PlaylistImport::parse(text, PlaylistImport::Format::Auto, &header);
                } else if (ext == QLatin1String("pls")) {
                    entries = parsePlsFile(filePath, &result.error);
                } else if (ext == QLatin1String("xspf")) {
                    entries = parseXspfFile(filePath, &sourceName, &result.error);
                } else if (!filePath.isEmpty()) {
                    entries = PlaylistImport::parseFile(filePath, &result.error, &header);
                }
                if (!result.error.isEmpty()) return result;
                if (entries.isEmpty()) {
                    result.error = QStringLiteral("No playlist entries found");
                    return result;
                }
                if (entries.size() > 10000) {
                    result.error = QStringLiteral("Too many playlist entries");
                    return result;
                }

                out.name = name.isEmpty() ? header.name.trimmed() : name;
                if (out.name.isEmpty()) out.name = sourceName;
                if (out.name.isEmpty()) out.name = QFileInfo(filePath).completeBaseName();
                if (out.name.isEmpty()) out.name = QStringLiteral("Imported Playlist");
                out.comment = header.comment;

                Search::SearchIndex index;
                if (stores.selectedCatalogue) {
                    Search::SelectedSearchSource source(stores.library, *stores.selectedCatalogue);
                    auto records = source.read([] { return false; });
                    const auto rank = Search::RankConfig::fromJsonString(
                        stores.library.setting(QStringLiteral("search.ranking")));
                    const auto excludes = Search::compileExcludes(rank.excludes);
                    records.removeIf([&](const auto &record) {
                        return std::ranges::any_of(excludes, [&](const auto &exclude) { return exclude.matches(record); });
                    });
                    index.build(std::move(records));
                } else {
                    index = PlaylistImport::buildMatchIndex(stores.library);
                }

                QHash<QString, Search::SearchRecord> byPath;
                for (const auto &record : index.records()) {
                    if (record.path.isEmpty()) continue;
                    byPath.insert(record.path, record);
                    const auto canonical = QFileInfo(record.path).canonicalFilePath();
                    if (!canonical.isEmpty()) byPath.insert(canonical, record);
                }
                const QDir base = filePath.isEmpty() ? QDir{} : QFileInfo(filePath).dir();
                for (auto &entry : entries) {
                    if (!entry.directPath.isEmpty() && (!filePath.isEmpty() || QDir::isAbsolutePath(entry.directPath)))
                        entry.directPath = resolvePlaylistEntryPath(entry.directPath, base);
                    auto outcome = PlaylistMatcher::match(index, entry, exactOnly);
                    if (outcome.decision != PlaylistMatcher::Decision::Matched
                        && outcome.decision != PlaylistMatcher::Decision::Approximate && !entry.directPath.isEmpty()) {
                        auto it = byPath.constFind(QDir::cleanPath(entry.directPath));
                        if (it == byPath.cend()) it = byPath.constFind(QFileInfo(entry.directPath).canonicalFilePath());
                        if (it != byPath.cend())
                            outcome = {PlaylistMatcher::Decision::Matched, *it, {}, outcome.queryUsed, 100};
                    }

                    PlaylistItem item;
                    item.candidatePaths = outcome.candidatePaths;
                    item.query = outcome.queryUsed;
                    item.externalId = entry.externalId;
                    item.addedAt = entry.addedAt;
                    item.sourceText = entry.artist.isEmpty() ? entry.title
                        : QStringLiteral("%1 - %2").arg(entry.artist, entry.title);
                    if (item.sourceText.isEmpty()) item.sourceText = entry.rawLine;
                    if (!entry.album.isEmpty()) item.sourceText += QStringLiteral(" / %1").arg(entry.album);
                    item.comment = entry.comment;
                    item.titleSnapshot = entry.title.isEmpty() ? QFileInfo(entry.directPath).completeBaseName() : entry.title;
                    item.artistSnapshot = entry.artist;
                    item.albumSnapshot = entry.album;
                    item.durationMs = entry.durationMs;
                    const QString originalTitle = item.titleSnapshot;
                    const QString originalArtist = item.artistSnapshot;
                    QString resolved;
                    if (outcome.decision == PlaylistMatcher::Decision::Matched
                        || outcome.decision == PlaylistMatcher::Decision::Approximate) {
                        const auto &best = outcome.best;
                        item.status = outcome.decision == PlaylistMatcher::Decision::Matched
                            ? PlaylistItemStatus::Matched : PlaylistItemStatus::Approximate;
                        item.trackPath = best.path;
                        item.titleSnapshot = best.title;
                        item.artistSnapshot = best.artistName;
                        item.albumSnapshot = best.albumTitle;
                        item.durationMs = best.durationMs;
                        if (item.status == PlaylistItemStatus::Approximate) {
                            if (!item.candidatePaths.contains(best.path)) item.candidatePaths.prepend(best.path);
                            if (item.comment.isEmpty()) item.comment = entry.rawLine;
                        }
                        resolved = best.artistName.isEmpty() ? best.title
                            : QStringLiteral("%1 - %2").arg(best.artistName, best.title);
                        if (resolved.isEmpty()) resolved = best.path;
                    } else {
                        item.status = outcome.decision == PlaylistMatcher::Decision::MultiMatch
                            ? PlaylistItemStatus::MultiMatch : PlaylistItemStatus::Pending;
                        if (item.comment.isEmpty()) item.comment = entry.rawLine;
                    }
                    out.rows.append(QJsonObject{
                        {QStringLiteral("status"), playlistItemStatusName(item.status)},
                        {QStringLiteral("title"), originalTitle.isEmpty() ? item.titleSnapshot : originalTitle},
                        {QStringLiteral("artist"), originalArtist.isEmpty() ? item.artistSnapshot : originalArtist},
                        {QStringLiteral("album"), entry.album},
                        {QStringLiteral("duration_ms"), entry.durationMs},
                        {QStringLiteral("resolved"), resolved},
                        {QStringLiteral("score"), outcome.confidence0To100},
                        {QStringLiteral("candidates"), playlistCandidates(item.candidatePaths, byPath)},
                    });
                    out.items.push_back(std::move(item));
                }
                return result;
            },
            [this, ctx, owner, reply, dryRun, overrides](Async::Result<WorkResult> result) mutable {
                ctx->deleteLater();
                if (!owner) return;
                if (!result.ok() || !result.value || !result.value->error.isEmpty()) {
                    const auto error = result.value ? result.value->error : result.error.message;
                    reply(makeError(error.isEmpty() ? QStringLiteral("Playlist import failed") : error));
                    return;
                }
                auto preview = std::move(result.value->preview);
                if (!dryRun) {
                    commitPlaylistImport(std::move(preview), overrides, std::move(reply));
                    return;
                }
                const auto matched = std::ranges::count_if(preview.items, [](const auto &item) { return !item.trackPath.isEmpty(); });
                preview.token = QUuid::createUuid().toString(QUuid::WithoutBraces);
                if (!m_playlistImportPreviews.contains(owner))
                    connect(owner, &QObject::destroyed, this, [this](QObject *socket) { m_playlistImportPreviews.remove(socket); });
                const QJsonObject response{
                    {QStringLiteral("dry_run"), true},
                    {QStringLiteral("exact_only"), preview.exactOnly},
                    {QStringLiteral("preview_token"), preview.token},
                    {QStringLiteral("name"), preview.name},
                    {QStringLiteral("matched_count"), matched},
                    {QStringLiteral("imported_count"), matched},
                    {QStringLiteral("unmatched_count"), preview.items.size() - matched},
                    {QStringLiteral("total_entries"), preview.items.size()},
                    {QStringLiteral("entries"), preview.rows},
                    {QStringLiteral("message"), QStringLiteral("Matched %1 of %2 tracks. All entries can be imported.")
                        .arg(matched).arg(preview.items.size())},
                };
                m_playlistImportPreviews.insert(owner, std::move(preview));
                reply(response);
            });
    };
    if (url.isEmpty()) {
        start({}, {});
    } else {
        auto *fetcher = new YouTubePlaylistFetcher(this);
        connect(requester, &QObject::destroyed, fetcher, &QObject::deleteLater);
        connect(fetcher, &YouTubePlaylistFetcher::finished, this,
            [fetcher, start = std::move(start)](auto entries, auto title) {
                fetcher->deleteLater();
                start(std::move(entries), std::move(title));
            });
        connect(fetcher, &YouTubePlaylistFetcher::error, this, [fetcher, reply](const QString &message) {
            fetcher->deleteLater();
            reply(makeError(message));
        });
        fetcher->fetch(url);
    }
    return {};
}

void RuntimeIpcV2::commitPlaylistImport(PlaylistImportPreview preview, const QJsonArray &overrides, IpcServer::Reply reply)
{
    QSet<qsizetype> overridden;
    for (const auto &value : overrides) {
        const auto spec = value.toObject();
        const auto index = spec.value(QStringLiteral("index")).toInteger(-1);
        const auto action = spec.value(QStringLiteral("action")).toString();
        const auto path = spec.value(QStringLiteral("path")).toString();
        if (index < 0 || index >= preview.items.size() || overridden.contains(index)
            || (action != QLatin1String("keep") && action != QLatin1String("clear") && action != QLatin1String("select"))
            || (action == QLatin1String("select") && path.isEmpty())) {
            reply(makeError(QStringLiteral("Invalid candidate override"), QStringLiteral("invalid-request")));
            return;
        }
        overridden.insert(index);
        auto &item = preview.items[index];
        if (action != QLatin1String("keep") && item.comment.isEmpty()) item.comment = item.sourceText;
        if (action == QLatin1String("select")) {
            item.trackPath = path;
            item.status = PlaylistItemStatus::Matched;
        } else if (action == QLatin1String("clear")) {
            const auto row = preview.rows.at(index).toObject();
            item.trackPath.clear();
            item.titleSnapshot = row.value(QStringLiteral("title")).toString();
            item.artistSnapshot = row.value(QStringLiteral("artist")).toString();
            item.albumSnapshot = row.value(QStringLiteral("album")).toString();
            item.durationMs = row.value(QStringLiteral("duration_ms")).toInteger();
            item.status = PlaylistItemStatus::Pending;
        }
    }

    QStringList paths;
    QSet<QString> externalIds;
    auto &items = preview.items;
    items.removeIf([&](const PlaylistItem &item) {
        if (!item.externalId.isEmpty() && externalIds.contains(item.externalId)) return true;
        if (!item.externalId.isEmpty()) externalIds.insert(item.externalId);
        if (!item.trackPath.isEmpty()) paths.push_back(item.trackPath);
        return false;
    });

    const bool selected = bool(m_core.m_selectedHistory);
    auto finish = [this, preview = std::move(preview), paths, selected, reply](const QVector<Track> &tracks) mutable {
        QHash<QString, Track> byPath;
        for (const auto &track : tracks)
            if (!track.path.isEmpty()) byPath.insert(track.path, track);
        for (auto &item : preview.items) {
            if (item.trackPath.isEmpty()) continue;
            if (const auto track = byPath.constFind(item.trackPath); track != byPath.cend()) {
                assignPlaylistMatch(item, *track, item.status);
            } else {
                reply(makeError(QStringLiteral("A playlist match changed. Preview the playlist again."), QStringLiteral("stale-preview")));
                return;
            }
        }

        QJsonObject response{
            {QStringLiteral("dry_run"), false},
            {QStringLiteral("exact_only"), preview.exactOnly},
            {QStringLiteral("name"), preview.name},
            {QStringLiteral("is_core"), selected},
            {QStringLiteral("matched_count"), paths.size()},
            {QStringLiteral("imported_count"), preview.items.size()},
            {QStringLiteral("unmatched_count"), preview.items.size() - paths.size()},
            {QStringLiteral("total_entries"), preview.rows.size()},
            {QStringLiteral("entries"), preview.rows},
            {QStringLiteral("message"), QStringLiteral("Imported %1 tracks into \"%2\" (%3 unresolved).")
                 .arg(preview.items.size()).arg(preview.name).arg(preview.items.size() - paths.size())},
        };
        if (selected) {
            using namespace muzaiten::domain;
            if (!m_core.m_catalogueOwner) {
                reply(makeError(QStringLiteral("Core playlist store is unavailable")));
                return;
            }
            CreatePlaylist command;
            command.name = preview.name.toStdString();
            command.description = preview.comment.toStdString();
            for (const auto &item : preview.items)
                command.occurrences.push_back(reviewedPlaylistInput(item));
            const auto sent = m_core.m_catalogueOwner->submit(
                this, CoreCommand{QUuid::createUuid().toString(QUuid::WithoutBraces).toStdString(),
                    PlaylistCommand{std::move(command)}, {}},
                [this, response, reply](CoreResult<CoreCommandOutcome> outcome) mutable {
                    if (!outcome) {
                        reply(makeError(QString::fromStdString(outcome.error().detail)));
                        return;
                    }
                    response.insert(QStringLiteral("playlist_id"), 0);
                    response.insert(QStringLiteral("core_id"), QString::fromStdString(outcome->playlistId.value_or("")));
                    notifyPlaylistsChanged();
                    reply(response);
                });
            if (!sent) reply(makeError(QString::fromStdString(sent.error().detail)));
            return;
        }

        auto *db = m_core.m_playlistDb.get();
        if (!db || !db->beginBatch()) {
            reply(makeError(db ? db->lastError() : QStringLiteral("Playlist store is unavailable")));
            return;
        }
        const qint64 id = db->createPlaylist(preview.name, preview.comment);
        if (id <= 0 || db->appendItems(id, preview.items).size() != preview.items.size() || !db->commitBatch()) {
            const QString error = db->lastError();
            db->rollbackBatch();
            reply(makeError(error));
            return;
        }
        response.insert(QStringLiteral("playlist_id"), id);
        notifyPlaylistsChanged();
        reply(response);
    };
    if (selected && !paths.isEmpty()) {
        auto *ctx = new QObject(this);
        ensureLibraryReader()->localPlaylistCandidates(ctx, 1, paths,
            [ctx, finish = std::move(finish), reply](Async::Result<QVector<Track>> result) mutable {
                ctx->deleteLater();
                if (!result.ok() || !result.value) {
                    reply(makeError(result.error.message));
                    return;
                }
                finish(*result.value);
            });
    } else {
        finish(m_core.m_database && !paths.isEmpty() ? m_core.m_database->tracksForPaths(paths) : QVector<Track>{});
    }
}

QJsonObject RuntimeIpcV2::handleQueueSnapshotsList()
{
    const QJsonObject root = m_core.m_queueSession ? m_core.m_queueSession->loadQueueSnapshotsRoot() : QJsonObject{};
    QJsonArray savedArr;
    QJsonArray backlogArr;
    QJsonArray radioArr;
    QJsonArray allArr;
    QSet<QString> seenAutoIds;
    int ordinal = 1;

    const auto appendEntry = [&](const QJsonObject &snap, const QString &kind, QJsonArray &bucket, bool dedupeById) {
        if (snap.isEmpty()) return;
        const QString id = snap.value(QStringLiteral("id")).toString();
        if (dedupeById && !id.isEmpty()) {
            if (seenAutoIds.contains(id)) return;
            seenAutoIds.insert(id);
        }
        const QJsonObject entry = normalizeSnapshotEntry(snap, kind, ordinal++);
        bucket.append(entry);
        allArr.append(entry);
    };

    for (const auto &v : root.value(QStringLiteral("saved")).toArray()) {
        appendEntry(v.toObject(), QStringLiteral("saved"), savedArr, /*dedupeById=*/false);
    }
    const QJsonObject previous = root.value(QStringLiteral("previous")).toObject();
    if (!previous.isEmpty()) {
        const bool isRadio = previous.value(QStringLiteral("source")).toString().trimmed() == QLatin1String("radio");
        appendEntry(previous, isRadio ? QStringLiteral("radio_backlog") : QStringLiteral("previous"),
                    isRadio ? radioArr : backlogArr, /*dedupeById=*/true);
    }
    for (const auto &v : root.value(QStringLiteral("backlog")).toArray()) {
        const QJsonObject obj = v.toObject();
        const bool isRadio = obj.value(QStringLiteral("source")).toString().trimmed() == QLatin1String("radio");
        appendEntry(obj, isRadio ? QStringLiteral("radio_backlog") : QStringLiteral("backlog"),
                    isRadio ? radioArr : backlogArr, /*dedupeById=*/true);
    }
    for (const auto &v : root.value(QStringLiteral("regular")).toArray()) {
        appendEntry(v.toObject(), QStringLiteral("regular"), backlogArr, /*dedupeById=*/true);
    }
    for (const auto &v : root.value(QStringLiteral("radioBacklog")).toArray()) {
        appendEntry(v.toObject(), QStringLiteral("radio_backlog"), radioArr, /*dedupeById=*/true);
    }
    for (const auto &v : root.value(QStringLiteral("radio")).toArray()) {
        appendEntry(v.toObject(), QStringLiteral("radio"), radioArr, /*dedupeById=*/true);
    }
    return {
        {QStringLiteral("saved"), savedArr},
        {QStringLiteral("backlog"), backlogArr},
        {QStringLiteral("radio_backlog"), radioArr},
        {QStringLiteral("snapshots"), allArr},
    };
}

QJsonObject RuntimeIpcV2::handleQueueSnapshotTracks(const QJsonObject &args)
{
    if (m_core.m_queueSession == nullptr) {
        return makeError(QStringLiteral("Queue session is unavailable"));
    }
    const QString key = args.value(QStringLiteral("key")).toString();
    if (key.isEmpty()) {
        return makeError(QStringLiteral("queue-snapshot-tracks requires \"key\""), QStringLiteral("invalid-request"));
    }
    const int offset = parseClampedInt(args, QStringLiteral("offset"), 0, 0, kMaxCollectionLimit);
    const int limit = parseClampedInt(args, QStringLiteral("limit"), kDefaultSnapshotLimit, 0, kMaxCollectionLimit);

    const QJsonObject root = m_core.m_queueSession->loadQueueSnapshotsRoot();
    QJsonObject found;
    QString foundKind;
    int foundOrdinal = 1;
    int ordinal = 1;

    const auto matchesKey = [&key](const QJsonObject &snap) {
        if (snap.isEmpty()) return false;
        return snap.value(QStringLiteral("key")).toString() == key
            || snap.value(QStringLiteral("id")).toString() == key
            || compositeSnapshotKey(snap) == key;
    };
    const auto inspect = [&](const QJsonObject &snap, const QString &kind) -> bool {
        if (snap.isEmpty()) return false;
        const int curOrd = ordinal++;
        if (matchesKey(snap)) {
            found = snap;
            foundKind = kind;
            foundOrdinal = curOrd;
            return true;
        }
        return false;
    };

    bool matched = false;
    for (const auto &v : root.value(QStringLiteral("saved")).toArray()) {
        if (inspect(v.toObject(), QStringLiteral("saved"))) { matched = true; break; }
    }
    if (!matched) {
        const QJsonObject previous = root.value(QStringLiteral("previous")).toObject();
        if (!previous.isEmpty()) {
            const bool isRadio = previous.value(QStringLiteral("source")).toString().trimmed() == QLatin1String("radio");
            matched = inspect(previous, isRadio ? QStringLiteral("radio_backlog") : QStringLiteral("previous"));
        }
    }
    if (!matched) {
        for (const auto &v : root.value(QStringLiteral("backlog")).toArray()) {
            const QJsonObject obj = v.toObject();
            const bool isRadio = obj.value(QStringLiteral("source")).toString().trimmed() == QLatin1String("radio");
            if (inspect(obj, isRadio ? QStringLiteral("radio_backlog") : QStringLiteral("backlog"))) {
                matched = true;
                break;
            }
        }
    }
    if (!matched) {
        for (const auto &v : root.value(QStringLiteral("regular")).toArray()) {
            if (inspect(v.toObject(), QStringLiteral("regular"))) { matched = true; break; }
        }
    }
    if (!matched) {
        for (const auto &v : root.value(QStringLiteral("radioBacklog")).toArray()) {
            if (inspect(v.toObject(), QStringLiteral("radio_backlog"))) { matched = true; break; }
        }
    }
    if (!matched) {
        for (const auto &v : root.value(QStringLiteral("radio")).toArray()) {
            if (inspect(v.toObject(), QStringLiteral("radio"))) { matched = true; break; }
        }
    }
    if (!matched) {
        return makeError(QStringLiteral("Queue snapshot not found"), QStringLiteral("not-found"));
    }

    const QJsonObject normalized = normalizeSnapshotEntry(found, foundKind, foundOrdinal);
    const QJsonArray rawTracks = found.value(QStringLiteral("tracks")).toArray();
    const int total = static_cast<int>(rawTracks.size());
    const auto [start, end] = computeCollectionSlice(total, offset, limit);

    QVector<Track> tracks;
    tracks.reserve(static_cast<qsizetype>(end - start));
    bool hasExtensionTracks = false;
    for (int i = start; i < end; ++i) {
        const QJsonObject obj = rawTracks.at(i).toObject();
        Track track = QueueSession::snapshotTrackFromJson(obj);
        if (track.durationMs <= 0 && obj.value(QStringLiteral("durationMs")).isDouble()) {
            track.durationMs = obj.value(QStringLiteral("durationMs")).toInteger(0);
        }
        if (track.hasServiceSource() || isExtensionMedia(track.path)) {
            hasExtensionTracks = true;
        }
        tracks.push_back(std::move(track));
    }
    if (hasExtensionTracks) {
        m_core.hydrateExtensionTracks(tracks);
    }

    const int current = normalized.value(QStringLiteral("current_index")).toInt(-1);
    const int playNextEnd = std::clamp(found.value(QStringLiteral("playNextInsertIndex")).toInt(-1), -1, total);
    QJsonArray tracksOut;
    for (int i = 0; i < static_cast<int>(tracks.size()); ++i) {
        const auto &track = tracks.at(i);
        auto json = serializeTrack(track, start + i);
        addQueueTrackIndicators(json, track, start + i, current, playNextEnd);
        tracksOut.append(std::move(json));
    }
    return {
        {QStringLiteral("key"), normalized.value(QStringLiteral("key")).toString()},
        {QStringLiteral("name"), normalized.value(QStringLiteral("name")).toString()},
        {QStringLiteral("kind"), normalized.value(QStringLiteral("kind")).toString()},
        {QStringLiteral("saved_at"), normalized.value(QStringLiteral("saved_at"))},
        {QStringLiteral("current_index"), current},
        {QStringLiteral("play_next_insert_index"), playNextEnd},
        {QStringLiteral("total_count"), total},
        {QStringLiteral("offset"), start},
        {QStringLiteral("limit"), limit},
        {QStringLiteral("has_more"), end < total},
        {QStringLiteral("tracks"), tracksOut},
    };
}

QJsonObject RuntimeIpcV2::handleQueueSnapshotRestore(const QJsonObject &args)
{
    if (m_core.m_queueSession == nullptr) return makeError(QStringLiteral("Queue session is unavailable"));
    const QString key = args.value(QStringLiteral("key")).toString();
    if (key.isEmpty()) {
        return makeError(QStringLiteral("queue-snapshot-restore requires \"key\""), QStringLiteral("invalid-request"));
    }
    const QJsonObject snap = m_core.m_queueSession->queueSnapshotByKey(key);
    if (snap.isEmpty()) {
        return makeError(QStringLiteral("Queue snapshot not found"), QStringLiteral("not-found"));
    }
    const int playIndex = args.value(QStringLiteral("play_index")).toInt(0);
    m_core.m_queueSession->restoreSnapshot(snap, key, playIndex);
    return {
        {QStringLiteral("restored"), true},
        {QStringLiteral("key"), key},
        {QStringLiteral("status"), m_core.ipcStatus()},
        {QStringLiteral("revision"), static_cast<qint64>(m_core.m_player->queueRevision())},
    };
}

QJsonObject RuntimeIpcV2::handleQueueSnapshotSaveAs(const QJsonObject &args)
{
    if (m_core.m_queueSession == nullptr) return makeError(QStringLiteral("Queue session is unavailable"));
    const QString name = args.value(QStringLiteral("name")).toString().trimmed();
    if (name.isEmpty()) {
        return makeError(QStringLiteral("queue-snapshot-save-as requires a non-empty \"name\""),
                         QStringLiteral("invalid-request"));
    }
    if (m_core.m_player == nullptr || m_core.m_player->queue().isEmpty()) {
        return makeError(QStringLiteral("Queue is empty"), QStringLiteral("empty-queue"));
    }
    m_core.m_queueSession->saveCurrentQueueAs(name);
    return {
        {QStringLiteral("saved"), true},
        {QStringLiteral("name"), name},
    };
}

QJsonObject RuntimeIpcV2::handleQueueSnapshotsRemove(const QJsonObject &args)
{
    if (m_core.m_queueSession == nullptr) return makeError(QStringLiteral("Queue session is unavailable"));
    QStringList keys;
    for (const auto &v : args.value(QStringLiteral("keys")).toArray()) {
        if (v.isString() && !v.toString().isEmpty()) keys.append(v.toString());
    }
    if (keys.isEmpty()) {
        return makeError(QStringLiteral("queue-snapshots-remove requires a non-empty \"keys\" array"),
                         QStringLiteral("invalid-request"));
    }
    const int removed = m_core.m_queueSession->removeSnapshots(keys);
    return {{QStringLiteral("removed"), removed}};
}

// ============================================================================
// 6. Files
// ============================================================================

QJsonObject RuntimeIpcV2::handleFilesRoots()
{
    QJsonArray libraryRoots;
    QJsonArray linkRoots;
    if (m_core.m_database != nullptr) {
        for (const ScanRoot &r : m_core.m_database->scanRoots()) {
            libraryRoots.append(QJsonObject{
                {QStringLiteral("id"), r.id},
                {QStringLiteral("name"), r.name},
                {QStringLiteral("path"), r.path},
                {QStringLiteral("scan_enabled"), r.scanEnabled},
                {QStringLiteral("library_enabled"), r.libraryEnabled},
            });
        }
        for (const LinkRoot &lr : m_core.m_database->linkRoots()) {
            linkRoots.append(QJsonObject{
                {QStringLiteral("id"), lr.id},
                {QStringLiteral("name"), lr.name},
                {QStringLiteral("source_prefix"), lr.sourcePrefix},
                {QStringLiteral("target_prefix"), lr.targetPrefix},
                {QStringLiteral("priority"), lr.priority},
                {QStringLiteral("readable"), lr.readable},
                {QStringLiteral("writable"), lr.writable},
                {QStringLiteral("enabled"), lr.enabled},
            });
        }
    }
    return {
        {QStringLiteral("library_roots"), libraryRoots},
        {QStringLiteral("link_roots"), linkRoots},
        {QStringLiteral("home_dir"), QDir::homePath()},
    };
}

QJsonObject RuntimeIpcV2::handleFilesList(const QJsonObject &args)
{
    const QString modeRaw = args.value(QStringLiteral("mode")).toString().trimmed().toLower();
    const QString mode = modeRaw.isEmpty() ? QStringLiteral("library") : modeRaw;
    if (mode != QLatin1String("library") && mode != QLatin1String("system")) {
        return makeError(QStringLiteral("files-list \"mode\" must be library or system"), QStringLiteral("invalid-request"));
    }
    QString directory = args.value(QStringLiteral("directory")).toString();
    if (!directory.isEmpty()) directory = QDir::cleanPath(directory);
    const QString sortKey = args.value(QStringLiteral("sort")).toString().trimmed().toLower();
    const bool descending = args.value(QStringLiteral("dir")).toString().trimmed().toLower() == QLatin1String("desc");
    const bool showUnsupported = args.value(QStringLiteral("show_unsupported")).toBool(false);
    const int offset = parseClampedInt(args, QStringLiteral("offset"), 0, 0, kMaxCollectionLimit);
    const int limit = parseClampedInt(args, QStringLiteral("limit"), kDefaultListLimit, 0, kMaxCollectionLimit);

    auto sortTracks = [sortKey, descending](QVector<Track> &tracks) {
        if (sortKey.isEmpty() || sortKey == QLatin1String("name")) {
            std::stable_sort(tracks.begin(), tracks.end(), [descending](const Track &a, const Track &b) {
                const int cmp = QString::localeAwareCompare(a.filename, b.filename);
                if (cmp != 0) return descending ? (cmp > 0) : (cmp < 0);
                return a.path < b.path;
            });
            return;
        }
        MusicSort::SortField field = MusicSort::SortField::FileName;
        if (sortKey == QLatin1String("title")) field = MusicSort::SortField::Title;
        else if (sortKey == QLatin1String("artist")) field = MusicSort::SortField::Artist;
        else if (sortKey == QLatin1String("album")) field = MusicSort::SortField::AlbumTitle;
        else if (sortKey == QLatin1String("duration")) field = MusicSort::SortField::Duration;
        else if (sortKey == QLatin1String("rating")) field = MusicSort::SortField::Rating;
        else if (sortKey == QLatin1String("size")) field = MusicSort::SortField::FileSize;
        else if (sortKey == QLatin1String("track")) field = MusicSort::SortField::TrackNumber;
        const auto cmp = MusicSort::makeComparator<Track>(
            field, descending ? MusicSort::SortDirection::Descending : MusicSort::SortDirection::Ascending, false);
        std::stable_sort(tracks.begin(), tracks.end(), cmp);
    };

    const auto computeParent = [](const QString &dir) -> QString {
        if (dir.isEmpty() || dir == QLatin1String("/")) return {};
        return QDir::cleanPath(QFileInfo(dir).absolutePath());
    };

    // An entry page counts directories, sidecars and tracks against one cursor.
    // The track-only contract returns complete auxiliary arrays on every call.
    const bool pageEntries = args.value(QStringLiteral("page_entries")).toBool();
    auto entryPage = [this, mode, computeParent, offset, limit](const QString &path, const QJsonArray &dirs,
                                                                const QJsonArray &other, const QVector<Track> &tracks) {
        const qsizetype total = dirs.size() + other.size() + tracks.size();
        if (total > kMaxCollectionLimit || offset > total || limit <= 0 || limit > 500)
            return makeError(QStringLiteral("Invalid Files page range"), QStringLiteral("invalid-request"));

        // Bind all pages to the same ordered membership even when the count is unchanged.
        QCryptographicHash hash(QCryptographicHash::Sha256);
        auto include = [&hash](char kind, const QString &name) {
            hash.addData(QByteArray(1, kind) + name.toUtf8() + '\0');
        };
        for (const auto &dir : dirs) include('d', dir.toObject().value(QStringLiteral("path")).toString());
        for (const auto &file : other) include('f', file.toObject().value(QStringLiteral("path")).toString());
        for (const auto &track : tracks) include('t', track.path);

        QJsonArray directories, unsupported, audio;
        qsizetype bytes = 0;
        int cursor = offset;
        for (; cursor < total && cursor - offset < limit; ++cursor) {
            QJsonArray *dest;
            QJsonObject row;
            if (cursor < dirs.size()) {
                dest = &directories;
                row = dirs.at(cursor).toObject();
            } else if (cursor < dirs.size() + other.size()) {
                dest = &unsupported;
                row = other.at(cursor - dirs.size()).toObject();
            } else {
                dest = &audio;
                row = serializeTrack(tracks.at(cursor - dirs.size() - other.size()));
            }
            bytes += QJsonDocument(row).toJson(QJsonDocument::Compact).size() + 1;
            if (bytes > 512 * 1024) {
                if (cursor == offset) return makeError(QStringLiteral("File metadata exceeds the page budget"));
                break;
            }
            dest->append(row);
        }
        return QJsonObject{
            {QStringLiteral("mode"), mode},
            {QStringLiteral("directory"), path},
            {QStringLiteral("parent_directory"), computeParent(path)},
            {QStringLiteral("page_entries"), true},
            {QStringLiteral("listing_key"), QString::fromLatin1(hash.result().toHex())},
            {QStringLiteral("directories"), directories},
            {QStringLiteral("unsupported_files"), unsupported},
            {QStringLiteral("tracks"), audio},
            {QStringLiteral("total_count"), static_cast<int>(total)},
            {QStringLiteral("offset"), offset},
            {QStringLiteral("limit"), limit},
            {QStringLiteral("has_more"), cursor < total},
        };
    };

    if (mode == QLatin1String("system")) {
        if (directory.isEmpty()) directory = QDir::homePath();
        const QFileInfo dirInfo(directory);
        if (!dirInfo.exists() || !dirInfo.isDir()) {
            return makeError(QStringLiteral("Directory does not exist"), QStringLiteral("not-found"));
        }
        const QFileInfoList entries = QDir(directory).entryInfoList(
            QDir::Dirs | QDir::Files | QDir::Readable | QDir::NoDotAndDotDot,
            QDir::DirsFirst | QDir::Name);
        QJsonArray dirsArr;
        QJsonArray unsupportedArr;
        QStringList audioPaths;
        QHash<QString, QFileInfo> audioInfos;
        for (const QFileInfo &entry : entries) {
            if (entry.isSymLink()) continue;
            const QString absPath = QDir::cleanPath(entry.absoluteFilePath());
            if (entry.isDir()) {
                dirsArr.append(QJsonObject{
                    {QStringLiteral("name"), entry.fileName()},
                    {QStringLiteral("path"), absPath},
                });
            } else if (LibraryScanner::isSupportedAudioFile(absPath)) {
                audioPaths.push_back(absPath);
                audioInfos.insert(absPath, entry);
            } else if (showUnsupported) {
                unsupportedArr.append(QJsonObject{
                    {QStringLiteral("name"), entry.fileName()},
                    {QStringLiteral("path"), absPath},
                    {QStringLiteral("size"), entry.size()},
                });
            }
        }
        QVector<Track> tracks;
        tracks.reserve(audioPaths.size());
        const QVector<Track> known = (m_core.m_database != nullptr && !audioPaths.isEmpty())
            ? m_core.m_database->tracksForPaths(audioPaths)
            : QVector<Track>{};
        for (qsizetype i = 0; i < audioPaths.size(); ++i) {
            Track t = (i < known.size() && !known.at(i).path.isEmpty()) ? known.at(i) : Track{};
            if (t.path.isEmpty()) {
                const QFileInfo info = audioInfos.value(audioPaths.at(i));
                t.path = audioPaths.at(i);
                t.parentDir = directory;
                t.filename = info.fileName();
                t.title = info.completeBaseName();
                t.fileSize = info.size();
                t.fileMtime = info.lastModified().toSecsSinceEpoch();
                t.codec = info.suffix().toLower();
            }
            tracks.push_back(std::move(t));
        }
        sortTracks(tracks);
        if (pageEntries) return entryPage(directory, dirsArr, unsupportedArr, tracks);
        const int total = static_cast<int>(tracks.size());
        const auto [start, end] = computeCollectionSlice(total, offset, limit);
        QJsonArray tracksArr;
        for (int i = start; i < end; ++i) tracksArr.append(serializeTrack(tracks.at(i)));
        return {
            {QStringLiteral("mode"), QStringLiteral("system")},
            {QStringLiteral("directory"), directory},
            {QStringLiteral("parent_directory"), computeParent(directory)},
            {QStringLiteral("root_directories"), QJsonArray{}},
            {QStringLiteral("directories"), dirsArr},
            {QStringLiteral("total_count"), total},
            {QStringLiteral("offset"), start},
            {QStringLiteral("limit"), limit},
            {QStringLiteral("has_more"), end < total},
            {QStringLiteral("tracks"), tracksArr},
            {QStringLiteral("unsupported_files"), unsupportedArr},
        };
    }

    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return {};
        return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
    }

    auto sharedReply = std::make_shared<IpcServer::Reply>(std::move(reply));
    auto finishLibrary = [this, directory, computeParent, sortTracks, offset, limit, sharedReply, pageEntries, entryPage](
                             LibraryReader::DirectoryRows rows) mutable {
        sortTracks(rows.tracks);
        QJsonArray dirsArr;
        for (const QString &d : rows.directories) {
            dirsArr.append(QJsonObject{
                {QStringLiteral("name"), QFileInfo(d).fileName().isEmpty() ? d : QFileInfo(d).fileName()},
                {QStringLiteral("path"), d},
            });
        }
        if (pageEntries) {
            if (*sharedReply) (*sharedReply)(entryPage(directory, dirsArr, {}, rows.tracks));
            return;
        }
        const int total = static_cast<int>(rows.tracks.size());
        const auto [start, end] = computeCollectionSlice(total, offset, limit);
        QJsonArray tracksArr;
        for (int i = start; i < end; ++i) tracksArr.append(serializeTrack(rows.tracks.at(i)));
        if (*sharedReply) {
            (*sharedReply)({
                {QStringLiteral("mode"), QStringLiteral("library")},
                {QStringLiteral("directory"), directory},
                {QStringLiteral("parent_directory"), computeParent(directory)},
                {QStringLiteral("root_directories"), QJsonArray::fromStringList(rows.rootDirectories)},
                {QStringLiteral("directories"), dirsArr},
                {QStringLiteral("total_count"), total},
                {QStringLiteral("offset"), start},
                {QStringLiteral("limit"), limit},
                {QStringLiteral("has_more"), end < total},
                {QStringLiteral("tracks"), tracksArr},
                {QStringLiteral("unsupported_files"), QJsonArray{}},
            });
        }
    };

    auto *reader = ensureLibraryReader();
    auto *ctx = new QObject(this);
    if (reader->readsLocalCatalogue()) {
        reader->localDirectory(ctx, 1, directory,
            [ctx, finishLibrary = std::move(finishLibrary), sharedReply](Async::Result<LibraryReader::DirectoryRows> res) mutable {
                ctx->deleteLater();
                if (!res.ok() || !res.value) {
                    if (*sharedReply) (*sharedReply)(makeError(res.error.message.isEmpty() ? QStringLiteral("Directory listing failed") : res.error.message));
                    return;
                }
                finishLibrary(std::move(*res.value));
            });
        return {};
    }

    reader->read(ctx, 1,
        [directory](LibraryReader::Stores &stores) -> LibraryReader::DirectoryRows {
            LibraryReader::DirectoryRows rows;
            rows.directories = stores.library.localLibraryDirectories(directory);
            if (!directory.isEmpty()) {
                rows.tracks = stores.library.tracksForDirectory(directory);
                if (rows.directories.isEmpty() && rows.tracks.isEmpty()) {
                    rows.rootDirectories = stores.library.localLibraryDirectories({});
                }
            }
            return rows;
        },
        [ctx, finishLibrary = std::move(finishLibrary), sharedReply](Async::Result<LibraryReader::DirectoryRows> res) mutable {
            ctx->deleteLater();
            if (!res.ok() || !res.value) {
                if (*sharedReply) (*sharedReply)(makeError(res.error.message.isEmpty() ? QStringLiteral("Directory listing failed") : res.error.message));
                return;
            }
            finishLibrary(std::move(*res.value));
        });
    return {};
}

QJsonObject RuntimeIpcV2::handleFilesImportDirectory(const QJsonObject &args)
{
    const QString dir = args.value(QStringLiteral("directory")).toString().trimmed();
    if (dir.isEmpty()) {
        return makeError(QStringLiteral("files-import-directory requires \"directory\""), QStringLiteral("invalid-request"));
    }
    const QString cleaned = QDir::cleanPath(dir);
    if (!QFileInfo(cleaned).isDir()) {
        return makeError(QStringLiteral("Directory does not exist"), QStringLiteral("not-found"));
    }
    if (m_core.m_scanService == nullptr) {
        return makeError(QStringLiteral("Scan service is unavailable"));
    }
    m_core.m_scanService->startScan(cleaned, 0);
    return {
        {QStringLiteral("started"), true},
        {QStringLiteral("directory"), cleaned},
        {QStringLiteral("running"), m_core.m_scanService->running()},
    };
}

// ============================================================================
// 7. History & Scrobblers
// ============================================================================

QJsonObject RuntimeIpcV2::handleHistoryList(const QJsonObject &args)
{
    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return {};
        return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
    }

    const int offset = parseClampedInt(args, QStringLiteral("offset"), 0, 0, kMaxCollectionLimit);
    const int limit = parseClampedInt(args, QStringLiteral("limit"), kDefaultHistoryLimit, 0, kMaxCollectionLimit);
    const QString filter = args.value(QStringLiteral("filter")).toString().trimmed();
    QStringList destinationIds;
    for (const auto &value : args.value(QStringLiteral("destination_ids")).toArray()) {
        const QString id = value.toString().trimmed();
        if (!id.isEmpty()) destinationIds.push_back(id);
    }
    if (destinationIds.isEmpty()) {
        const QString id = args.value(QStringLiteral("destination_id")).toString().trimmed();
        if (!id.isEmpty()) destinationIds.push_back(id);
    }

    struct HistoryResult {
        int totalListens = 0;
        QList<ListenHistoryStore::HistoryRow> rows;
    };

    // A destination can scope the displayed delivery state without hiding unowed listens.
    const bool scopeOnly = args.value(QStringLiteral("delivery_scope_only")).toBool();
    const QStringList deliveryScope = scopeOnly ? destinationIds : QStringList{};
    if (scopeOnly) destinationIds.clear();
    const bool hasFilter = !filter.isEmpty() || !destinationIds.isEmpty();

    auto *ctx = new QObject(this);
    ensureLibraryReader()->read(
        ctx, 1,
        [filter, destinationIds, offset, limit, hasFilter](LibraryReader::Stores &stores) -> HistoryResult {
            HistoryResult out;
            out.totalListens = stores.totalListens();
            if (out.totalListens <= 0) {
                return out;
            }
            if (!hasFilter) {
                const auto [start, end] = computeCollectionSlice(out.totalListens, offset, limit);
                if (end > start) {
                    out.rows = stores.historyRows(end - start, start);
                }
                return out;
            }
            const QList<ListenHistoryStore::HistoryRow> all = stores.historyRows(0, 0);
            QList<ListenHistoryStore::HistoryRow> filtered;
            for (const auto &row : all) {
                if (!destinationIds.isEmpty()
                    && std::none_of(destinationIds.cbegin(), destinationIds.cend(),
                                    [&row](const QString &id) { return row.owedTo(id); })) {
                    continue;
                }
                if (!filter.isEmpty()
                    && !row.track.title.contains(filter, Qt::CaseInsensitive)
                    && !row.track.artistName.contains(filter, Qt::CaseInsensitive)
                    && !row.track.albumTitle.contains(filter, Qt::CaseInsensitive)) {
                    continue;
                }
                filtered.push_back(row);
            }
            out.totalListens = static_cast<int>(filtered.size());
            const auto [start, end] = computeCollectionSlice(out.totalListens, offset, limit);
            for (int i = start; i < end; ++i) out.rows.push_back(filtered.at(i));
            return out;
        },
        [this, ctx, offset, limit, deliveryScope, reply = std::move(reply)](Async::Result<HistoryResult> res) mutable {
            ctx->deleteLater();
            if (!res.ok() || !res.value) {
                reply(makeError(res.error.message.isEmpty() ? QStringLiteral("History read failed") : res.error.message));
                return;
            }
            QJsonArray rowsArr;
            for (const auto &r : res.value->rows) {
                QJsonArray deliveries;
                for (const auto &d : r.deliveries) {
                    if (!deliveryScope.isEmpty() && !deliveryScope.contains(d.destinationId)) continue;
                    deliveries.append(QJsonObject{
                        {QStringLiteral("destination_id"), d.destinationId},
                        {QStringLiteral("sent"), d.sent},
                    });
                }
                QJsonObject rowObj{
                    {QStringLiteral("id"), r.id},
                    {QStringLiteral("listened_at_secs"), r.listenedAtSecs},
                    {QStringLiteral("time_known"), r.timeKnown},
                    {QStringLiteral("locally_recorded"), r.locallyRecorded},
                    {QStringLiteral("track"), serializeTrack(r.track)},
                    {QStringLiteral("deliveries"), deliveries},
                };
                if (!r.listenId.isEmpty()) rowObj.insert(QStringLiteral("listen_id"), r.listenId);
                rowsArr.append(std::move(rowObj));
            }
            const int total = res.value->totalListens;
            const int start = std::clamp(offset, 0, total);
            const int returned = static_cast<int>(rowsArr.size());
            reply({
                {QStringLiteral("total_listens"), total},
                {QStringLiteral("total"), total},
                {QStringLiteral("offset"), start},
                {QStringLiteral("limit"), limit},
                {QStringLiteral("has_more"), start + returned < total},
                {QStringLiteral("rows"), rowsArr},
            });
        });
    return {};
}

QJsonObject RuntimeIpcV2::handleHistoryStats()
{
    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return {};
        return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
    }

    const ScrobbleDestinationSet destinations = m_core.scrobbleDestinations();
    struct StatsOut {
        int totalListens = 0;
        QJsonArray destArray;
    };
    auto *ctx = new QObject(this);
    ensureLibraryReader()->read(
        ctx, 1,
        [destinations](LibraryReader::Stores &stores) -> StatsOut {
            StatsOut out;
            out.totalListens = stores.totalListens();
            for (const ScrobbleDestination &d : destinations.items) {
                out.destArray.append(QJsonObject{
                    {QStringLiteral("id"), d.id},
                    {QStringLiteral("name"), d.name},
                    {QStringLiteral("pending"), stores.deliveryCount(d.id, false)},
                    {QStringLiteral("sent"), stores.deliveryCount(d.id, true)},
                });
            }
            return out;
        },
        [ctx, reply = std::move(reply)](Async::Result<StatsOut> res) mutable {
            ctx->deleteLater();
            if (!res.ok() || !res.value) {
                reply(makeError(res.error.message.isEmpty() ? QStringLiteral("History stats failed") : res.error.message));
                return;
            }
            reply({
                {QStringLiteral("total_listens"), res.value->totalListens},
                {QStringLiteral("destinations"), res.value->destArray},
            });
        });
    return {};
}

QJsonObject RuntimeIpcV2::handleHistoryScrobbleSelected(const QJsonObject &args)
{
    const auto invalid = [] {
        return makeError(QStringLiteral("Select local listens and enabled destinations"), QStringLiteral("invalid-request"));
    };
    const auto generation = args.value(QStringLiteral("store_generation"));
    if (!generation.isUndefined() && (!generation.isString() || generation.toString() != m_core.ipcStoreGeneration()))
        return makeError(QStringLiteral("History generation changed"), QStringLiteral("wrong-generation"));
    const auto single = args.value(QStringLiteral("destination_id"));
    const auto many = args.value(QStringLiteral("destination_ids"));
    if (!single.isUndefined() && !many.isUndefined()) return invalid();
    const auto targets = many.isUndefined() ? QJsonArray{single} : many.toArray();
    const auto configured = m_core.scrobbleDestinations();
    QStringList destIds;
    for (const auto &value : targets) {
        const auto id = value.toString();
        const auto *dest = configured.find(id);
        if (id.isEmpty() || !dest || !dest->enabled || m_core.m_removingScrobblers.contains(id)) return invalid();
        if (!destIds.contains(id)) destIds.append(id);
    }
    if (destIds.isEmpty()) return invalid();

    const bool selected = bool(m_core.m_selectedHistory);
    if (args.contains(selected ? QStringLiteral("ids") : QStringLiteral("listen_ids"))) return invalid();
    const auto ids = args.value(selected ? QStringLiteral("listen_ids") : QStringLiteral("ids")).toArray();
    if (ids.isEmpty()) return invalid();
    if (ids.size() > 5000 || destIds.size() > 50000 / ids.size())
        return makeError(QStringLiteral("Select fewer listens or destinations"), QStringLiteral("invalid-request"));

    // Keep the read and write in this command's scope for replay and effect tracking.
    QHash<QString, int> counts;
    int marked;
    if (selected) {
        if (!m_core.m_delivery || m_core.m_deliveryPath.generation != m_core.ipcStoreGeneration())
            return makeError(QStringLiteral("Selected delivery store unavailable"));
        QStringList keys;
        QSet<QString> seen;
        for (const auto &value : ids) {
            const QString id = value.toString();
            if (id.isEmpty() || id != id.trimmed()) return invalid();
            if (!seen.contains(id)) {
                keys.append(id);
                seen.insert(id);
            }
        }
        const auto listens = LibraryReader::selectedListens(*m_core.m_selectedHistory, keys);
        if (!listens) return makeError(listens.error());
        marked = m_core.m_delivery->oweSelected(*listens, destIds, counts);
    } else {
        if (!m_core.m_listenHistory) return makeError(QStringLiteral("Listening history unavailable"));
        QList<qint64> rowIds;
        for (const auto &value : ids) {
            const auto id = value.toInteger(-1);
            if (id <= 0) return invalid();
            rowIds.append(id);
        }
        QHash<QString, QList<qint64>> byDest;
        for (const auto &id : destIds) byDest.insert(id, rowIds);
        marked = m_core.m_listenHistory->markOwed(byDest, &counts, /*requireAll=*/true);
    }
    if (marked < 0) return makeError(QStringLiteral("Failed to queue selected listens"));
    if (marked > 0) {
        QStringList changed;
        for (const auto &id : destIds)
            if (counts.value(id) > 0) changed.append(id);
        if (!m_core.scrobbleOffline()) uploadScrobbleBacklog(changed);
        publishDomainEvent(QStringLiteral("scrobble"), {QStringLiteral("backlog")}, {
            {QStringLiteral("marked"), marked},
        });
    }
    return {
        {QStringLiteral("marked"), marked},
        {QStringLiteral("destinations"), QJsonArray::fromStringList(destIds)},
    };
}

QJsonObject RuntimeIpcV2::handleHistoryForgetBehavior(const QJsonObject &args)
{
    const QString path = args.value(QStringLiteral("path")).toString().trimmed();
    if (path.isEmpty()) {
        return makeError(QStringLiteral("history-forget-behavior requires \"path\""), QStringLiteral("invalid-request"));
    }
    const bool includeImported = args.value(QStringLiteral("include_imported")).toBool(false);
    const int affected = m_core.forgetTrackBehaviorForSong(path, includeImported);
    publishDomainEvent(QStringLiteral("scrobble"), {QStringLiteral("history")}, {
        {QStringLiteral("path"), path},
        {QStringLiteral("affected"), affected},
    });
    return {
        {QStringLiteral("path"), path},
        {QStringLiteral("include_imported"), includeImported},
        {QStringLiteral("affected"), affected},
    };
}

QJsonObject RuntimeIpcV2::handleScrobblerCredentialAction(const QJsonObject &args)
{
    const auto id = args.value(QStringLiteral("id")).toString();
    const auto action = args.value(QStringLiteral("action")).toString();
    const auto destinations = m_core.scrobbleDestinations();
    if (id.isEmpty() || !destinations.find(id)) {
        return makeError(QStringLiteral("Scrobbler destination not found"), QStringLiteral("not-found"));
    }
    if (action == QLatin1String("resume")) {
        m_core.retryScrobbleCredential(id);
        return {{QStringLiteral("id"), id}, {QStringLiteral("retried"), true}};
    }
    if (action != QLatin1String("adopt")) {
        return makeError(QStringLiteral("Choose adopt or resume"), QStringLiteral("invalid-request"));
    }
    const auto backend = parseVaultBackend(args.value(QStringLiteral("backend")).toString());
    if (!backend || *backend == ExtensionSecretBackend::SessionMemory) {
        return makeError(QStringLiteral("Choose keyring or passphrase storage"), QStringLiteral("invalid-request"));
    }
    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return {};
        return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
    }
    m_core.adoptScrobbleCredential(id, *backend,
        [id, sharedReply = std::make_shared<IpcServer::Reply>(std::move(reply))](ScrobbleSessions::Result result) {
            if (!*sharedReply) return;
            if (result != ScrobbleSessions::Result::Ok) {
                (*sharedReply)(makeError(scrobbleStorageOutcomeText(result), QStringLiteral("credential-storage-error")));
                return;
            }
            (*sharedReply)({{QStringLiteral("id"), id}, {QStringLiteral("adopted"), true}});
        });
    return {};
}

static QStringList backlogDestinationIds(const QJsonObject &args)
{
    const auto ids = args.value(QStringLiteral("destination_ids"));
    const auto id = args.value(QStringLiteral("id"));
    if (ids.isUndefined()) {
        const QString single = id.toString();
        if (single.isEmpty() || single != single.trimmed()) return {};
        return {single};
    }
    if (!ids.isArray() || !id.isUndefined()) return {};
    QStringList result;
    for (const auto &value : ids.toArray()) {
        const QString key = value.toString();
        if (!value.isString() || key != key.trimmed()) return {};
        if (!key.isEmpty() && !result.contains(key)) result.append(key);
    }
    return result;
}

void RuntimeIpcV2::uploadScrobbleBacklog(const QStringList &ids)
{
    const auto destinations = m_core.scrobbleDestinations();
    for (const auto &id : ids) {
        const auto *dest = destinations.find(id);
        if (!dest || !dest->enabled) continue;
        if (dest->type == ScrobbleDestination::Type::LastFm) {
            if (m_core.m_lastFmScrobbler)
                QMetaObject::invokeMethod(m_core.m_lastFmScrobbler, &LastFmScrobbler::uploadBacklog, Qt::QueuedConnection);
        } else if (m_core.m_listenBrainzHub) {
            m_core.m_listenBrainzHub->uploadBacklog(id);
        }
    }
}

QJsonObject RuntimeIpcV2::handleScrobblerRetryPending(const QJsonObject &args)
{
    const auto ids = backlogDestinationIds(args);
    if (ids.isEmpty()) {
        return makeError(QStringLiteral("Select a scrobbler destination"), QStringLiteral("invalid-request"));
    }
    if (m_core.scrobbleOffline()) {
        return makeError(QStringLiteral("Turn off Offline mode to retry pending scrobbles"), QStringLiteral("offline"));
    }

    // Validate the complete scope before waking any worker. A disabled server keeps its queue.
    const auto destinations = m_core.scrobbleDestinations();
    QStringList enabled;
    for (const auto &id : ids) {
        const auto *dest = destinations.find(id);
        if (!dest || m_core.m_removingScrobblers.contains(id)) {
            return makeError(QStringLiteral("Scrobbler destination unavailable"), QStringLiteral("not-found"));
        }
        if (!dest->enabled) continue;
        const bool lastFm = dest->type == ScrobbleDestination::Type::LastFm;
        if (m_core.m_shutdownStarted || (lastFm ? !m_core.m_lastFmScrobbler : !m_core.m_listenBrainzHub)) {
            return makeError(QStringLiteral("Scrobbler unavailable"), QStringLiteral("busy"));
        }
        enabled.append(id);
    }
    if (enabled.isEmpty()) {
        return makeError(QStringLiteral("Select an enabled scrobbler to retry"), QStringLiteral("disabled"));
    }
    uploadScrobbleBacklog(enabled);
    publishDomainEvent(QStringLiteral("scrobble"), {QStringLiteral("retry")}, {
        {QStringLiteral("destinations"), QJsonArray::fromStringList(enabled)},
    });
    return {
        {QStringLiteral("retried"), true},
        {QStringLiteral("destinations"), QJsonArray::fromStringList(ids)},
        {QStringLiteral("enabled_destinations"), QJsonArray::fromStringList(enabled)},
    };
}

QJsonObject RuntimeIpcV2::handleScrobblerClearBacklog(const QJsonObject &args)
{
    const auto destIds = backlogDestinationIds(args);
    if (destIds.isEmpty()) {
        return makeError(QStringLiteral("scrobbler-clear-backlog requires at least one destination id"),
                         QStringLiteral("invalid-request"));
    }
    // History acts on configured rows. Maintenance clients may explicitly clear orphaned obligations.
    if (args.value(QStringLiteral("require_configured")).toBool()) {
        const auto destinations = m_core.scrobbleDestinations();
        for (const auto &id : destIds) {
            if (!destinations.find(id) || m_core.m_removingScrobblers.contains(id)) {
                return makeError(QStringLiteral("Scrobbler destination unavailable"), QStringLiteral("not-found"));
            }
        }
    }
    int cleared = 0;
    if (m_core.m_delivery != nullptr) {
        cleared = m_core.m_delivery->clearPending(destIds);
        if (cleared < 0) {
            return makeError(m_core.m_delivery->lastError().isEmpty()
                ? QStringLiteral("Failed to clear pending scrobbles")
                : m_core.m_delivery->lastError());
        }
    } else if (m_core.m_listenHistory != nullptr) {
        cleared = m_core.m_listenHistory->clearPending(destIds);
        if (cleared < 0) {
            return makeError(m_core.m_listenHistory->lastError().isEmpty()
                ? QStringLiteral("Failed to clear pending scrobbles")
                : m_core.m_listenHistory->lastError());
        }
    } else {
        return makeError(QStringLiteral("Scrobble backlog unavailable"));
    }
    publishDomainEvent(QStringLiteral("scrobble"), {QStringLiteral("backlog")}, {
        {QStringLiteral("cleared"), cleared},
    });
    return {
        {QStringLiteral("cleared"), cleared},
        {QStringLiteral("destinations"), QJsonArray::fromStringList(destIds)},
    };
}

QJsonObject RuntimeIpcV2::backfillStatusJson() const
{
    const AppCore::BackfillStatus bf = m_core.backfillStatus();
    const int imported = bf.storedTotal > 0 ? bf.storedTotal : bf.inserted;
    double progress = 0.0;
    if (bf.totalListens > 0) {
        const double num = static_cast<double>(imported > 0 ? imported : bf.processed);
        progress = std::clamp(num / static_cast<double>(bf.totalListens), 0.0, 1.0);
    }
    return {
        {QStringLiteral("running"), bf.running || m_core.m_backfillCredentialPending},
        {QStringLiteral("service"), bf.service},
        {QStringLiteral("progress"), progress},
        {QStringLiteral("imported"), imported},
        {QStringLiteral("total"), bf.totalListens},
        {QStringLiteral("message"), bf.lastMessage},
        {QStringLiteral("can_resume_lb"), m_core.canResumeListenBrainzBackfill()},
        // Backwards-compatible fields.
        {QStringLiteral("processed"), bf.processed},
        {QStringLiteral("inserted"), bf.inserted},
        {QStringLiteral("stored_total"), bf.storedTotal},
        {QStringLiteral("reached_ts"), bf.reachedTs},
        {QStringLiteral("total_listens"), bf.totalListens},
    };
}

QString RuntimeIpcV2::scrobbleDestinationKind(const ScrobbleDestination &d) const
{
    if (d.id == ScrobbleDestinationConfig::lastFmId() || d.type == ScrobbleDestination::Type::LastFm) {
        return QStringLiteral("lastfm");
    }
    if (d.id == ScrobbleDestinationConfig::listenBrainzId()) {
        return QStringLiteral("listenbrainz");
    }
    const QString hint = m_core.scrobbleSettings().setting(
        QStringLiteral("scrobble.destination.%1.kind").arg(d.id)).trimmed().toLower();
    if (hint == QLatin1String("maloja") || hint == QLatin1String("listenbrainz") || hint == QLatin1String("custom")) {
        return hint;
    }
    if (d.name.contains(QLatin1String("maloja"), Qt::CaseInsensitive)) {
        return QStringLiteral("maloja");
    }
    return QStringLiteral("custom");
}

QString RuntimeIpcV2::scrobbleDestinationUsername(const ScrobbleDestination &d) const
{
    if (m_core.m_scrobbleSessions != nullptr) {
        const QString acct = m_core.m_scrobbleSessions->status(d.id).account.trimmed();
        if (!acct.isEmpty()) return acct;
    }
    if (d.id == ScrobbleDestinationConfig::lastFmId()) {
        return m_core.scrobbleSettings().setting(QStringLiteral("lastfm.username")).trimmed();
    }
    if (d.id == ScrobbleDestinationConfig::listenBrainzId()) {
        return m_core.scrobbleSettings().setting(QStringLiteral("listenbrainz.username")).trimmed();
    }
    return m_core.scrobbleSettings().setting(
        QStringLiteral("scrobble.destination.%1.username").arg(d.id)).trimmed();
}

QJsonObject RuntimeIpcV2::serializeScrobbleDestination(const ScrobbleDestination &d, int queuedCount, int sentCount,
                                                       bool offline) const
{
    ScrobbleSessions::Status sessStatus;
    if (m_core.m_scrobbleSessions != nullptr) {
        sessStatus = m_core.m_scrobbleSessions->status(d.id);
    }
    const bool tokenSet = sessStatus.backend.has_value() || sessStatus.legacyActive || sessStatus.environmentActive;
    const QString kind = scrobbleDestinationKind(d);
    const QString username = scrobbleDestinationUsername(d);
    const QString endpoint = d.type == ScrobbleDestination::Type::LastFm
        ? QStringLiteral("https://ws.audioscrobbler.com/2.0/")
        : d.apiRoot;
    const QString lastError = m_scrobbleLastErrors.value(d.id);
    const QString lastTestStatus = m_scrobbleLastTestStatus.value(d.id);

    QString statusText;
    if (m_core.m_removingScrobblers.contains(d.id)) {
        statusText = QStringLiteral("Removing...");
    } else if (!lastError.isEmpty()) {
        statusText = lastError;
    } else if (!lastTestStatus.isEmpty()) {
        statusText = lastTestStatus;
    } else if (offline) {
        statusText = QStringLiteral("Offline (buffering locally)");
    } else if (!tokenSet) {
        statusText = QStringLiteral("Not authenticated");
    } else if (!d.enabled) {
        statusText = QStringLiteral("Disabled");
    } else if (!username.isEmpty()) {
        statusText = QStringLiteral("Connected as %1").arg(username);
    } else {
        statusText = QStringLiteral("Ready");
    }

    QString storageBackend = QStringLiteral("none");
    if (sessStatus.backend.has_value()) {
        storageBackend = vaultBackendRpcName(*sessStatus.backend);
    } else if (sessStatus.legacyActive) {
        storageBackend = QStringLiteral("legacy");
    } else if (sessStatus.environmentActive) {
        storageBackend = QStringLiteral("environment");
    }

    const bool removing = m_core.m_removingScrobblers.contains(d.id);
    const QString health = removing ? QStringLiteral("busy")
        : offline ? QStringLiteral("unanswered")
        : m_scrobbleHealth.value(d.id, !lastError.isEmpty() || (d.enabled && !tokenSet)
            ? QStringLiteral("bad") : !lastTestStatus.isEmpty() ? QStringLiteral("good") : QStringLiteral("unknown"));
    return {
        {QStringLiteral("id"), d.id},
        {QStringLiteral("health"), health},
        {QStringLiteral("can_adopt"), sessStatus.legacyActive && !removing},
        {QStringLiteral("can_resume"), tokenSet && !removing && (!d.enabled || !lastError.isEmpty())},
        {QStringLiteral("kind"), kind},
        {QStringLiteral("type"),
         d.type == ScrobbleDestination::Type::LastFm ? QStringLiteral("lastfm") : QStringLiteral("listenbrainz")},
        {QStringLiteral("name"), d.name},
        {QStringLiteral("enabled"), d.enabled},
        {QStringLiteral("authenticated"), tokenSet},
        {QStringLiteral("token_set"), tokenSet},
        {QStringLiteral("username"), username},
        {QStringLiteral("endpoint"), endpoint},
        {QStringLiteral("api_root"), d.apiRoot},
        {QStringLiteral("reserved"), d.isReserved()},
        {QStringLiteral("status_text"), statusText},
        {QStringLiteral("queued_count"), queuedCount},
        {QStringLiteral("pending"), queuedCount},
        {QStringLiteral("sent"), sentCount},
        {QStringLiteral("last_error"), lastError},
        {QStringLiteral("storage_backend"), storageBackend},
    };
}

QJsonObject RuntimeIpcV2::handleScrobblersStatus()
{
    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return {};
        return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
    }

    const bool offline = m_core.scrobbleOffline();
    const ScrobbleDestinationSet destinations = m_core.scrobbleDestinations();
    const QJsonObject backfill = backfillStatusJson();

    struct CountsOut {
        QHash<QString, int> pending;
        QHash<QString, int> sent;
    };

    auto *ctx = new QObject(this);
    ensureLibraryReader()->read(
        ctx, 1,
        [destinations](LibraryReader::Stores &stores) -> CountsOut {
            CountsOut out;
            for (const ScrobbleDestination &d : destinations.items) {
                out.pending.insert(d.id, stores.deliveryCount(d.id, false));
                out.sent.insert(d.id, stores.deliveryCount(d.id, true));
            }
            return out;
        },
        [this, ctx, offline, destinations, backfill, reply = std::move(reply)](Async::Result<CountsOut> res) mutable {
            ctx->deleteLater();
            if (!res.ok() || !res.value) {
                reply(makeError(res.error.message.isEmpty() ? QStringLiteral("Scrobblers status failed") : res.error.message));
                return;
            }
            QJsonArray arr;
            for (const ScrobbleDestination &d : destinations.items) {
                arr.append(serializeScrobbleDestination(
                    d, res.value->pending.value(d.id, 0), res.value->sent.value(d.id, 0), offline));
            }
            reply({
                {QStringLiteral("offline"), offline},
                {QStringLiteral("scrobble_percent"), 50},
                {QStringLiteral("scrobble_min_secs"), 240},
                {QStringLiteral("destinations"), arr},
                {QStringLiteral("backfill"), backfill},
            });
        });
    return {};
}

QJsonObject RuntimeIpcV2::handleScrobblersSetOffline(const QJsonObject &args)
{
    if (!args.value(QStringLiteral("offline")).isBool()) {
        return makeError(QStringLiteral("scrobblers-set-offline needs boolean \"offline\""),
                         QStringLiteral("invalid-request"));
    }
    m_core.setScrobbleOffline(args.value(QStringLiteral("offline")).toBool());
    publishDomainEvent(QStringLiteral("scrobble"), {QStringLiteral("offline")}, {
        {QStringLiteral("offline"), m_core.scrobbleOffline()},
    });
    return {{QStringLiteral("offline"), m_core.scrobbleOffline()}};
}

QJsonObject RuntimeIpcV2::handleScrobblerSetEnabled(const QJsonObject &args)
{
    const QString id = args.value(QStringLiteral("id")).toString().trimmed();
    if (id.isEmpty() || !args.value(QStringLiteral("enabled")).isBool()) {
        return makeError(QStringLiteral("scrobbler-set-enabled requires \"id\" and boolean \"enabled\""),
                         QStringLiteral("invalid-request"));
    }
    auto destinations = m_core.scrobbleDestinations();
    if (!destinations.find(id)) {
        return makeError(QStringLiteral("Unknown scrobbler destination"), QStringLiteral("not-found"));
    }
    const bool enabled = args.value(QStringLiteral("enabled")).toBool();
    destinations.setEnabled(id, enabled);
    m_core.setScrobbleDestinations(destinations);
    if (enabled) {
        m_scrobbleLastErrors.remove(id);
    }
    publishDomainEvent(QStringLiteral("scrobble"), {QStringLiteral("destination_enabled")}, {
        {QStringLiteral("id"), id},
        {QStringLiteral("enabled"), enabled},
    });
    return {
        {QStringLiteral("id"), id},
        {QStringLiteral("enabled"), enabled},
    };
}

QJsonObject RuntimeIpcV2::handleScrobblerAdd(const QJsonObject &args)
{
    QString rawToken = args.value(QStringLiteral("token")).toString();
    const auto wipeToken = qScopeGuard([&rawToken] { wipeQString(rawToken); });

    const QString kindRaw = args.value(QStringLiteral("kind")).toString().trimmed().toLower();
    const QString kind = kindRaw.isEmpty() ? QStringLiteral("custom") : kindRaw;
    if (kind == QLatin1String("lastfm")) {
        return makeError(QStringLiteral("Last.fm is a built-in destination; configure it directly instead of adding a new one."),
                         QStringLiteral("invalid-request"));
    }
    if (kind != QLatin1String("listenbrainz") && kind != QLatin1String("maloja") && kind != QLatin1String("custom")) {
        return makeError(QStringLiteral("scrobbler-add \"kind\" must be listenbrainz, maloja, or custom"),
                         QStringLiteral("invalid-request"));
    }

    QString endpointRaw = args.value(QStringLiteral("endpoint")).toString().trimmed();
    if (endpointRaw.isEmpty()) endpointRaw = args.value(QStringLiteral("api_root")).toString().trimmed();
    if (endpointRaw.isEmpty()) endpointRaw = args.value(QStringLiteral("url")).toString().trimmed();
    if (endpointRaw.isEmpty()) {
        return makeError(QStringLiteral("scrobbler-add requires a server \"endpoint\""),
                         QStringLiteral("invalid-request"));
    }

    const ListenBrainzUrl::Normalized normalized = ListenBrainzUrl::normalizeBase(endpointRaw);
    if (!normalized.valid) {
        return makeError(normalized.error.isEmpty() ? QStringLiteral("Invalid server endpoint URL") : normalized.error,
                         QStringLiteral("invalid-request"));
    }

    std::optional<ExtensionSecretBackend> explicitBackend;
    if (args.contains(QStringLiteral("backend")) && !args.value(QStringLiteral("backend")).toString().trimmed().isEmpty()) {
        explicitBackend = parseVaultBackend(args.value(QStringLiteral("backend")).toString());
        if (!explicitBackend) {
            return makeError(QStringLiteral("Invalid credential storage backend; expected keyring, passphrase, or memory"),
                             QStringLiteral("invalid-request"));
        }
    }

    const QString nameArg = args.value(QStringLiteral("name")).toString().trimmed();
    const QString username = args.value(QStringLiteral("username")).toString().trimmed();
    const bool enabled = args.value(QStringLiteral("enabled")).toBool(false);

    ScrobbleDestinationSet minted;
    const QString id = minted.addCustom(nameArg.isEmpty() ? normalized.apiRoot : nameArg, normalized.apiRoot, enabled);
    const ScrobbleDestination *created = minted.find(id);
    if (created == nullptr) {
        return makeError(QStringLiteral("Failed to create scrobbler destination"));
    }
    const ScrobbleDestination dest = *created;

    m_core.saveScrobbleDestination(dest, /*newDestination=*/true);
    if (kind != QLatin1String("custom")) {
        m_core.scrobbleSettings().setSetting(QStringLiteral("scrobble.destination.%1.kind").arg(id), kind);
    }
    if (!username.isEmpty()) {
        m_core.scrobbleSettings().setSetting(QStringLiteral("scrobble.destination.%1.username").arg(id), username);
    }

    const QString trimmedToken = rawToken.trimmed();
    QString tokenCopy = trimmedToken;
    const auto wipeCopy = qScopeGuard([&tokenCopy] { wipeQString(tokenCopy); });
    wipeQString(rawToken);

    if (tokenCopy.isEmpty()) {
        publishDomainEvent(QStringLiteral("scrobble"), {QStringLiteral("destinations")}, {
            {QStringLiteral("id"), id},
        });
        return {
            {QStringLiteral("id"), id},
            {QStringLiteral("destination"), serializeScrobbleDestination(dest, 0, 0, m_core.scrobbleOffline())},
        };
    }

    auto secretVal = ScrobbleSessions::secret(std::move(tokenCopy));
    wipeQString(tokenCopy);
    if (!secretVal) {
        return makeError(QStringLiteral("Enter a valid single-line token of up to 16 KiB."),
                         QStringLiteral("invalid-request"));
    }

    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return {};
        return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
    }

    ExtensionSecretBackend chosenBackend = explicitBackend.value_or(
        m_core.m_extensions != nullptr ? m_core.m_extensions->secretStatus().backend : ExtensionSecretBackend::Keyring);
    if (!explicitBackend && chosenBackend == ExtensionSecretBackend::Passphrase
        && !m_core.scrobbleSecrets().vaultState().unlocked) {
        chosenBackend = ExtensionSecretBackend::SessionMemory;
    }

    auto sharedReply = std::make_shared<IpcServer::Reply>(std::move(reply));
    auto finishStore = [this, id, dest, sharedReply](ScrobbleSessions::Result result) mutable {
        if (!*sharedReply) return;
        publishDomainEvent(QStringLiteral("scrobble"), {QStringLiteral("destinations"), QStringLiteral("credentials")}, {
            {QStringLiteral("id"), id},
        });
        if (result != ScrobbleSessions::Result::Ok) {
            (*sharedReply)(makeError(scrobbleStorageOutcomeText(result), QStringLiteral("credential-storage-error")));
            return;
        }
        (*sharedReply)({
            {QStringLiteral("id"), id},
            {QStringLiteral("destination"), serializeScrobbleDestination(dest, 0, 0, m_core.scrobbleOffline())},
        });
    };

    m_core.storeScrobbleCredential(
        id, chosenBackend, secretVal,
        [this, id, explicitBackend, chosenBackend, secretVal, finishStore = std::move(finishStore)](ScrobbleSessions::Result result) mutable {
            if (result != ScrobbleSessions::Result::Ok && !explicitBackend
                && chosenBackend != ExtensionSecretBackend::SessionMemory) {
                const ExtensionSecretBackend fallback = m_core.scrobbleSecrets().vaultState().unlocked
                    ? ExtensionSecretBackend::Passphrase
                    : ExtensionSecretBackend::SessionMemory;
                m_core.storeScrobbleCredential(id, fallback, std::move(secretVal), std::move(finishStore));
                return;
            }
            finishStore(result);
        });
    return {};
}

QJsonObject RuntimeIpcV2::handleScrobblerRemove(const QJsonObject &args)
{
    const QString id = args.value(QStringLiteral("id")).toString().trimmed();
    if (id.isEmpty()) {
        return makeError(QStringLiteral("scrobbler-remove requires \"id\""), QStringLiteral("invalid-request"));
    }
    const auto destinations = m_core.scrobbleDestinations();
    const ScrobbleDestination *dest = destinations.find(id);
    if (dest == nullptr) {
        return makeError(QStringLiteral("Unknown scrobbler destination"), QStringLiteral("not-found"));
    }
    if (dest->isReserved() || !ScrobbleDestinationConfig::isCustomId(id)) {
        return makeError(QStringLiteral("Built-in scrobbler destinations cannot be removed."),
                         QStringLiteral("invalid-request"));
    }
    if (m_core.m_removingScrobblers.contains(id)) {
        return makeError(QStringLiteral("This scrobbler destination is already being removed."),
                         QStringLiteral("busy"));
    }

    auto conn = std::make_shared<QMetaObject::Connection>();
    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply([conn] {
        QObject::disconnect(*conn);
    }) : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return {};
        return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
    }
    auto sharedReply = std::make_shared<IpcServer::Reply>(std::move(reply));

    *conn = connect(&m_core, &AppCore::scrobbleRemovalChanged, this,
                    [this, id, conn, sharedReply](const QString &changedId, ScrobbleRemovalStatus status) mutable {
                        if (changedId != id || status.stage == ScrobbleRemovalStatus::Stage::Removing) {
                            return;
                        }
                        QObject::disconnect(*conn);
                        if (!*sharedReply) return;
                        if (status.stage == ScrobbleRemovalStatus::Stage::Removed) {
                            m_core.scrobbleSettings().removeSetting(QStringLiteral("scrobble.destination.%1.kind").arg(id));
                            m_core.scrobbleSettings().removeSetting(QStringLiteral("scrobble.destination.%1.username").arg(id));
                            m_scrobbleLastErrors.remove(id);
                            m_scrobbleLastTestStatus.remove(id);
                            publishDomainEvent(QStringLiteral("scrobble"), {QStringLiteral("destinations")}, {
                                {QStringLiteral("id"), id},
                                {QStringLiteral("removed"), true},
                            });
                            (*sharedReply)({
                                {QStringLiteral("id"), id},
                                {QStringLiteral("removed"), true},
                            });
                            return;
                        }
                        QString errMsg = QStringLiteral("Failed to remove scrobbler destination.");
                        if (status.stage == ScrobbleRemovalStatus::Stage::CredentialFailed) {
                            errMsg = scrobbleStorageOutcomeText(status.credential);
                        } else if (status.stage == ScrobbleRemovalStatus::Stage::HistoryFailed
                                   || status.stage == ScrobbleRemovalStatus::Stage::HistoryQueueFailed) {
                            errMsg = QStringLiteral("Failed to remove scrobbler delivery history.");
                        } else if (status.stage == ScrobbleRemovalStatus::Stage::ConfigurationFailed) {
                            errMsg = QStringLiteral("Failed to save updated scrobbler configuration.");
                        }
                        (*sharedReply)(makeError(errMsg));
                    });

    m_core.removeScrobbleDestination(id);
    return {};
}

QJsonObject RuntimeIpcV2::handleScrobblerCredentialsSet(const QJsonObject &args)
{
    QString rawToken = args.value(QStringLiteral("token")).toString();
    QString rawApiKey = args.value(QStringLiteral("api_key")).toString();
    QString rawApiSecret = args.contains(QStringLiteral("api_secret"))
        ? args.value(QStringLiteral("api_secret")).toString()
        : args.value(QStringLiteral("shared_secret")).toString();
    const auto wipeAllSecrets = qScopeGuard([&rawToken, &rawApiKey, &rawApiSecret] {
        wipeQString(rawToken);
        wipeQString(rawApiKey);
        wipeQString(rawApiSecret);
    });

    const QString id = args.value(QStringLiteral("id")).toString().trimmed();
    if (id.isEmpty()) {
        return makeError(QStringLiteral("scrobbler-credentials-set requires \"id\""),
                         QStringLiteral("invalid-request"));
    }
    const auto destinations = m_core.scrobbleDestinations();
    const ScrobbleDestination *existing = destinations.find(id);
    if (existing == nullptr) {
        return makeError(QStringLiteral("Unknown scrobbler destination"), QStringLiteral("not-found"));
    }

    const bool hasUsername = args.contains(QStringLiteral("username"));
    const QString username = args.value(QStringLiteral("username")).toString().trimmed();
    const bool hasEndpoint = args.contains(QStringLiteral("endpoint")) || args.contains(QStringLiteral("api_root"));
    const QString endpointRaw = args.contains(QStringLiteral("endpoint"))
        ? args.value(QStringLiteral("endpoint")).toString().trimmed()
        : args.value(QStringLiteral("api_root")).toString().trimmed();
    const bool hasToken = args.contains(QStringLiteral("token"));
    const bool clearToken = args.value(QStringLiteral("clear_token")).toBool(false)
        || args.value(QStringLiteral("disconnect")).toBool(false);
    const bool hasApiKey = args.contains(QStringLiteral("api_key"));
    const bool hasApiSecret = args.contains(QStringLiteral("api_secret")) || args.contains(QStringLiteral("shared_secret"));

    if (id == ScrobbleDestinationConfig::lastFmId()) {
        if (hasApiKey) {
            QString k = rawApiKey.trimmed();
            const auto wipeK = qScopeGuard([&k] { wipeQString(k); });
            if (k.isEmpty()) m_core.scrobbleSettings().removeSetting(QStringLiteral("lastfm.apiKey"));
            else m_core.scrobbleSettings().setSetting(QStringLiteral("lastfm.apiKey"), k);
        }
        if (hasApiSecret) {
            QString s = rawApiSecret.trimmed();
            const auto wipeS = qScopeGuard([&s] { wipeQString(s); });
            if (s.isEmpty()) m_core.scrobbleSettings().removeSetting(QStringLiteral("lastfm.sharedSecret"));
            else m_core.scrobbleSettings().setSetting(QStringLiteral("lastfm.sharedSecret"), s);
        }
        if (hasUsername) {
            if (username.isEmpty()) m_core.scrobbleSettings().removeSetting(QStringLiteral("lastfm.username"));
            else m_core.scrobbleSettings().setSetting(QStringLiteral("lastfm.username"), username);
        }
        if (clearToken) {
            auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
            if (!reply) {
                if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return {};
                return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
            }
            m_core.disconnectScrobbleCredential(id, [this, id, reply = std::move(reply)](ScrobbleSessions::Result result) mutable {
                if (result != ScrobbleSessions::Result::Ok) {
                    reply(makeError(scrobbleStorageOutcomeText(result)));
                    return;
                }
                publishDomainEvent(QStringLiteral("scrobble"), {QStringLiteral("credentials")}, {{QStringLiteral("id"), id}});
                reply({{QStringLiteral("id"), id}, {QStringLiteral("token_set"), false}});
            });
            return {};
        }
        if (hasToken && !rawToken.trimmed().isEmpty() && !hasApiKey && !hasApiSecret && !hasUsername) {
            return makeError(QStringLiteral("Last.fm sessions are created via browser authentication (scrobbler-lastfm-auth-begin)."),
                             QStringLiteral("invalid-request"));
        }
        m_core.reconfigureScrobblers();
        m_scrobbleLastErrors.remove(id);
        publishDomainEvent(QStringLiteral("scrobble"), {QStringLiteral("credentials")}, {{QStringLiteral("id"), id}});
        const auto st = m_core.m_scrobbleSessions->status(id);
        const bool tokenSet = st.backend.has_value() || st.legacyActive || st.environmentActive;
        return {
            {QStringLiteral("id"), id},
            {QStringLiteral("token_set"), tokenSet},
        };
    }

    // ListenBrainz / custom destination.
    ScrobbleDestination updated = *existing;
    bool destModified = false;
    if (hasEndpoint) {
        const ListenBrainzUrl::Normalized normalized = ListenBrainzUrl::normalizeBase(endpointRaw);
        if (!normalized.valid) {
            return makeError(normalized.error.isEmpty() ? QStringLiteral("Invalid endpoint URL") : normalized.error,
                             QStringLiteral("invalid-request"));
        }
        if (updated.isReserved() && normalized.apiRoot != ListenBrainzUrl::officialApiRoot()) {
            return makeError(QStringLiteral("Built-in ListenBrainz endpoint cannot be changed."),
                             QStringLiteral("invalid-request"));
        }
        if (updated.apiRoot != normalized.apiRoot) {
            updated.apiRoot = normalized.apiRoot;
            destModified = true;
        }
    }
    if (args.contains(QStringLiteral("name")) && !updated.isReserved()) {
        const QString newName = args.value(QStringLiteral("name")).toString().trimmed();
        if (!newName.isEmpty() && newName != updated.name) {
            updated.name = newName;
            destModified = true;
        }
    }
    if (destModified) {
        m_core.saveScrobbleDestination(updated, /*newDestination=*/false);
    }
    if (hasUsername) {
        const QString userKey = id == ScrobbleDestinationConfig::listenBrainzId()
            ? QStringLiteral("listenbrainz.username")
            : QStringLiteral("scrobble.destination.%1.username").arg(id);
        if (username.isEmpty()) m_core.scrobbleSettings().removeSetting(userKey);
        else m_core.scrobbleSettings().setSetting(userKey, username);
    }

    if (clearToken) {
        auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
        if (!reply) {
            if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return {};
            return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
        }
        m_core.disconnectScrobbleCredential(id, [this, id, reply = std::move(reply)](ScrobbleSessions::Result result) mutable {
            if (result != ScrobbleSessions::Result::Ok) {
                reply(makeError(scrobbleStorageOutcomeText(result)));
                return;
            }
            m_scrobbleLastErrors.remove(id);
            m_scrobbleLastTestStatus.remove(id);
            publishDomainEvent(QStringLiteral("scrobble"), {QStringLiteral("credentials")}, {{QStringLiteral("id"), id}});
            reply({{QStringLiteral("id"), id}, {QStringLiteral("token_set"), false}});
        });
        return {};
    }

    if (!hasToken) {
        publishDomainEvent(QStringLiteral("scrobble"), {QStringLiteral("credentials")}, {{QStringLiteral("id"), id}});
        const auto st = m_core.m_scrobbleSessions->status(id);
        const bool tokenSet = st.backend.has_value() || st.legacyActive || st.environmentActive;
        return {
            {QStringLiteral("id"), id},
            {QStringLiteral("token_set"), tokenSet},
        };
    }

    std::optional<ExtensionSecretBackend> explicitBackend;
    if (args.contains(QStringLiteral("backend")) && !args.value(QStringLiteral("backend")).toString().trimmed().isEmpty()) {
        explicitBackend = parseVaultBackend(args.value(QStringLiteral("backend")).toString());
        if (!explicitBackend) {
            return makeError(QStringLiteral("Invalid credential storage backend; expected keyring, passphrase, or memory"),
                             QStringLiteral("invalid-request"));
        }
    }

    QString trimmedToken = rawToken.trimmed();
    const auto wipeTrimmed = qScopeGuard([&trimmedToken] { wipeQString(trimmedToken); });
    wipeQString(rawToken);
    auto secretVal = ScrobbleSessions::secret(std::move(trimmedToken));
    wipeQString(trimmedToken);
    if (!secretVal) {
        return makeError(QStringLiteral("Enter a valid single-line token of up to 16 KiB."),
                         QStringLiteral("invalid-request"));
    }

    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return {};
        return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
    }

    const auto currentStatus = m_core.m_scrobbleSessions->status(id);
    ExtensionSecretBackend chosenBackend = explicitBackend.value_or(
        currentStatus.backend.value_or(
            m_core.m_extensions != nullptr ? m_core.m_extensions->secretStatus().backend : ExtensionSecretBackend::Keyring));
    if (!explicitBackend && !currentStatus.backend.has_value()
        && chosenBackend == ExtensionSecretBackend::Passphrase
        && !m_core.scrobbleSecrets().vaultState().unlocked) {
        chosenBackend = ExtensionSecretBackend::SessionMemory;
    }

    auto sharedReply = std::make_shared<IpcServer::Reply>(std::move(reply));
    auto finishStore = [this, id, sharedReply](ExtensionSecretBackend usedBackend, ScrobbleSessions::Result result) mutable {
        if (!*sharedReply) return;
        if (result != ScrobbleSessions::Result::Ok) {
            (*sharedReply)(makeError(scrobbleStorageOutcomeText(result), QStringLiteral("credential-storage-error")));
            return;
        }
        m_scrobbleLastErrors.remove(id);
        m_scrobbleLastTestStatus.remove(id);
        publishDomainEvent(QStringLiteral("scrobble"), {QStringLiteral("credentials")}, {{QStringLiteral("id"), id}});
        (*sharedReply)({
            {QStringLiteral("id"), id},
            {QStringLiteral("token_set"), true},
            {QStringLiteral("storage_backend"), vaultBackendRpcName(usedBackend)},
        });
    };

    m_core.storeScrobbleCredential(
        id, chosenBackend, secretVal,
        [this, id, explicitBackend, chosenBackend, secretVal, finishStore = std::move(finishStore)](ScrobbleSessions::Result result) mutable {
            if (result != ScrobbleSessions::Result::Ok && !explicitBackend
                && chosenBackend != ExtensionSecretBackend::SessionMemory) {
                const ExtensionSecretBackend fallback = m_core.scrobbleSecrets().vaultState().unlocked
                    ? ExtensionSecretBackend::Passphrase
                    : ExtensionSecretBackend::SessionMemory;
                m_core.storeScrobbleCredential(id, fallback, std::move(secretVal),
                    [fallback, finishStore = std::move(finishStore)](ScrobbleSessions::Result fallbackResult) mutable {
                        finishStore(fallback, fallbackResult);
                    });
                return;
            }
            finishStore(chosenBackend, result);
        });
    return {};
}

QJsonObject RuntimeIpcV2::handleScrobblerTest(const QJsonObject &args)
{
    const QString id = args.value(QStringLiteral("id")).toString().trimmed();
    if (id.isEmpty()) {
        return makeError(QStringLiteral("scrobbler-test requires \"id\""), QStringLiteral("invalid-request"));
    }
    const auto destinations = m_core.scrobbleDestinations();
    const ScrobbleDestination *dest = destinations.find(id);
    if (dest == nullptr) {
        return makeError(QStringLiteral("Unknown scrobbler destination"), QStringLiteral("not-found"));
    }

    if (dest->type == ScrobbleDestination::Type::LastFm) {
        const auto [key, secret] = m_core.resolvedLastFmCredentials();
        if (key.isEmpty() || secret.isEmpty()) {
            const QString msg = QStringLiteral("Last.fm API key and shared secret are not configured.");
            m_scrobbleLastErrors.insert(id, msg);
            return {
                {QStringLiteral("id"), id},
                {QStringLiteral("passed"), false},
                {QStringLiteral("message"), msg},
            };
        }
        auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
        if (!reply) {
            if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return {};
            return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
        }
        m_core.scrobbleCredentialStatus(id, [this, id, reply = std::move(reply)](ScrobbleSessions::Status st) mutable {
            const bool ok = st.result == ScrobbleSessions::Result::Ok;
            const QString username = !st.account.trimmed().isEmpty()
                ? st.account.trimmed()
                : m_core.scrobbleSettings().setting(QStringLiteral("lastfm.username")).trimmed();
            QString msg;
            if (ok) {
                msg = username.isEmpty()
                    ? QStringLiteral("Last.fm credentials are configured.")
                    : QStringLiteral("Connected as %1").arg(username);
                m_scrobbleLastErrors.remove(id);
                m_scrobbleLastTestStatus.insert(id, msg);
            } else {
                msg = QStringLiteral("Last.fm is not authenticated. Sign in with Last.fm first.");
                m_scrobbleLastErrors.insert(id, msg);
            }
            publishDomainEvent(QStringLiteral("scrobble"), {QStringLiteral("test")}, {{QStringLiteral("id"), id}});
            reply({
                {QStringLiteral("id"), id},
                {QStringLiteral("passed"), ok},
                {QStringLiteral("username"), username},
                {QStringLiteral("message"), msg},
            });
        });
        return {};
    }

    if (dest->apiRoot.isEmpty()) {
        const QString msg = QStringLiteral("Server endpoint URL is required.");
        m_scrobbleLastErrors.insert(id, msg);
        return {
            {QStringLiteral("id"), id},
            {QStringLiteral("passed"), false},
            {QStringLiteral("message"), msg},
        };
    }

    const auto sessStatus = m_core.m_scrobbleSessions->status(id);
    const bool hasCredential = sessStatus.backend.has_value() || sessStatus.legacyActive || sessStatus.environmentActive;
    if (!hasCredential) {
        const QString msg = QStringLiteral("No token configured for this destination.");
        m_scrobbleLastErrors.insert(id, msg);
        return {
            {QStringLiteral("id"), id},
            {QStringLiteral("passed"), false},
            {QStringLiteral("message"), msg},
        };
    }

    if (m_core.scrobbleOffline()) {
        const QString msg = QStringLiteral("Scrobbling is in offline mode. Disable offline mode to test the connection.");
        return {
            {QStringLiteral("id"), id},
            {QStringLiteral("passed"), false},
            {QStringLiteral("message"), msg},
        };
    }

    if (m_core.m_listenBrainzHub == nullptr) {
        return makeError(QStringLiteral("ListenBrainz service is unavailable"), QStringLiteral("unavailable"));
    }

    const quint64 reqId = ++m_nextScrobbleTestId;
    auto conn = std::make_shared<QMetaObject::Connection>();
    auto timer = new QTimer(this);
    timer->setSingleShot(true);
    auto doneFlag = std::make_shared<bool>(false);

    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply([conn, timer, doneFlag] {
        *doneFlag = true;
        QObject::disconnect(*conn);
        timer->stop();
        timer->deleteLater();
    }) : IpcServer::Reply{};
    if (!reply) {
        timer->deleteLater();
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return {};
        return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
    }
    auto sharedReply = std::make_shared<IpcServer::Reply>(std::move(reply));

    *conn = connect(m_core.m_listenBrainzHub, &ListenBrainzHub::tokenValidated, this,
                    [this, id, reqId, conn, timer, doneFlag, sharedReply](
                        const QString &destId, quint64 ansId, const ScrobbleTestResult &result) mutable {
                        if (*doneFlag || destId != id || ansId != reqId) return;
                        *doneFlag = true;
                        QObject::disconnect(*conn);
                        timer->stop();
                        timer->deleteLater();

                        bool passed = false;
                        QString msg;
                        switch (result.outcome) {
                        case ScrobbleTestResult::Outcome::Accepted:
                            passed = true;
                            msg = result.userName.isEmpty()
                                ? QStringLiteral("Credential accepted.")
                                : QStringLiteral("Connected as %1").arg(result.userName);
                            m_scrobbleLastErrors.remove(id);
                            m_scrobbleLastTestStatus.insert(id, msg);
                            if (!result.userName.trimmed().isEmpty()) {
                                const QString userKey = id == ScrobbleDestinationConfig::listenBrainzId()
                                    ? QStringLiteral("listenbrainz.username")
                                    : QStringLiteral("scrobble.destination.%1.username").arg(id);
                                m_core.scrobbleSettings().setSetting(userKey, result.userName.trimmed());
                            }
                            break;
                        case ScrobbleTestResult::Outcome::Rejected:
                            msg = QStringLiteral("Token rejected by server.");
                            m_scrobbleLastErrors.insert(id, msg);
                            break;
                        case ScrobbleTestResult::Outcome::StorageUnavailable:
                            msg = result.error.isEmpty()
                                ? QStringLiteral("Credential storage is unavailable.")
                                : result.error;
                            m_scrobbleLastErrors.insert(id, msg);
                            break;
                        case ScrobbleTestResult::Outcome::Unanswered:
                            msg = result.error.isEmpty()
                                ? QStringLiteral("No answer from server.")
                                : result.error;
                            m_scrobbleLastErrors.insert(id, msg);
                            break;
                        }
                        m_scrobbleHealth.insert(id, passed ? QStringLiteral("good")
                            : result.outcome == ScrobbleTestResult::Outcome::Unanswered
                            ? QStringLiteral("unanswered") : QStringLiteral("bad"));
                        publishDomainEvent(QStringLiteral("scrobble"), {QStringLiteral("test")}, {{QStringLiteral("id"), id}});
                        if (*sharedReply) {
                            (*sharedReply)({
                                {QStringLiteral("id"), id},
                                {QStringLiteral("passed"), passed},
                                {QStringLiteral("username"), result.userName},
                                {QStringLiteral("message"), msg},
                            });
                        }
                    });

    connect(timer, &QTimer::timeout, this, [this, id, conn, timer, doneFlag, sharedReply]() mutable {
        if (*doneFlag) return;
        *doneFlag = true;
        QObject::disconnect(*conn);
        timer->deleteLater();
        const QString msg = QStringLiteral("Timed out waiting for scrobbler test response.");
        m_scrobbleHealth.insert(id, QStringLiteral("unanswered"));
        m_scrobbleLastErrors.insert(id, msg);
        if (*sharedReply) {
            (*sharedReply)({
                {QStringLiteral("id"), id},
                {QStringLiteral("passed"), false},
                {QStringLiteral("message"), msg},
            });
        }
    });
    timer->start(15'000);

    m_core.testScrobbleCredential(id, reqId, dest->apiRoot);
    return {};
}

QJsonObject RuntimeIpcV2::handleScrobblerLastFmAuthBegin(const QJsonObject &args)
{
    const auto [apiKey, apiSecret] = m_core.resolvedLastFmCredentials();
    if (apiKey.isEmpty() || apiSecret.isEmpty()) {
        const QString msg = QStringLiteral("Last.fm API key and shared secret are not configured.");
        return {
            {QStringLiteral("error"), msg},
            {QStringLiteral("code"), QStringLiteral("not-configured")},
            {QStringLiteral("message"), msg},
        };
    }

    std::optional<ExtensionSecretBackend> explicitBackend;
    if (args.contains(QStringLiteral("backend")) && !args.value(QStringLiteral("backend")).toString().trimmed().isEmpty()) {
        explicitBackend = parseVaultBackend(args.value(QStringLiteral("backend")).toString());
        if (!explicitBackend) {
            return makeError(QStringLiteral("Invalid credential storage backend; expected keyring, passphrase, or memory"),
                             QStringLiteral("invalid-request"));
        }
    }
    ExtensionSecretBackend backend = explicitBackend.value_or(
        m_core.m_extensions != nullptr ? m_core.m_extensions->secretStatus().backend : ExtensionSecretBackend::Keyring);
    if (!explicitBackend && backend == ExtensionSecretBackend::Passphrase
        && !m_core.scrobbleSecrets().vaultState().unlocked) {
        backend = ExtensionSecretBackend::SessionMemory;
    }

    auto urlConn = std::make_shared<QMetaObject::Connection>();
    auto failConn = std::make_shared<QMetaObject::Connection>();
    auto timer = new QTimer(this);
    timer->setSingleShot(true);
    auto doneFlag = std::make_shared<bool>(false);

    auto cleanup = [urlConn, failConn, timer] {
        QObject::disconnect(*urlConn);
        QObject::disconnect(*failConn);
        timer->stop();
        timer->deleteLater();
    };

    auto reply = m_core.m_ipc ? m_core.m_ipc->deferAuthUrlReply([doneFlag, cleanup] {
        *doneFlag = true;
        cleanup();
    }) : IpcServer::Reply{};
    if (!reply) {
        timer->deleteLater();
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return {};
        return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
    }
    auto sharedReply = std::make_shared<IpcServer::Reply>(std::move(reply));

    *urlConn = connect(&m_core, &AppCore::lastFmAuthenticationUrlReady, this,
                       [doneFlag, cleanup, sharedReply](const QUrl &url) mutable {
                           if (*doneFlag) return;
                           *doneFlag = true;
                           cleanup();
                           if (*sharedReply) {
                               (*sharedReply)({
                                   {QStringLiteral("url"), url.toString(QUrl::FullyEncoded)},
                                   {QStringLiteral("message"),
                                    QStringLiteral("Open the authorization URL in your browser to complete Last.fm sign-in.")},
                               });
                           }
                       });

    *failConn = connect(&m_core, &AppCore::lastFmAuthenticationFailed, this,
                        [doneFlag, cleanup, sharedReply](const QString &message) mutable {
                            if (*doneFlag) return;
                            *doneFlag = true;
                            cleanup();
                            if (*sharedReply) {
                                const QString msg = message.isEmpty()
                                    ? QStringLiteral("Last.fm authentication failed.")
                                    : message;
                                (*sharedReply)({
                                    {QStringLiteral("error"), msg},
                                    {QStringLiteral("code"), QStringLiteral("auth-failed")},
                                    {QStringLiteral("message"), msg},
                                });
                            }
                        });

    connect(timer, &QTimer::timeout, this, [doneFlag, cleanup, sharedReply]() mutable {
        if (*doneFlag) return;
        *doneFlag = true;
        cleanup();
        if (*sharedReply) {
            const QString msg = QStringLiteral("Timed out waiting for Last.fm authorization URL.");
            (*sharedReply)({
                {QStringLiteral("error"), msg},
                {QStringLiteral("code"), QStringLiteral("timeout")},
                {QStringLiteral("message"), msg},
            });
        }
    });
    timer->start(15'000);

    m_core.startLastFmAuthentication(backend);
    return {};
}

QJsonObject RuntimeIpcV2::handleScrobblerBackfillStart(const QJsonObject &args)
{
    const QString service = args.value(QStringLiteral("service")).toString().trimmed().toLower();
    if (service.isEmpty()) {
        return makeError(QStringLiteral("scrobbler-backfill-start requires \"service\" (listenbrainz or lastfm)"),
                         QStringLiteral("invalid-request"));
    }
    const QString result = m_core.startBackfill(service);
    if (result == QLatin1String("unknown-service")) {
        return makeError(QStringLiteral("Unknown backfill service; expected listenbrainz or lastfm"),
                         QStringLiteral("invalid-request"));
    }
    return {
        {QStringLiteral("service"), service},
        {QStringLiteral("result"), result},
        {QStringLiteral("backfill"), backfillStatusJson()},
    };
}

QJsonObject RuntimeIpcV2::handleScrobblerBackfillCancel()
{
    m_core.cancelBackfill();
    return {
        {QStringLiteral("canceled"), true},
        {QStringLiteral("backfill"), backfillStatusJson()},
    };
}

QJsonObject RuntimeIpcV2::handleScrobblerBackfillReset(const QJsonObject &args)
{
    const QString service = args.value(QStringLiteral("service")).toString().trimmed().toLower();
    if (service.isEmpty()) {
        return makeError(QStringLiteral("scrobbler-backfill-reset requires \"service\" (listenbrainz or lastfm)"),
                         QStringLiteral("invalid-request"));
    }
    const QString result = m_core.resetBackfill(service);
    if (result == QLatin1String("unknown-service")) {
        return makeError(QStringLiteral("Unknown backfill service; expected listenbrainz or lastfm"),
                         QStringLiteral("invalid-request"));
    }
    if (result == QLatin1String("already-running")) {
        return makeError(QStringLiteral("Cannot reset while a backfill is running; cancel it first."),
                         QStringLiteral("busy"));
    }
    if (result == QLatin1String("history-unavailable")) {
        return makeError(QStringLiteral("Listen history store is unavailable."), QStringLiteral("unavailable"));
    }
    return {
        {QStringLiteral("service"), service},
        {QStringLiteral("result"), result},
        {QStringLiteral("backfill"), backfillStatusJson()},
    };
}

// ============================================================================
// 8. Rating / Preference / Flags
// ============================================================================

QJsonObject RuntimeIpcV2::handleRateAlbum(const QJsonObject &args)
{
    const QString albumArtist = args.value(QStringLiteral("album_artist")).toString();
    const QString albumTitle = args.value(QStringLiteral("album_title")).toString();
    const QString releaseId = args.value(QStringLiteral("release")).toString();
    const bool clear = args.value(QStringLiteral("clear")).toBool(false);
    int rating = -1;
    if (!clear) {
        rating = args.contains(QStringLiteral("rating"))
            ? args.value(QStringLiteral("rating")).toInt(-1)
            : args.value(QStringLiteral("rating0To100")).toInt(-1);
        if (rating < 0 || rating > 100) {
            return makeError(QStringLiteral("rate-album needs a rating in 0..100 or \"clear\": true"),
                             QStringLiteral("invalid-request"));
        }
    }

    if (m_core.m_selectedHistory && m_core.m_ratingSyncService != nullptr) {
        if (releaseId.isEmpty() && (albumArtist.isEmpty() || albumTitle.isEmpty())) {
            return makeError(QStringLiteral("rate-album requires \"release\" or \"album_artist\" and \"album_title\""),
                             QStringLiteral("invalid-request"));
        }
        auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
        if (!reply) {
            if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return {};
            return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
        }
        auto submitRelease = [this, albumArtist, albumTitle, rating, clear, reply = std::move(reply)](const QString &subject) mutable {
            if (subject.isEmpty()) {
                reply(makeError(QStringLiteral("No Core release found for this album"), QStringLiteral("not-found")));
                return;
            }
            m_core.m_ratingSyncService->editPersonalAnnotation(
                subject, {}, rating, std::nullopt,
                [this, subject, albumArtist, albumTitle, rating, clear, reply = std::move(reply)](QString editId, QString error) mutable {
                    if (!error.isEmpty()) {
                        reply(makeError(error));
                        return;
                    }
                    ++m_libraryRevision;
                    publishDomainEvent(QStringLiteral("library"), {QStringLiteral("album_rating")});
                    reply({
                        {QStringLiteral("release"), subject},
                        {QStringLiteral("album_artist"), albumArtist},
                        {QStringLiteral("album_title"), albumTitle},
                        {QStringLiteral("rating"), clear ? Rating::unset : rating},
                        {QStringLiteral("cleared"), clear},
                        {QStringLiteral("edit_id"), editId},
                    });
                });
        };
        if (!releaseId.isEmpty()) {
            submitRelease(releaseId);
            return {};
        }
        LibraryReader::CatalogueQuery q;
        q.page = LibraryReader::CatalogueQuery::Page::Albums;
        q.artist = albumArtist;
        q.showPlaceholders = false;
        auto *ctx = new QObject(this);
        ensureLibraryReader()->localCatalogue(
            ctx, 1, std::move(q),
            [ctx, albumTitle, submitRelease = std::move(submitRelease)](Async::Result<LibraryReader::CatalogueRows> res) mutable {
                ctx->deleteLater();
                QString matchedRelease;
                if (res.ok() && res.value) {
                    for (const Album &a : res.value->albums) {
                        if (a.title == albumTitle && a.browseId.startsWith(QLatin1String("release_"))) {
                            matchedRelease = a.browseId;
                            break;
                        }
                    }
                }
                submitRelease(matchedRelease);
            });
        return {};
    }

    if (albumArtist.isEmpty() || albumTitle.isEmpty()) {
        return makeError(QStringLiteral("rate-album requires \"album_artist\" and \"album_title\""),
                         QStringLiteral("invalid-request"));
    }
    if (m_core.m_database == nullptr) return makeError(QStringLiteral("Library database is unavailable"));
    const bool ok = clear
        ? m_core.m_database->clearUserAlbumRating(albumArtist, albumTitle)
        : m_core.m_database->setUserAlbumRating(albumArtist, albumTitle, rating);
    if (!ok) {
        return makeError(QStringLiteral("rate-album failed: %1").arg(m_core.m_database->lastError()));
    }
    ++m_libraryRevision;
    publishDomainEvent(QStringLiteral("library"), {QStringLiteral("album_rating")});
    return {
        {QStringLiteral("album_artist"), albumArtist},
        {QStringLiteral("album_title"), albumTitle},
        {QStringLiteral("rating"), clear ? Rating::unset : rating},
        {QStringLiteral("cleared"), clear},
    };
}

QJsonObject RuntimeIpcV2::handleTrackFlagsGet(const QJsonObject &args)
{
    const QJsonArray pathsArr = args.value(QStringLiteral("paths")).toArray();
    if (pathsArr.isEmpty()) {
        return {{QStringLiteral("flags"), QJsonObject{}}};
    }
    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return {};
        return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
    }

    const auto sources = m_core.radioSources();
    QVector<Track> tracks;
    QStringList requestedPaths;
    tracks.reserve(pathsArr.size());
    requestedPaths.reserve(pathsArr.size());
    for (const auto &v : pathsArr) {
        const QString p = v.toString();
        if (p.isEmpty()) continue;
        requestedPaths.push_back(p);
        Track t = m_core.ipcPathTrack(sources, p);
        if (t.path.isEmpty()) t.path = p;
        tracks.push_back(std::move(t));
    }

    auto *ctx = new QObject(this);
    ensureLibraryReader()->trackFlags(
        ctx, 1, std::move(tracks),
        [ctx, requestedPaths = std::move(requestedPaths), reply = std::move(reply)](
            Async::Result<LibraryReader::TrackFlagBatch> res) mutable {
            ctx->deleteLater();
            if (!res.ok() || !res.value) {
                reply(makeError(res.error.message.isEmpty() ? QStringLiteral("Track flags lookup failed") : res.error.message));
                return;
            }
            QJsonObject flagsObj;
            for (const QString &p : requestedPaths) {
                const auto f = res.value->value(p);
                flagsObj.insert(p, QJsonObject{
                    {QStringLiteral("never_radio"), f.neverRadio},
                    {QStringLiteral("no_learn"), f.noLearn},
                });
            }
            reply({{QStringLiteral("flags"), flagsObj}});
        });
    return {};
}

QJsonObject RuntimeIpcV2::handleTrackFlagsSet(const QJsonObject &args)
{
    const QString flag = args.value(QStringLiteral("flag")).toString().trimmed();
    if (flag != QLatin1String("never_radio") && flag != QLatin1String("no_learn")) {
        return makeError(QStringLiteral("track-flags-set \"flag\" must be never_radio or no_learn"),
                         QStringLiteral("invalid-request"));
    }
    if (!args.value(QStringLiteral("on")).isBool()) {
        return makeError(QStringLiteral("track-flags-set needs boolean \"on\""), QStringLiteral("invalid-request"));
    }
    const bool on = args.value(QStringLiteral("on")).toBool();
    const QJsonArray pathsArr = args.value(QStringLiteral("paths")).toArray();
    if (pathsArr.isEmpty()) {
        return makeError(QStringLiteral("track-flags-set requires a non-empty \"paths\" array"),
                         QStringLiteral("invalid-request"));
    }

    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return {};
        return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
    }

    QVector<AppCore::TrackFlagEdit> edits;
    edits.reserve(pathsArr.size());
    for (const auto &v : pathsArr) {
        const QString p = v.toString();
        if (p.isEmpty()) continue;
        AppCore::TrackFlagEdit edit;
        edit.path = p;
        edit.on = on;
        edits.push_back(std::move(edit));
    }

    m_core.setTrackFlagsForSongsAsync(
        flag, edits,
        [this, flag, on, reply = std::move(reply)](QVector<AppCore::TrackFlagEditResult> results) mutable {
            QJsonArray arr;
            for (const auto &r : results) {
                arr.append(QJsonObject{
                    {QStringLiteral("path"), r.path},
                    {QStringLiteral("ok"), r.ok},
                    {QStringLiteral("changed_paths"), QJsonArray::fromStringList(r.changedPaths)},
                });
            }
            ++m_libraryRevision;
            publishDomainEvent(QStringLiteral("library"), {QStringLiteral("track_flags")});
            reply({
                {QStringLiteral("flag"), flag},
                {QStringLiteral("on"), on},
                {QStringLiteral("results"), arr},
            });
        });
    return {};
}

// ============================================================================
// 9. Extensions Catalogue
// ============================================================================

void RuntimeIpcV2::onClientDisconnected(quint64 clientId)
{
    if (clientId == 0) return;
    cleanupClientArtworkSync(clientId);
    m_clientTelemetryStates.remove(clientId);
    for (int kind = 0; kind <= static_cast<int>(LibraryReadKind::TrackSource); ++kind) {
        auto it = m_libraryReadSlots.find(qMakePair(clientId, kind));
        if (it != m_libraryReadSlots.end()) {
            if (it->context) delete it->context;
            m_libraryReadSlots.erase(it);
        }
    }
    cancelClientSignIns(clientId);
    QVector<QUuid> toClose;
    for (auto it = m_catalogueRoutes.cbegin(); it != m_catalogueRoutes.cend(); ++it) {
        if (it.value().clientId == clientId) toClose.push_back(it.key());
    }
    for (const QUuid &routeId : toClose) {
        failCatalogueArtworkForRoute(routeId);
        m_catalogueRoutes.remove(routeId);
        m_closedCatalogueErrors.remove(routeId);
        if (m_core.m_extensions != nullptr) {
            m_core.m_extensions->closeCatalogueRoute(routeId);
        }
    }
}

void RuntimeIpcV2::closeAllCatalogueRoutes()
{
    const auto routes = m_catalogueRoutes.keys();
    for (const QUuid &routeId : routes) {
        failCatalogueArtworkForRoute(routeId);
    }
    m_catalogueRoutes.clear();
    m_closedCatalogueErrors.clear();
    if (m_core.m_extensions != nullptr) {
        for (const QUuid &routeId : routes) {
            m_core.m_extensions->closeCatalogueRoute(routeId);
        }
    }
}

namespace {
constexpr qint64 kClosedCatalogueErrorTtlMs = 5LL * 60 * 1000;
constexpr qsizetype kMaxClosedCatalogueErrors = 64;

qint64 closedCatalogueNowMs()
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}
} // namespace

void RuntimeIpcV2::pruneClosedCatalogueErrors(qint64 nowMs)
{
    for (auto it = m_closedCatalogueErrors.begin(); it != m_closedCatalogueErrors.end();) {
        if (nowMs - it.value().closedAtMs >= kClosedCatalogueErrorTtlMs) {
            it = m_closedCatalogueErrors.erase(it);
        } else {
            ++it;
        }
    }
}

QJsonObject RuntimeIpcV2::closedCatalogueRouteError(const QUuid &routeId)
{
    const qint64 nowMs = closedCatalogueNowMs();
    pruneClosedCatalogueErrors(nowMs);
    if (!routeId.isNull()) {
        if (const auto errIt = m_closedCatalogueErrors.constFind(routeId);
            errIt != m_closedCatalogueErrors.cend()) {
            const Async::Error &err = errIt.value().error;
            QJsonObject out = makeError(
                err.message.isEmpty() ? QStringLiteral("Catalogue route closed") : err.message,
                err.code.isEmpty() ? QStringLiteral("route_invalidated") : err.code);
            out.insert(QStringLiteral("route_closed"), true);
            return out;
        }
    }
    QJsonObject out = makeError(QStringLiteral("Unknown catalogue route"), QStringLiteral("not-found"));
    out.insert(QStringLiteral("route_closed"), true);
    return out;
}

void RuntimeIpcV2::CatalogueRouteState::supersede(bool detailOnly)
{
    for (qsizetype i = pending.size(); i-- > 0;) {
        if (detailOnly && !pending.at(i).detail()) continue;
        pending.takeAt(i).finish(makeError(QStringLiteral("Catalogue navigation changed"), QStringLiteral("stale_navigation")));
    }
    lastDetailResult.reset();
    lastDetailSerial = 0;
    detailArtworkMeta.clear();
    if (!detailOnly) {
        lastPageResult.reset();
        lastPageSerial = 0;
        pageArtworkMeta.clear();
        initialConsumed = true;
        cachedInitialUpdate.reset();
    }
}

void RuntimeIpcV2::onCatalogueUpdated(const ExtensionCatalogue::Update &update)
{
    auto it = m_catalogueRoutes.find(update.route);
    if (it == m_catalogueRoutes.end()) return;

    const auto evictRoute = [&](const QString &message, const QString &code) {
        const QString routeExtensionId = it.value().extensionId;
        if (update.route == m_openingCatalogueRoute) {
            Async::Error err;
            err.message = message;
            err.code = code;
            m_openingCatalogueError = std::move(err);
        }
        auto pending = std::exchange(it.value().pending, {});
        m_catalogueRoutes.erase(it);
        failCatalogueArtworkForRoute(update.route);
        if (m_core.m_extensions != nullptr && m_core.m_extensions->hasCatalogueRoute(update.route)) {
            m_core.m_extensions->closeCatalogueRoute(update.route);
        }
        QJsonObject errObj = makeError(message, code);
        errObj.insert(QStringLiteral("route_closed"), true);
        if (std::ranges::any_of(pending, [](const auto &p) { return !p.replies.isEmpty(); })) {
            for (auto &p : pending) p.finish(errObj);
        }
        if (update.route != m_openingCatalogueRoute) {
            const qint64 nowMs = closedCatalogueNowMs();
            pruneClosedCatalogueErrors(nowMs);
            while (m_closedCatalogueErrors.size() >= kMaxClosedCatalogueErrors) {
                auto oldest = m_closedCatalogueErrors.begin();
                for (auto cand = std::next(oldest); cand != m_closedCatalogueErrors.end(); ++cand) {
                    if (cand.value().closedAtMs < oldest.value().closedAtMs) oldest = cand;
                }
                m_closedCatalogueErrors.erase(oldest);
            }
            Async::Error remembered;
            remembered.message = message;
            remembered.code = code;
            m_closedCatalogueErrors.insert(update.route, {std::move(remembered), nowMs});
            publishDomainEvent(QStringLiteral("extensions"), {QStringLiteral("catalogue_route_closed")},
                               {{QStringLiteral("route_id"), update.route.toString(QUuid::WithoutBraces)},
                                {QStringLiteral("extension_id"), routeExtensionId},
                                {QStringLiteral("code"), code},
                                {QStringLiteral("message"), message}});
        }
    };

    if (update.serial == 0) {
        evictRoute(QStringLiteral("Catalogue route invalidated"), QStringLiteral("route_invalidated"));
        return;
    }

    auto &route = it.value();
    const bool opening = route.opening && update.serial == route.initialSerial;
    auto match = std::ranges::find(route.pending, update.serial, &CatalogueRouteState::PendingQuery::serial);
    if (match == route.pending.end() && !opening) return;

    if (!update.reply.ok()) {
        const QString msg = update.reply.error.message.isEmpty()
            ? QStringLiteral("Catalogue query failed")
            : update.reply.error.message;
        const QString code = update.reply.error.code;
        const bool hostDropped = (m_core.m_extensions == nullptr)
            || !m_core.m_extensions->hasCatalogueRoute(update.route);
        if (hostDropped || isFatalCatalogueErrorCode(code)) {
            evictRoute(msg, code);
            return;
        }
    }

    if (opening) route.opening = false;
    if (match != route.pending.end()) {
        auto request = route.pending.takeAt(match - route.pending.begin());
        if (update.reply.ok()) {
            const auto &result = update.accumulated ? *update.accumulated : *update.reply.value;
            route.lastSession = result.session;
            if (request.detail()) {
                route.lastDetailSerial = update.serial;
                route.lastDetailResult = result;
                route.rebuildArtworkMeta(/*detail=*/true);
                route.detailQuery = std::get<ExtensionCatalogue::Detail>(request.query);
                if (std::get<ExtensionCatalogue::Item>(result.content).kind == ExtensionCatalogue::SubjectKind::Playlist)
                    observeCatalogueResult(catalogueResultToJson(update.route, update.serial, result));
            } else {
                route.lastPageSerial = update.serial;
                route.lastPageResult = result;
                route.rebuildArtworkMeta(/*detail=*/false);
                route.pageQuery = request.query;
            }
        }
        if (opening && !route.initialConsumed) route.cachedInitialUpdate = update;
        if (!request.replies.isEmpty()) {
            request.finish(update.reply.ok()
                ? serializeCatalogueResult(update.route, update.serial, *update.reply.value)
                : makeError(update.reply.error.message.isEmpty() ? QStringLiteral("Catalogue query failed")
                                                                  : update.reply.error.message, update.reply.error.code));
        }
    }

    // A nonfatal first-page error still leaves an admitted host session.
    // Rediscover the route after each dispatch, which can fail synchronously.
    if (!opening) return;
    while ((it = m_catalogueRoutes.find(update.route)) != m_catalogueRoutes.end()) {
        auto &pending = it->pending;
        auto next = std::ranges::find(pending, true, &CatalogueRouteState::PendingQuery::queued);
        if (next == pending.end()) break;
        next->queued = false;
        const auto query = next->query;
        const auto pin = next->accountPin;
        m_core.m_extensions->queryCatalogueRoute(update.route, next->serial, query, pin);
    }
}

QJsonObject RuntimeIpcV2::handleExtensionCatalogueOpen(const QJsonObject &args)
{
    if (m_core.m_extensions == nullptr) return makeError(QStringLiteral("Extensions host is unavailable"));
    const QString extensionId = args.value(QStringLiteral("extension_id")).toString().trimmed();
    const QString destination = args.value(QStringLiteral("destination")).toString().trimmed();
    if (extensionId.isEmpty() || destination.isEmpty()) {
        return makeError(QStringLiteral("extension-catalogue-open requires \"extension_id\" and \"destination\""),
                         QStringLiteral("invalid-request"));
    }
    const QUuid routeId = QUuid::createUuid();
    CatalogueRouteState state;
    state.routeId = routeId;
    state.clientId = m_core.m_ipc ? m_core.m_ipc->currentIpcClientId() : 0;
    state.extensionId = extensionId;
    state.destination = destination;
    state.nextSerial = 1;
    state.initialSerial = 1;
    state.pending.push_back({1, ExtensionCatalogue::Browse{destination, {}}, {}, {}});
    m_catalogueRoutes.insert(routeId, std::move(state));

    m_openingCatalogueRoute = routeId;
    m_openingCatalogueError.reset();
    const auto resetOpening = qScopeGuard([this] {
        m_openingCatalogueRoute = {};
        m_openingCatalogueError.reset();
    });
    m_core.m_extensions->openCatalogueRoute(routeId, 1, extensionId, destination);
    if (!m_core.m_extensions->hasCatalogueRoute(routeId) || !m_catalogueRoutes.contains(routeId)) {
        m_catalogueRoutes.remove(routeId);
        m_closedCatalogueErrors.remove(routeId);
        const QString msg = (m_openingCatalogueError && !m_openingCatalogueError->message.isEmpty())
            ? m_openingCatalogueError->message
            : QStringLiteral("Catalogue route could not be opened");
        const QString code = (m_openingCatalogueError && !m_openingCatalogueError->code.isEmpty())
            ? m_openingCatalogueError->code
            : QStringLiteral("extension_unavailable");
        return makeError(msg, code);
    }
    QJsonObject opened{
        {QStringLiteral("route_id"), routeId.toString(QUuid::WithoutBraces)},
        {QStringLiteral("serial"), 1},
        {QStringLiteral("extension_id"), extensionId},
        {QStringLiteral("destination"), destination},
    };
    const auto active = m_core.m_extensions->activeConnectionId(extensionId);
    if (!active.isEmpty()) {
        for (const auto &extension : m_core.m_extensions->extensions()) {
            if (extension.id != extensionId) continue;
            for (const auto &account : extension.connections) {
                if (account.retired || account.ref.id != active) continue;
                opened.insert(QStringLiteral("connection_id"), active);
                opened.insert(QStringLiteral("connection_generation"), account.ref.generation);
                break;
            }
        }
    }
    return opened;
}

QJsonObject RuntimeIpcV2::handleExtensionCatalogueBrowse(const QJsonObject &args)
{
    return requestCataloguePage(args, ExtensionCatalogue::Browse{
        args.value(QStringLiteral("destination")).toString().trimmed(), {}});
}

QJsonObject RuntimeIpcV2::handleExtensionCatalogueSearch(const QJsonObject &args)
{
    return requestCataloguePage(args, ExtensionCatalogue::Search{args.value(QStringLiteral("query")).toString(), {}});
}

QJsonObject RuntimeIpcV2::requestCataloguePage(const QJsonObject &args, ExtensionCatalogue::Query query)
{
    using namespace Qt::StringLiterals;
    using namespace ExtensionCatalogue;
    if (!m_core.m_extensions) return makeError(u"Extensions host is unavailable"_s);
    const auto routeId = QUuid::fromString(args.value("route_id"_L1).toString());
    auto it = m_catalogueRoutes.find(routeId);
    if (routeId.isNull() || it == m_catalogueRoutes.end()) return closedCatalogueRouteError(routeId);
    auto &route = it.value();
    if (!m_core.m_ipc || route.clientId != m_core.m_ipc->currentIpcClientId())
        return makeError(u"Unknown catalogue route"_s, u"not-found"_s);
    const auto supplied = args.value("cursor"_L1);
    const auto cursor = QUuid::fromString(supplied.toString());
    const auto stale = [] { return makeError(u"Catalogue continuation is stale"_s, u"stale_cursor"_s); };
    if (!supplied.isUndefined() && !supplied.isNull()
        && (!supplied.isString() || (!supplied.toString().isEmpty() && cursor.isNull()))) return stale();
    auto *browse = std::get_if<Browse>(&query);
    auto *detail = std::get_if<Detail>(&query);
    if (browse && !args.contains("destination"_L1)) browse->destination = route.destination;
    const auto pin = args.value("account_pin"_L1).toString().trimmed();
    if (!pin.isEmpty()) {
        const auto connection = m_core.serviceRouting()->connectionForAccountPin(route.extensionId, pin);
        if (!connection || (route.lastSession && *connection != route.lastSession->connection.id))
            return makeError(u"Catalogue account is unavailable"_s, u"needs_sign_in"_s);
    }
    if (!cursor.isNull()) {
        if (detail) {
            if (!route.lastDetailResult || cursor != route.lastDetailResult->detailNext || detail->refresh)
                return stale();
            if (!args.contains("limit"_L1)) detail->limit = route.detailQuery.limit;
            if (detail->ref != route.detailQuery.ref || detail->kind != route.detailQuery.kind
                || detail->limit != route.detailQuery.limit) return stale();
        } else {
            if (!route.lastPageResult || cursor != std::get<Page>(route.lastPageResult->content).next) return stale();
            auto original = route.pageQuery;
            std::visit([](auto &input) { input.cursor = {}; }, original);
            if (query != original) return stale();
        }
        std::visit([&](auto &input) { input.cursor = cursor; }, query);
    }
    const bool initial = browse && cursor.isNull() && browse->destination == route.destination && !route.initialConsumed;
    if (initial && route.cachedInitialUpdate) {
        route.initialConsumed = true;
        const auto update = std::exchange(route.cachedInitialUpdate, std::nullopt);
        return update->reply.ok() ? serializeCatalogueResult(routeId, update->serial, *update->reply.value)
            : makeError(update->reply.error.message.isEmpty() ? u"Catalogue browse failed"_s : update->reply.error.message,
                        update->reply.error.code);
    }
    auto reply = m_core.m_ipc->deferReply();
    if (!reply) {
        if (m_core.m_ipc->isCurrentCallDeferralRefused()) return {};
        return makeError(u"Deferred IPC reply is unavailable"_s);
    }
    if (initial) route.initialConsumed = true;
    for (auto &pending : route.pending) {
        if (pending.query == query && (initial || pending.accountPin == pin)) {
            if (initial) pending.accountPin = pin;
            pending.replies.push_back(std::move(reply));
            return {};
        }
    }
    const bool reopen = browse && browse->destination != route.destination;
    if (cursor.isNull()) route.supersede(detail != nullptr);
    const quint64 serial = ++route.nextSerial;
    route.pending.push_back({serial, query, pin, {std::move(reply)}, route.opening && !reopen});
    if (reopen) {
        route.opening = true;
        route.initialSerial = serial;
        route.destination = browse->destination;
        route.lastSession.reset();
        m_core.m_extensions->openCatalogueRoute(routeId, serial, route.extensionId, route.destination);
    } else if (!route.opening) {
        m_core.m_extensions->queryCatalogueRoute(routeId, serial, std::move(query), pin);
    }
    return {};
}

const Track *RuntimeIpcV2::navigationTrack(const QJsonObject &args) const
{
    const QString occurrence = args.value(QStringLiteral("occurrence_id")).toString();
    if (!m_core.m_player || occurrence.isEmpty()) return nullptr;
    const int index = m_core.m_player->indexOfOccurrence(occurrence);
    if (index < 0) return nullptr;
    return &m_core.m_player->queue().at(index);
}

QJsonObject RuntimeIpcV2::handleTrackEntityDetail(const QJsonObject &args)
{
    const auto *track = navigationTrack(args);
    const QString field = args.value(QStringLiteral("field")).toString();
    const auto target = args.value(QStringLiteral("target")).toObject();
    if (!track || target.isEmpty() || (field != QLatin1String("artist") && field != QLatin1String("album")))
        return makeError(QStringLiteral("Track entity link is no longer available"), QStringLiteral("stale_navigation"));

    // The visible row's authorization must still match the exact occurrence and live session.
    QJsonObject navigation;
    addTrackNavigation(navigation, *track);
    const auto current = navigation.value(QStringLiteral("entity_links")).toObject().value(field).toObject();
    if (current != target)
        return makeError(QStringLiteral("Track entity link is no longer available"), QStringLiteral("stale_navigation"));
    const auto session = m_core.m_extensions->readyTrackSession(*track, ExtensionCatalogue::capability);
    const auto kind = parseSubjectKind(target.value(QStringLiteral("kind")).toString());
    if (!session || !kind)
        return makeError(QStringLiteral("Track entity link is no longer available"), QStringLiteral("stale_navigation"));

    const auto routeId = QUuid::createUuid();
    const QString destination = target.value(QStringLiteral("destination")).toString();
    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return {};
        return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
    }

    CatalogueRouteState state;
    state.routeId = routeId;
    state.clientId = m_core.m_ipc->currentIpcClientId();
    state.extensionId = session->extension;
    state.destination = destination;
    state.nextSerial = 1;
    state.initialConsumed = true;
    const ExtensionCatalogue::Detail query{{
        target.value(QStringLiteral("service")).toString(),
        target.value(QStringLiteral("item")).toString(),
        target.value(QStringLiteral("key")).toString()}, *kind};
    state.pending.push_back({1, query, {}, {[this, routeId, destination, extension = session->extension,
                                             reply = std::move(reply)](QJsonObject result) {
        if (result.contains(QStringLiteral("error"))) {
            m_catalogueRoutes.remove(routeId);
            m_core.m_extensions->closeCatalogueRoute(routeId);
        } else {
            result.insert(QStringLiteral("extension_id"), extension);
            result.insert(QStringLiteral("destination"), destination);
        }
        reply(std::move(result));
    }}});
    m_catalogueRoutes.insert(routeId, std::move(state));
    m_core.m_extensions->openCatalogueDetailRoute(routeId, 1, *session, destination, query);
    return {};
}

QJsonObject RuntimeIpcV2::handleExtensionCatalogueDetail(const QJsonObject &args)
{
    if (args.contains(QStringLiteral("target"))) return handleTrackEntityDetail(args);
    const QString service = args.value(QStringLiteral("service")).toString();
    const QString item = args.value(QStringLiteral("item")).toString();
    const QString key = args.value(QStringLiteral("key")).toString();
    const auto kind = parseSubjectKind(args.value(QStringLiteral("kind")).toString());
    if (key.isEmpty() || !kind) {
        return makeError(QStringLiteral("extension-catalogue-detail requires \"key\" and valid \"kind\""),
                         QStringLiteral("invalid-request"));
    }
    const int limit = parseClampedInt(args, QStringLiteral("limit"), 50, 1, 200);
    return requestCataloguePage(args, ExtensionCatalogue::Detail{
        {service, item, key}, *kind, {}, limit, args.value(QStringLiteral("refresh")).toBool()});
}

QJsonObject RuntimeIpcV2::handleExtensionCatalogueClose(const QJsonObject &args)
{
    if (m_core.m_extensions == nullptr) return makeError(QStringLiteral("Extensions host is unavailable"));
    const QUuid routeId = QUuid::fromString(args.value(QStringLiteral("route_id")).toString());
    if (routeId.isNull()) {
        return makeError(QStringLiteral("extension-catalogue-close requires \"route_id\""), QStringLiteral("invalid-request"));
    }
    const bool detailOnly = args.value(QStringLiteral("detail_only")).toBool(false);
    if (auto it = m_catalogueRoutes.find(routeId); it != m_catalogueRoutes.end()) {
        if (!m_core.m_ipc || it->clientId != m_core.m_ipc->currentIpcClientId())
            return makeError(QStringLiteral("Unknown catalogue route"), QStringLiteral("not-found"));
        it->supersede(detailOnly);
    }
    if (detailOnly) {
        m_core.m_extensions->closeCatalogueDetail(routeId);
    } else {
        failCatalogueArtworkForRoute(routeId);
        m_catalogueRoutes.remove(routeId);
        m_closedCatalogueErrors.remove(routeId);
        m_core.m_extensions->closeCatalogueRoute(routeId);
    }
    return {
        {QStringLiteral("closed"), true},
        {QStringLiteral("route_id"), routeId.toString(QUuid::WithoutBraces)},
        {QStringLiteral("detail_only"), detailOnly},
    };
}

QJsonObject RuntimeIpcV2::handleExtensionCatalogueAction(const QJsonObject &args)
{
    const QUuid routeId = QUuid::fromString(args.value(QStringLiteral("route_id")).toString());
    auto it = m_catalogueRoutes.find(routeId);
    if (routeId.isNull() || it == m_catalogueRoutes.end()) {
        return closedCatalogueRouteError(routeId);
    }
    if (!m_core.m_ipc || it->clientId != m_core.m_ipc->currentIpcClientId())
        return makeError(QStringLiteral("Unknown catalogue route"), QStringLiteral("not-found"));
    if (!it->lastSession) {
        return makeError(QStringLiteral("Catalogue route has no active session"), QStringLiteral("not-found"));
    }
    AppCore::PlayIntent playIntent = AppCore::PlayIntent::Default;
    if (args.contains(QStringLiteral("placement"))) {
        if (!args.value(QStringLiteral("placement")).isString()) {
            return makeError(QStringLiteral("placement must be \"default\", \"append\", or \"replace\""),
                             QStringLiteral("invalid-request"));
        }
        const auto parsed = AppCore::parsePlayIntent(args.value(QStringLiteral("placement")).toString());
        if (!parsed) {
            return makeError(QStringLiteral("placement must be \"default\", \"append\", or \"replace\""),
                             QStringLiteral("invalid-request"));
        }
        playIntent = *parsed;
    }
    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return {};
        return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
    }
    const bool detail = args.value(QStringLiteral("detail")).toBool(false);
    ExtensionCatalogue::ActionSelection sel;
    sel.route = routeId;
    sel.detail = detail;
    sel.serial = args.contains(QStringLiteral("serial"))
        ? static_cast<quint64>(std::max<qint64>(0, args.value(QStringLiteral("serial")).toInteger(0)))
        : (detail ? it->lastDetailSerial : it->lastPageSerial);
    sel.session = *it->lastSession;
    sel.index = args.value(QStringLiteral("index")).toInt(0);
    sel.subject = {
        args.value(QStringLiteral("service")).toString(),
        args.value(QStringLiteral("item")).toString(),
        args.value(QStringLiteral("key")).toString(),
    };
    sel.revision = args.contains(QStringLiteral("revision"))
        ? static_cast<quint64>(std::max<qint64>(0, args.value(QStringLiteral("revision")).toInteger(0)))
        : m_core.m_player->queueRevision();
    const QJsonObject input = args.value(QStringLiteral("input")).toObject();

    m_core.submitCatalogueAction(std::move(sel), input, std::move(reply), playIntent);
    return {};
}

QJsonObject RuntimeIpcV2::handleExtensionCatalogueDirectAction(const QJsonObject &args)
{
    const QUuid routeId = QUuid::fromString(args.value(QStringLiteral("route_id")).toString());
    auto it = m_catalogueRoutes.find(routeId);
    if (routeId.isNull() || it == m_catalogueRoutes.end()) {
        return closedCatalogueRouteError(routeId);
    }
    if (!m_core.m_ipc || it->clientId != m_core.m_ipc->currentIpcClientId())
        return makeError(QStringLiteral("Unknown catalogue route"), QStringLiteral("not-found"));
    if (!it->lastSession) {
        return makeError(QStringLiteral("Catalogue route has no active session"), QStringLiteral("not-found"));
    }
    const QString action = args.value(QStringLiteral("action")).toString().trimmed();
    if (action.isEmpty()) {
        return makeError(QStringLiteral("extension-catalogue-direct-action requires \"action\""),
                         QStringLiteral("invalid-request"));
    }
    AppCore::PlayIntent playIntent = AppCore::PlayIntent::Default;
    if (args.contains(QStringLiteral("placement"))) {
        if (!args.value(QStringLiteral("placement")).isString()) {
            return makeError(QStringLiteral("placement must be \"default\", \"append\", or \"replace\""),
                             QStringLiteral("invalid-request"));
        }
        const auto parsed = AppCore::parsePlayIntent(args.value(QStringLiteral("placement")).toString());
        if (!parsed) {
            return makeError(QStringLiteral("placement must be \"default\", \"append\", or \"replace\""),
                             QStringLiteral("invalid-request"));
        }
        playIntent = *parsed;
    }

    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return {};
        return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
    }

    const bool detail = args.value(QStringLiteral("detail")).toBool(false);
    ExtensionCatalogue::DirectActionSelection sel;
    sel.route = routeId;
    sel.detail = detail;
    sel.serial = args.contains(QStringLiteral("serial"))
        ? static_cast<quint64>(std::max<qint64>(0, args.value(QStringLiteral("serial")).toInteger(0)))
        : (detail ? it->lastDetailSerial : it->lastPageSerial);
    sel.session = *it->lastSession;
    sel.action = action;
    sel.startIndex = args.value(QStringLiteral("start_index")).toInt(0);
    sel.revision = args.contains(QStringLiteral("revision"))
        ? static_cast<quint64>(std::max<qint64>(0, args.value(QStringLiteral("revision")).toInteger(0)))
        : m_core.m_player->queueRevision();

    const auto &cachedResult = detail ? it->lastDetailResult : it->lastPageResult;
    if (args.value(QStringLiteral("detail_root")).toBool(false) && detail && cachedResult) {
        if (const auto *rootItem = std::get_if<ExtensionCatalogue::Item>(&cachedResult->content)) {
            sel.items.push_back(ExtensionCatalogue::DirectActionItem::fromItem(*rootItem, std::nullopt));
        }
    } else if (args.contains(QStringLiteral("rows")) && args.value(QStringLiteral("rows")).isArray() && cachedResult) {
        const QVector<ExtensionCatalogue::Item> *sourceItems = nullptr;
        if (detail) {
            sourceItems = &cachedResult->detailItems;
        } else if (const auto *page = std::get_if<ExtensionCatalogue::Page>(&cachedResult->content)) {
            sourceItems = &page->items;
        }
        if (sourceItems != nullptr) {
            for (const auto &v : args.value(QStringLiteral("rows")).toArray()) {
                const int row = v.toInt(-1);
                if (row < 0 || row >= sourceItems->size()) {
                    reply(makeError(QStringLiteral("Invalid catalogue row"), QStringLiteral("invalid-request")));
                    return {};
                }
                sel.items.push_back(ExtensionCatalogue::DirectActionItem::fromItem(sourceItems->at(row), row));
            }
        }
    } else if (args.contains(QStringLiteral("items")) && args.value(QStringLiteral("items")).isArray()) {
        for (const auto &v : args.value(QStringLiteral("items")).toArray()) {
            const QJsonObject obj = v.toObject();
            ExtensionCatalogue::DirectActionItem item;
            item.subject = {
                obj.value(QStringLiteral("service")).toString(),
                obj.value(QStringLiteral("item")).toString(),
                obj.value(QStringLiteral("key")).toString(),
            };
            if (obj.contains(QStringLiteral("row"))) item.row = obj.value(QStringLiteral("row")).toInt(-1);
            sel.items.push_back(std::move(item));
        }
    }

    if (cachedResult) {
        sel.collectionKind = cachedResult->collectionKind;
        sel.ordering = cachedResult->ordering;
        sel.continuationDynamic = sel.collectionKind == QLatin1String("generated");
        const bool follow = sel.action == QLatin1String("play_now")
            && args.value(QStringLiteral("with_continuation")).toBool(true);
        if (detail) {
            sel.continuationDetailRef = it->detailQuery.ref;
            sel.continuationDetailKind = it->detailQuery.kind;
            sel.continuationLimit = it->detailQuery.limit;
            if (follow) sel.continuationNext = cachedResult->detailNext;
        } else {
            if (const auto *search = std::get_if<ExtensionCatalogue::Search>(&it->pageQuery))
                sel.continuationSearch = search->query.isNull() ? QStringLiteral("") : search->query;
            else
                sel.continuationDestination = it->destination;
            if (follow) sel.continuationNext = std::get<ExtensionCatalogue::Page>(cachedResult->content).next;
        }
    }

    const auto observation = detail && sel.serial == it->lastDetailSerial ? it->observedRevision : QString{};
    m_core.submitDirectCatalogueAction(std::move(sel), std::move(reply), observation, playIntent);
    return {};
}

QJsonObject RuntimeIpcV2::handleExtensionAccountsList(const QJsonObject &args)
{
    if (m_core.m_extensions == nullptr) return makeError(QStringLiteral("Extensions host is unavailable"));
    const QString extensionId = args.value(QStringLiteral("extension_id")).toString().trimmed();
    if (extensionId.isEmpty()) {
        return makeError(QStringLiteral("extension-accounts-list requires \"extension_id\""),
                         QStringLiteral("invalid-request"));
    }
    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return {};
        return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
    }
    m_core.m_extensions->listAccounts(
        extensionId,
        [extensionId, reply = std::move(reply)](Async::Result<QVector<ExtensionAccountEntry>> res) mutable {
            if (!res.ok() || !res.value) {
                reply(makeError(res.error.message.isEmpty() ? QStringLiteral("Failed to list extension accounts")
                                                            : res.error.message,
                                res.error.code));
                return;
            }
            QJsonArray arr;
            for (const auto &acc : *res.value) {
                arr.append(QJsonObject{
                    {QStringLiteral("id"), acc.id},
                    {QStringLiteral("label"), acc.label},
                    {QStringLiteral("handle"), acc.handle},
                    {QStringLiteral("active"), acc.active},
                    {QStringLiteral("is_brand"), acc.isBrand},
                });
            }
            reply({
                {QStringLiteral("extension_id"), extensionId},
                {QStringLiteral("accounts"), arr},
            });
        });
    return {};
}

QJsonObject RuntimeIpcV2::handleExtensionAccountSwitch(const QJsonObject &args)
{
    if (m_core.m_extensions == nullptr) return makeError(QStringLiteral("Extensions host is unavailable"));
    const QString extensionId = args.value(QStringLiteral("extension_id")).toString().trimmed();
    const QString accountId = args.value(QStringLiteral("account_id")).toString().trimmed();
    if (extensionId.isEmpty() || accountId.isEmpty()) {
        return makeError(QStringLiteral("extension-account-switch requires \"extension_id\" and \"account_id\""),
                         QStringLiteral("invalid-request"));
    }
    const QString label = args.value(QStringLiteral("label")).toString();
    const QString handle = args.value(QStringLiteral("handle")).toString();
    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return {};
        return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
    }
    m_core.m_extensions->switchAccount(
        extensionId, accountId, label, handle,
        [extensionId, accountId, reply = std::move(reply)](Async::Result<QJsonObject> res) mutable {
            if (!res.ok() || !res.value) {
                reply(makeError(res.error.message.isEmpty() ? QStringLiteral("Failed to switch extension account")
                                                            : res.error.message,
                                res.error.code));
                return;
            }
            reply({
                {QStringLiteral("extension_id"), extensionId},
                {QStringLiteral("account_id"), accountId},
                {QStringLiteral("result"), *res.value},
            });
        });
    return {};
}

// ============================================================================
// 9b. Extension Sign-In & Secret Vault
// ============================================================================

void RuntimeIpcV2::cancelClientSignIns(quint64 clientId)
{
    if (clientId == 0) return;
    QVector<QPair<quint64, QString>> keys;
    for (auto it = m_clientSignInOwners.cbegin(); it != m_clientSignInOwners.cend(); ++it) {
        if (it.key().first == clientId) {
            keys.push_back(it.key());
        }
    }
    for (const auto &key : keys) {
        const QString owner = m_clientSignInOwners.take(key);
        if (m_core.m_extensions != nullptr && !owner.isEmpty()) {
            m_core.m_extensions->cancelSignIn(key.second, owner);
        }
    }
}

void RuntimeIpcV2::cancelAllSignIns()
{
    const auto owners = std::exchange(m_clientSignInOwners, {});
    if (m_core.m_extensions == nullptr) return;
    for (auto it = owners.cbegin(); it != owners.cend(); ++it) {
        if (!it.value().isEmpty()) {
            m_core.m_extensions->cancelSignIn(it.key().second, it.value());
        }
    }
}

QJsonObject RuntimeIpcV2::handleExtensionManagementOptions(const QJsonObject &args)
{
    const auto id = extensionIdFromArgs(args);
    if (!m_core.m_extensions) return makeError(QStringLiteral("Extensions are unavailable"));
    const auto extensions = m_core.m_extensions->extensions();
    const auto found = std::ranges::find(extensions, id, &ExtensionStatus::id);
    if (found == extensions.end()) return makeError(QStringLiteral("Extension not found"), QStringLiteral("not-found"));
    const bool enabled = extensionCanInvokeActions(found->state);
    QStringList optional;
    for (const auto &capability : found->availableOptional) {
        if (enabled && !found->granted.contains(capability)) optional.append(capability);
    }
    const auto status = extensionStatusJson(*found);
    return {
        {QStringLiteral("id"), id},
        {QStringLiteral("name"), found->name},
        {QStringLiteral("ungranted"), QJsonArray::fromStringList(optional)},
        {QStringLiteral("actions"), enabled ? status.value(QStringLiteral("actions")) : QJsonValue(QJsonArray{})},
        {QStringLiteral("connections"), status.value(QStringLiteral("connections"))},
        {QStringLiteral("backend"), vaultBackendRpcName(m_core.m_extensions->secretStatus().backend)},
    };
}

QJsonObject RuntimeIpcV2::handleExtensionCapabilityGrant(const QJsonObject &args)
{
    const auto id = extensionIdFromArgs(args);
    const auto capability = args.value(QStringLiteral("capability")).toString();
    auto *host = m_core.m_extensions;
    if (!host) return makeError(QStringLiteral("Extensions are unavailable"));
    const auto statuses = host->extensions();
    const auto found = std::ranges::find(statuses, id, &ExtensionStatus::id);
    if (found == statuses.end() || !extensionCanInvokeActions(found->state) || !found->availableOptional.contains(capability)) {
        return makeError(QStringLiteral("This capability cannot be granted to the selected extension"),
                         QStringLiteral("invalid-request"));
    }
    if (!host->setEnabled(id, true, false, {capability})) {
        return makeError(host->lastError(), QStringLiteral("extension-grant-error"));
    }
    return handleExtensionManagementOptions(args);
}

QJsonObject RuntimeIpcV2::handleExtensionCredentialsCopy(const QJsonObject &args)
{
    auto *host = m_core.m_extensions;
    if (!host) return makeError(QStringLiteral("Extensions are unavailable"));
    const auto id = extensionIdFromArgs(args);
    const auto connection = ExtensionConnectionRef::read(args);
    const auto source = parseVaultBackend(args.value(QStringLiteral("source")).toString());
    const auto destination = parseVaultBackend(args.value(QStringLiteral("destination")).toString());
    if (id.isEmpty() || !connection || !source || !destination || *source == *destination
        || *destination == ExtensionSecretBackend::SessionMemory
        || !args.value(QStringLiteral("confirmed")).toBool()) {
        return makeError(QStringLiteral("Confirm the connection and credential storage locations"), QStringLiteral("invalid-request"));
    }
    if ((*source == ExtensionSecretBackend::Passphrase || *destination == ExtensionSecretBackend::Passphrase)
        && !host->secretVaultState().unlocked) {
        return makeError(QStringLiteral("Unlock the passphrase vault before copying credentials"), QStringLiteral("vault-locked"));
    }
    auto permit = std::make_shared<std::atomic_bool>(true);
    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply([permit] { *permit = false; }) : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return {};
        return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
    }
    host->transferSecrets(id, *connection, *source, *destination, false, permit,
        [send = std::make_shared<IpcServer::Reply>(std::move(reply))](ExtensionSecrets::TransferReport report) {
            if (!*send) return;
            if (report.result != ExtensionSecrets::Result::Ok) {
                return (*send)(makeError(QStringLiteral("Credential copy could not complete"), vaultResultName(report.result)));
            }
            QJsonArray copiedSlots;
            for (const auto &row : report.entries) {
                copiedSlots.append(QJsonObject{{QStringLiteral("slot"), row.slot},
                    {QStringLiteral("result"), vaultResultName(row.result)}});
            }
            (*send)({{QStringLiteral("slots"), copiedSlots}});
        });
    return {};
}

QJsonObject RuntimeIpcV2::handleExtensionSignInBegin(const QJsonObject &args)
{
    if (m_core.m_extensions == nullptr) {
        return makeError(QStringLiteral("Extensions host is unavailable"), QStringLiteral("unavailable"));
    }
    const QString id = extensionIdFromArgs(args);
    if (id.isEmpty()) {
        return makeError(QStringLiteral("extension-signin-begin requires \"id\""), QStringLiteral("invalid-request"));
    }

    const auto statuses = m_core.m_extensions->extensions();
    const auto extIt = std::ranges::find_if(statuses, [&](const ExtensionStatus &s) { return s.id == id; });
    if (extIt == statuses.end()) {
        return makeError(QStringLiteral("Unknown extension"), QStringLiteral("not-found"));
    }

    const quint64 clientId = m_core.m_ipc ? m_core.m_ipc->currentIpcClientId() : 0;
    const QPair<quint64, QString> key{clientId, id};
    if (const auto existingOwner = m_clientSignInOwners.value(key); !existingOwner.isEmpty()) {
        const auto existingView = m_core.m_extensions->signInView(id, existingOwner);
        if (existingView.state == ExtensionSignIn::State::Pending) {
            return {
                {QStringLiteral("started"), false},
                {QStringLiteral("view"), serializeSignInView(id, existingView, /*hasSession=*/true)},
            };
        }
    }

    QString requestedConnId = args.value(QStringLiteral("connection_id")).toString().trimmed();
    if (requestedConnId.isEmpty()) {
        requestedConnId = args.value(QStringLiteral("connection")).toString().trimmed();
    }
    qint64 requestedGen = args.value(QStringLiteral("generation")).toInteger(0);
    if (requestedGen <= 0) {
        requestedGen = args.value(QStringLiteral("connection_generation")).toInteger(0);
    }

    std::optional<ExtensionConnectionRef> connRef;
    if (!requestedConnId.isEmpty()) {
        for (const auto &row : extIt->connections) {
            if (row.ref.id == requestedConnId
                && (requestedGen <= 0 || row.ref.generation == requestedGen)
                && row.connected && !row.retired) {
                connRef = row.ref;
                break;
            }
        }
        if (!connRef) {
            for (const auto &row : extIt->connections) {
                if (row.ref.id == requestedConnId && (requestedGen <= 0 || row.ref.generation == requestedGen)) {
                    connRef = row.ref;
                    break;
                }
            }
        }
        if (!connRef && requestedGen > 0) {
            connRef = ExtensionConnectionRef{requestedConnId, requestedGen};
        }
    } else {
        for (const auto &row : extIt->connections) {
            if (row.connected && !row.retired) {
                connRef = row.ref;
                break;
            }
        }
    }

    if (!connRef) {
        ExtensionSignIn::View unavailable;
        unavailable.state = ExtensionSignIn::State::Unavailable;
        unavailable.extensionName = extIt->name;
        return {
            {QStringLiteral("started"), false},
            {QStringLiteral("view"), serializeSignInView(id, unavailable, /*hasSession=*/true)},
        };
    }

    const QString owner = QStringLiteral("ipc:%1:%2")
        .arg(clientId)
        .arg(QUuid::createUuid().toString(QUuid::Id128));
    const bool started = m_core.m_extensions->beginSignIn(id, *connRef, owner);
    if (!started) {
        ExtensionSignIn::View unavailable;
        unavailable.state = ExtensionSignIn::State::Unavailable;
        unavailable.extensionName = extIt->name;
        unavailable.connectionId = connRef->id;
        return {
            {QStringLiteral("started"), false},
            {QStringLiteral("view"), serializeSignInView(id, unavailable, /*hasSession=*/true)},
        };
    }

    m_clientSignInOwners.insert(key, owner);
    return {
        {QStringLiteral("started"), true},
        {QStringLiteral("view"), serializeSignInView(id, m_core.m_extensions->signInView(id, owner), /*hasSession=*/true)},
    };
}

QJsonObject RuntimeIpcV2::handleExtensionSignInView(const QJsonObject &args)
{
    if (m_core.m_extensions == nullptr) {
        return makeError(QStringLiteral("Extensions host is unavailable"), QStringLiteral("unavailable"));
    }
    const QString id = extensionIdFromArgs(args);
    if (id.isEmpty()) {
        return makeError(QStringLiteral("extension-signin-view requires \"id\""), QStringLiteral("invalid-request"));
    }
    const quint64 clientId = m_core.m_ipc ? m_core.m_ipc->currentIpcClientId() : 0;
    const QString owner = m_clientSignInOwners.value({clientId, id});
    if (owner.isEmpty()) {
        return {{QStringLiteral("view"), serializeSignInView(id, {}, /*hasSession=*/false)}};
    }
    return {{QStringLiteral("view"), serializeSignInView(id, m_core.m_extensions->signInView(id, owner), /*hasSession=*/true)}};
}

QJsonObject RuntimeIpcV2::handleExtensionSignInAnswer(const QJsonObject &args)
{
    if (m_core.m_extensions == nullptr) {
        return makeError(QStringLiteral("Extensions host is unavailable"), QStringLiteral("unavailable"));
    }
    const QString id = extensionIdFromArgs(args);
    const QString ticket = args.value(QStringLiteral("ticket")).toString().trimmed();
    if (id.isEmpty() || ticket.isEmpty()) {
        return makeError(QStringLiteral("extension-signin-answer requires \"id\" and \"ticket\""),
                         QStringLiteral("invalid-request"));
    }

    QString value;
    const auto wipeValue = qScopeGuard([&value] { wipeQString(value); });
    if (args.contains(QStringLiteral("value"))) {
        if (!args.value(QStringLiteral("value")).isString()) {
            return makeError(QStringLiteral("extension-signin-answer \"value\" must be a string"),
                             QStringLiteral("invalid-request"));
        }
        value = args.value(QStringLiteral("value")).toString();
    } else if (args.value(QStringLiteral("fields")).isObject()) {
        const QJsonObject fields = args.value(QStringLiteral("fields")).toObject();
        if (fields.contains(QStringLiteral("value"))) {
            value = fields.value(QStringLiteral("value")).toString();
        } else if (fields.size() == 1) {
            value = fields.constBegin().value().toString();
        }
    }

    const quint64 clientId = m_core.m_ipc ? m_core.m_ipc->currentIpcClientId() : 0;
    const QString owner = m_clientSignInOwners.value({clientId, id});
    if (owner.isEmpty()) {
        return makeError(QStringLiteral("No active sign-in for this extension"), QStringLiteral("not-found"));
    }

    const auto currentView = m_core.m_extensions->signInView(id, owner);
    if (currentView.state != ExtensionSignIn::State::Pending || !currentView.prompt
        || currentView.prompt->ticket != ticket) {
        return makeError(QStringLiteral("Sign-in ticket is stale or inactive"), QStringLiteral("invalid-request"));
    }

    if (std::holds_alternative<ExtensionSignIn::MaskedInput>(currentView.prompt->form)
        && !ExtensionSignIn::validMaskedValue(value)) {
        return makeError(QStringLiteral("Enter valid text of at most 1,024 UTF-8 bytes."),
                         QStringLiteral("invalid-request"));
    }
    if (const auto *choose = std::get_if<ExtensionSignIn::Choose>(&currentView.prompt->form)) {
        const bool match = std::ranges::any_of(choose->options, [&value](const auto &opt) { return opt.id == value; });
        if (!match) {
            return makeError(QStringLiteral("Invalid sign-in choice"), QStringLiteral("invalid-request"));
        }
    }

    m_core.m_extensions->answerSignIn(id, owner, ticket, value);
    wipeQString(value);
    return {{QStringLiteral("view"), serializeSignInView(id, m_core.m_extensions->signInView(id, owner), /*hasSession=*/true)}};
}

QJsonObject RuntimeIpcV2::handleExtensionSignInLaunch(const QJsonObject &args)
{
    if (m_core.m_extensions == nullptr) {
        return makeError(QStringLiteral("Extensions host is unavailable"), QStringLiteral("unavailable"));
    }
    const QString id = extensionIdFromArgs(args);
    const QString ticket = args.value(QStringLiteral("ticket")).toString().trimmed();
    if (id.isEmpty() || ticket.isEmpty()) {
        return makeError(QStringLiteral("extension-signin-launch requires \"id\" and \"ticket\""),
                         QStringLiteral("invalid-request"));
    }
    const quint64 clientId = m_core.m_ipc ? m_core.m_ipc->currentIpcClientId() : 0;
    const QString owner = m_clientSignInOwners.value({clientId, id});
    if (owner.isEmpty()) {
        return makeError(QStringLiteral("No active sign-in for this extension"), QStringLiteral("not-found"));
    }
    const auto permit = m_core.m_extensions->prepareSignInLaunch(id, owner, ticket);
    if (!permit) {
        return makeError(QStringLiteral("Sign-in launch URL is unavailable for this ticket"),
                         QStringLiteral("unavailable"));
    }
    const QUrl url = permit->claim();
    if (!url.isValid() || url.isEmpty()) {
        return makeError(QStringLiteral("Sign-in launch permit expired or was already claimed"),
                         QStringLiteral("unavailable"));
    }
    const bool opened = args.contains(QStringLiteral("opened"))
        ? args.value(QStringLiteral("opened")).toBool(true)
        : true;
    m_core.m_extensions->signInLaunched(id, owner, ticket, opened);
    return {
        {QStringLiteral("url"), url.toString(QUrl::FullyEncoded)},
        {QStringLiteral("opened"), opened},
        {QStringLiteral("view"), serializeSignInView(id, m_core.m_extensions->signInView(id, owner), /*hasSession=*/true)},
    };
}

QJsonObject RuntimeIpcV2::handleExtensionSignInCancel(const QJsonObject &args)
{
    if (m_core.m_extensions == nullptr) {
        return makeError(QStringLiteral("Extensions host is unavailable"), QStringLiteral("unavailable"));
    }
    const QString id = extensionIdFromArgs(args);
    if (id.isEmpty()) {
        return makeError(QStringLiteral("extension-signin-cancel requires \"id\""), QStringLiteral("invalid-request"));
    }
    const quint64 clientId = m_core.m_ipc ? m_core.m_ipc->currentIpcClientId() : 0;
    const QString owner = m_clientSignInOwners.value({clientId, id});
    if (owner.isEmpty()) {
        return {
            {QStringLiteral("cancelled"), false},
            {QStringLiteral("view"), serializeSignInView(id, {}, /*hasSession=*/false)},
        };
    }
    m_core.m_extensions->cancelSignIn(id, owner);
    return {
        {QStringLiteral("cancelled"), true},
        {QStringLiteral("view"), serializeSignInView(id, m_core.m_extensions->signInView(id, owner), /*hasSession=*/true)},
    };
}

QJsonObject RuntimeIpcV2::extensionVaultStatusJson() const
{
    const ExtensionSecretStatus status = m_core.m_extensions->secretStatus();
    const ExtensionSecrets::VaultState vault = m_core.m_extensions->secretVaultState();
    const bool vaultExists = m_core.m_extensions->secretVaultExists();
    bool keyringAvailable = true;
    if (status.backend == ExtensionSecretBackend::Keyring) {
        keyringAvailable = status.health == ExtensionSecretHealth::Unchecked
            || status.health == ExtensionSecretHealth::Ready
            || status.health == ExtensionSecretHealth::Locked;
    }
    const QString vaultDesc = vaultStateDescription(vault, status.backend, vaultExists);
    const QString description = status.backend == ExtensionSecretBackend::Passphrase
        ? vaultDesc
        : vaultStorageDescription(status);
    return {
        {QStringLiteral("backend"), vaultBackendRpcName(status.backend)},
        {QStringLiteral("backend_id"), extensionSecretBackendName(status.backend)},
        {QStringLiteral("secret_storage"), status.toJson()},
        {QStringLiteral("keyring_available"), keyringAvailable},
        {QStringLiteral("vault_exists"), vaultExists},
        {QStringLiteral("vault_unlocked"), vault.unlocked},
        {QStringLiteral("vault_opening"), vault.opening},
        {QStringLiteral("vault_result"), vaultResultName(vault.result)},
        {QStringLiteral("description"), description},
        {QStringLiteral("vault_description"), vaultDesc},
    };
}

QJsonObject RuntimeIpcV2::handleExtensionVaultStatus()
{
    if (m_core.m_extensions == nullptr) {
        return makeError(QStringLiteral("Extensions host is unavailable"), QStringLiteral("unavailable"));
    }
    return extensionVaultStatusJson();
}

QJsonObject RuntimeIpcV2::handleExtensionVaultSelectBackend(const QJsonObject &args)
{
    if (m_core.m_extensions == nullptr) {
        return makeError(QStringLiteral("Extensions host is unavailable"), QStringLiteral("unavailable"));
    }
    const auto backend = parseVaultBackend(args.value(QStringLiteral("backend")).toString());
    if (!backend) {
        return makeError(QStringLiteral("extension-vault-select-backend requires \"backend\" of keyring, passphrase, or memory"),
                         QStringLiteral("invalid-request"));
    }
    if (!m_core.m_extensions->selectSecretBackend(*backend)) {
        return makeError(QStringLiteral("Could not save the credential storage choice."),
                         QStringLiteral("unavailable"));
    }
    publishDomainEvent(QStringLiteral("extensions"), {QStringLiteral("vault")});
    return extensionVaultStatusJson();
}

QJsonObject RuntimeIpcV2::handleExtensionVaultOpen(const QJsonObject &args)
{
    if (m_core.m_extensions == nullptr) {
        return makeError(QStringLiteral("Extensions host is unavailable"), QStringLiteral("unavailable"));
    }
    const bool create = args.value(QStringLiteral("create")).toBool(false);
    QString rawPassphrase = args.value(QStringLiteral("passphrase")).toString();
    const auto wipeRaw = qScopeGuard([&rawPassphrase] { wipeQString(rawPassphrase); });
    auto pass = ExtensionSecrets::passphrase(std::move(rawPassphrase));
    wipeQString(rawPassphrase);
    if (!pass) {
        return makeError(QStringLiteral("Enter 1 to 1,024 UTF-8 bytes of valid single-line text."),
                         QStringLiteral("invalid-passphrase"));
    }
    m_core.m_extensions->openSecretVault(create, std::move(pass));
    return extensionVaultStatusJson();
}

QJsonObject RuntimeIpcV2::handleExtensionVaultLock()
{
    if (m_core.m_extensions == nullptr) {
        return makeError(QStringLiteral("Extensions host is unavailable"), QStringLiteral("unavailable"));
    }
    m_core.m_extensions->lockSecretVault();
    return extensionVaultStatusJson();
}

// ============================================================================
// 10. Radio
// ============================================================================

QJsonObject RuntimeIpcV2::radioStatusJson() const
{
    QJsonArray profilesArr;
    const QString activeProfile = m_core.activeRadioProfile().name;
    for (const RadioProfile &p : m_core.radioProfiles()) {
        profilesArr.append(QJsonObject{
            {QStringLiteral("name"), p.name},
            {QStringLiteral("active"), p.name == activeProfile},
            {QStringLiteral("created_at"), p.createdAtUtc},
            {QStringLiteral("modified_at"), p.modifiedAtUtc},
        });
    }

    QJsonArray tasteSeedsArr;
    QMap<QString, TasteProfile> seeds;
    QString seedErr;
    if (TasteProfiles::load(&seeds, &seedErr)) {
        for (auto it = seeds.cbegin(); it != seeds.cend(); ++it) {
            tasteSeedsArr.append(it.key());
        }
    }

    QJsonArray seedPaths;
    for (const QString &p : m_core.m_radioSessionSeedPaths) {
        seedPaths.append(TrackJson::publicPath(p));
    }

    return {
        {QStringLiteral("active"), m_core.m_player != nullptr && m_core.m_player->radioActive()},
        {QStringLiteral("loading"), m_core.radioLoading()},
        {QStringLiteral("kind"), m_core.m_radioSessionKind},
        {QStringLiteral("seed"), QJsonObject{
            {QStringLiteral("path"), TrackJson::publicPath(m_core.m_radioSessionSeedPath)},
            {QStringLiteral("paths"), seedPaths},
            {QStringLiteral("artist"), m_core.m_radioSessionArtistName},
            {QStringLiteral("taste_seed"), m_core.activeTasteSeedName()},
        }},
        {QStringLiteral("exploration"), m_core.radioExploration()},
        {QStringLiteral("batch_size"), m_core.radioBatchSize()},
        {QStringLiteral("refill_threshold"), m_core.radioRefillThreshold()},
        {QStringLiteral("anchor_mode"), m_core.radioAnchorMode()},
        {QStringLiteral("adventurous"), m_core.radioAdventurous()},
        {QStringLiteral("active_profile"), activeProfile},
        {QStringLiteral("profiles"), profilesArr},
        {QStringLiteral("taste_seeds"), tasteSeedsArr},
    };
}

QJsonObject RuntimeIpcV2::handleRadioStatus()
{
    return radioStatusJson();
}

QJsonObject RuntimeIpcV2::handleRadioToggle(const QJsonObject &args)
{
    if (m_core.m_player != nullptr && m_core.m_player->radioActive()) {
        m_core.stopRadio();
        QJsonObject out = radioStatusJson();
        out.insert(QStringLiteral("action"), QStringLiteral("stopped"));
        return out;
    }

    const QString artist = args.value(QStringLiteral("artist")).toString().trimmed();
    if (!artist.isEmpty()) {
        const bool accepted = m_core.startArtistRadio(artist);
        if (!accepted) {
            return makeError(QStringLiteral("Artist radio could not be started"), QStringLiteral("unknown-artist"));
        }
        QJsonObject out = radioStatusJson();
        out.insert(QStringLiteral("action"), QStringLiteral("started"));
        return out;
    }

    QStringList seedPaths;
    if (args.contains(QStringLiteral("seed_paths")) && args.value(QStringLiteral("seed_paths")).isArray()) {
        for (const auto &v : args.value(QStringLiteral("seed_paths")).toArray()) {
            const QString p = v.toString();
            if (!p.isEmpty()) seedPaths.append(p);
        }
    }
    if (seedPaths.isEmpty() && m_core.m_player != nullptr) {
        const QString cur = m_core.m_player->currentTrack().path;
        if (!cur.isEmpty()) seedPaths.append(cur);
    }
    if (seedPaths.isEmpty()) {
        return makeError(QStringLiteral("radio-toggle needs \"seed_paths\", \"artist\", or a current track"),
                         QStringLiteral("unavailable"));
    }
    const bool started = m_core.startRadio(seedPaths);
    if (!started) {
        return makeError(QStringLiteral("Radio could not be started from the supplied seed"),
                         QStringLiteral("unknown-track"));
    }
    QJsonObject out = radioStatusJson();
    out.insert(QStringLiteral("action"), QStringLiteral("started"));
    return out;
}

QJsonObject RuntimeIpcV2::handleExtensionRadioStart(const QJsonObject &args, const QString &actor)
{
    const auto *track = navigationTrack(args);
    const auto session = track && m_core.m_extensions
        ? m_core.m_extensions->readyTrackSession(*track, QStringLiteral("radio")) : std::nullopt;
    if (!session)
        return makeError(QStringLiteral("Extension radio is unavailable for this track"), QStringLiteral("unavailable"));
    if (args.value(QStringLiteral("target")).toObject() != trackSessionJson(*session))
        return makeError(QStringLiteral("Extension radio target is stale"), QStringLiteral("stale_connection"));

    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return {};
        return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
    }
    const auto media = MediaRef::fromUri(track->path);
    const auto occurrence = track->queueOccurrenceId;
    const auto revision = m_core.m_player->queueRevision();
    ExtensionRadioSeed seed;
    seed.kind = QStringLiteral("item");
    seed.id = media->item;
    m_core.m_extensions->startExtensionRadio(session->extension, seed, {},
        [this, session, occurrence, revision, actor, reply = std::move(reply)](auto result) {
            if (!result.ok() || !result.value)
                return reply(makeError(result.error.message.isEmpty() ? QStringLiteral("Extension radio could not start")
                                                                      : result.error.message, result.error.code));
            if (result.value->tracks.isEmpty())
                return reply(makeError(QStringLiteral("Extension radio returned no tracks"), QStringLiteral("empty-radio")));
            const auto *current = navigationTrack({{QStringLiteral("occurrence_id"), occurrence}});
            if (!current || m_core.m_player->queueRevision() != revision
                || m_core.m_extensions->readyTrackSession(*current, QStringLiteral("radio")) != session)
                return reply(makeError(QStringLiteral("Extension radio target changed"), QStringLiteral("stale_navigation")));
            auto receipt = m_core.startServiceRadioQueue(*session, *current, *result.value, actor);
            if (receipt.contains(QStringLiteral("error"))) return reply(std::move(receipt));
            receipt.insert(QStringLiteral("started"), true);
            receipt.insert(QStringLiteral("title"), result.value->title);
            reply(std::move(receipt));
        }, session->connection.id);
    return {};
}

QJsonObject RuntimeIpcV2::handleRadioRefresh(const QJsonObject &args)
{
    if (m_core.m_player == nullptr) return makeError(QStringLiteral("Player is unavailable"));
    int targetRow = m_core.m_player->queueIndex();
    if (args.contains(QStringLiteral("occurrence_id"))) {
        const QString occ = args.value(QStringLiteral("occurrence_id")).toString();
        targetRow = m_core.m_player->indexOfOccurrence(occ);
        if (targetRow < 0) {
            return makeError(QStringLiteral("Target queue occurrence was not found"), QStringLiteral("not-found"));
        }
    } else if (args.contains(QStringLiteral("row"))) {
        targetRow = args.value(QStringLiteral("row")).toInt(-1);
    }
    if (targetRow < 0 || targetRow >= m_core.m_player->queue().size()) {
        return makeError(QStringLiteral("Target queue row is out of bounds"), QStringLiteral("not-found"));
    }
    const bool refreshed = m_core.refreshRadioPicksBelow(targetRow);
    return {
        {QStringLiteral("refreshed"), refreshed},
        {QStringLiteral("row"), targetRow},
        {QStringLiteral("status"), m_core.ipcStatus()},
    };
}

QJsonObject RuntimeIpcV2::handleRadioConfigSet(const QJsonObject &args)
{
    const bool persist = args.value(QStringLiteral("persist")).toBool(true);
    if (args.contains(QStringLiteral("exploration"))) {
        m_core.setRadioExploration(args.value(QStringLiteral("exploration")).toInt(m_core.radioExploration()), persist);
    }
    if (args.contains(QStringLiteral("batch_size"))) {
        m_core.setRadioBatchSize(args.value(QStringLiteral("batch_size")).toInt(m_core.radioBatchSize()));
    }
    if (args.contains(QStringLiteral("refill_threshold"))) {
        m_core.setRadioRefillThreshold(args.value(QStringLiteral("refill_threshold")).toInt(m_core.radioRefillThreshold()));
    }
    if (args.contains(QStringLiteral("anchor_mode"))) {
        m_core.setRadioAnchorMode(args.value(QStringLiteral("anchor_mode")).toString());
    }
    if (args.contains(QStringLiteral("adventurous"))) {
        m_core.setRadioAdventurous(args.value(QStringLiteral("adventurous")).toBool());
    }
    publishDomainEvent(QStringLiteral("radio"), {QStringLiteral("config")});
    return radioStatusJson();
}

namespace {

QString reviewToken(const muzaiten::domain::RatingReviewRow &row)
{
    const QJsonArray identity{
        static_cast<qint64>(row.target.id), QString::fromStdString(row.target.file), static_cast<int>(row.target.state),
        QString::fromStdString(row.attempt.value_or(std::string{})), static_cast<qint64>(row.version.value_or(0)),
        QString::fromStdString(row.recording), QString::fromStdString(row.edit),
        QString::fromLatin1(row.observedBasis.toBase64()),
        row.difference ? QString::fromLatin1(row.difference->basis.toBase64()) : QString{},
    };
    return QString::fromLatin1(QCryptographicHash::hash(QJsonDocument(identity).toJson(QJsonDocument::Compact),
                                                       QCryptographicHash::Sha256).toHex());
}

bool canResolveRatingRow(const muzaiten::domain::RatingReviewRow &row, bool apply)
{
    using State = muzaiten::domain::RatingIntentState;
    switch (row.target.state) {
    case State::Published:
    case State::Matching:
    case State::Superseded:
    case State::ExternalConflict:
    case State::Ineligible:
        return false;
    default:
        return apply ? row.target.state != State::Pending && row.version.has_value()
                     : row.target.state != State::Cancelled;
    }
}

QJsonObject ratingReviewRowJson(const muzaiten::domain::RatingReviewRow &row)
{
    return {
        {QStringLiteral("id"), static_cast<qint64>(row.target.id)},
        {QStringLiteral("token"), reviewToken(row)},
        {QStringLiteral("path"), QFile::decodeName(QByteArray::fromStdString(row.path))},
        {QStringLiteral("file"), QString::fromStdString(row.target.file)},
        {QStringLiteral("recording"), QString::fromStdString(row.recording)},
        {QStringLiteral("title"), row.title},
        {QStringLiteral("observation"), row.observation},
        {QStringLiteral("binding"), row.binding},
        {QStringLiteral("intended_fields"), row.intendedFields},
        {QStringLiteral("intended_rating"), row.intended ? QJsonValue(*row.intended) : QJsonValue()},
        {QStringLiteral("observed_rating"), row.observed ? QJsonValue(*row.observed) : QJsonValue()},
        {QStringLiteral("observed_missing"), row.observedMissing},
        {QStringLiteral("can_apply"), canResolveRatingRow(row, true)},
        {QStringLiteral("can_keep_file"), canResolveRatingRow(row, false)},
    };
}

} // namespace

QJsonObject RuntimeIpcV2::handleRatingTagsSync(const QJsonObject &args)
{
    auto *service = m_core.m_ratingSyncService;
    if (!service) return makeError(QStringLiteral("Rating tag sync is unavailable"));
    const auto scope = args.value(QStringLiteral("scope")).toString();
    if (scope != QLatin1String("track") && scope != QLatin1String("artist") && scope != QLatin1String("all")) {
        return makeError(QStringLiteral("Choose track, artist, or all"), QStringLiteral("invalid-request"));
    }
    if (service->isolated()) {
        return {{QStringLiteral("review_required"), true}};
    }
    if (scope == QLatin1String("track")) {
        if (!m_core.m_player || m_core.m_player->currentTrack().path.isEmpty()) {
            return makeError(QStringLiteral("There is no current track"), QStringLiteral("not-found"));
        }
        service->syncCurrentTrack();
    } else if (scope == QLatin1String("artist")) {
        const auto artist = args.value(QStringLiteral("artist")).toString().trimmed();
        if (artist.isEmpty()) return makeError(QStringLiteral("Choose an artist"), QStringLiteral("invalid-request"));
        service->syncArtist(artist);
    } else {
        service->syncAll();
    }
    return {{QStringLiteral("requested"), true}, {QStringLiteral("running"), service->running()}};
}

QJsonObject RuntimeIpcV2::handleRatingReview(const QJsonObject &args, bool resolve)
{
    auto *service = m_core.m_ratingSyncService;
    if (!service || !service->isolated()) return makeError(QStringLiteral("Core rating review is unavailable"));
    const auto action = args.value(QStringLiteral("action")).toString();
    const auto token = args.value(QStringLiteral("token")).toString();
    const auto recording = args.value(QStringLiteral("recording")).toString();
    const auto path = args.value(QStringLiteral("path")).toString();
    const auto split = args.value(QStringLiteral("split")).toString();
    const auto before = args.value(QStringLiteral("before")).toInteger(0);
    const bool splitAction = resolve && action == QLatin1String("split_recording");
    if (resolve && !splitAction && (token.isEmpty() || (action != QLatin1String("apply") && action != QLatin1String("keep_file")))) {
        return makeError(QStringLiteral("Choose a current review item and action"), QStringLiteral("invalid-request"));
    }
    if (splitAction && args.value(QStringLiteral("link")).toString().isEmpty()) {
        return makeError(QStringLiteral("Choose a recording match to split"), QStringLiteral("invalid-request"));
    }
    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return {};
        return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
    }
    auto send = std::make_shared<IpcServer::Reply>(std::move(reply));
    if (splitAction) {
        service->splitRecording(args.value(QStringLiteral("link")).toString().toStdString(),
            [send](std::string id, QString error) {
                if (*send) (*send)(error.isEmpty() ? QJsonObject{{QStringLiteral("split"), QString::fromStdString(id)}}
                                                 : makeError(error, QStringLiteral("rating-review-error")));
            });
        return {};
    }

    const auto finish = [service, send, token, resolve, action, path, recording]
        (std::string subject, std::vector<muzaiten::domain::RatingReviewRow> rows,
         std::vector<muzaiten::domain::RatingSplitChoice> splits, QString error) {
        if (!*send) return;
        if (!error.isEmpty()) return (*send)(makeError(error, QStringLiteral("rating-review-error")));
        if (resolve) {
            const auto row = std::ranges::find_if(rows, [&](const auto &entry) { return reviewToken(entry) == token; });
            const bool apply = action == QLatin1String("apply");
            if (row == rows.end() || !canResolveRatingRow(*row, apply)) {
                return (*send)(makeError(QStringLiteral("The rating review item changed"), QStringLiteral("stale-precondition")));
            }
            service->resolve(*row, apply, [send](QString failure) {
                if (*send) (*send)(failure.isEmpty() ? QJsonObject{{QStringLiteral("resolved"), true}}
                                                    : makeError(failure, QStringLiteral("rating-review-error")));
            });
            return;
        }
        QJsonArray items, choices;
        for (const auto &row : rows) items.append(ratingReviewRowJson(row));
        for (const auto &choice : splits) {
            choices.append(QJsonObject{{QStringLiteral("link"), QString::fromStdString(choice.link)},
                {QStringLiteral("left"), QString::fromStdString(choice.left)},
                {QStringLiteral("right"), QString::fromStdString(choice.right)}, {QStringLiteral("split"), choice.split}});
        }
        QJsonObject out{{QStringLiteral("items"), items}, {QStringLiteral("splits"), choices},
            {QStringLiteral("recording"), QString::fromStdString(subject)}};
        if (path.isEmpty() && recording.isEmpty() && !rows.empty()) {
            out.insert(QStringLiteral("before"), static_cast<qint64>(rows.back().target.id));
        }
        (*send)(out);
    };
    if (!recording.isEmpty() || !path.isEmpty()) {
        Track track;
        track.path = path;
        service->reviewRecording(std::move(track), recording.toStdString(),
            split.isEmpty() ? std::nullopt : std::optional(split.toStdString()), finish);
    } else {
        service->review(before > 0 ? std::optional<std::int64_t>(before) : std::nullopt,
            [finish](auto rows, auto error) { finish({}, std::move(rows), {}, std::move(error)); });
    }
    return {};
}

QJsonObject RuntimeIpcV2::handlePersonalAnnotation(const QJsonObject &args, bool resolve, bool clearRating)
{
    using namespace muzaiten::domain;
    auto recording = args.value(QStringLiteral("recording")).toString();
    auto path = args.value(QStringLiteral("path")).toString();
    const auto connection = args.value(QStringLiteral("extension_connection_id")).toString();
    if (!resolve && recording.isEmpty() && isExtensionMedia(path)) {
        const auto track = findCachedExtensionTrack(path, connection);
        if (track && track->localCatalogue) recording = track->localCatalogue->recording;
        if (recording.isEmpty() && m_core.m_player) {
            for (const auto &row : m_core.m_player->queue()) {
                if (row.path == path && row.extensionConnectionId == connection && row.localCatalogue) {
                    recording = row.localCatalogue->recording;
                    break;
                }
            }
        }
        path.clear();
    }
    if ((!recording.startsWith(QLatin1String("recording_")) && (resolve || path.isEmpty()))
        || !m_core.m_catalogueOwner || !m_core.m_ratingSyncService) {
        return makeError(QStringLiteral("Choose an accepted Core recording"), QStringLiteral("invalid-request"));
    }

    const auto kind = args.value(QStringLiteral("kind")).toString();
    const auto value = args.value(QStringLiteral("value"));
    const bool preference = kind == QLatin1String("preference");
    const auto heads = args.value(QStringLiteral("expected_heads"));
    if (resolve && ((!preference && kind != QLatin1String("rating")) || !heads.isArray()
        || heads.toArray().isEmpty() || heads.toArray().size() > 1024
        || (preference ? (!value.isNull() && value != QLatin1String("like") && value != QLatin1String("dislike"))
                       : (!value.isNull() && (value.toInt(-1) < 0 || value.toInt(-1) > 100))))) {
        return makeError(QStringLiteral("Choose a valid resolution and the inspected revision heads"), QStringLiteral("invalid-request"));
    }
    std::vector<std::string> expected;
    for (const auto &head : heads.toArray()) {
        if (!head.isString() || head.toString().isEmpty()) {
            return makeError(QStringLiteral("Invalid annotation revision head"), QStringLiteral("invalid-request"));
        }
        expected.push_back(head.toString().toStdString());
    }
    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return {};
        return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
    }
    auto send = std::make_shared<IpcServer::Reply>(std::move(reply));
    if (resolve) {
        m_core.m_ratingSyncService->editPersonalAnnotation(recording,
            preference ? value.toString(QStringLiteral("clear")) : QString{}, value.toInt(-1), std::move(expected),
            [this, send, recording](QString id, QString error) {
                if (!*send) return;
                if (!error.isEmpty()) return (*send)(makeError(error, QStringLiteral("annotation-error")));
                publishDomainEvent(QStringLiteral("library"), {QStringLiteral("annotations")});
                (*send)({{QStringLiteral("recording"), recording}, {QStringLiteral("edit"), id}});
            });
        return {};
    }
    auto out = std::make_shared<QJsonObject>();
    auto ratingHeads = std::make_shared<std::vector<std::string>>();
    const auto read = m_core.m_catalogueOwner->readPair(this,
        [recording, path, out, clearRating, ratingHeads](const PairedRead &snapshot, const auto &) -> CoreResult<void> {
            const auto install = snapshot.core.installation();
            if (!install) return std::unexpected(install.error());
            std::string subject = recording.toStdString();
            if (subject.empty()) {
                const auto selected = snapshot.core.ratingSelection(QFile::encodeName(path).toStdString());
                if (!selected) return std::unexpected(selected.error());
                if (!*selected) return std::unexpected(CoreError{CoreErrorCode::Rejected, "No accepted recording for this path"});
                subject = (*selected)->recording;
            }
            const auto views = snapshot.core.personalViews(install->listener, std::span(&subject, 1));
            if (!views) return std::unexpected(views.error());
            if (views->empty()) return {};
            if (clearRating) {
                const auto &ratings = views->front().ratings;
                if (ratings.conflict()) {
                    return std::unexpected(CoreError{CoreErrorCode::StaleRevision, "Inspect and resolve the rating conflict first"});
                }
                for (const auto &head : ratings.heads) ratingHeads->push_back(head.id);
            }
            const auto expose = [](const AnnotationView &view) {
                QJsonArray revisionHeads, values;
                for (const auto &head : view.heads) {
                    revisionHeads.append(QString::fromStdString(head.id));
                    QJsonValue annotationValue;
                    if (head.value) {
                        if (const auto *number = std::get_if<std::uint64_t>(&head.value->data)) annotationValue = static_cast<qint64>(*number);
                        else if (const auto *text = std::get_if<std::string>(&head.value->data)) annotationValue = QString::fromStdString(*text);
                    }
                    const auto state = head.state == PersonalState::Set ? QStringLiteral("set")
                        : head.state == PersonalState::Cleared ? QStringLiteral("cleared")
                        : head.state == PersonalState::Erased ? QStringLiteral("erased")
                        : head.state == PersonalState::Withheld ? QStringLiteral("withheld")
                        : QStringLiteral("unknown");
                    values.append(QJsonObject{{QStringLiteral("id"), QString::fromStdString(head.id)},
                        {QStringLiteral("state"), state}, {QStringLiteral("origin"), QString::fromStdString(head.origin)},
                        {QStringLiteral("value"), annotationValue}});
                }
                return QJsonObject{{QStringLiteral("heads"), revisionHeads}, {QStringLiteral("values"), values},
                                   {QStringLiteral("conflict"), view.conflict()}};
            };
            *out = {{QStringLiteral("recording"), QString::fromStdString(subject)},
                {QStringLiteral("rating"), expose(views->front().ratings)},
                {QStringLiteral("preference"), expose(views->front().preference.group)}};
            return {};
        }, [this, send, out, clearRating, ratingHeads](CoreResult<PairedCut> result) {
            if (!*send) return;
            if (!result) return (*send)(makeError(QString::fromStdString(result.error().detail), QStringLiteral("annotation-error")));
            if (!clearRating) return (*send)(*out);
            const auto subject = out->value(QStringLiteral("recording")).toString();
            m_core.m_ratingSyncService->editPersonalAnnotation(subject, {}, -1, std::move(*ratingHeads),
                [this, send, subject](QString id, QString error) {
                    if (!*send) return;
                    if (!error.isEmpty()) return (*send)(makeError(error, QStringLiteral("annotation-error")));
                    publishDomainEvent(QStringLiteral("library"), {QStringLiteral("annotations")});
                    (*send)({{QStringLiteral("recording"), subject}, {QStringLiteral("edit"), id}});
                });
        });
    if (!read && *send) (*send)(makeError(QString::fromStdString(read.error().detail), QStringLiteral("annotation-error")));
    return {};
}

QJsonObject RuntimeIpcV2::handleDuplicateCopies(const QJsonObject &args, bool edit)
{
    using namespace muzaiten::domain;
    const auto group = args.value(QStringLiteral("group_id")).toInteger(-1);
    const auto path = args.value(QStringLiteral("path"));
    if (edit && (group < 0 || (!path.isUndefined() && !path.isString()))) {
        return makeError(QStringLiteral("Choose a duplicate group and copy"), QStringLiteral("invalid-request"));
    }
    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return {};
        return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
    }
    auto send = std::make_shared<IpcServer::Reply>(std::move(reply));
    if (edit && m_core.m_selectedHistory) {
        m_core.editContentGroupPin(group, path.toString(), this, [this, send](CoreResult<void> result) {
            if (!*send) return;
            if (result) {
                publishDomainEvent(QStringLiteral("library"), {QStringLiteral("duplicate_copies")});
                (*send)({{QStringLiteral("updated"), true}});
            } else {
                (*send)(makeError(QString::fromStdString(result.error().detail), QStringLiteral("duplicate-pin-error")));
            }
        });
        return {};
    }
    if (edit) {
        if (!m_core.m_database) {
            (*send)(makeError(QStringLiteral("The library is unavailable")));
            return {};
        }
        FeatureStore features(m_core.featuresPath());
        if (!features.isOpen() || features.pathsInGroup(group).size() < 2
            || (!path.toString().isEmpty() && !features.pathsInGroup(group).contains(path.toString()))) {
            (*send)(makeError(QStringLiteral("The selected duplicate group or copy is unavailable"), QStringLiteral("not-found")));
            return {};
        }
        const bool ok = path.toString().isEmpty() ? m_core.m_database->removeContentGroupPin(group)
            : m_core.m_database->setContentGroupPin(group, path.toString());
        if (ok) publishDomainEvent(QStringLiteral("library"), {QStringLiteral("duplicate_copies")});
        (*send)(ok ? QJsonObject{{QStringLiteral("updated"), true}} : makeError(m_core.m_database->lastError()));
        return {};
    }
    auto *ctx = new QObject(this);
    ensureLibraryReader()->read(ctx, 1, [](LibraryReader::Stores &stores) {
        if (!stores.selectedCatalogue) return AudioAnalysisData::loadDuplicateGroups(stores.library, stores.features);
        const auto core = CoreStore::open(*stores.selectedCatalogue);
        if (!core) throw std::runtime_error(core.error().detail);
        auto groups = AudioAnalysisData::loadDuplicateGroups(*core, stores.library, stores.features);
        if (!groups) throw std::runtime_error(groups.error().detail);
        return std::move(*groups);
    }, [ctx, send](Async::Result<QVector<AudioAnalysisData::DuplicateGroup>> result) {
        ctx->deleteLater();
        if (!*send) return;
        if (!result.ok() || !result.value) return (*send)(makeError(result.error.message, QStringLiteral("duplicate-list-error")));
        QJsonArray list;
        for (const auto &duplicate : *result.value) {
            QJsonArray copies;
            for (const auto &copy : duplicate.copies) {
                copies.append(QJsonObject{{QStringLiteral("path"), copy.path}, {QStringLiteral("title"), copy.title},
                    {QStringLiteral("artist"), copy.artist}, {QStringLiteral("album"), copy.album},
                    {QStringLiteral("codec"), copy.codec}, {QStringLiteral("bit_depth"), copy.bitDepth},
                    {QStringLiteral("sample_rate_hz"), copy.sampleRateHz}, {QStringLiteral("bitrate_kbps"), copy.bitrateKbps},
                    {QStringLiteral("size_bytes"), QFileInfo(copy.path).size()}, {QStringLiteral("quality"), copy.qualitySummary},
                    {QStringLiteral("pinned"), copy.pinned}, {QStringLiteral("best"), copy.best}});
            }
            list.append(QJsonObject{{QStringLiteral("id"), duplicate.groupId}, {QStringLiteral("copies"), copies}});
        }
        (*send)({{QStringLiteral("groups"), list}});
    });
    return {};
}

QJsonObject RuntimeIpcV2::handleRadioProfileEdit(const QJsonObject &args)
{
    const QString action = args.value(QStringLiteral("action")).toString();
    const QString name = args.value(QStringLiteral("name")).toString().trimmed();
    const QString expected = args.value(QStringLiteral("expected_profile")).toString();
    const RadioProfile before = m_core.activeRadioProfile();
    if (!expected.isEmpty() && expected != before.name) {
        return makeError(QStringLiteral("The active radio profile changed"), QStringLiteral("stale-precondition"));
    }

    bool ok = false;
    if (action == QLatin1String("create") || action == QLatin1String("duplicate") || action == QLatin1String("rename")) {
        if (name.isEmpty() || name.size() > RadioProfileExchange::MaximumNameLength) {
            return makeError(QStringLiteral("Enter a profile name from 1 to 200 characters"), QStringLiteral("invalid-request"));
        }
        ok = action == QLatin1String("rename") ? m_core.renameActiveRadioProfile(name)
            : m_core.createRadioProfile(name, action == QLatin1String("duplicate"));
    } else if (action == QLatin1String("delete")) {
        ok = m_core.deleteActiveRadioProfile();
    } else if (action == QLatin1String("reset")) {
        ok = m_core.resetActiveRadioProfile();
    } else if (action == QLatin1String("settings")) {
        RadioProfile draft = before;
        const auto weights = args.value(QStringLiteral("weights"));
        const auto decay = args.value(QStringLiteral("session_decay"));
        if ((!weights.isUndefined() && !weights.isObject()) || (!decay.isUndefined() && !decay.isObject())) {
            return makeError(QStringLiteral("Weights and session decay must be JSON objects"), QStringLiteral("invalid-request"));
        }
        const auto values = weights.toObject();
        for (auto it = values.constBegin(); it != values.constEnd(); ++it) {
            const auto specs = TrackScorer::weightSpecs();
            const auto spec = std::ranges::find(specs, it.key(), &TrackScorer::WeightSpec::key);
            if (spec == specs.end() || !it.value().isDouble()
                || it.value().toDouble() < spec->minimum || it.value().toDouble() > spec->maximum) {
                return makeError(QStringLiteral("Invalid radio weight: %1").arg(it.key()), QStringLiteral("invalid-request"));
            }
            TrackScorer::setWeightValue(draft.weights, it.key(), it.value().toDouble());
        }
        const auto decayValues = decay.toObject();
        for (auto it = decayValues.constBegin(); it != decayValues.constEnd(); ++it) {
            const auto value = it.value();
            if (it.key() == QLatin1String("start_after") && value.toInt(-1) >= 1 && value.toInt(-1) <= 1000) {
                draft.sessionDecay.decayStartTrack = value.toInt();
            } else if (it.key() == QLatin1String("curve")
                       && (value == QLatin1String("linear") || value == QLatin1String("exponential"))) {
                draft.sessionDecay.decayCurve = value == QLatin1String("exponential") ? 1.0 : 0.0;
            } else if (value.isDouble() && value.toDouble() >= 0 && value.toDouble() <= 1
                       && it.key() == QLatin1String("novelty_floor")) {
                draft.sessionDecay.noveltyDecayFloor = value.toDouble();
            } else if (value.isDouble() && value.toDouble() >= 0 && value.toDouble() <= 1
                       && it.key() == QLatin1String("rating_floor")) {
                draft.sessionDecay.ratingDecayFloor = value.toDouble();
            } else {
                return makeError(QStringLiteral("Invalid session decay setting: %1").arg(it.key()), QStringLiteral("invalid-request"));
            }
        }
        if (draft == before) return handleRadioProfilesList();
        draft.origin = RadioProfile::Origin::Manual;
        ok = m_core.previewActiveRadioProfile(draft) && m_core.commitActiveRadioProfilePreview();
        if (!ok) m_core.restoreActiveRadioProfile(before);
    } else {
        return makeError(QStringLiteral("Unknown radio profile action"), QStringLiteral("invalid-request"));
    }

    if (!ok) return makeError(QStringLiteral("The radio profile change could not be saved"), QStringLiteral("profile-error"));
    publishDomainEvent(QStringLiteral("radio"), {QStringLiteral("profile")});
    return handleRadioProfilesList();
}

QJsonObject RuntimeIpcV2::handleRadioProfileExchange(const QJsonObject &args)
{
    const auto path = args.value(QStringLiteral("path")).toString().trimmed();
    const auto action = args.value(QStringLiteral("action")).toString();
    if (path.isEmpty() || !QFileInfo(path).isAbsolute()) {
        return makeError(QStringLiteral("Choose an absolute path for the radio profile"), QStringLiteral("invalid-request"));
    }
    QString error;
    if (action == QLatin1String("export")) {
        if (!RadioProfileExchange::write(path, m_core.activeRadioProfile(),
                args.value(QStringLiteral("allow_learned")).toBool(),
                args.value(QStringLiteral("replace")).toBool(), &error)) {
            return makeError(error, QStringLiteral("profile-export-failed"));
        }
        return {{QStringLiteral("exported"), true}};
    }
    if (action != QLatin1String("import")) {
        return makeError(QStringLiteral("Choose import or export"), QStringLiteral("invalid-request"));
    }
    RadioProfile profile;
    if (!RadioProfileExchange::read(path, &profile, &error)
        || !m_core.importRadioProfile(profile, args.value(QStringLiteral("replace")).toBool(), &error)) {
        return makeError(error, QStringLiteral("profile-import-failed"));
    }
    publishDomainEvent(QStringLiteral("radio"), {QStringLiteral("profile")});
    return handleRadioProfilesList();
}

QJsonObject RuntimeIpcV2::handleRadioProfilesList()
{
    const QString activeName = m_core.activeRadioProfile().name;
    const int exploration = m_core.radioExploration();
    const int batchSize = m_core.radioBatchSize();
    const int refillThreshold = m_core.radioRefillThreshold();
    const QString anchorMode = m_core.radioAnchorMode();
    const auto specs = TrackScorer::weightSpecs();

    QJsonArray weightSpecs;
    for (const auto &spec : specs) {
        weightSpecs.append(QJsonObject{{QStringLiteral("key"), spec.key}, {QStringLiteral("label"), spec.label},
            {QStringLiteral("minimum"), spec.minimum}, {QStringLiteral("maximum"), spec.maximum}});
    }
    QJsonArray profilesArr;
    for (const RadioProfile &p : m_core.radioProfiles()) {
        QJsonObject weightsObj;
        for (const TrackScorer::WeightSpec &spec : specs) {
            double val = spec.defaultValue;
            TrackScorer::weightValue(p.weights, spec.key, &val);
            weightsObj.insert(spec.key, val);
        }
        profilesArr.append(QJsonObject{
            {QStringLiteral("name"), p.name},
            {QStringLiteral("active"), p.name == activeName},
            {QStringLiteral("exploration"), exploration},
            {QStringLiteral("batch_size"), batchSize},
            {QStringLiteral("refill_threshold"), refillThreshold},
            {QStringLiteral("anchor_mode"), anchorMode},
            {QStringLiteral("created_at"), p.createdAtUtc},
            {QStringLiteral("modified_at"), p.modifiedAtUtc},
            {QStringLiteral("weights"), weightsObj},
            {QStringLiteral("session_decay"), QJsonObject{
                {QStringLiteral("start_after"), p.sessionDecay.decayStartTrack},
                {QStringLiteral("curve"), p.sessionDecay.decayCurve >= 0.5 ? QStringLiteral("exponential") : QStringLiteral("linear")},
                {QStringLiteral("novelty_floor"), p.sessionDecay.noveltyDecayFloor},
                {QStringLiteral("rating_floor"), p.sessionDecay.ratingDecayFloor},
            }},
        });
    }

    return {
        {QStringLiteral("active_profile"), activeName},
        {QStringLiteral("exploration"), exploration},
        {QStringLiteral("batch_size"), batchSize},
        {QStringLiteral("refill_threshold"), refillThreshold},
        {QStringLiteral("anchor_mode"), anchorMode},
        {QStringLiteral("adventurous"), m_core.radioAdventurous()},
        {QStringLiteral("can_undo"), m_core.canUndoRadioProfile()},
        {QStringLiteral("can_redo"), m_core.canRedoRadioProfile()},
        {QStringLiteral("profiles"), profilesArr},
        {QStringLiteral("weight_specs"), weightSpecs},
    };
}

QJsonObject RuntimeIpcV2::handleRadioProfileSelect(const QJsonObject &args)
{
    const QString name = args.value(QStringLiteral("name")).toString().trimmed();
    if (name.isEmpty()) {
        return makeError(QStringLiteral("radio-profile-select requires \"name\""), QStringLiteral("invalid-request"));
    }
    if (!m_core.selectRadioProfile(name)) {
        return makeError(QStringLiteral("Radio profile not found"), QStringLiteral("not-found"));
    }
    publishDomainEvent(QStringLiteral("radio"), {QStringLiteral("profile")});
    return {
        {QStringLiteral("active_profile"), m_core.activeRadioProfile().name},
        {QStringLiteral("can_undo"), m_core.canUndoRadioProfile()},
        {QStringLiteral("can_redo"), m_core.canRedoRadioProfile()},
        {QStringLiteral("status"), radioStatusJson()},
    };
}

QJsonObject RuntimeIpcV2::handleRadioProfileUndo()
{
    const bool applied = m_core.undoRadioProfile();
    if (applied) {
        publishDomainEvent(QStringLiteral("radio"), {QStringLiteral("profile"), QStringLiteral("weights")});
    }
    QJsonObject out = rankingConfigJson();
    out.insert(QStringLiteral("applied"), applied);
    return out;
}

QJsonObject RuntimeIpcV2::handleRadioProfileRedo()
{
    const bool applied = m_core.redoRadioProfile();
    if (applied) {
        publishDomainEvent(QStringLiteral("radio"), {QStringLiteral("profile"), QStringLiteral("weights")});
    }
    QJsonObject out = rankingConfigJson();
    out.insert(QStringLiteral("applied"), applied);
    return out;
}

QJsonArray RuntimeIpcV2::collectExclusionsJson() const
{
    QJsonArray out;
    if (m_core.m_database == nullptr) return out;

    QStringList neverRadio = m_core.m_database->flaggedPaths(Database::TrackFlag::NeverRadio).values();
    std::sort(neverRadio.begin(), neverRadio.end());
    for (const QString &path : neverRadio) {
        out.append(QJsonObject{
            {QStringLiteral("kind"), QStringLiteral("track")},
            {QStringLiteral("value"), TrackJson::publicPath(path)},
        });
    }

    QStringList ignoredGenres = m_core.m_database->ignoredRadioGenres().values();
    std::sort(ignoredGenres.begin(), ignoredGenres.end());
    for (const QString &genre : ignoredGenres) {
        out.append(QJsonObject{
            {QStringLiteral("kind"), QStringLiteral("genre")},
            {QStringLiteral("value"), genre},
        });
    }

    const Search::RankConfig rankCfg = Search::RankConfig::fromJsonString(
        m_core.m_database->setting(QStringLiteral("search.ranking")));
    for (const Search::ExcludeRule &rule : rankCfg.excludes) {
        out.append(QJsonObject{
            {QStringLiteral("kind"), rule.scope == Search::ExcludeScope::Path
                 ? QStringLiteral("path")
                 : QStringLiteral("any")},
            {QStringLiteral("value"), rule.glob},
        });
    }

    const QJsonArray custom = QJsonDocument::fromJson(
        m_core.m_database->setting(QStringLiteral("taste.exclusions")).toUtf8()).array();
    for (const QJsonValue &v : custom) {
        const QJsonObject obj = v.toObject();
        const QString kind = obj.value(QStringLiteral("kind")).toString().trimmed().toLower();
        const QString value = obj.value(QStringLiteral("value")).toString().trimmed();
        if (!kind.isEmpty() && !value.isEmpty()) {
            out.append(QJsonObject{
                {QStringLiteral("kind"), kind},
                {QStringLiteral("value"), value},
            });
        }
    }
    return out;
}

QJsonObject RuntimeIpcV2::handleTasteProfileStatus()
{
    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return {};
        return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
    }

    struct ArtistAgg {
        QString name;
        double score = 0.0;
        int plays = 0;
    };
    struct GenreAgg {
        QString name;
        double score = 0.0;
        int plays = 0;
    };
    struct TrackAgg {
        QString title;
        QString artist;
        QString album;
        QString path;
        double score = 0.0;
        int plays = 0;
    };
    struct TasteSnapshot {
        int totalListens = 0;
        QVector<ArtistAgg> topArtists;
        QVector<GenreAgg> topGenres;
        QVector<TrackAgg> topTracks;
        QStringList coreIgnoredGenres;
    };

    auto sharedReply = std::make_shared<IpcServer::Reply>(std::move(reply));
    auto *ctx = new QObject(this);
    ensureLibraryReader()->read(
        ctx, 1,
        [](LibraryReader::Stores &stores) -> TasteSnapshot {
            TasteSnapshot snap;
            snap.totalListens = stores.totalListens();

            QHash<QString, Track> trackByPath;
            QHash<QString, QStringList> genresByPath;
            QHash<QString, QString> genreAliases;

            if (stores.selectedCatalogue != nullptr) {
                const auto core = muzaiten::domain::CoreStore::open(*stores.selectedCatalogue);
                if (core) {
                    if (const auto gs = core->genreSettings()) {
                        genreAliases = gs->aliases;
                        snap.coreIgnoredGenres = gs->ignored.values();
                    }
                    if (const auto files = SelectedRadioLibrary::read(*core, stores.library)) {
                        for (const auto &file : *files) {
                            trackByPath.insert(file.track.path, file.track);
                            genresByPath.insert(file.track.path, file.foldedGenres);
                        }
                    }
                }
            } else {
                genreAliases = stores.library.genreAliases();
                const QVector<Track> all = stores.library.allTracks();
                trackByPath.reserve(all.size());
                for (const Track &t : all) {
                    trackByPath.insert(t.path, t);
                    const QStringList genres = stores.library.genresForTrack(t.path);
                    if (!genres.isEmpty()) {
                        genresByPath.insert(t.path, genres);
                    }
                }
            }

            const QHash<QString, ListenHistoryStore::TrackAffinityRow> affinities = stores.history.trackAffinities();
            const QList<ListenHistoryStore::HistoryRow> listens = stores.historyRows(kMaxCollectionLimit, 0);

            QHash<QString, int> listenCountsByPath;
            QHash<QString, Track> fallbackTrackByPath;
            for (const ListenHistoryStore::HistoryRow &row : listens) {
                const QString key = !row.track.path.isEmpty()
                    ? row.track.path
                    : (row.track.artistName + QLatin1Char('\x1f') + row.track.title);
                ++listenCountsByPath[key];
                if (!fallbackTrackByPath.contains(key)) {
                    fallbackTrackByPath.insert(key, row.track);
                }
            }

            QSet<QString> allKeys;
            for (auto it = affinities.cbegin(); it != affinities.cend(); ++it) allKeys.insert(it.key());
            for (auto it = listenCountsByPath.cbegin(); it != listenCountsByPath.cend(); ++it) allKeys.insert(it.key());

            QHash<QString, ArtistAgg> artistMap;
            QHash<QString, GenreAgg> genreMap;

            for (const QString &key : allKeys) {
                const auto aff = affinities.value(key);
                const int plays = std::max({aff.listenCount, aff.baselineMax, listenCountsByPath.value(key)});
                if (plays <= 0 && aff.playEvents <= 0) continue;

                Track t = trackByPath.value(key);
                if (t.path.isEmpty()) t = fallbackTrackByPath.value(key);
                const QString title = !t.title.isEmpty()
                    ? t.title
                    : (!t.filename.isEmpty() ? t.filename : QFileInfo(key).completeBaseName());
                const QString artist = !t.artistName.isEmpty() ? t.artistName : t.albumArtistName;

                double score = static_cast<double>(plays)
                    + static_cast<double>(aff.finished) * 0.5
                    - static_cast<double>(aff.skipped) * 0.25;
                if (t.effectiveRating0To100 >= 0) {
                    score += (static_cast<double>(t.effectiveRating0To100) / 100.0) * 1.5;
                }
                if (score < 0.0) score = 0.0;

                snap.topTracks.push_back(TrackAgg{
                    title, artist, t.albumTitle, TrackJson::publicPath(t.path.isEmpty() ? key : t.path), score, plays});

                if (!artist.isEmpty()) {
                    const QString foldedArtist = artist.toLower();
                    auto &agg = artistMap[foldedArtist];
                    if (agg.name.isEmpty()) agg.name = artist;
                    agg.score += score;
                    agg.plays += plays;
                }

                const QStringList trackGenres = genresByPath.value(key);
                QSet<QString> seenCanon;
                for (const QString &g : trackGenres) {
                    const QString canon = GenreTags::canonical(GenreTags::folded(g), genreAliases);
                    if (canon.isEmpty() || GenreTags::isNonGenre(canon) || seenCanon.contains(canon)) continue;
                    seenCanon.insert(canon);
                    auto &gAgg = genreMap[canon];
                    if (gAgg.name.isEmpty()) gAgg.name = canon;
                    gAgg.score += score;
                    gAgg.plays += plays;
                }
            }

            // Fallback to library genre counts when no listening history exists yet.
            if (genreMap.isEmpty()) {
                for (auto it = genresByPath.cbegin(); it != genresByPath.cend(); ++it) {
                    QSet<QString> seenCanon;
                    for (const QString &g : it.value()) {
                        const QString canon = GenreTags::canonical(GenreTags::folded(g), genreAliases);
                        if (canon.isEmpty() || GenreTags::isNonGenre(canon) || seenCanon.contains(canon)) continue;
                        seenCanon.insert(canon);
                        auto &gAgg = genreMap[canon];
                        if (gAgg.name.isEmpty()) gAgg.name = canon;
                        gAgg.score += 1.0;
                    }
                }
            }

            snap.topArtists.reserve(artistMap.size());
            for (auto it = artistMap.cbegin(); it != artistMap.cend(); ++it) {
                snap.topArtists.push_back(it.value());
            }
            snap.topGenres.reserve(genreMap.size());
            for (auto it = genreMap.cbegin(); it != genreMap.cend(); ++it) {
                snap.topGenres.push_back(it.value());
            }

            std::sort(snap.topArtists.begin(), snap.topArtists.end(), [](const ArtistAgg &a, const ArtistAgg &b) {
                if (a.score != b.score) return a.score > b.score;
                if (a.plays != b.plays) return a.plays > b.plays;
                return a.name.compare(b.name, Qt::CaseInsensitive) < 0;
            });
            std::sort(snap.topGenres.begin(), snap.topGenres.end(), [](const GenreAgg &a, const GenreAgg &b) {
                if (a.score != b.score) return a.score > b.score;
                if (a.plays != b.plays) return a.plays > b.plays;
                return a.name.compare(b.name, Qt::CaseInsensitive) < 0;
            });
            std::sort(snap.topTracks.begin(), snap.topTracks.end(), [](const TrackAgg &a, const TrackAgg &b) {
                if (a.score != b.score) return a.score > b.score;
                if (a.plays != b.plays) return a.plays > b.plays;
                return a.title.compare(b.title, Qt::CaseInsensitive) < 0;
            });
            return snap;
        },
        [this, ctx, sharedReply](Async::Result<TasteSnapshot> res) mutable {
            ctx->deleteLater();
            if (!*sharedReply) return;
            if (!res.ok() || !res.value) {
                (*sharedReply)(makeError(res.error.message.isEmpty() ? QStringLiteral("Taste profile read failed")
                                                                     : res.error.message));
                return;
            }
            const TasteSnapshot &snap = *res.value;
            QJsonArray artistsArr;
            for (const ArtistAgg &a : snap.topArtists) {
                artistsArr.append(QJsonObject{
                    {QStringLiteral("name"), a.name},
                    {QStringLiteral("score"), std::round(a.score * 100.0) / 100.0},
                    {QStringLiteral("plays"), a.plays},
                });
            }
            QJsonArray genresArr;
            for (const GenreAgg &g : snap.topGenres) {
                genresArr.append(QJsonObject{
                    {QStringLiteral("name"), g.name},
                    {QStringLiteral("score"), std::round(g.score * 100.0) / 100.0},
                    {QStringLiteral("plays"), g.plays},
                });
            }
            QJsonArray tracksArr;
            for (const TrackAgg &t : snap.topTracks) {
                tracksArr.append(QJsonObject{
                    {QStringLiteral("title"), t.title},
                    {QStringLiteral("artist"), t.artist},
                    {QStringLiteral("album"), t.album},
                    {QStringLiteral("path"), t.path},
                    {QStringLiteral("score"), std::round(t.score * 100.0) / 100.0},
                    {QStringLiteral("plays"), t.plays},
                });
            }

            QJsonArray exclusions = collectExclusionsJson();
            if (m_core.m_selectedHistory && !snap.coreIgnoredGenres.isEmpty()) {
                QSet<QString> existingGenres;
                for (const QJsonValue &v : exclusions) {
                    const QJsonObject obj = v.toObject();
                    if (obj.value(QStringLiteral("kind")).toString() == QLatin1String("genre")) {
                        existingGenres.insert(obj.value(QStringLiteral("value")).toString());
                    }
                }
                QStringList sortedCore = snap.coreIgnoredGenres;
                std::sort(sortedCore.begin(), sortedCore.end());
                for (const QString &g : sortedCore) {
                    if (!existingGenres.contains(g)) {
                        exclusions.append(QJsonObject{
                            {QStringLiteral("kind"), QStringLiteral("genre")},
                            {QStringLiteral("value"), g},
                        });
                    }
                }
            }

            QJsonArray tasteSeeds;
            QMap<QString, TasteProfile> seeds;
            QString seedErr;
            if (TasteProfiles::load(&seeds, &seedErr)) {
                for (auto it = seeds.cbegin(); it != seeds.cend(); ++it) {
                    tasteSeeds.append(it.key());
                }
            }

            (*sharedReply)({
                {QStringLiteral("total_listens"), snap.totalListens},
                {QStringLiteral("top_artists"), artistsArr},
                {QStringLiteral("top_genres"), genresArr},
                {QStringLiteral("top_tracks"), tracksArr},
                {QStringLiteral("exclusions"), exclusions},
                {QStringLiteral("taste_seeds"), tasteSeeds},
                {QStringLiteral("active_taste_seed"), m_core.activeTasteSeedName()},
            });
        });
    return {};
}

QJsonObject RuntimeIpcV2::handleTasteProfileExclude(const QJsonObject &args)
{
    const QString kind = args.value(QStringLiteral("kind")).toString().trimmed().toLower();
    const QString value = args.value(QStringLiteral("value")).toString().trimmed();
    const bool remove = args.value(QStringLiteral("remove")).toBool(false);
    if (kind.isEmpty() || value.isEmpty()) {
        return makeError(QStringLiteral("taste-profile-exclude requires \"kind\" and \"value\""),
                         QStringLiteral("invalid-request"));
    }
    if (m_core.m_database == nullptr) {
        return makeError(QStringLiteral("Library database is unavailable"));
    }

    if (kind == QLatin1String("track")) {
        if (m_core.m_selectedHistory) {
            auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
            if (!reply) {
                if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return {};
                return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
            }
            auto sharedReply = std::make_shared<IpcServer::Reply>(std::move(reply));
            m_core.setTrackFlagForSongAsync(
                value, QStringLiteral("never_radio"), !remove,
                [this, kind, value, remove, sharedReply](bool ok, const QStringList &) mutable {
                    if (!*sharedReply) return;
                    if (!ok) {
                        (*sharedReply)(makeError(QStringLiteral("Failed to update track exclusion")));
                        return;
                    }
                    publishDomainEvent(QStringLiteral("radio"), {QStringLiteral("exclusions")});
                    (*sharedReply)({
                        {QStringLiteral("kind"), kind},
                        {QStringLiteral("value"), value},
                        {QStringLiteral("removed"), remove},
                        {QStringLiteral("exclusions"), collectExclusionsJson()},
                    });
                });
            return {};
        }
        if (!m_core.setTrackFlagForSong(value, QStringLiteral("never_radio"), !remove)) {
            return makeError(QStringLiteral("Track not found or could not update track exclusion"),
                             QStringLiteral("not-found"));
        }
        publishDomainEvent(QStringLiteral("radio"), {QStringLiteral("exclusions")});
        return {
            {QStringLiteral("kind"), kind},
            {QStringLiteral("value"), value},
            {QStringLiteral("removed"), remove},
            {QStringLiteral("exclusions"), collectExclusionsJson()},
        };
    }

    if (kind == QLatin1String("genre")) {
        const QString folded = GenreTags::folded(value);
        if (folded.isEmpty()) {
            return makeError(QStringLiteral("Genre name cannot be empty"), QStringLiteral("invalid-request"));
        }
        const muzaiten::domain::EditIgnoredRadioGenre edit{folded, !remove, !remove};
        if (m_core.m_selectedHistory) {
            auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
            if (!reply) {
                if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return {};
                return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
            }
            auto sharedReply = std::make_shared<IpcServer::Reply>(std::move(reply));
            m_core.editGenreSettings(
                edit, this,
                [this, kind, folded, remove, sharedReply](muzaiten::domain::CoreResult<QString> res) mutable {
                    if (!*sharedReply) return;
                    if (!res) {
                        (*sharedReply)(makeError(QString::fromStdString(res.error().detail)));
                        return;
                    }
                    publishDomainEvent(QStringLiteral("radio"), {QStringLiteral("exclusions")});
                    publishDomainEvent(QStringLiteral("library"), {QStringLiteral("genres")});
                    (*sharedReply)({
                        {QStringLiteral("kind"), kind},
                        {QStringLiteral("value"), *res},
                        {QStringLiteral("removed"), remove},
                        {QStringLiteral("exclusions"), collectExclusionsJson()},
                    });
                });
            return {};
        }
        QString err;
        const QString canonical = GenreCuration::editLegacySettings(*m_core.m_database, edit, err);
        if (!err.isEmpty()) {
            return makeError(err);
        }
        publishDomainEvent(QStringLiteral("radio"), {QStringLiteral("exclusions")});
        publishDomainEvent(QStringLiteral("library"), {QStringLiteral("genres")});
        return {
            {QStringLiteral("kind"), kind},
            {QStringLiteral("value"), canonical},
            {QStringLiteral("removed"), remove},
            {QStringLiteral("exclusions"), collectExclusionsJson()},
        };
    }

    if (kind == QLatin1String("path") || kind == QLatin1String("any")) {
        Search::RankConfig cfg = Search::RankConfig::fromJsonString(
            m_core.m_database->setting(QStringLiteral("search.ranking")));
        const Search::ExcludeScope scope = kind == QLatin1String("path")
            ? Search::ExcludeScope::Path
            : Search::ExcludeScope::AnyField;
        if (remove) {
            cfg.excludes.removeIf([&](const Search::ExcludeRule &r) {
                return r.scope == scope && r.glob == value;
            });
        } else {
            const bool exists = std::ranges::any_of(cfg.excludes, [&](const Search::ExcludeRule &r) {
                return r.scope == scope && r.glob == value;
            });
            if (!exists) {
                cfg.excludes.push_back(Search::ExcludeRule{value, scope});
            }
        }
        if (!m_core.m_database->setSetting(QStringLiteral("search.ranking"), cfg.toJsonString())) {
            return makeError(m_core.m_database->lastError());
        }
        refreshSearchRanking();
        publishDomainEvent(QStringLiteral("search"), {QStringLiteral("ranking")});
        publishDomainEvent(QStringLiteral("radio"), {QStringLiteral("exclusions")});
        return {
            {QStringLiteral("kind"), kind},
            {QStringLiteral("value"), value},
            {QStringLiteral("removed"), remove},
            {QStringLiteral("exclusions"), collectExclusionsJson()},
        };
    }

    if (kind == QLatin1String("artist") || kind == QLatin1String("pattern") || kind == QLatin1String("album")) {
        QJsonArray current = QJsonDocument::fromJson(
            m_core.m_database->setting(QStringLiteral("taste.exclusions")).toUtf8()).array();
        QJsonArray next;
        bool exists = false;
        for (const QJsonValue &v : current) {
            const QJsonObject obj = v.toObject();
            const QString k = obj.value(QStringLiteral("kind")).toString().trimmed().toLower();
            const QString val = obj.value(QStringLiteral("value")).toString().trimmed();
            if (k.isEmpty() || val.isEmpty()) continue;
            if (k == kind && val.compare(value, Qt::CaseInsensitive) == 0) {
                exists = true;
                if (remove) continue;
            }
            next.append(QJsonObject{{QStringLiteral("kind"), k}, {QStringLiteral("value"), val}});
        }
        if (!remove && !exists) {
            next.append(QJsonObject{{QStringLiteral("kind"), kind}, {QStringLiteral("value"), value}});
        }
        if (!m_core.m_database->setSetting(
                QStringLiteral("taste.exclusions"),
                QString::fromUtf8(QJsonDocument(next).toJson(QJsonDocument::Compact)))) {
            return makeError(m_core.m_database->lastError());
        }
        publishDomainEvent(QStringLiteral("radio"), {QStringLiteral("exclusions")});
        return {
            {QStringLiteral("kind"), kind},
            {QStringLiteral("value"), value},
            {QStringLiteral("removed"), remove},
            {QStringLiteral("exclusions"), collectExclusionsJson()},
        };
    }

    return makeError(QStringLiteral("taste-profile-exclude \"kind\" must be track, genre, artist, album, path, any, or pattern"),
                     QStringLiteral("invalid-request"));
}

QJsonObject RuntimeIpcV2::rankingConfigJson() const
{
    const RadioProfile &profile = m_core.activeRadioProfile();
    const auto specs = TrackScorer::weightSpecs();
    QJsonArray weightsArr;
    for (const TrackScorer::WeightSpec &spec : specs) {
        double currentVal = spec.defaultValue;
        TrackScorer::weightValue(profile.weights, spec.key, &currentVal);
        weightsArr.append(QJsonObject{
            {QStringLiteral("key"), spec.key},
            {QStringLiteral("label"), spec.label},
            {QStringLiteral("tooltip"), spec.tooltip},
            {QStringLiteral("value"), currentVal},
            {QStringLiteral("min"), spec.minimum},
            {QStringLiteral("max"), spec.maximum},
            {QStringLiteral("default_value"), spec.defaultValue},
            {QStringLiteral("fallback_only"), spec.fallbackOnly},
        });
    }

    const Search::RankConfig searchCfg = m_core.m_database != nullptr
        ? Search::RankConfig::fromJsonString(m_core.m_database->setting(QStringLiteral("search.ranking")))
        : Search::RankConfig::defaultConfig();
    const QJsonObject searchJson = searchCfg.toJson();

    return {
        {QStringLiteral("active_profile"), profile.name},
        {QStringLiteral("can_undo"), m_core.canUndoRadioProfile()},
        {QStringLiteral("can_redo"), m_core.canRedoRadioProfile()},
        {QStringLiteral("weights"), weightsArr},
        {QStringLiteral("rules"), searchJson.value(QStringLiteral("rules")).toArray()},
        {QStringLiteral("excludes"), searchJson.value(QStringLiteral("excludes")).toArray()},
    };
}

QJsonObject RuntimeIpcV2::handleRankingConfigGet()
{
    return rankingConfigJson();
}

QJsonObject RuntimeIpcV2::handleRankingConfigSet(const QJsonObject &args)
{
    const bool reset = args.value(QStringLiteral("reset")).toBool(false);
    if (reset) {
        m_core.resetActiveRadioProfile();
        if (m_core.m_database != nullptr) {
            m_core.m_database->setSetting(QStringLiteral("search.ranking"),
                                          Search::RankConfig::defaultConfig().toJsonString());
        }
    }

    if (args.contains(QStringLiteral("weights"))) {
        RadioProfile updated = m_core.activeRadioProfile();
        const auto specs = TrackScorer::weightSpecs();
        QHash<QString, TrackScorer::WeightSpec> specByKey;
        for (const auto &s : specs) specByKey.insert(s.key, s);

        const QJsonValue rawWeights = args.value(QStringLiteral("weights"));
        auto applyEntry = [&](const QString &key, const QJsonValue &val) -> QString {
            const auto it = specByKey.constFind(key);
            if (it == specByKey.cend()) {
                return QStringLiteral("Unknown ranking weight key: %1").arg(key);
            }
            if (!val.isDouble()) {
                return QStringLiteral("Ranking weight \"%1\" must be numeric").arg(key);
            }
            const double num = val.toDouble();
            if (!std::isfinite(num)) {
                return QStringLiteral("Ranking weight \"%1\" must be finite").arg(key);
            }
            const double clamped = std::clamp(num, it->minimum, it->maximum);
            TrackScorer::setWeightValue(updated.weights, key, clamped);
            return {};
        };

        if (rawWeights.isObject()) {
            const QJsonObject obj = rawWeights.toObject();
            for (auto it = obj.cbegin(); it != obj.cend(); ++it) {
                const QString err = applyEntry(it.key(), it.value());
                if (!err.isEmpty()) return makeError(err, QStringLiteral("invalid-request"));
            }
        } else if (rawWeights.isArray()) {
            for (const QJsonValue &item : rawWeights.toArray()) {
                const QJsonObject obj = item.toObject();
                const QString err = applyEntry(obj.value(QStringLiteral("key")).toString(),
                                               obj.value(QStringLiteral("value")));
                if (!err.isEmpty()) return makeError(err, QStringLiteral("invalid-request"));
            }
        } else {
            return makeError(QStringLiteral("ranking-config-set \"weights\" must be an object or array"),
                             QStringLiteral("invalid-request"));
        }

        m_core.previewActiveRadioProfile(updated);
        m_core.commitActiveRadioProfilePreview();
    }

    if (m_core.m_database != nullptr
        && (args.contains(QStringLiteral("rules")) || args.contains(QStringLiteral("excludes")))) {
        Search::RankConfig current = Search::RankConfig::fromJsonString(
            m_core.m_database->setting(QStringLiteral("search.ranking")));
        QJsonObject merged = current.toJson();
        if (args.contains(QStringLiteral("rules")) && args.value(QStringLiteral("rules")).isArray()) {
            merged.insert(QStringLiteral("rules"), args.value(QStringLiteral("rules")).toArray());
        }
        if (args.contains(QStringLiteral("excludes")) && args.value(QStringLiteral("excludes")).isArray()) {
            merged.insert(QStringLiteral("excludes"), args.value(QStringLiteral("excludes")).toArray());
        }
        const Search::RankConfig parsed = Search::RankConfig::fromJson(merged);
        if (!m_core.m_database->setSetting(QStringLiteral("search.ranking"), parsed.toJsonString())) {
            return makeError(m_core.m_database->lastError());
        }
    }

    if (reset || args.contains(QStringLiteral("rules")) || args.contains(QStringLiteral("excludes"))) {
        refreshSearchRanking();
        publishDomainEvent(QStringLiteral("search"), {QStringLiteral("ranking")});
    }
    if (reset || args.contains(QStringLiteral("weights"))) {
        publishDomainEvent(QStringLiteral("radio"), {QStringLiteral("weights")});
    }
    return rankingConfigJson();
}

void RuntimeIpcV2::replyWithGenreCurationStatus(IpcServer::Reply reply)
{
    struct GenreSnapshot {
        QVector<GenreCuration::ReportRow> rows;
        QHash<QString, QString> aliases;
        QSet<QString> ignored;
        int taggedTrackTotal = 0;
    };

    auto sharedReply = std::make_shared<IpcServer::Reply>(std::move(reply));
    auto *ctx = new QObject(this);
    ensureLibraryReader()->read(
        ctx, 1,
        [](LibraryReader::Stores &stores) -> GenreSnapshot {
            GenreSnapshot snap;
            muzaiten::domain::GenreSettings settings;
            if (stores.selectedCatalogue != nullptr) {
                const auto core = muzaiten::domain::CoreStore::open(*stores.selectedCatalogue);
                if (!core) throw std::runtime_error(core.error().detail);
                auto current = core->genreSettings();
                if (!current) throw std::runtime_error(current.error().detail);
                auto rows = GenreCuration::buildReportRows(*core, stores.library, *current, &snap.taggedTrackTotal);
                if (!rows) throw std::runtime_error(rows.error().detail);
                snap.rows = std::move(*rows);
                settings = std::move(*current);
            } else {
                snap.rows = GenreCuration::buildReportRows(stores.library, &snap.taggedTrackTotal);
                settings = GenreCuration::legacySettings(stores.library);
            }
            snap.aliases = std::move(settings.aliases);
            snap.ignored = std::move(settings.ignored);
            return snap;
        },
        [ctx, sharedReply](Async::Result<GenreSnapshot> res) mutable {
            ctx->deleteLater();
            if (!*sharedReply) return;
            if (!res.ok() || !res.value) {
                (*sharedReply)(makeError(res.error.message.isEmpty() ? QStringLiteral("Genre curation read failed")
                                                                     : res.error.message));
                return;
            }
            const GenreSnapshot &snap = *res.value;
            QJsonArray genresArr;
            for (const GenreCuration::ReportRow &row : snap.rows) {
                const QString aliasOf = snap.aliases.value(row.genre);
                const bool hidden = snap.ignored.contains(row.canonical) || snap.ignored.contains(row.genre);
                genresArr.append(QJsonObject{
                    {QStringLiteral("name"), row.genre},
                    {QStringLiteral("track_count"), row.df},
                    {QStringLiteral("alias_of"), aliasOf},
                    {QStringLiteral("canonical"), row.canonical},
                    {QStringLiteral("hidden"), hidden},
                    {QStringLiteral("status"), row.status},
                    {QStringLiteral("idf"), std::round(row.idf * 1000.0) / 1000.0},
                    {QStringLiteral("sample_artists"), QJsonArray::fromStringList(row.sampleArtists)},
                    {QStringLiteral("flags"), QJsonArray::fromStringList(row.flags)},
                });
            }

            QStringList aliasKeys = snap.aliases.keys();
            std::sort(aliasKeys.begin(), aliasKeys.end());
            QJsonArray aliasesArr;
            for (const QString &from : aliasKeys) {
                aliasesArr.append(QJsonObject{
                    {QStringLiteral("from"), from},
                    {QStringLiteral("to"), snap.aliases.value(from)},
                });
            }

            QStringList hiddenList = snap.ignored.values();
            std::sort(hiddenList.begin(), hiddenList.end());
            (*sharedReply)({
                {QStringLiteral("genres"), genresArr},
                {QStringLiteral("aliases"), aliasesArr},
                {QStringLiteral("hidden"), QJsonArray::fromStringList(hiddenList)},
                {QStringLiteral("tagged_track_total"), snap.taggedTrackTotal},
            });
        });
}

QJsonObject RuntimeIpcV2::handleGenreCurationStatus()
{
    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return {};
        return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
    }
    replyWithGenreCurationStatus(std::move(reply));
    return {};
}

QJsonObject RuntimeIpcV2::handleGenreCurationSet(const QJsonObject &args)
{
    const QString action = args.value(QStringLiteral("action")).toString().trimmed().toLower();
    const QString genre = args.value(QStringLiteral("genre")).toString().trimmed();
    const QString target = args.value(QStringLiteral("target")).toString().trimmed();

    if (action != QLatin1String("alias") && action != QLatin1String("unalias")
        && action != QLatin1String("hide") && action != QLatin1String("unhide")
        && action != QLatin1String("reset")) {
        return makeError(QStringLiteral("genre-curation-set \"action\" must be alias, unalias, hide, unhide, or reset"),
                         QStringLiteral("invalid-request"));
    }

    QVector<muzaiten::domain::GenreSettingsEdit> edits;
    if (action == QLatin1String("alias")) {
        const auto valid = GenreCuration::validateAlias(genre, target);
        if (!valid.ok()) {
            return makeError(valid.error, QStringLiteral("invalid-request"));
        }
        edits.push_back(muzaiten::domain::EditGenreAlias{valid.aliasFolded, valid.canonicalFolded, {}});
    } else if (action == QLatin1String("unalias")) {
        const QString folded = GenreTags::folded(genre);
        if (folded.isEmpty()) {
            return makeError(QStringLiteral("genre-curation-set unalias requires \"genre\""),
                             QStringLiteral("invalid-request"));
        }
        edits.push_back(muzaiten::domain::EditGenreAlias{folded, std::nullopt, {}});
    } else if (action == QLatin1String("hide") || action == QLatin1String("unhide")) {
        const QString folded = GenreTags::folded(genre);
        if (folded.isEmpty()) {
            return makeError(QStringLiteral("genre-curation-set %1 requires \"genre\"").arg(action),
                             QStringLiteral("invalid-request"));
        }
        const bool hide = action == QLatin1String("hide");
        edits.push_back(muzaiten::domain::EditIgnoredRadioGenre{folded, hide, hide});
    } else if (action == QLatin1String("reset")) {
        const QString folded = GenreTags::folded(genre);
        if (!folded.isEmpty()) {
            edits.push_back(muzaiten::domain::EditGenreAlias{folded, std::nullopt, {}});
            edits.push_back(muzaiten::domain::EditIgnoredRadioGenre{folded, false, false});
        }
    }

    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return {};
        return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
    }

    auto runCoreEdits = [this](QVector<muzaiten::domain::GenreSettingsEdit> pendingEdits, IpcServer::Reply finalReply) mutable {
        auto sharedReply = std::make_shared<IpcServer::Reply>(std::move(finalReply));
        auto state = std::make_shared<std::pair<QVector<muzaiten::domain::GenreSettingsEdit>, qsizetype>>(
            std::move(pendingEdits), 0);
        auto step = std::make_shared<std::function<void()>>();
        *step = [this, state, sharedReply, step]() mutable {
            if (state->second >= state->first.size()) {
                publishDomainEvent(QStringLiteral("library"), {QStringLiteral("genres")});
                publishDomainEvent(QStringLiteral("radio"), {QStringLiteral("genres")});
                if (*sharedReply) replyWithGenreCurationStatus(std::move(*sharedReply));
                *step = nullptr;
                return;
            }
            const auto edit = state->first.at(state->second++);
            m_core.editGenreSettings(
                edit, this,
                [sharedReply, step](muzaiten::domain::CoreResult<QString> res) mutable {
                    if (!res) {
                        if (*sharedReply) (*sharedReply)(makeError(QString::fromStdString(res.error().detail)));
                        *step = nullptr;
                        return;
                    }
                    (*step)();
                });
        };
        (*step)();
    };

    if (m_core.m_selectedHistory) {
        if (action == QLatin1String("reset") && edits.isEmpty()) {
            auto sharedReply = std::make_shared<IpcServer::Reply>(std::move(reply));
            auto *ctx = new QObject(this);
            ensureLibraryReader()->read(
                ctx, 1,
                [](LibraryReader::Stores &stores) -> muzaiten::domain::GenreSettings {
                    if (stores.selectedCatalogue != nullptr) {
                        const auto core = muzaiten::domain::CoreStore::open(*stores.selectedCatalogue);
                        if (!core) throw std::runtime_error(core.error().detail);
                        auto gs = core->genreSettings();
                        if (!gs) throw std::runtime_error(gs.error().detail);
                        return *gs;
                    }
                    return GenreCuration::legacySettings(stores.library);
                },
                [ctx, sharedReply, runCoreEdits = std::move(runCoreEdits)](
                    Async::Result<muzaiten::domain::GenreSettings> res) mutable {
                    ctx->deleteLater();
                    if (!*sharedReply) return;
                    if (!res.ok() || !res.value) {
                        (*sharedReply)(makeError(res.error.message.isEmpty()
                                                     ? QStringLiteral("Failed to read genre settings")
                                                     : res.error.message));
                        return;
                    }
                    QVector<muzaiten::domain::GenreSettingsEdit> clearEdits;
                    for (auto it = res.value->aliases.cbegin(); it != res.value->aliases.cend(); ++it) {
                        clearEdits.push_back(muzaiten::domain::EditGenreAlias{it.key(), std::nullopt, {}});
                    }
                    for (const QString &g : res.value->ignored) {
                        clearEdits.push_back(muzaiten::domain::EditIgnoredRadioGenre{g, false, false});
                    }
                    runCoreEdits(std::move(clearEdits), std::move(*sharedReply));
                });
            return {};
        }
        runCoreEdits(std::move(edits), std::move(reply));
        return {};
    }

    if (m_core.m_database == nullptr) {
        reply(makeError(QStringLiteral("Library database is unavailable")));
        return {};
    }
    if (action == QLatin1String("reset") && edits.isEmpty()) {
        const auto current = GenreCuration::legacySettings(*m_core.m_database);
        for (auto it = current.aliases.cbegin(); it != current.aliases.cend(); ++it) {
            edits.push_back(muzaiten::domain::EditGenreAlias{it.key(), std::nullopt, {}});
        }
        for (const QString &g : current.ignored) {
            edits.push_back(muzaiten::domain::EditIgnoredRadioGenre{g, false, false});
        }
    }
    for (const auto &edit : edits) {
        QString err;
        (void)GenreCuration::editLegacySettings(*m_core.m_database, edit, err);
        if (!err.isEmpty()) {
            reply(makeError(err));
            return {};
        }
    }
    publishDomainEvent(QStringLiteral("library"), {QStringLiteral("genres")});
    publishDomainEvent(QStringLiteral("radio"), {QStringLiteral("genres")});
    replyWithGenreCurationStatus(std::move(reply));
    return {};
}

// ============================================================================
// 11. Audio Analysis & Semantic Search
// ============================================================================

QJsonObject RuntimeIpcV2::handleSemanticProvider(const QJsonObject &args, bool download)
{
    auto *service = m_core.m_analysisService;
    const QString binary = AppCore::featuresBinary();
    if (!service || binary.isEmpty()) {
        return makeError(QStringLiteral("The audio analysis helper is unavailable"), QStringLiteral("unavailable"));
    }
    if (download) {
        const auto components = args.value(QStringLiteral("components")).toString();
        if ((components != QLatin1String("full") && components != QLatin1String("audio"))
            || !args.value(QStringLiteral("confirmed")).toBool()) {
            return makeError(QStringLiteral("Confirm which semantic model components to download"), QStringLiteral("invalid-request"));
        }
        if (service->modelRunning()) return makeError(QStringLiteral("A model download is already running"), QStringLiteral("busy"));
        m_semanticModelNotice.clear();
        service->downloadSemanticModel(binary, components);
        return {{QStringLiteral("started"), service->modelRunning()}};
    }
    if (service->semanticStatusRunning()) {
        return makeError(QStringLiteral("The semantic provider is already being checked"), QStringLiteral("busy"));
    }
    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return {};
        return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
    }
    auto send = std::make_shared<IpcServer::Reply>(std::move(reply));
    const quint64 expected = ++m_semanticStatusSerial;
    auto *ctx = new QObject(this);
    connect(service, &AnalysisService::semanticStatusFinished, ctx,
        [this, ctx, send, expected](quint64 serial, QJsonObject result, const QString &error) {
            if (serial != expected) return;
            ctx->deleteLater();
            if (!*send) return;
            if (!error.isEmpty()) return (*send)(makeError(error, QStringLiteral("semantic-provider-error")));
            result.insert(QStringLiteral("model_running"), m_core.m_analysisService->modelRunning());
            result.insert(QStringLiteral("model_notice"), m_semanticModelNotice);
            (*send)(result);
        });
    service->requestSemanticStatus(binary, expected);
    return {};
}

QJsonObject RuntimeIpcV2::handleAnalysisSemanticConfig(const QJsonObject &args)
{
    if (!m_core.m_analysisService || !m_core.m_state) {
        return makeError(QStringLiteral("Semantic analysis is unavailable"));
    }
    const auto enabled = args.value(QStringLiteral("enabled"));
    const auto providerPath = args.value(QStringLiteral("provider_path"));
    const auto enabledKey = QStringLiteral("analysis.semantic.enabled");
    const auto providerKey = QStringLiteral("analysis.semantic.providerPath");
    if (!enabled.isUndefined() && !enabled.isBool()) {
        return makeError(QStringLiteral("enabled must be a boolean"), QStringLiteral("invalid-request"));
    }
    if (!providerPath.isUndefined() && (!providerPath.isString()
        || (!providerPath.toString().isEmpty() && !QFileInfo(providerPath.toString()).isExecutable()))) {
        return makeError(QStringLiteral("Choose an executable semantic provider"), QStringLiteral("invalid-request"));
    }
    if (!enabled.isUndefined()) m_core.m_state->setSetting(enabledKey,
        enabled.toBool() ? QStringLiteral("true") : QStringLiteral("false"));
    if (!providerPath.isUndefined()) m_core.m_state->setSetting(providerKey, providerPath.toString());
    if (!enabled.isUndefined() || !providerPath.isUndefined()) {
        publishDomainEvent(QStringLiteral("library"), {QStringLiteral("semantic_config")});
    }
    return {
        {QStringLiteral("enabled"), m_core.m_state->setting(enabledKey) == QLatin1String("true")},
        {QStringLiteral("provider_path"), m_core.m_state->setting(providerKey)},
        {QStringLiteral("model_running"), m_core.m_analysisService->modelRunning()},
        {QStringLiteral("model_notice"), m_semanticModelNotice},
    };
}

QJsonObject RuntimeIpcV2::handleAnalysisStatus()
{
    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return {};
        return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
    }

    struct AnalysisSnapshot {
        FeatureStore::Status fs;
        qint64 totalTracks = 0;
        bool storeOpen = false;
    };

    auto sharedReply = std::make_shared<IpcServer::Reply>(std::move(reply));
    auto *ctx = new QObject(this);
    ensureLibraryReader()->read(
        ctx, 1,
        [](LibraryReader::Stores &stores) -> AnalysisSnapshot {
            AnalysisSnapshot snap;
            snap.storeOpen = stores.features.isOpen();
            if (snap.storeOpen) {
                snap.fs = stores.features.status();
            }
            if (stores.selectedCatalogue != nullptr) {
                const auto core = muzaiten::domain::CoreStore::open(*stores.selectedCatalogue);
                if (core) {
                    if (const auto files = SelectedRadioLibrary::read(*core, stores.library)) {
                        snap.totalTracks = static_cast<qint64>(files->size());
                    }
                }
            } else {
                snap.totalTracks = static_cast<qint64>(stores.library.allTracks().size());
            }
            return snap;
        },
        [this, ctx, sharedReply](Async::Result<AnalysisSnapshot> res) mutable {
            ctx->deleteLater();
            if (!*sharedReply) return;
            if (!res.ok() || !res.value) {
                (*sharedReply)(makeError(res.error.message.isEmpty() ? QStringLiteral("Analysis status read failed")
                                                                     : res.error.message));
                return;
            }
            const AnalysisSnapshot &snap = *res.value;
            const AnalysisStatus svc = m_core.m_analysisService != nullptr
                ? m_core.m_analysisService->status()
                : AnalysisStatus{};
            const QString binary = AppCore::featuresBinary();
            const bool available = m_core.m_analysisService != nullptr && !binary.isEmpty();

            QString provider = m_core.m_state != nullptr
                ? m_core.m_state->setting(QStringLiteral("analysis.semantic.providerPath")).trimmed()
                : QString{};
            if (provider.isEmpty() && !snap.fs.embeddingModel.isEmpty()) {
                provider = snap.fs.embeddingModel;
            }
            if (provider.isEmpty() && available) {
                provider = QStringLiteral("dsp");
            }

            const qint64 analyzed = std::max<qint64>(0, snap.fs.ok);
            const qint64 failed = std::max<qint64>(0, snap.fs.failed);
            const qint64 total = std::max<qint64>(snap.totalTracks, analyzed + failed);
            const qint64 pending = std::max<qint64>(0, total - analyzed - failed);

            double progress = 0.0;
            if (svc.running && svc.progress.contains(QStringLiteral("done"))
                && svc.progress.contains(QStringLiteral("total"))) {
                const double pDone = svc.progress.value(QStringLiteral("done")).toDouble(0.0);
                const double pTotal = svc.progress.value(QStringLiteral("total")).toDouble(0.0);
                if (pTotal > 0.0) progress = std::clamp(pDone / pTotal, 0.0, 1.0);
            } else if (total > 0) {
                progress = std::clamp(static_cast<double>(analyzed) / static_cast<double>(total), 0.0, 1.0);
            }

            QString message;
            if (svc.running) {
                message = svc.phase.isEmpty()
                    ? QStringLiteral("Audio analysis is running.")
                    : QStringLiteral("Audio analysis running (%1).").arg(svc.phase);
            } else if (!available) {
                message = QStringLiteral("Audio analysis helper binary (muzaiten) was not found.");
            } else if (total == 0) {
                message = QStringLiteral("No tracks in library to analyze.");
            } else if (pending == 0) {
                message = QStringLiteral("All %1 tracks analyzed.").arg(analyzed);
            } else {
                message = QStringLiteral("%1 of %2 tracks analyzed (%3 pending).")
                    .arg(analyzed).arg(total).arg(pending);
            }

            (*sharedReply)({
                {QStringLiteral("running"), svc.running},
                {QStringLiteral("available"), available},
                {QStringLiteral("provider"), provider},
                {QStringLiteral("analyzed_tracks"), analyzed},
                {QStringLiteral("total_tracks"), total},
                {QStringLiteral("pending_tracks"), pending},
                {QStringLiteral("failed_tracks"), failed},
                {QStringLiteral("progress"), std::round(progress * 10000.0) / 10000.0},
                {QStringLiteral("message"), message},
                {QStringLiteral("phase"), svc.phase},
                {QStringLiteral("elapsed_secs"), svc.elapsedSecs},
                {QStringLiteral("embedded_groups"), snap.fs.embeddedGroups},
                {QStringLiteral("embedding_model"), snap.fs.embeddingModel},
                {QStringLiteral("dsp_version"), snap.fs.dspVersion},
                {QStringLiteral("expected_dsp_version"), snap.fs.expectedDspVersion},
                {QStringLiteral("index_maintenance_running"), m_core.featureIndexMaintenanceRunning()},
            });
        });
    return {};
}

QJsonObject RuntimeIpcV2::handleAnalysisStart(const QJsonObject &args)
{
    if (m_core.m_analysisService == nullptr) {
        return makeError(QStringLiteral("Analysis service is unavailable"), QStringLiteral("unavailable"));
    }
    if (m_core.m_analysisService->running()) {
        return {
            {QStringLiteral("running"), true},
            {QStringLiteral("started"), false},
            {QStringLiteral("message"), QStringLiteral("Audio analysis is already running.")},
        };
    }
    const QString binary = AppCore::featuresBinary();
    if (binary.isEmpty()) {
        return makeError(QStringLiteral("Audio analysis helper binary (muzaiten) was not found."),
                         QStringLiteral("unavailable"));
    }
    const int power = std::clamp(args.value(QStringLiteral("power")).toInt(0), 0, 2);
    const bool force = args.value(QStringLiteral("force")).toBool(false);
    m_core.m_analysisService->start(binary, power);
    publishDomainEvent(QStringLiteral("library"), {QStringLiteral("analysis")});
    return {
        {QStringLiteral("running"), m_core.m_analysisService->running()},
        {QStringLiteral("started"), true},
        {QStringLiteral("force"), force},
        {QStringLiteral("message"), QStringLiteral("Audio analysis started.")},
    };
}

QJsonObject RuntimeIpcV2::handleAnalysisCancel()
{
    if (m_core.m_analysisService == nullptr) {
        return {
            {QStringLiteral("running"), false},
            {QStringLiteral("cancelled"), false},
        };
    }
    const bool wasRunning = m_core.m_analysisService->running();
    if (wasRunning) {
        m_core.m_analysisService->cancel();
        publishDomainEvent(QStringLiteral("library"), {QStringLiteral("analysis")});
    }
    return {
        {QStringLiteral("running"), m_core.m_analysisService->running()},
        {QStringLiteral("cancelled"), wasRunning},
    };
}

QJsonObject RuntimeIpcV2::handleSemanticSearchStatus()
{
    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return {};
        return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
    }

    struct SemanticSnap {
        bool storeOpen = false;
        FeatureStore::Status fs;
        FeatureStore::SemanticGeneration gen;
        qint64 totalTracks = 0;
    };

    auto sharedReply = std::make_shared<IpcServer::Reply>(std::move(reply));
    auto *ctx = new QObject(this);
    ensureLibraryReader()->read(
        ctx, 1,
        [](LibraryReader::Stores &stores) -> SemanticSnap {
            SemanticSnap snap;
            snap.storeOpen = stores.features.isOpen();
            if (snap.storeOpen) {
                snap.fs = stores.features.status();
                snap.gen = stores.features.activeSemanticGeneration();
            }
            if (stores.selectedCatalogue != nullptr) {
                const auto core = muzaiten::domain::CoreStore::open(*stores.selectedCatalogue);
                if (core) {
                    if (const auto files = SelectedRadioLibrary::read(*core, stores.library)) {
                        snap.totalTracks = static_cast<qint64>(files->size());
                    }
                }
            } else {
                snap.totalTracks = static_cast<qint64>(stores.library.allTracks().size());
            }
            return snap;
        },
        [this, ctx, sharedReply](Async::Result<SemanticSnap> res) mutable {
            ctx->deleteLater();
            if (!*sharedReply) return;
            if (!res.ok() || !res.value) {
                (*sharedReply)(makeError(res.error.message.isEmpty() ? QStringLiteral("Semantic search status read failed")
                                                                     : res.error.message));
                return;
            }
            const SemanticSnap &snap = *res.value;
            const bool binaryAvailable = !AppCore::featuresBinary().isEmpty();
            const QString providerPath = m_core.m_state != nullptr
                ? m_core.m_state->setting(QStringLiteral("analysis.semantic.providerPath")).trimmed()
                : QString{};
            const QString model = !snap.gen.model.isEmpty() ? snap.gen.model : snap.fs.embeddingModel;
            const bool available = binaryAvailable && (!providerPath.isEmpty() || snap.gen.valid());
            const bool ready = binaryAvailable && snap.storeOpen && snap.fs.embeddedGroups > 0 && snap.gen.valid();

            QString message;
            if (ready) {
                message = QStringLiteral("Semantic search ready (%1 indexed groups).").arg(snap.fs.embeddedGroups);
            } else if (!binaryAvailable) {
                message = QStringLiteral("Semantic search helper binary (muzaiten) was not found.");
            } else if (!snap.storeOpen || snap.fs.embeddedGroups <= 0 || !snap.gen.valid()) {
                message = QStringLiteral("No semantic embeddings are indexed yet. Run audio analysis with a semantic provider first.");
            } else {
                message = QStringLiteral("Semantic search is unavailable.");
            }

            (*sharedReply)({
                {QStringLiteral("available"), available},
                {QStringLiteral("ready"), ready},
                {QStringLiteral("indexed_tracks"), snap.fs.embeddedGroups},
                {QStringLiteral("total_tracks"), snap.totalTracks},
                {QStringLiteral("model"), model},
                {QStringLiteral("message"), message},
            });
        });
    return {};
}

QJsonObject RuntimeIpcV2::handleSemanticSearchQuery(const QJsonObject &args)
{
    const QString query = args.value(QStringLiteral("query")).toString().trimmed();
    if (query.isEmpty()) {
        return makeError(QStringLiteral("semantic-search-query requires a non-empty \"query\""),
                         QStringLiteral("invalid-request"));
    }
    const int limit = parseClampedInt(args, QStringLiteral("limit"), 0, 0, kMaxCollectionLimit);

    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return {};
        return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
    }

    struct SemanticQueryPrecheck {
        bool ready = false;
        FeatureStore::SemanticGeneration gen;
        QString reason;
    };

    auto sharedReply = std::make_shared<IpcServer::Reply>(std::move(reply));
    auto *ctx = new QObject(this);
    ensureLibraryReader()->read(
        ctx, 1,
        [](LibraryReader::Stores &stores) -> SemanticQueryPrecheck {
            SemanticQueryPrecheck pre;
            if (!stores.features.isOpen()) {
                pre.reason = QStringLiteral("Feature store is not open. Run audio analysis first.");
                return pre;
            }
            const auto st = stores.features.status();
            const auto gen = stores.features.activeSemanticGeneration();
            if (st.embeddedGroups <= 0 || !gen.valid()) {
                pre.reason = QStringLiteral("Semantic search embeddings are not available. Run audio analysis with a semantic provider first.");
                return pre;
            }
            pre.ready = true;
            pre.gen = gen;
            return pre;
        },
        [this, ctx, query, limit, sharedReply](Async::Result<SemanticQueryPrecheck> preRes) mutable {
            ctx->deleteLater();
            if (!*sharedReply) return;
            if (!preRes.ok() || !preRes.value) {
                const QString msg = preRes.error.message.isEmpty()
                    ? QStringLiteral("Semantic search read failed")
                    : preRes.error.message;
                (*sharedReply)({
                    {QStringLiteral("error"), msg},
                    {QStringLiteral("code"), QStringLiteral("unavailable")},
                    {QStringLiteral("message"), msg},
                });
                return;
            }
            if (!preRes.value->ready) {
                const QString msg = preRes.value->reason;
                (*sharedReply)({
                    {QStringLiteral("error"), msg},
                    {QStringLiteral("code"), QStringLiteral("unavailable")},
                    {QStringLiteral("message"), msg},
                });
                return;
            }

            const FeatureStore::SemanticGeneration gen = preRes.value->gen;
            const StoreFile settingsFile = m_core.m_stores.settings(false);
            const QString featuresPath = m_core.featuresPath();
            QPointer<RuntimeIpcV2> self(this);

            (void)QtConcurrent::run([self, query, limit, gen, settingsFile, featuresPath, sharedReply]() mutable {
                QVector<float> queryVec;
                QueryVectorCache::Identity cacheId;
                cacheId.capability = gen.capability;
                cacheId.model = gen.model;
                cacheId.checkpointSha256 = gen.checkpointSha256;
                cacheId.featureRevision = gen.featureRevision;
                cacheId.vectorDimension = gen.vectorDimension;

                QueryVectorCache cache(QueryVectorCache::defaultPath());
                if (cache.isOpen() && cacheId.valid()) {
                    queryVec = cache.lookup(cacheId, query);
                }

                QString embedErr;
                if (queryVec.isEmpty()) {
                    const auto emb = QueryEmbedding::viaFeatures(query, settingsFile, featuresPath, 15000);
                    if (!emb.ok()) {
                        embedErr = emb.error.isEmpty()
                            ? QStringLiteral("Semantic query embedding provider is unavailable.")
                            : emb.error;
                    } else {
                        queryVec = emb.vector;
                        if (cache.isOpen() && cacheId.valid()) {
                            cache.store(cacheId, query, queryVec);
                        }
                    }
                }

                if (self.isNull()) return;
                QMetaObject::invokeMethod(
                    self.data(),
                    [self, query, limit, queryVec = std::move(queryVec), embedErr, sharedReply]() mutable {
                        if (self.isNull() || !*sharedReply) return;
                        if (!embedErr.isEmpty() || queryVec.isEmpty()) {
                            const QString msg = embedErr.isEmpty()
                                ? QStringLiteral("Semantic query embedding provider is unavailable.")
                                : embedErr;
                            (*sharedReply)({
                                {QStringLiteral("error"), msg},
                                {QStringLiteral("code"), QStringLiteral("unavailable")},
                                {QStringLiteral("message"), msg},
                            });
                            return;
                        }

                        struct RankedTrack {
                            double score = 0.0;
                            qint64 groupId = -1;
                            Track track;
                        };
                        auto *rankCtx = new QObject(self.data());
                        const int rankLimit = limit > 0 ? limit : kMaxCollectionLimit;
                        self->ensureLibraryReader()->read(
                            rankCtx, 1,
                            [queryVec = std::move(queryVec), rankLimit](LibraryReader::Stores &stores) -> QVector<RankedTrack> {
                                QVector<FeatureStore::SemanticRankMatch> matches =
                                    stores.features.rankSemantic(queryVec, rankLimit);
                                if (matches.isEmpty()) {
                                    // Fallback brute-force cosine similarity across all embedded groups.
                                    const QVector<qint64> groupIds = stores.features.contentGroupIds(1);
                                    QList<qint64> groupList(groupIds.cbegin(), groupIds.cend());
                                    const QHash<qint64, QVector<float>> embs = stores.features.embeddingsForGroups(groupList);
                                    for (auto it = embs.cbegin(); it != embs.cend(); ++it) {
                                        const double sim = cosineSimilarity(queryVec, it.value());
                                        if (std::isfinite(sim)) {
                                            matches.push_back({it.key(), sim});
                                        }
                                    }
                                    std::sort(matches.begin(), matches.end(),
                                              [](const auto &a, const auto &b) { return a.score > b.score; });
                                    if (matches.size() > rankLimit) matches.resize(rankLimit);
                                }

                                QHash<QString, Track> coreTracksByPath;
                                if (stores.selectedCatalogue != nullptr) {
                                    const auto core = muzaiten::domain::CoreStore::open(*stores.selectedCatalogue);
                                    if (core) {
                                        if (const auto files = SelectedRadioLibrary::read(*core, stores.library)) {
                                            for (const auto &f : *files) {
                                                coreTracksByPath.insert(f.track.path, f.track);
                                            }
                                        }
                                    }
                                }

                                QVector<RankedTrack> results;
                                results.reserve(matches.size());
                                for (const auto &m : matches) {
                                    const QStringList paths = stores.features.pathsInGroup(m.groupId);
                                    if (paths.isEmpty()) continue;
                                    Track resolved;
                                    if (stores.selectedCatalogue != nullptr) {
                                        for (const QString &p : paths) {
                                            auto it = coreTracksByPath.constFind(p);
                                            if (it != coreTracksByPath.cend()) {
                                                resolved = it.value();
                                                break;
                                            }
                                        }
                                    } else {
                                        const QVector<Track> candidates = stores.library.tracksForPaths(paths);
                                        for (const Track &t : candidates) {
                                            if (!t.path.isEmpty()) {
                                                resolved = t;
                                                break;
                                            }
                                        }
                                    }
                                    if (!resolved.path.isEmpty()) {
                                        results.push_back({m.score, m.groupId, std::move(resolved)});
                                    }
                                }
                                return results;
                            },
                            [self, rankCtx, query, limit, sharedReply](Async::Result<QVector<RankedTrack>> rankRes) mutable {
                                rankCtx->deleteLater();
                                if (self.isNull() || !*sharedReply) return;
                                if (!rankRes.ok() || !rankRes.value) {
                                    (*sharedReply)(makeError(rankRes.error.message.isEmpty()
                                                                 ? QStringLiteral("Semantic search ranking failed")
                                                                 : rankRes.error.message));
                                    return;
                                }
                                QJsonArray arr;
                                for (const RankedTrack &item : *rankRes.value) {
                                    arr.append(QJsonObject{
                                        {QStringLiteral("score"), std::round(item.score * 10000.0) / 10000.0},
                                        {QStringLiteral("group_id"), item.groupId},
                                        {QStringLiteral("track"), self->serializeTrack(item.track)},
                                    });
                                }
                                (*sharedReply)({
                                    {QStringLiteral("query"), query},
                                    {QStringLiteral("limit"), limit},
                                    {QStringLiteral("total_count"), static_cast<int>(arr.size())},
                                    {QStringLiteral("results"), arr},
                                });
                            });
                    },
                    Qt::QueuedConnection);
            });
        });
    return {};
}

// ============================================================================
// 12. Checkpoints, Recovery Folder, Legacy Adoption
// ============================================================================

void RuntimeIpcV2::replyWithCheckpointsList(const QString &folderOverride, IpcServer::Reply reply)
{
    QJsonObject recoveryStatus;
    QString folder = folderOverride.trimmed();
    if (m_core.m_recoveryFolder != nullptr) {
        recoveryStatus = m_core.m_recoveryFolder->status();
        if (folder.isEmpty()) {
            folder = recoveryStatus.value(QStringLiteral("folder")).toString();
        }
    }
    if (folder.isEmpty() && m_core.m_database != nullptr) {
        folder = m_core.m_database->setting(QStringLiteral("recovery.folder")).trimmed();
    }

    if (folder.isEmpty() || !QFileInfo(folder).isDir()) {
        QJsonObject out{
            {QStringLiteral("recovery_folder"), folder},
            {QStringLiteral("checkpoints"), QJsonArray{}},
        };
        if (!recoveryStatus.isEmpty()) out.insert(QStringLiteral("recovery_status"), recoveryStatus);
        if (!folder.isEmpty()) {
            out.insert(QStringLiteral("message"), QStringLiteral("Recovery folder is unavailable or is not a directory."));
        }
        reply(out);
        return;
    }

    auto sharedReply = std::make_shared<IpcServer::Reply>(std::move(reply));
    QPointer<RuntimeIpcV2> self(this);
    (void)QtConcurrent::run([self, folder, recoveryStatus, sharedReply]() mutable {
        QJsonArray checkpointsArr;
        QString discoveryError;
        const std::filesystem::path fsFolder = std::filesystem::path(QFile::encodeName(folder).constData());
        const qint64 dirSize = checkpointDirSizeBytes(folder);
        const auto scan = muzaiten::domain::discoverCheckpoints(
            fsFolder, {}, {}, muzaiten::domain::CheckpointDiscovery::IncludeEarlier);
        if (!scan) {
            discoveryError = QString::fromStdString(scan.error().detail);
        } else {
            for (const auto &lineage : scan->lineages) {
                for (const auto &point : lineage.points) {
                    const QString installation = QString::fromStdString(point.manifest.lineage.installation);
                    const QString coreOrigin = QString::fromStdString(point.manifest.lineage.coreOrigin);
                    const QString historyOrigin = QString::fromStdString(point.manifest.lineage.historyOrigin);
                    QString generation;
                    QString digestHex;
                    if (!point.manifest.segments.empty()) {
                        const auto &tip = point.manifest.segments.back();
                        generation = QString::fromStdString(tip.generation);
                        digestHex = checkpointDigestHex(tip);
                    }
                    const QString id = QStringLiteral("%1:%2:%3")
                        .arg(installation, generation, digestHex.left(16));
                    const qint64 createdAt = static_cast<qint64>(
                        (point.manifest.completedAtMs > 0 ? point.manifest.completedAtMs : point.manifest.capturedAtMs) / 1000);
                    const QString kind = checkpointKindName(point.kind);
                    const QString timeLabel = createdAt > 0
                        ? QDateTime::fromSecsSinceEpoch(createdAt, QTimeZone::utc()).toString(QStringLiteral("yyyy-MM-dd HH:mm 'UTC'"))
                        : QStringLiteral("unknown time");
                    const QString label = QStringLiteral("%1 checkpoint (%2)").arg(kind, timeLabel);

                    checkpointsArr.append(QJsonObject{
                        {QStringLiteral("id"), id},
                        {QStringLiteral("label"), label},
                        {QStringLiteral("kind"), kind},
                        {QStringLiteral("created_at"), createdAt},
                        {QStringLiteral("path"), folder},
                        {QStringLiteral("track_count"), 0},
                        {QStringLiteral("playlist_count"), 0},
                        {QStringLiteral("size_bytes"), dirSize},
                        {QStringLiteral("generation"), generation},
                        {QStringLiteral("digest"), digestHex},
                        {QStringLiteral("segment_count"), static_cast<int>(point.manifest.segments.size())},
                        {QStringLiteral("lineage"), QJsonObject{
                            {QStringLiteral("installation"), installation},
                            {QStringLiteral("core_origin"), coreOrigin},
                            {QStringLiteral("history_origin"), historyOrigin},
                        }},
                    });
                }
            }
        }

        if (self.isNull()) return;
        QMetaObject::invokeMethod(
            self.data(),
            [folder, recoveryStatus, checkpointsArr = std::move(checkpointsArr), discoveryError, sharedReply]() mutable {
                if (!*sharedReply) return;
                QJsonObject out{
                    {QStringLiteral("recovery_folder"), folder},
                    {QStringLiteral("checkpoints"), checkpointsArr},
                };
                if (!recoveryStatus.isEmpty()) out.insert(QStringLiteral("recovery_status"), recoveryStatus);
                if (!discoveryError.isEmpty()) out.insert(QStringLiteral("message"), discoveryError);
                (*sharedReply)(out);
            },
            Qt::QueuedConnection);
    });
}

QJsonObject RuntimeIpcV2::handleCheckpointsList(const QJsonObject &args)
{
    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return {};
        return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
    }
    const QString overridePath = args.value(QStringLiteral("path")).toString().trimmed();
    replyWithCheckpointsList(overridePath, std::move(reply));
    return {};
}

QJsonObject RuntimeIpcV2::handleCheckpointRestore(const QJsonObject &args)
{
    const QString id = args.value(QStringLiteral("id")).toString().trimmed();
    QString folder = args.value(QStringLiteral("path")).toString().trimmed();
    const QString destination = args.value(QStringLiteral("destination")).toString().trimmed();
    const bool acceptPrefix = args.value(QStringLiteral("accept_prefix")).toBool(false);

    if (folder.isEmpty() && m_core.m_recoveryFolder != nullptr) {
        folder = m_core.m_recoveryFolder->status().value(QStringLiteral("folder")).toString();
    }
    if (folder.isEmpty() && m_core.m_database != nullptr) {
        folder = m_core.m_database->setting(QStringLiteral("recovery.folder")).trimmed();
    }
    if (id.isEmpty()) {
        return makeError(QStringLiteral("checkpoint-restore requires \"id\""), QStringLiteral("invalid-request"));
    }
    if (folder.isEmpty() || !QFileInfo(folder).isDir()) {
        return makeError(QStringLiteral("Recovery checkpoint folder is not configured or does not exist"),
                         QStringLiteral("not-found"));
    }

    const AppPaths::Profile activeProfile = m_core.m_stores.profile();
    if (!destination.isEmpty()) {
        const std::filesystem::path destFs(QFile::encodeName(destination).constData());
        if (pathOverlapsProfile(destFs, activeProfile)) {
            return makeError(QStringLiteral("Restore destination cannot overlap the active runtime profile directory"),
                             QStringLiteral("invalid-request"));
        }
    }

    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return {};
        return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
    }

    auto sharedReply = std::make_shared<IpcServer::Reply>(std::move(reply));
    QPointer<RuntimeIpcV2> self(this);
    (void)QtConcurrent::run([self, id, folder, destination, acceptPrefix, sharedReply]() mutable {
        const std::filesystem::path sourceFs(QFile::encodeName(folder).constData());
        const auto scan = muzaiten::domain::discoverCheckpoints(
            sourceFs, {}, {}, muzaiten::domain::CheckpointDiscovery::IncludeEarlier);
        QJsonObject out;
        if (!scan) {
            out = makeError(QString::fromStdString(scan.error().detail), QStringLiteral("unavailable"));
        } else {
            std::optional<muzaiten::domain::CheckpointRecoveryPoint> matched;
            for (const auto &lineage : scan->lineages) {
                for (const auto &point : lineage.points) {
                    if (point.manifest.segments.empty()) continue;
                    const auto &tip = point.manifest.segments.back();
                    const QString installation = QString::fromStdString(point.manifest.lineage.installation);
                    const QString generation = QString::fromStdString(tip.generation);
                    const QString digestHex = checkpointDigestHex(tip);
                    const QString compositeId = QStringLiteral("%1:%2:%3").arg(installation, generation, digestHex.left(16));
                    if (id == compositeId || id == digestHex || id == generation
                        || (id == QLatin1String("latest") && point.kind == muzaiten::domain::CheckpointPointKind::Current)) {
                        matched = point;
                        break;
                    }
                }
                if (matched) break;
            }
            if (!matched) {
                out = makeError(QStringLiteral("Checkpoint \"%1\" was not found in recovery folder").arg(id),
                                QStringLiteral("not-found"));
            } else {
                const auto &tip = matched->manifest.segments.back();
                const auto inspected = muzaiten::domain::inspectCheckpoint(
                    sourceFs, matched->manifest.lineage, tip);
                if (!inspected) {
                    out = makeError(QString::fromStdString(inspected.error().detail), QStringLiteral("corrupt"));
                } else if (!destination.isEmpty()) {
                    muzaiten::domain::RestoreCheckpoint cmd;
                    cmd.source = sourceFs;
                    cmd.destination = std::filesystem::path(QFile::encodeName(destination).constData());
                    cmd.lineage = inspected->manifest.lineage;
                    cmd.point = tip;
                    cmd.operation = muzaiten::musicdata::TypeId::mint("op").format();
                    cmd.listener = !inspected->manifest.localListener.empty()
                        ? inspected->manifest.localListener
                        : muzaiten::musicdata::TypeId::mint("lis").format();
                    cmd.acceptPrefix = acceptPrefix;
                    const auto restored = muzaiten::domain::restoreCheckpoint(cmd);
                    if (!restored) {
                        out = makeError(QString::fromStdString(restored.error().detail));
                    } else {
                        out = {
                            {QStringLiteral("restored"), true},
                            {QStringLiteral("verified"), true},
                            {QStringLiteral("id"), id},
                            {QStringLiteral("destination"), destination},
                            {QStringLiteral("operation"), QString::fromStdString(restored->operation)},
                            {QStringLiteral("message"), QStringLiteral("Checkpoint restored to destination directory.")},
                        };
                    }
                } else {
                    out = {
                        {QStringLiteral("restored"), false},
                        {QStringLiteral("verified"), true},
                        {QStringLiteral("requires_offline_restore"), true},
                        {QStringLiteral("id"), id},
                        {QStringLiteral("path"), folder},
                        {QStringLiteral("message"),
                         QStringLiteral("Checkpoint verified. In-place restore requires stopping the active runtime or supplying a separate \"destination\" directory.")},
                    };
                }
            }
        }

        if (self.isNull()) return;
        QMetaObject::invokeMethod(
            self.data(),
            [out = std::move(out), sharedReply]() mutable {
                if (*sharedReply) (*sharedReply)(out);
            },
            Qt::QueuedConnection);
    });
    return {};
}

QJsonObject RuntimeIpcV2::handleRecoveryFolderSet(const QJsonObject &args)
{
    const QString path = args.value(QStringLiteral("path")).toString().trimmed();
    const bool decline = args.value(QStringLiteral("decline")).toBool(false);

    if (m_core.m_recoveryFolder != nullptr) {
        const QString err = (decline || path.isEmpty())
            ? m_core.m_recoveryFolder->decline()
            : m_core.m_recoveryFolder->choose(path);
        if (!err.isEmpty()) {
            return makeError(err, QStringLiteral("invalid-request"));
        }
        publishDomainEvent(QStringLiteral("library"), {QStringLiteral("recovery_folder")});
        auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
        if (!reply) {
            if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return {};
            return {
                {QStringLiteral("recovery_folder"), m_core.m_recoveryFolder->status().value(QStringLiteral("folder")).toString()},
                {QStringLiteral("checkpoints"), QJsonArray{}},
            };
        }
        replyWithCheckpointsList({}, std::move(reply));
        return {};
    }

    if (m_core.m_database == nullptr) {
        return makeError(QStringLiteral("Library database is unavailable"));
    }
    if (decline || path.isEmpty()) {
        m_core.m_database->removeSetting(QStringLiteral("recovery.folder"));
    } else {
        const QString cleaned = cleanDirPath(path);
        const QFileInfo fi(cleaned);
        if (!fi.exists() || !fi.isDir()) {
            return makeError(QStringLiteral("Recovery folder does not exist or is not a directory"),
                             QStringLiteral("invalid-request"));
        }
        const std::filesystem::path fsPath(QFile::encodeName(cleaned).constData());
        if (pathOverlapsProfile(fsPath, m_core.m_stores.profile())) {
            return makeError(QStringLiteral("Choose a recovery folder outside application data, cache, state, and configuration."),
                             QStringLiteral("invalid-request"));
        }
        if (!m_core.m_database->setSetting(QStringLiteral("recovery.folder"), cleaned)) {
            return makeError(m_core.m_database->lastError());
        }
    }
    publishDomainEvent(QStringLiteral("library"), {QStringLiteral("recovery_folder")});
    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return {};
        return {
            {QStringLiteral("recovery_folder"), m_core.m_database->setting(QStringLiteral("recovery.folder"))},
            {QStringLiteral("checkpoints"), QJsonArray{}},
        };
    }
    replyWithCheckpointsList({}, std::move(reply));
    return {};
}

QJsonObject RuntimeIpcV2::handleLegacyAdoptionStatus()
{
    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return {};
        return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
    }

    const AppPaths::Profile profile = m_core.m_stores.profile();
    const QString legacyLibPath = QDir(profile.data).filePath(QStringLiteral("library.sqlite"));
    const bool legacyDetected = QFileInfo::exists(legacyLibPath);
    const bool adopted = bool(m_core.m_selectedHistory);
    const bool legacyBridge = m_core.m_stores.legacyBridge();
    const bool interrupted = StoreGeneration::interruptedLegacyAdoption(profile);
    const bool reconcileIdle = m_core.legacyIdentityReconciliationIdle();

    struct AdoptionCounts {
        int trackCount = 0;
        int playlistCount = 0;
    };

    auto sharedReply = std::make_shared<IpcServer::Reply>(std::move(reply));
    auto *ctx = new QObject(this);
    ensureLibraryReader()->read(
        ctx, 1,
        [](LibraryReader::Stores &stores) -> AdoptionCounts {
            AdoptionCounts c;
            c.trackCount = static_cast<int>(stores.library.allTracks().size());
            c.playlistCount = static_cast<int>(stores.playlists.playlists().size());
            return c;
        },
        [ctx, legacyDetected, legacyLibPath, adopted, legacyBridge, interrupted, reconcileIdle, sharedReply](
            Async::Result<AdoptionCounts> res) mutable {
            ctx->deleteLater();
            if (!*sharedReply) return;
            const int tracks = (res.ok() && res.value) ? res.value->trackCount : 0;
            const int playlists = (res.ok() && res.value) ? res.value->playlistCount : 0;

            QString message;
            if (interrupted) {
                message = QStringLiteral("An earlier legacy adoption was interrupted and needs offline recovery.");
            } else if (adopted && legacyBridge) {
                message = reconcileIdle
                    ? QStringLiteral("Legacy library is adopted into the active Core store.")
                    : QStringLiteral("Legacy library is adopted; background identity reconciliation is running.");
            } else if (adopted) {
                message = QStringLiteral("Core store is active.");
            } else if (legacyDetected) {
                message = QStringLiteral("Legacy SQLite library detected (%1 tracks, %2 playlists).")
                    .arg(tracks).arg(playlists);
            } else {
                message = QStringLiteral("No legacy SQLite library detected.");
            }

            (*sharedReply)({
                {QStringLiteral("legacy_detected"), legacyDetected},
                {QStringLiteral("legacy_path"), legacyDetected ? legacyLibPath : QString{}},
                {QStringLiteral("adopted"), adopted},
                {QStringLiteral("legacy_bridge"), legacyBridge},
                {QStringLiteral("interrupted"), interrupted},
                {QStringLiteral("reconciliation_idle"), reconcileIdle},
                {QStringLiteral("track_count"), tracks},
                {QStringLiteral("playlist_count"), playlists},
                {QStringLiteral("message"), message},
            });
        });
    return {};
}

QJsonObject RuntimeIpcV2::handleLegacyAdoptionRun(const QJsonObject &args)
{
    const QString requestedPath = args.value(QStringLiteral("path")).toString().trimmed();
    const bool adoptRatings = args.value(QStringLiteral("adopt_ratings")).toBool(true);
    const bool adoptPlaylists = args.value(QStringLiteral("adopt_playlists")).toBool(true);

    if (!requestedPath.isEmpty() && !QFileInfo::exists(requestedPath)) {
        return makeError(QStringLiteral("Requested legacy library path does not exist"), QStringLiteral("not-found"));
    }

    if (m_core.m_selectedHistory) {
        if (m_core.m_stores.legacyBridge()) {
            m_core.scheduleLegacyIdentityReconciliation();
            return {
                {QStringLiteral("adopted"), true},
                {QStringLiteral("reconciliation_scheduled"), true},
                {QStringLiteral("adopt_ratings"), adoptRatings},
                {QStringLiteral("adopt_playlists"), adoptPlaylists},
                {QStringLiteral("message"),
                 QStringLiteral("Legacy library is already adopted; identity reconciliation has been scheduled.")},
            };
        }
        return {
            {QStringLiteral("adopted"), true},
            {QStringLiteral("reconciliation_scheduled"), false},
            {QStringLiteral("adopt_ratings"), adoptRatings},
            {QStringLiteral("adopt_playlists"), adoptPlaylists},
            {QStringLiteral("message"), QStringLiteral("Core store is already active.")},
        };
    }

    const QString legacyLibPath = !requestedPath.isEmpty()
        ? requestedPath
        : QDir(m_core.m_stores.profile().data).filePath(QStringLiteral("library.sqlite"));
    return {
        {QStringLiteral("adopted"), false},
        {QStringLiteral("requires_offline_adoption"), true},
        {QStringLiteral("legacy_path"), QFileInfo::exists(legacyLibPath) ? legacyLibPath : QString{}},
        {QStringLiteral("adopt_ratings"), adoptRatings},
        {QStringLiteral("adopt_playlists"), adoptPlaylists},
        {QStringLiteral("message"),
         QStringLiteral("Close the player and runtime. Inspect the same profile offline with muzaiten legacy-bridge inspect.")},
    };
}

QJsonObject RuntimeIpcV2::handleUiLegacySettingsExport()
{
    static const QStringList kExportKeys{
        // Keybindings & focus order
        QStringLiteral("fileExplorer.keyBindingProfile"),
        QStringLiteral("fileExplorer.keyBindingOverrides"),
        QStringLiteral("fileExplorer.showKeyHints"),
        QStringLiteral("mainPanel.keyBindingProfile"),
        QStringLiteral("mainPanel.keyBindingOverrides"),
        QStringLiteral("mainPanel.focusOrder"),
        QStringLiteral("mainPanel.activePanel"),
        QStringLiteral("mainPanel.scrollPadding"),
        QStringLiteral("queueScreen.keyBindingProfile"),
        QStringLiteral("queueScreen.keyBindingOverrides"),
        QStringLiteral("navigation.keyBindingOverrides"),
        // View & explorer preferences
        QStringLiteral("artistSidebar.view"),
        QStringLiteral("albumGrid.view"),
        QStringLiteral("trackTable.view"),
        QStringLiteral("rightSidebar.view"),
        QStringLiteral("queueScreen.view"),
        QStringLiteral("playlistView.view"),
        QStringLiteral("playerBar.view"),
        QStringLiteral("mainWindow.view"),
        QStringLiteral("fileExplorer.startDirectory"),
        QStringLiteral("fileExplorer.sortField"),
        QStringLiteral("fileExplorer.sortDescending"),
        QStringLiteral("fileExplorer.sortReverseGroups"),
        QStringLiteral("fileExplorer.rowHeight"),
        QStringLiteral("fileExplorer.showUnsupported"),
        QStringLiteral("listeningHistory.rowHeight"),
        QStringLiteral("ui.showTabBar"),
        QStringLiteral("ui.tabBarConfig"),
        QStringLiteral("tray.alwaysVisible"),
        QStringLiteral("queue.autoplay"),
        QStringLiteral("artwork.size"),
    };

    QJsonObject settings;
    if (m_core.m_state != nullptr) {
        for (const QString &key : kExportKeys) {
            const QString val = m_core.m_state->setting(key);
            if (!val.isEmpty()) {
                settings.insert(key, val);
            }
        }
    }

    return {
        {QStringLiteral("read_only"), true},
        {QStringLiteral("key_count"), static_cast<int>(settings.size())},
        {QStringLiteral("settings"), settings},
    };
}

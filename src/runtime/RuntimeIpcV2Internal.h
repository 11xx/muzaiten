#pragma once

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
#include "core/QtEventLoopBridge.h"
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
#include "extensions/ExtensionSettings.h"
#include "features/FeatureStore.h"
#include "features/AudioAnalysisData.h"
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
#include "core/NativePoolQt.h"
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

#include "native/Crypto.h"
#include "native/Fs.h"

#include "native/Log.h"
#include "native/ScopeGuard.h"
#include "native/Url.h"
#include "native/Utf8.h"
#include "native/Xml.h"

#include <QJsonDocument>
#include <QPointer>
#include <QThread>
#include <QTimer>
#include <QSocketNotifier>

#include <pthread.h>
#include <set>
#include <sys/resource.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <limits>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>

#ifdef Q_OS_UNIX
#include <fcntl.h>
#include <pwd.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace muzaiten::runtime_ipc_detail {

constexpr int kDefaultListLimit = 500;
constexpr int kMaxCollectionLimit = 10'000'000;

inline QString mintUuidString()
{
    return QString::fromStdString(muzaiten::native::randomUuidV4());
}

inline QString parseCanonicalUuid(const QString &raw)
{
    QStringView view(raw);
    if (view.size() == 38 && view.front() == u'{' && view.back() == u'}') {
        view = view.mid(1, 36);
    }
    if (view.size() != 36) return {};
    QString out;
    out.reserve(36);
    for (qsizetype i = 0; i < 36; ++i) {
        const ushort c = view.at(i).unicode();
        if (i == 8 || i == 13 || i == 18 || i == 23) {
            if (c != u'-') return {};
            out.append(u'-');
        } else if (c >= u'0' && c <= u'9') {
            out.append(QChar(c));
        } else if (c >= u'a' && c <= u'f') {
            out.append(QChar(c));
        } else if (c >= u'A' && c <= u'F') {
            out.append(QChar(c + (u'a' - u'A')));
        } else {
            return {};
        }
    }
    return out;
}

inline qint64 nowEpochMs()
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
}

inline qint64 nowEpochSecs()
{
    return std::chrono::duration_cast<std::chrono::seconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
}

inline QString formatEpochLocalYmdHm(qint64 secs)
{
    const std::time_t t = static_cast<std::time_t>(secs);
    std::tm tm{};
    localtime_r(&t, &tm);
    char buf[64];
    std::snprintf(buf, sizeof(buf), "%04d-%02d-%02d %02d:%02d",
                  tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min);
    return QString::fromLatin1(buf);
}

inline QString formatEpochUtcYmdHm(qint64 secs)
{
    const std::time_t t = static_cast<std::time_t>(secs);
    std::tm tm{};
    gmtime_r(&t, &tm);
    char buf[64];
    std::snprintf(buf, sizeof(buf), "%04d-%02d-%02d %02d:%02d UTC",
                  tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min);
    return QString::fromLatin1(buf);
}

inline QString sha256HexQ(std::string_view bytes)
{
    return QString::fromStdString(muzaiten::native::sha256Hex(bytes));
}

inline QString sha256HexQ(const QByteArray &bytes)
{
    return sha256HexQ(std::string_view(bytes.constData(), static_cast<std::size_t>(bytes.size())));
}

inline std::filesystem::path toFsPath(const QString &path)
{
    return std::filesystem::path(path.toUtf8().toStdString());
}

inline QString fromFsPath(const std::filesystem::path &path)
{
    const std::string s = path.string();
    return QString::fromUtf8(s.data(), static_cast<qsizetype>(s.size()));
}

inline QString cleanPathQ(const QString &path)
{
    if (path.isEmpty()) return {};
    std::string norm = toFsPath(path).lexically_normal().string();
    while (norm.size() > 1 && norm.back() == '/') norm.pop_back();
    return QString::fromUtf8(norm.data(), static_cast<qsizetype>(norm.size()));
}

inline QString absoluteFilePathQ(const QString &path)
{
    if (path.isEmpty()) return {};
    std::error_code ec;
    std::filesystem::path p = toFsPath(path);
    if (p.is_relative()) p = std::filesystem::absolute(p, ec);
    return fromFsPath(p);
}

inline QString cleanAbsolutePathQ(const QString &path)
{
    if (path.isEmpty()) return {};
    std::error_code ec;
    std::filesystem::path p = toFsPath(path);
    if (p.is_relative()) p = std::filesystem::absolute(p, ec);
    std::string norm = p.lexically_normal().string();
    while (norm.size() > 1 && norm.back() == '/') norm.pop_back();
    return QString::fromUtf8(norm.data(), static_cast<qsizetype>(norm.size()));
}

inline QString absoluteParentDirQ(const QString &path)
{
    if (path.isEmpty()) return {};
    std::error_code ec;
    std::filesystem::path p = toFsPath(path);
    if (p.is_relative()) p = std::filesystem::absolute(p, ec);
    std::string s = p.lexically_normal().string();
    while (s.size() > 1 && s.back() == '/') s.pop_back();
    std::string parent = std::filesystem::path(s).parent_path().string();
    while (parent.size() > 1 && parent.back() == '/') parent.pop_back();
    return QString::fromUtf8(parent.data(), static_cast<qsizetype>(parent.size()));
}

inline QString canonicalFilePathQ(const QString &path)
{
    if (path.isEmpty()) return {};
    std::error_code ec;
    const auto canon = std::filesystem::canonical(toFsPath(path), ec);
    return ec ? QString{} : fromFsPath(canon);
}

inline QString fileNameQ(const QString &path)
{
    const qsizetype slash = path.lastIndexOf(u'/');
    return slash >= 0 ? path.mid(slash + 1) : path;
}

inline QString completeBaseNameQ(const QString &path)
{
    const QString name = fileNameQ(path);
    const qsizetype dot = name.lastIndexOf(u'.');
    return dot >= 0 ? name.left(dot) : name;
}

inline QString suffixLowerQ(const QString &path)
{
    const QString name = fileNameQ(path);
    if (name.isEmpty() || name == QLatin1String(".") || name == QLatin1String("..")) return {};
    const qsizetype dot = name.lastIndexOf(u'.');
    return dot >= 0 ? name.mid(dot + 1).toLower() : QString{};
}

inline bool pathExistsQ(const QString &path)
{
    if (path.isEmpty()) return false;
    struct stat st{};
    return ::stat(path.toUtf8().constData(), &st) == 0;
}

inline bool pathIsFileQ(const QString &path)
{
    if (path.isEmpty()) return false;
    struct stat st{};
    return ::stat(path.toUtf8().constData(), &st) == 0 && S_ISREG(st.st_mode);
}

inline bool pathIsDirQ(const QString &path)
{
    if (path.isEmpty()) return false;
    struct stat st{};
    return ::stat(path.toUtf8().constData(), &st) == 0 && S_ISDIR(st.st_mode);
}

inline bool pathIsReadableQ(const QString &path)
{
    if (path.isEmpty()) return false;
    return ::access(path.toUtf8().constData(), R_OK) == 0;
}

inline bool pathIsExecutableQ(const QString &path)
{
    if (path.isEmpty()) return false;
    return ::access(path.toUtf8().constData(), X_OK) == 0;
}

inline qint64 pathFileSizeQ(const QString &path)
{
    if (path.isEmpty()) return 0;
    struct stat st{};
    return ::stat(path.toUtf8().constData(), &st) == 0 ? static_cast<qint64>(st.st_size) : 0;
}

inline QString homeDirQ()
{
    if (const char *env = std::getenv("HOME"); env != nullptr && env[0] != '\0') {
        return cleanPathQ(QString::fromUtf8(env));
    }
    if (const struct passwd *pw = ::getpwuid(::getuid()); pw != nullptr && pw->pw_dir != nullptr && pw->pw_dir[0] != '\0') {
        return cleanPathQ(QString::fromUtf8(pw->pw_dir));
    }
    return QStringLiteral("/");
}

inline QString joinPathQ(const QString &dir, const QString &child)
{
    if (child.isEmpty()) return dir;
    if (child.startsWith(u'/') || dir.isEmpty()) return child;
    return dir.endsWith(u'/') ? (dir + child) : (dir + u'/' + child);
}

QJsonObject makeError(const QString &message, const QString &code = {});
int parseClampedInt(const QJsonObject &args, const QString &key, int fallback, int minVal, int maxVal);
std::pair<int, int> computeCollectionSlice(int total, int offset, int limit) noexcept;
QString hashHexShort(const QString &input);
QString subjectKindName(ExtensionCatalogue::SubjectKind kind);
void wipeQString(QString &text);
QString vaultBackendRpcName(ExtensionSecretBackend backend);
std::optional<ExtensionSecretBackend> parseVaultBackend(const QString &name);
QJsonObject trackSessionJson(const ExtensionCatalogue::Session &session);
QJsonObject catalogueResultToJson(const QString &routeId, quint64 serial, const ExtensionCatalogue::Result &res);

} // namespace muzaiten::runtime_ipc_detail

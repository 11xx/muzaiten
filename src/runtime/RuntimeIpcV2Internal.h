#pragma once

#include "runtime/RuntimeIpcV2.h"

#include "app/AppCore.h"
#include "app/AppPaths.h"
#include "app/LegacyConversion.h"
#include "app/LegacySource.h"
#include "app/RecoveryFolder.h"
#include "app/StoreGeneration.h"
#include "app/StorePathChecks.h"
#include "artwork/ArtworkSignerClient.h"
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
#include "core/ScanReadWitness.h"
#include "core/ScanRoot.h"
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
#include "extensions/ExtensionHost.h"
#include "extensions/ExtensionSecrets.h"
#include "extensions/ExtensionSettings.h"
#include "extensions/ServiceRouting.h"
#include "features/AudioAnalysisData.h"
#include "features/FeatureStore.h"
#include "features/QueryEmbedding.h"
#include "features/QueryVectorCache.h"
#include "fs/LinkRoot.h"
#include "musicdata/TypeId.h"
#include "native/Crypto.h"
#include "native/EventLoop.h"
#include "native/Fs.h"
#include "native/Json.h"
#include "native/Log.h"
#include "native/ScopeGuard.h"
#include "native/ThreadPool.h"
#include "native/Url.h"
#include "native/Utf8.h"
#include "native/Xml.h"
#include "playback/AudioDeviceControl.h"
#include "playback/PlaybackBackend.h"
#include "playback/PlaybackProfileJson.h"
#include "player/PlayerCore.h"
#include "playlist/PlaylistExport.h"
#include "playlist/PlaylistImport.h"
#include "playlist/PlaylistMatchIndex.h"
#include "playlist/PlaylistMatcher.h"
#include "playlist/import/YouTubeImport.h"
#include "projections/CatalogueCompiler.h"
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
#include "runtime/ObservedPlayback.h"
#include "runtime/ObservedPlaylists.h"
#include "runtime/OutputController.h"
#include "runtime/PlaybackStateKeeper.h"
#include "runtime/QueueSession.h"
#include "runtime/RatingSyncService.h"
#include "runtime/RemotePlaylist.h"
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

#include <pthread.h>
#include <set>
#include <sys/epoll.h>
#include <sys/resource.h>

#include <algorithm>
#include <atomic>
#include <cassert>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <format>
#include <limits>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>

#if defined(__unix__) || defined(__APPLE__)
#include <fcntl.h>
#include <pwd.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace muzaiten::runtime_ipc_detail {

constexpr int kDefaultListLimit = 500;
constexpr int kMaxCollectionLimit = 10'000'000;

inline std::string mintUuidString()
{
    return muzaiten::native::randomUuidV4();
}

inline std::string parseCanonicalUuid(std::string_view raw)
{
    std::string_view view = raw;
    if (view.size() == 38 && view.front() == '{' && view.back() == '}') {
        view = view.substr(1, 36);
    }
    if (view.size() != 36) return {};
    std::string out;
    out.reserve(36);
    for (std::size_t i = 0; i < 36; ++i) {
        const unsigned char c = static_cast<unsigned char>(view[i]);
        if (i == 8 || i == 13 || i == 18 || i == 23) {
            if (c != '-') return {};
            out.push_back('-');
        } else if (c >= '0' && c <= '9') {
            out.push_back(static_cast<char>(c));
        } else if (c >= 'a' && c <= 'f') {
            out.push_back(static_cast<char>(c));
        } else if (c >= 'A' && c <= 'F') {
            out.push_back(static_cast<char>(c + ('a' - 'A')));
        } else {
            return {};
        }
    }
    return out;
}

inline std::int64_t nowEpochMs()
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
}

inline std::int64_t nowEpochSecs()
{
    return std::chrono::duration_cast<std::chrono::seconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
}

inline std::string formatEpochLocalYmdHm(std::int64_t secs)
{
    const std::time_t t = static_cast<std::time_t>(secs);
    std::tm tm{};
    localtime_r(&t, &tm);
    char buf[64];
    std::snprintf(buf, sizeof(buf), "%04d-%02d-%02d %02d:%02d",
                  tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min);
    return std::string(buf);
}

inline std::string formatEpochUtcYmdHm(std::int64_t secs)
{
    const std::time_t t = static_cast<std::time_t>(secs);
    std::tm tm{};
    gmtime_r(&t, &tm);
    char buf[64];
    std::snprintf(buf, sizeof(buf), "%04d-%02d-%02d %02d:%02d UTC",
                  tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min);
    return std::string(buf);
}

inline std::string sha256HexStr(std::string_view bytes)
{
    return muzaiten::native::sha256Hex(bytes);
}

inline std::filesystem::path toFsPath(std::string_view path)
{
    return std::filesystem::path(path);
}

inline std::string fromFsPath(const std::filesystem::path &path)
{
    return path.string();
}

inline std::string cleanPath(std::string_view path)
{
    if (path.empty()) return {};
    std::string norm = toFsPath(path).lexically_normal().string();
    while (norm.size() > 1 && norm.back() == '/') norm.pop_back();
    return norm;
}

inline std::string absoluteFilePath(std::string_view path)
{
    if (path.empty()) return {};
    std::error_code ec;
    std::filesystem::path p = toFsPath(path);
    if (p.is_relative()) p = std::filesystem::absolute(p, ec);
    return fromFsPath(p);
}

inline std::string cleanAbsolutePath(std::string_view path)
{
    if (path.empty()) return {};
    std::error_code ec;
    std::filesystem::path p = toFsPath(path);
    if (p.is_relative()) p = std::filesystem::absolute(p, ec);
    std::string norm = p.lexically_normal().string();
    while (norm.size() > 1 && norm.back() == '/') norm.pop_back();
    return norm;
}

inline std::string absoluteParentDir(std::string_view path)
{
    if (path.empty()) return {};
    std::error_code ec;
    std::filesystem::path p = toFsPath(path);
    if (p.is_relative()) p = std::filesystem::absolute(p, ec);
    std::string s = p.lexically_normal().string();
    while (s.size() > 1 && s.back() == '/') s.pop_back();
    std::string parent = std::filesystem::path(s).parent_path().string();
    while (parent.size() > 1 && parent.back() == '/') parent.pop_back();
    return parent;
}

inline std::string canonicalFilePath(std::string_view path)
{
    if (path.empty()) return {};
    std::error_code ec;
    const auto canon = std::filesystem::canonical(toFsPath(path), ec);
    return ec ? std::string{} : fromFsPath(canon);
}

inline std::string fileName(std::string_view path)
{
    const auto slash = path.rfind('/');
    return std::string(slash != std::string_view::npos ? path.substr(slash + 1) : path);
}

inline std::string completeBaseName(std::string_view path)
{
    const std::string name = fileName(path);
    const auto dot = name.rfind('.');
    return dot != std::string::npos ? name.substr(0, dot) : name;
}

inline std::string suffixLower(std::string_view path)
{
    const std::string name = fileName(path);
    if (name.empty() || name == "." || name == "..") return {};
    const auto dot = name.rfind('.');
    return dot != std::string::npos ? muzaiten::native::toLowerAscii(name.substr(dot + 1)) : std::string{};
}

inline bool pathExists(const std::string &path)
{
    if (path.empty()) return false;
    struct stat st{};
    return ::stat(path.c_str(), &st) == 0;
}

inline bool pathIsFile(const std::string &path)
{
    if (path.empty()) return false;
    struct stat st{};
    return ::stat(path.c_str(), &st) == 0 && S_ISREG(st.st_mode);
}

inline bool pathIsDir(const std::string &path)
{
    if (path.empty()) return false;
    struct stat st{};
    return ::stat(path.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
}

inline bool pathIsReadable(const std::string &path)
{
    if (path.empty()) return false;
    return ::access(path.c_str(), R_OK) == 0;
}

inline bool pathIsExecutable(const std::string &path)
{
    if (path.empty()) return false;
    return ::access(path.c_str(), X_OK) == 0;
}

inline std::int64_t pathFileSize(const std::string &path)
{
    if (path.empty()) return 0;
    struct stat st{};
    return ::stat(path.c_str(), &st) == 0 ? static_cast<std::int64_t>(st.st_size) : 0;
}

inline std::string homeDir()
{
    if (const char *env = std::getenv("HOME"); env != nullptr && env[0] != '\0') {
        return cleanPath(env);
    }
    if (const struct passwd *pw = ::getpwuid(::getuid()); pw != nullptr && pw->pw_dir != nullptr && pw->pw_dir[0] != '\0') {
        return cleanPath(pw->pw_dir);
    }
    return "/";
}

inline std::string joinPath(const std::string &dir, const std::string &child)
{
    if (child.empty()) return dir;
    if (child.starts_with('/') || dir.empty()) return child;
    return dir.ends_with('/') ? (dir + child) : (dir + '/' + child);
}

inline int parseIntOr(std::string_view text, int fallback = 0) noexcept
{
    text = muzaiten::native::trim(text);
    if (text.empty()) return fallback;
    int value = fallback;
    const auto [ptr, ec] = std::from_chars(text.data(), text.data() + text.size(), value, 10);
    return (ec == std::errc{} && ptr == text.data() + text.size()) ? value : fallback;
}

inline std::int64_t parseInt64Or(std::string_view text, std::int64_t fallback = 0) noexcept
{
    text = muzaiten::native::trim(text);
    if (text.empty()) return fallback;
    std::int64_t value = fallback;
    const auto [ptr, ec] = std::from_chars(text.data(), text.data() + text.size(), value, 10);
    return (ec == std::errc{} && ptr == text.data() + text.size()) ? value : fallback;
}

inline double parseDoubleOr(std::string_view text, double fallback = 0.0) noexcept
{
    text = muzaiten::native::trim(text);
    if (text.empty()) return fallback;
    double value = fallback;
    const auto [ptr, ec] = std::from_chars(text.data(), text.data() + text.size(), value);
    return (ec == std::errc{} && ptr == text.data() + text.size()) ? value : fallback;
}

template <typename Map, typename Key, typename Val = typename Map::mapped_type>
inline typename Map::mapped_type mapValue(const Map &m, const Key &k, Val fallback = {})
{
    const auto it = m.find(k);
    return it != m.end() ? it->second : typename Map::mapped_type(std::move(fallback));
}

template <typename Map, typename Key>
inline typename Map::mapped_type mapTake(Map &m, const Key &k)
{
    const auto it = m.find(k);
    if (it == m.end()) return {};
    auto val = std::move(it->second);
    m.erase(it);
    return val;
}

template <typename T, typename U>
inline bool vecContains(const std::vector<T> &v, const U &value)
{
    return std::find(v.begin(), v.end(), value) != v.end();
}

template <typename T>
inline T takeFirst(std::vector<T> &v)
{
    T out = std::move(v.front());
    v.erase(v.begin());
    return out;
}

inline std::string joinStrings(const std::vector<std::string> &parts, std::string_view sep)
{
    std::string out;
    for (std::size_t i = 0; i < parts.size(); ++i) {
        if (i > 0) out += sep;
        out += parts[i];
    }
    return out;
}

muzaiten::native::Json makeError(const std::string &message, const std::string &code = {});
int parseClampedInt(const muzaiten::native::Json &args, std::string_view key, int fallback, int minVal, int maxVal);
std::pair<int, int> computeCollectionSlice(int total, int offset, int limit) noexcept;
std::string hashHexShort(std::string_view input);
std::string subjectKindName(ExtensionCatalogue::SubjectKind kind);
void wipeString(std::string &text);
std::string vaultBackendRpcName(ExtensionSecretBackend backend);
std::optional<ExtensionSecretBackend> parseVaultBackend(std::string_view name);
muzaiten::native::Json trackSessionJson(const ExtensionCatalogue::Session &session);
muzaiten::native::Json catalogueResultToJson(const std::string &routeId, std::uint64_t serial, const ExtensionCatalogue::Result &res);

} // namespace muzaiten::runtime_ipc_detail

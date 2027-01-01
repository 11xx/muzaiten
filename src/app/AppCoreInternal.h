#pragma once

#include "app/AppCore.h"

#include "app/AppPaths.h"
#include "app/LegacyConversion.h"
#include "app/LegacySource.h"
#include "app/RecoveryFolder.h"
#include "app/StartupStorage.h"
#include "app/TimingControl.h"
#include "core/AllocatorTuning.h"
#include "core/ConsoleWriter.h"
#include "core/FoldKey.h"
#include "core/GenreTags.h"
#include "core/MediaRef.h"
#include "core/MetadataBlob.h"
#include "core/PlaybackTiming.h"
#include "core/ScanReadWitness.h"
#include "core/SecretRedactor.h"
#include "core/StartupTiming.h"
#include "core/TimingHistory.h"
#include "core/TrackJson.h"
#include "core/Version.h"
#include "db/Database.h"
#include "db/PlaylistDatabase.h"
#include "db/SettingsMirror.h"
#include "db/SettingsStore.h"
#include "db/WalCheckpointer.h"
#include "domain/DomainCoordinator.h"
#include "extensions/CatalogueObservation.h"
#include "extensions/ExtensionCatalogueWire.h"
#include "extensions/ExtensionHost.h"
#include "features/AudioFingerprint.h"
#include "features/FeatureStore.h"
#include "features/FeatureStoreLock.h"
#include "features/FeatureStoreProvenance.h"
#include "features/QualityRank.h"
#include "features/SongIdentity.h"
#include "fs/LinkRoot.h"
#include "ipc/IpcPolicy.h"
#include "ipc/IpcServer.h"
#include "ipc/IpcSocket.h"
#include "mpris/MprisService.h"
#include "musicdata/ReaderRules.h"
#include "musicdata/TransformRecords.h"
#include "musicdata/TypeId.h"
#include "native/Crypto.h"
#include "native/Deadline.h"
#include "native/EventLoop.h"
#include "native/Fs.h"
#include "native/Json.h"
#include "native/Log.h"
#include "native/Process.h"
#include "native/ScopeGuard.h"
#include "native/ThreadPool.h"
#include "native/Utf8.h"
#include "playback/AudioDeviceControl.h"
#include "playback/DirectDeviceResolver.h"
#include "playback/GStreamerPlaybackBackend.h"
#include "playback/PlaybackBackend.h"
#include "playback/PlaybackProfileJson.h"
#include "player/PlaybackSessionTracker.h"
#include "player/PlayerCore.h"
#include "projections/CatalogueCompiler.h"
#include "projections/FeaturesProjection.h"
#include "projections/HistoryAffinityProjection.h"
#include "reco/AffinityPool.h"
#include "reco/ArtistRadio.h"
#include "reco/RadioFilters.h"
#include "reco/RadioMix.h"
#include "reco/RadioProfile.h"
#include "reco/RadioSession.h"
#include "reco/ReasonText.h"
#include "reco/TrackScorer.h"
#include "reco/WeightLearnerData.h"
#include "runtime/AnalysisService.h"
#include "runtime/ImportService.h"
#include "runtime/LocalCatalogue.h"
#include "runtime/LocalFileError.h"
#include "runtime/ObservedPlayback.h"
#include "runtime/ObservedPlaylists.h"
#include "runtime/OutputController.h"
#include "runtime/PlaybackStateKeeper.h"
#include "runtime/QueueSession.h"
#include "runtime/RatingSyncService.h"
#include "runtime/RuntimeIpcV2.h"
#include "runtime/ScanService.h"
#include "scanner/ArtworkCodec.h"
#include "scanner/CoreScanStore.h"
#include "scanner/LegacyScanStore.h"
#include "scanner/TagReader.h"
#include "scrobble/HistoryWriter.h"
#include "scrobble/LastFmCredentials.h"
#include "scrobble/LastFmScrobbler.h"
#include "scrobble/ListenBrainzHub.h"
#include "scrobble/ListenHistoryStore.h"
#include "scrobble/ListenTracker.h"
#include "scrobble/PlayEventRecorder.h"
#include "scrobble/ScrobbleBackfill.h"
#include "search/SearchIndex.h"
#include "search/SearchSource.h"

#include <algorithm>
#include <cassert>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <format>
#include <linux/openat2.h>
#include <optional>
#include <ranges>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <utility>

#if defined(__GLIBC__)
#include <malloc.h>
#endif

namespace muzaiten::app_core_detail {

// Radio settings defaults and limits. batchSize == 1 preserves pure-JIT behavior.
constexpr int kDefaultRadioExploration = 30;
constexpr int kDefaultRadioBatchSize = 15;
constexpr int kAdventurousExploration = 85;
constexpr int kDefaultRadioRefillThreshold = 5;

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

inline std::string joinPath(const std::string &dir, const std::string &leaf)
{
    if (dir.empty()) return leaf;
    if (leaf.empty()) return dir;
    if (leaf.starts_with('/')) return leaf;
    return dir.ends_with('/') ? (dir + leaf) : (dir + '/' + leaf);
}

inline std::string cleanPath(std::string_view p)
{
    if (p.empty()) return {};
    std::string out = std::filesystem::path(p).lexically_normal().string();
    while (out.size() > 1 && out.back() == '/') out.pop_back();
    return out;
}

inline std::string absoluteFilePath(std::string_view p)
{
    if (p.empty()) return {};
    std::error_code ec;
    std::string out = std::filesystem::absolute(std::filesystem::path(p), ec).lexically_normal().string();
    while (out.size() > 1 && out.back() == '/') out.pop_back();
    return out;
}

inline std::string parentDirPath(std::string_view p)
{
    if (p.empty()) return {};
    std::error_code ec;
    const auto abs = std::filesystem::absolute(std::filesystem::path(p), ec).lexically_normal();
    std::string out = abs.parent_path().string();
    if (out.empty()) out = "/";
    while (out.size() > 1 && out.back() == '/') out.pop_back();
    return out;
}

inline std::string fileNameOf(std::string_view p)
{
    if (p.empty()) return {};
    return std::filesystem::path(p).filename().string();
}

inline std::string completeBaseNameOf(std::string_view p)
{
    const std::string name = fileNameOf(p);
    const auto dot = name.rfind('.');
    return dot != std::string::npos ? name.substr(0, dot) : name;
}

inline bool pathExists(std::string_view p)
{
    if (p.empty()) return false;
    std::error_code ec;
    return std::filesystem::exists(std::filesystem::path(p), ec);
}

inline bool isRegularFile(std::string_view p)
{
    if (p.empty()) return false;
    std::error_code ec;
    return std::filesystem::is_regular_file(std::filesystem::path(p), ec);
}

inline bool isReadablePath(const std::string &p)
{
    if (p.empty()) return false;
    return ::access(p.c_str(), R_OK) == 0;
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

inline std::string envVar(const char *name, std::string_view fallback = {})
{
    const char *v = std::getenv(name);
    return v != nullptr ? std::string(v) : std::string(fallback);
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

inline std::string joinStrings(const std::vector<std::string> &parts, std::string_view sep)
{
    std::string out;
    for (std::size_t i = 0; i < parts.size(); ++i) {
        if (i > 0) out += sep;
        out += parts[i];
    }
    return out;
}

inline muzaiten::native::Json trackJson(const Track &track, int index = -1,
                                        const RuntimeIpcV2::TrackJsonContext *ctx = nullptr)
{
    return RuntimeIpcV2::trackToJson(track, index, ctx);
}

bool admittedCoreTrack(const Track &track);

void assignExtensionIdentity(Track &track, const muzaiten::domain::CoreStore *core,
                             const std::string &recording, const std::string &listing);

} // namespace muzaiten::app_core_detail

struct AppCore::PendingRadioStart {
    std::uint64_t id = 0;
    std::string state = "pending";
    std::string seedOccurrenceId;
    std::string seedPath;
    ExtensionCatalogue::Session session;
    std::string source;
    std::string label;
    std::string error;
    std::string undoActor;
    std::uint64_t initialUndoOpSeq = 0;
    bool editedSinceStart = false;
    bool pendingPlayOnArrival = false;
    bool userExplicitlyStopped = false;

    struct RollbackStash {
        std::vector<Track> queue;
        int currentIndex = -1;
        std::string currentOccurrenceId;
        int playNextInsertIndex = -1;
        std::optional<AppCore::ServiceRadioContinuation> serviceRadio;
        std::optional<AppCore::DynamicQueueContinuation> dynamicQueueContinuation;
        std::string exhaustedTail;
        std::string exhaustedSeed;
        std::string exhaustedOrigin;
        std::optional<bool> radioAutoplay;
        bool wasLocalRadioActive = false;
        QueueSession::RadioRollbackStash queueSession;
        muzaiten::native::Json backlogSnapshot = muzaiten::native::Json::object();
        bool hasObservedStash = false;
    };
    std::optional<RollbackStash> rollback;
};

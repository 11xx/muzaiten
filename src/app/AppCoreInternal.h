#pragma once

#include "app/AppCore.h"
#include "core/StartupTiming.h"
#include "core/AllocatorTuning.h"

#include "domain/DomainCoordinator.h"
#include "app/RecoveryFolder.h"
#include "musicdata/ReaderRules.h"
#include "musicdata/TransformRecords.h"
#include "musicdata/TypeId.h"
#include "app/StartupStorage.h"
#include "app/TimingControl.h"
#include "app/LegacyConversion.h"
#include "app/LegacySource.h"
#include "core/ConsoleWriter.h"
#include "core/NativePoolQt.h"
#include "native/Crypto.h"
#include "native/Deadline.h"
#include "native/Fs.h"
#include "native/Log.h"
#include "native/Process.h"
#include "native/ScopeGuard.h"
#include <QPointer>
#include <cstring>

#include "app/AppPaths.h"
#include "core/FoldKey.h"
#include "core/MediaRef.h"
#include "core/GenreTags.h"
#include "core/MetadataBlob.h"
#include "core/ScanReadWitness.h"
#include "db/Database.h"
#include "db/PlaylistDatabase.h"
#include "db/SettingsStore.h"
#include "db/WalCheckpointer.h"
#include "scanner/ArtworkCodec.h"
#include "features/AudioFingerprint.h"
#include "features/FeatureStore.h"
#include "features/FeatureStoreProvenance.h"
#include "features/QualityRank.h"
#include "features/SongIdentity.h"
#include "projections/FeaturesProjection.h"
#include "projections/HistoryAffinityProjection.h"
#include "fs/LinkRoot.h"
#include "core/SecretRedactor.h"
#include "core/TimingHistory.h"
#include "core/Version.h"
#include "ipc/IpcPolicy.h"
#include "ipc/IpcServer.h"
#include "ipc/IpcSocket.h"
#include "runtime/LocalFileError.h"
#include "runtime/RuntimeIpcV2.h"
#include "core/PlaybackTiming.h"
#include "mpris/MprisService.h"
#include "core/TrackJson.h"
#include "search/SearchIndex.h"
#include "search/SearchSource.h"
#include "playback/AudioDeviceControl.h"
#include "playback/DirectDeviceResolver.h"
#include "playback/GStreamerPlaybackBackend.h"
#include "playback/PlaybackBackend.h"
#include "playback/PlaybackProfileJson.h"
#include "player/PlayerCore.h"
#include "reco/AffinityPool.h"
#include "reco/ArtistRadio.h"
#include "reco/WeightLearnerData.h"
#include "reco/RadioFilters.h"
#include "reco/RadioMix.h"
#include "reco/RadioProfile.h"
#include "reco/RadioSession.h"
#include "reco/ReasonText.h"
#include "reco/TrackScorer.h"
#include "scrobble/LastFmCredentials.h"
#include "scrobble/LastFmScrobbler.h"
#include "scrobble/ListenBrainzHub.h"
#include "scrobble/ListenHistoryStore.h"
#include "scrobble/ListenTracker.h"
#include "scrobble/PlayEventRecorder.h"
#include "scrobble/ScrobbleBackfill.h"
#include "runtime/QueueSession.h"
#include "runtime/ObservedPlaylists.h"
#include "runtime/ObservedPlayback.h"
#include "runtime/LocalCatalogue.h"
#include "runtime/OutputController.h"
#include "runtime/PlaybackStateKeeper.h"
#include "runtime/ScanService.h"
#include "scanner/CoreScanStore.h"
#include "scanner/LegacyScanStore.h"
#include "scanner/TagReader.h"
#include "runtime/ImportService.h"
#include "runtime/RatingSyncService.h"
#include "runtime/AnalysisService.h"
#include "extensions/ExtensionHost.h"
#include "extensions/ExtensionCatalogueWire.h"
#include "extensions/CatalogueObservation.h"
#include "scrobble/HistoryWriter.h"
#include "db/SettingsMirror.h"

#include <QCoreApplication>
#include <QEventLoop>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonParseError>
#include <QThread>
#include <QTimer>

#include <algorithm>
#include <ranges>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <fcntl.h>
#include <filesystem>
#include <linux/openat2.h>
#include <optional>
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

inline QString joinPath(const QString &dir, const QString &leaf)
{
    if (dir.isEmpty()) return leaf;
    if (leaf.isEmpty()) return dir;
    if (leaf.startsWith(QLatin1Char('/'))) return leaf;
    return dir.endsWith(QLatin1Char('/')) ? (dir + leaf) : (dir + QLatin1Char('/') + leaf);
}

inline QString cleanPath(const QString &p)
{
    if (p.isEmpty()) return {};
    std::string out = std::filesystem::path(p.toStdString()).lexically_normal().string();
    while (out.size() > 1 && out.back() == '/') out.pop_back();
    return QString::fromStdString(out);
}

inline QString absoluteFilePath(const QString &p)
{
    if (p.isEmpty()) return {};
    std::error_code ec;
    std::string out = std::filesystem::absolute(std::filesystem::path(p.toStdString()), ec).lexically_normal().string();
    while (out.size() > 1 && out.back() == '/') out.pop_back();
    return QString::fromStdString(out);
}

inline QString parentDirPath(const QString &p)
{
    if (p.isEmpty()) return {};
    std::error_code ec;
    const auto abs = std::filesystem::absolute(std::filesystem::path(p.toStdString()), ec).lexically_normal();
    std::string out = abs.parent_path().string();
    if (out.empty()) out = "/";
    while (out.size() > 1 && out.back() == '/') out.pop_back();
    return QString::fromStdString(out);
}

inline QString fileNameOf(const QString &p)
{
    if (p.isEmpty()) return {};
    return QString::fromStdString(std::filesystem::path(p.toStdString()).filename().string());
}

inline QString completeBaseNameOf(const QString &p)
{
    const QString name = fileNameOf(p);
    const qsizetype dot = name.lastIndexOf(QLatin1Char('.'));
    return dot >= 0 ? name.left(dot) : name;
}

inline bool pathExists(const QString &p)
{
    if (p.isEmpty()) return false;
    std::error_code ec;
    return std::filesystem::exists(std::filesystem::path(p.toStdString()), ec);
}

inline bool isRegularFile(const QString &p)
{
    if (p.isEmpty()) return false;
    std::error_code ec;
    return std::filesystem::is_regular_file(std::filesystem::path(p.toStdString()), ec);
}

inline bool isReadablePath(const QString &p)
{
    if (p.isEmpty()) return false;
    const std::string native = p.toStdString();
    return ::access(native.c_str(), R_OK) == 0;
}

inline QJsonObject trackJson(const Track &track, int index = -1,
                             const RuntimeIpcV2::TrackJsonContext *ctx = nullptr)
{
    return RuntimeIpcV2::trackToJson(track, index, ctx);
}

bool admittedCoreTrack(const Track &track);

void assignExtensionIdentity(Track &track, const muzaiten::domain::CoreStore *core,
                             const std::string &recording, const std::string &listing);

} // namespace muzaiten::app_core_detail

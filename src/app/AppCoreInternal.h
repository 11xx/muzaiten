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
#include <QCryptographicHash>
#include <QFile>
#include <QPointer>
#include <QScopedValueRollback>
#include <QTextStream>
#include <QFutureWatcher>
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
#include <QScopeGuard>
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
#include <QDateTime>
#include <QDeadlineTimer>
#include <QEventLoop>
#include <QDir>
#include <QLockFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonParseError>
#include <QProcess>
#include <QStandardPaths>
#include <QThread>
#include <QTimer>
#include <QUuid>
#include <QtConcurrent/QtConcurrentRun>

#include <algorithm>
#include <ranges>
#include <cerrno>
#include <cmath>
#include <fcntl.h>
#include <linux/openat2.h>
#include <optional>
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

inline QJsonObject trackJson(const Track &track, int index = -1,
                             const RuntimeIpcV2::TrackJsonContext *ctx = nullptr)
{
    return RuntimeIpcV2::trackToJson(track, index, ctx);
}

bool admittedCoreTrack(const Track &track);

void assignExtensionIdentity(Track &track, const muzaiten::domain::CoreStore *core,
                             const std::string &recording, const std::string &listing);

} // namespace muzaiten::app_core_detail

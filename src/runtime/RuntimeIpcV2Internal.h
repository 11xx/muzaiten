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

#include <QCryptographicHash>
#include <QDateTime>
#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QPointer>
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

namespace muzaiten::runtime_ipc_detail {

constexpr int kDefaultListLimit = 500;
constexpr int kMaxCollectionLimit = 10'000'000;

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
inline QString parseCanonicalUuid(const QString &raw)
{
    const QUuid parsed = QUuid::fromString(raw);
    return parsed.isNull() ? QString{} : parsed.toString(QUuid::WithoutBraces);
}

} // namespace muzaiten::runtime_ipc_detail

#pragma once

#include "core/AsyncResult.h"
#include "core/RuntimeIdentity.h"
#include "extensions/ExtensionArtwork.h"
#include "app/AppCore.h"
#include "playback/PlaybackBackend.h"
#include "player/PlayerCore.h"

#include <QJsonObject>
#include <QMetaType>

struct RowRef {
    Async::Revision queueRevision = 0;
    int row = -1;
    QString path;
    QString occurrenceId;
    QString storeGeneration;
};

template <typename T>
struct DerivedValue {
    Async::Revision revision = 0;
    QVector<Async::Revision> inputTokens;
    T value{};
    bool valid = false;
};

struct QueueSnapshot {
    Async::Revision revision = 0;
    Async::Revision contentRevision = 0;
    Async::Revision playlistRevision = 0;
    Async::Revision playlistDiffRevision = 0;
    quint64 resetSerial = 0;
    QVector<Track> tracks;
    int currentIndex = -1;
    int playNextInsertIndex = -1;
    QString currentOccurrenceId;
    QString playNextBoundaryOccurrenceId;
    bool canUndoEdit = false;
    bool canRedoEdit = false;
    QString id;
    QString sourceKind = QStringLiteral("queue");
    qint64 sourcePlaylistId = 0;
    QString sourcePlaylistCoreId;
    QString sourceName;
    bool playlistLiveMirror = false;
    int playlistDiffAdded = 0;
    int playlistDiffRemoved = 0;
    int playlistDiffMoved = 0;
    int playlistDiffEphemeral = 0;
};

struct PlayerSnapshot {
    Async::Revision revision = 0;
    QueueSnapshot queue;
    Track currentTrack;
    std::optional<MediaRendition> unverifiedRendition;
    ExtensionArtwork::PlaybackOffer playbackArtwork;
    quint64 currentTrackSerial = 0;
    quint64 currentTrackUpdateSerial = 0;
    quint64 currentIndexSerial = 0;
    bool notifyScrobbler = true;
    bool userInitiated = false;
    double volume = 1.0;
    RepeatMode repeatMode = RepeatMode::Off;
    ShuffleMode shuffleMode = ShuffleMode::Off;
    int libraryShufflePercent = 0;
    int radioShufflePercent = 0;
    bool radioActive = false;
    bool radioLoading = false;
    bool dynamicQueueHasMore = false;
    bool dynamicQueueLoading = false;
    bool dynamicQueueIsGenerated = false;
    bool queueAutoplay = false;
    int radioExploration = 30;
    int radioBatchSize = 15;
    int radioRefillThreshold = 5;
    QString radioAnchorMode;
    bool radioAdventurous = false;
    QString activeTasteSeedName;
    bool analysisRunning = false;
    bool semanticModelRunning = false;
    bool scanBusy = false;
    bool mpdImportRunning = false;
    bool ratingSyncRunning = false;
    bool featureIndexMaintenanceRunning = false;
    AppCore::BackfillStatus backfill;
    bool scrobbleOffline = false;
    PlayerCore::StopAfterStatus stopAfter;
    std::optional<PlayerCore::DsdTakeoverRequest> pendingDsdTakeover;
    PlaybackBackend::State state = PlaybackBackend::State::Stopped;
    bool hasSource = false;
    qint64 positionMs = 0;
    qint64 durationMs = 0;
    muzaiten::PlayInstanceId playInstanceId;
    muzaiten::PlayInstanceState playInstanceState = muzaiten::PlayInstanceState::None;
    muzaiten::TimebaseSnapshot timebase;
    QString playbackStallReason;
    QString playbackErrorCode;
    QString playbackErrorMessage;
    QString technicalInfo;
    OutputStatus output;
    PlaybackProfile playbackProfile;
    PlaybackBackend::DsdSupport dsdSupport;
    bool supportsSharedEndpoint = false;
    bool canReleaseOutputDevice = false;
    bool canTakeOverOutputDevice = false;
    quint64 takeoverRequestId = 0;
    QString takeoverDeviceLabel;
    qint64 takeoverDeadlineMonotonicMs = 0;
    int takeoverSecondsRemaining = 0;
    std::optional<muzaiten::RuntimePrompt> activePrompt;
};

Q_DECLARE_METATYPE(RowRef)
Q_DECLARE_METATYPE(QueueSnapshot)
Q_DECLARE_METATYPE(PlayerSnapshot)

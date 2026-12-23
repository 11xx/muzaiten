#pragma once

#include "core/AsyncResult.h"
#include "core/RuntimeIdentity.h"
#include "extensions/ExtensionArtwork.h"
#include "app/AppCore.h"
#include "playback/PlaybackBackend.h"
#include "player/PlayerCore.h"

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

struct RowRef {
    Async::Revision queueRevision = 0;
    int row = -1;
    std::string path;
    std::string occurrenceId;
    std::string storeGeneration;
};

template <typename T>
struct DerivedValue {
    Async::Revision revision = 0;
    std::vector<Async::Revision> inputTokens;
    T value{};
    bool valid = false;
};

struct QueueSnapshot {
    Async::Revision revision = 0;
    Async::Revision contentRevision = 0;
    Async::Revision playlistRevision = 0;
    Async::Revision playlistDiffRevision = 0;
    std::uint64_t resetSerial = 0;
    std::shared_ptr<const std::vector<Track>> tracks;
    const std::vector<Track> &trackList() const noexcept
    {
        static const std::vector<Track> kEmpty;
        return tracks ? *tracks : kEmpty;
    }
    int currentIndex = -1;
    int playNextInsertIndex = -1;
    std::string currentOccurrenceId;
    std::string playNextBoundaryOccurrenceId;
    bool canUndoEdit = false;
    bool canRedoEdit = false;
    std::string id;
    std::string sourceKind = "queue";
    std::int64_t sourcePlaylistId = 0;
    std::string sourcePlaylistCoreId;
    std::string sourceName;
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
    std::uint64_t currentTrackSerial = 0;
    std::uint64_t currentTrackUpdateSerial = 0;
    std::uint64_t currentIndexSerial = 0;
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
    std::string radioAnchorMode;
    bool radioAdventurous = false;
    std::string activeTasteSeedName;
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
    std::int64_t positionMs = 0;
    std::int64_t durationMs = 0;
    muzaiten::PlayInstanceId playInstanceId;
    muzaiten::PlayInstanceState playInstanceState = muzaiten::PlayInstanceState::None;
    muzaiten::TimebaseSnapshot timebase;
    std::string playbackStallReason;
    std::string playbackErrorCode;
    std::string playbackErrorMessage;
    std::string technicalInfo;
    OutputStatus output;
    PlaybackProfile playbackProfile;
    PlaybackBackend::DsdSupport dsdSupport;
    bool supportsSharedEndpoint = false;
    bool canReleaseOutputDevice = false;
    bool canTakeOverOutputDevice = false;
    std::uint64_t takeoverRequestId = 0;
    std::string takeoverDeviceLabel;
    std::int64_t takeoverDeadlineMonotonicMs = 0;
    int takeoverSecondsRemaining = 0;
    std::optional<muzaiten::RuntimePrompt> activePrompt;
};

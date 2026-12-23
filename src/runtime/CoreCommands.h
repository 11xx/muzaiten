#pragma once

#include "core/RuntimeIdentity.h"
#include "extensions/ServiceRouting.h"
#include "runtime/PlayerSnapshot.h"

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

struct CommandEnvelope {
    std::string actorId;
    std::string storeGeneration;
    std::uint64_t incarnation = 0;
    std::uint64_t commandId = 0;
    std::string payloadHash{};
    std::optional<std::int64_t> notAfterMs{};
    std::optional<muzaiten::ClientAccessTier> accessTier{};
};

struct CoreCommand {
    enum class Kind {
        Play, Pause, TogglePlayPause, Stop, Next, Previous, Seek, SeekRelative,
        SetVolume, SetRepeatMode, SetShuffleMode, SetLibraryShufflePercent,
        SetRadioShufflePercent, SetRadioActive, PlayAt, AppendAndPlay,
        PlayTracksNext, AppendTracks, InjectTracks, InsertTracksAt, MoveRows, RemoveRows,
        DeduplicateQueue, UndoQueueEdit, RedoQueueEdit,
        ClearKeepingCurrent, ClearAll, CollapsePlayNext, ResetQueue, ReplaceAndPlay,
        ReplaceQueueAbsolute, ReplaceQueueDerived, ApplyPlaylistDiff, RestorePlaylistRevision,
        PresentTrack,
        PatchTracks, MarkMissing, UpdateRating, ApplyRatingSync, PrepareNext,
        ArmStopAfterMinutes, ArmStopAfterDuration, ArmStopAfterCompletions,
        CancelStopAfter, ResolveDsdTakeover, SetPendingDsdResumePosition,
        ApplyPlaybackProfile, ReleaseOutputDevice, StartRadio, StartArtistRadio,
        StartTasteRadio, StartMix, StopRadio, RefreshRadioPicks, SetRadioExploration,
        SetRadioBatchSize, SetRadioRefillThreshold, SetRadioAnchorMode,
        SetRadioAdventurous, ShowWindow, ReleaseWindow, Quit
    };
    enum class MoveTargetKind { Index, AfterOccurrence, BeforeStart };
    Kind kind = Kind::Play;
    CommandEnvelope envelope{};
    std::string storeGeneration{};
    RowRef row{};
    std::vector<RowRef> rows{};
    MoveTargetKind moveTargetKind = MoveTargetKind::Index;
    std::string afterOccurrenceId{};
    std::string afterOccurrenceGeneration{};
    std::string expectedPlayInstanceId{};
    std::string expectedPlayInstanceGeneration{};
    bool globalTransport = false;
    std::vector<Track> tracks{};
    std::vector<std::string> paths{};
    std::string text{};
    std::string subject{};
    std::optional<ExtensionTrackOwnerKey> ownerKey{};
    std::int64_t number = 0;
    int destination = -1;
    int index = -1;
    int boundary = -1;
    double real = 0;
    bool flag = false;
    bool notifyScrobbler = true;
    bool startPaused = false;
    bool explicitJump = false;
    bool userInitiated = true;
    PlayerCore::QueueResetIntent resetIntent = PlayerCore::QueueResetIntent::IntentionalReplace;
    std::optional<Async::Revision> expectedQueueRevision{};
    std::optional<Async::Revision> expectedPlaylistRevision{};
    PlayerCore::UndoPolicy undoPolicy = PlayerCore::UndoPolicy::PreserveActiveAround;
    bool recordUndo = true;
    PlaybackProfile profile{};
};

struct CommandReply {
    Async::RequestId request = 0;
    Async::Revision revision = 0;
    Async::Status status = Async::Status::Failed;
    Async::Error error{};
    bool deduplicated = false;
    std::uint64_t incarnation = 0;
    std::string actorId{};
};

struct CommandAdmission {
    enum class Status { Admitted, Refused };
    Status status = Status::Refused;
    Async::RequestId request = 0;
    std::uint64_t commandId = 0;
    Async::Revision atEpoch = 0;
    std::uint64_t incarnation = 0;
    std::string actorId{};
    muzaiten::PlayInstanceId playInstanceId{};
    Async::Error error{};
    bool deduplicated = false;

    bool admitted() const { return status == Status::Admitted; }
};

struct CommandMilestone {
    enum class Stage {
        Executed,
        Durable,
        FirstAudible,
        Superseded,
        Failed,
    };
    Async::RequestId request = 0;
    std::uint64_t commandId = 0;
    std::string actorId{};
    Stage stage = Stage::Executed;
    Async::Revision effectWatermark = 0;
    Async::Revision queueRevision = 0;
    muzaiten::PlayInstanceId playInstanceId{};
    muzaiten::PlayInstanceId supersededByPlayInstanceId{};
    std::uint64_t supersededByCommandId = 0;
    std::string reportingSessionId{};
    Async::Error error{};
};

#pragma once

#include "core/RuntimeIdentity.h"
#include "extensions/ServiceRouting.h"
#include "runtime/PlayerSnapshot.h"
#include <QByteArray>
#include <QJsonObject>
#include <optional>

struct CommandEnvelope {
    QString actorId;
    QString storeGeneration;
    quint64 incarnation = 0;
    quint64 commandId = 0;
    QByteArray payloadHash{};
    std::optional<qint64> notAfterMs{};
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
    QString storeGeneration{};
    RowRef row{};
    QVector<RowRef> rows{};
    MoveTargetKind moveTargetKind = MoveTargetKind::Index;
    QString afterOccurrenceId{};
    QString afterOccurrenceGeneration{};
    QString expectedPlayInstanceId{};
    QString expectedPlayInstanceGeneration{};
    bool globalTransport = false;
    QVector<Track> tracks{};
    QStringList paths{};
    QString text{};
    QString subject{};
    std::optional<ExtensionTrackOwnerKey> ownerKey{};
    qint64 number = 0;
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
    quint64 incarnation = 0;
    QString actorId{};
};
Q_DECLARE_METATYPE(CommandReply)

struct CommandAdmission {
    enum class Status { Admitted, Refused };
    Status status = Status::Refused;
    Async::RequestId request = 0;
    quint64 commandId = 0;
    Async::Revision atEpoch = 0;
    quint64 incarnation = 0;
    QString actorId{};
    muzaiten::PlayInstanceId playInstanceId{};
    Async::Error error{};
    bool deduplicated = false;

    bool admitted() const { return status == Status::Admitted; }
};
Q_DECLARE_METATYPE(CommandAdmission)

struct CommandMilestone {
    enum class Stage {
        Executed,
        Durable,
        FirstAudible,
        Superseded,
        Failed,
    };
    Async::RequestId request = 0;
    quint64 commandId = 0;
    QString actorId{};
    Stage stage = Stage::Executed;
    Async::Revision effectWatermark = 0;
    Async::Revision queueRevision = 0;
    muzaiten::PlayInstanceId playInstanceId{};
    muzaiten::PlayInstanceId supersededByPlayInstanceId{};
    quint64 supersededByCommandId = 0;
    QString reportingSessionId{};
    Async::Error error{};
};
Q_DECLARE_METATYPE(CommandMilestone)

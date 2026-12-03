#pragma once

#include "extensions/ServiceRouting.h"
#include "runtime/PlayerSnapshot.h"
#include <QJsonObject>
#include <optional>

struct CoreCommand {
    enum class Kind {
        Play, Pause, TogglePlayPause, Stop, Next, Previous, Seek, SeekRelative,
        SetVolume, SetRepeatMode, SetShuffleMode, SetLibraryShufflePercent,
        SetRadioShufflePercent, SetRadioActive, PlayAt, AppendAndPlay,
        PlayTracksNext, AppendTracks, InjectTracks, InsertTracksAt, MoveRows, RemoveRows,
        DeduplicateQueue, UndoQueueEdit, RedoQueueEdit,
        ClearKeepingCurrent, ClearAll, CollapsePlayNext, ResetQueue, ReplaceAndPlay, PresentTrack,
        PatchTracks, MarkMissing, UpdateRating, ApplyRatingSync, PrepareNext,
        ArmStopAfterMinutes, ArmStopAfterDuration, ArmStopAfterCompletions,
        CancelStopAfter, ResolveDsdTakeover, SetPendingDsdResumePosition,
        ApplyPlaybackProfile, ReleaseOutputDevice, StartRadio, StartArtistRadio,
        StartTasteRadio, StartMix, StopRadio, RefreshRadioPicks, SetRadioExploration,
        SetRadioBatchSize, SetRadioRefillThreshold, SetRadioAnchorMode,
        SetRadioAdventurous, ShowWindow, ReleaseWindow, Quit
    };
    Kind kind = Kind::Play;
    RowRef row{};
    QVector<RowRef> rows{};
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
    PlaybackProfile profile{};
};

struct CommandReply {
    Async::RequestId request = 0;
    Async::Revision revision = 0;
    Async::Status status = Async::Status::Failed;
    Async::Error error{};
};
Q_DECLARE_METATYPE(CommandReply)

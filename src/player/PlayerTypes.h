#pragma once

#include "core/Track.h"

#include <cstdint>
#include <string>

// Auto-advance behaviour when a track ends or the queue runs out.
enum class RepeatMode {
    Off,   // stop at end of queue
    All,   // wrap to the first track at the end of the queue
    One    // replay the current track
};

// How the next track is chosen on auto-advance / Next.
enum class ShuffleMode {
    Off,      // linear queue order
    Queue,    // random order within the current queue
    Library,  // queue shuffle, but with a tunable chance to pull a fresh track
              // from the whole library instead
    Radio     // queue shuffle, but library pulls come from the radio provider
};

enum class PlayerStopAfterMode { None, Deadline, NaturalCompletions };

struct PlayerStopAfterStatus {
    PlayerStopAfterMode mode = PlayerStopAfterMode::None;
    std::int64_t remainingMs = 0;
    int remainingCompletions = 0;
};

struct PlayerDsdTakeoverRequest {
    Track track;
    std::string device;
    std::int64_t resumePositionMs = 0;
};

enum class PlayerQueueResetIntent {
    IntentionalReplace,
    DerivedEdit,
};

enum class PlayerUndoPolicy {
    PreserveActiveAround,
    RefuseIfWouldRemoveActive,
};

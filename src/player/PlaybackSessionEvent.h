#pragma once

#include "native/Json.h"
#include "player/MediaResolver.h"

#include <cstdint>
#include <string>

struct PlaybackReportScope {
    std::string sessionId, connectionId;
};

struct PlaybackSessionEvent {
    enum class Kind { Started, Paused, Resumed, Seeked, StallStarted, StallEnded, Progress, Ended };
    enum class EndReason { None, Natural, Skipped, Stopped, Replaced, Error, Shutdown, Interrupted, ResolveFailed, Disabled };
    std::string sessionId;
    std::uint32_t eventSeq = 0;
    Kind kind = Kind::Started;
    std::string trackPath;
    muzaiten::native::Json reportContext = muzaiten::native::Json::object();
    std::int64_t atMs = 0;
    std::int64_t positionMs = 0;
    std::int64_t audibleMs = 0;
    std::int64_t seekFromMs = -1;
    bool userInitiated = false;
    std::string gaplessFrom;
    EndReason endReason = EndReason::None;
    std::string error;
    bool recovered = false;
    bool alreadyDurable = false;
    bool prospectiveStart = false;
    std::string accountingMethod = "estimated-rendered-progress";
    std::string occurrenceId;
    std::uint64_t sessionGeneration = 0;
    std::string connectionId;
    std::int64_t connectionGeneration = 0;
    std::string leaseCorrelation;
    std::string listingId;
    MediaRendition requestedRendition;
    MediaRendition actualRendition;
    std::string listenId;
    muzaiten::native::Json toJson() const;
};

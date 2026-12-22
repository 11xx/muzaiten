#pragma once

#include "native/Json.h"
#include "player/MediaResolver.h"

#include <QString>

struct PlaybackReportScope {
    QString sessionId, connectionId;
};

struct PlaybackSessionEvent {
    enum class Kind { Started, Paused, Resumed, Seeked, StallStarted, StallEnded, Progress, Ended };
    enum class EndReason { None, Natural, Skipped, Stopped, Replaced, Error, Shutdown, Interrupted, ResolveFailed, Disabled };
    QString sessionId;
    quint32 eventSeq = 0;
    Kind kind = Kind::Started;
    QString trackPath;
    muzaiten::native::Json reportContext = muzaiten::native::Json::object();
    qint64 atMs = 0;
    qint64 positionMs = 0;
    qint64 audibleMs = 0;
    qint64 seekFromMs = -1;
    bool userInitiated = false;
    QString gaplessFrom;
    EndReason endReason = EndReason::None;
    QString error;
    bool recovered = false;
    bool alreadyDurable = false;
    bool prospectiveStart = false;
    QString accountingMethod = QStringLiteral("estimated-rendered-progress");
    QString occurrenceId;
    quint64 sessionGeneration = 0;
    QString connectionId;
    qint64 connectionGeneration = 0;
    QString leaseCorrelation;
    QString listingId;
    MediaRendition requestedRendition;
    MediaRendition actualRendition;
    QString listenId;
    muzaiten::native::Json toJson() const;
};

#pragma once

#include <QJsonObject>
#include <QMetaType>
#include <QString>

struct PlaybackSessionEvent {
    enum class Kind { Started, Paused, Resumed, Seeked, StallStarted, StallEnded, Progress, Ended };
    enum class EndReason { None, Natural, Skipped, Stopped, Replaced, Error, Shutdown, Interrupted };
    QString sessionId;
    quint32 eventSeq = 0;
    Kind kind = Kind::Started;
    QString trackPath;
    QJsonObject reportContext;
    qint64 atMs = 0;
    qint64 positionMs = 0;
    qint64 audibleMs = 0;
    qint64 seekFromMs = -1;
    bool userInitiated = false;
    QString gaplessFrom;
    EndReason endReason = EndReason::None;
    QString error;
    bool recovered = false;
    QString accountingMethod = QStringLiteral("estimated-rendered-progress");
    QString occurrenceId;
    quint64 sessionGeneration = 0;
    QJsonObject toJson() const;
};
Q_DECLARE_METATYPE(PlaybackSessionEvent)

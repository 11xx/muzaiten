#pragma once

#include "core/Track.h"
#include "player/PlaybackSessionEvent.h"
#include "playback/PlaybackBackend.h"

#include <QElapsedTimer>
#include <QObject>

class PlaybackSessionTracker final : public QObject {
    Q_OBJECT
public:
    explicit PlaybackSessionTracker(QObject *parent = nullptr);
    void stage(const Track &track, const QJsonObject &context, bool userInitiated, quint64 sessionGeneration = 0);
    void gapless(const Track &track, const QJsonObject &context, quint64 sessionGeneration = 0);
    void stateChanged(PlaybackBackend::State state);
    void sample(qint64 positionMs);
    void seek(qint64 fromMs, qint64 toMs);
    void end(PlaybackSessionEvent::EndReason reason, const QString &error = {});
signals:
    void eventReady(const PlaybackSessionEvent &event);
private:
    void begin(const QString &gaplessFrom = {});
    void emitEvent(PlaybackSessionEvent::Kind kind);
    PlaybackSessionEvent m_event;
    PlaybackBackend::State m_state = PlaybackBackend::State::Stopped;
    QElapsedTimer m_clock;
    qint64 m_lastPosition = -1;
    qint64 m_lastProgress = 0;
    bool m_started = false;
    bool m_staged = false;
    bool m_pendingSeek = false;
};

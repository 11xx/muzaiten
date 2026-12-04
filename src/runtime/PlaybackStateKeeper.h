#pragma once

#include <QObject>
#include <QTimer>
#include <optional>

class Database;
class SettingsStore;
class PlayerCore;
class PlaybackBackend;
class QueueSession;
struct Track;

class PlaybackStateKeeper final : public QObject {
    Q_OBJECT
public:
    PlaybackStateKeeper(PlayerCore &player, PlaybackBackend &backend, Database &library,
                        SettingsStore &state, QueueSession &queue, QObject *parent = nullptr);
    void schedule(bool immediate = false, int delayMs = 250);
    void save(bool force = false);
    void restore();
    void resumeAt(int queueIndex, qint64 positionMs, bool playing, int settleDelayMs = 250);
    void invalidateResume();
    void shutdown();
    void setResumeSettings(bool savePosition, bool restoreState);
    bool savePositionEnabled() const { return m_savePosition; }
    bool restoreStateEnabled() const { return m_restoreState; }
signals:
    void resumeScrobblers(const Track &track, qint64 elapsedMs, bool playing);
    void resumeSettled(bool restoredIntent, QString trackPath);
    void positionRestored(qint64 positionMs);
    void failed(QString error);
private:
    PlayerCore &m_player;
    PlaybackBackend &m_backend;
    Database &m_library;
    SettingsStore &m_state;
    QueueSession &m_queue;
    QTimer m_saveTimer;
    enum class ResumePhase { PendingStart, Settling };
    struct ResumeIntent {
        int index = -1;
        QString path;
        QString occurrenceId;
        qint64 positionMs = 0;
        bool playing = false;
        int settleDelayMs = 250;
        quint64 generation = 0;
        ResumePhase phase = ResumePhase::PendingStart;
    };
    bool resumeOccurrenceStillActive() const;
    void settleResume(const ResumeIntent &intent);
    std::optional<ResumeIntent> m_resume;
    bool m_issuingResume = false;
    bool m_stopping = false;
    bool m_restored = false;
    bool m_savePosition = true;
    bool m_restoreState = true;
    quint64 m_resumeGeneration = 0;
    qint64 m_lastPosition = -1;
    QString m_lastTrack;
    QString m_lastState;
};

#pragma once

#include "core/Track.h"
#include "runtime/PlayerSnapshot.h"
#include "search/SearchMatcher.h"

#include <QObject>
#include <QVector>

class QueueStore final : public QObject {
    Q_OBJECT

public:
    explicit QueueStore(QObject *parent = nullptr);

    void setSnapshot(const QueueSnapshot &snapshot);
    RowRef rowRef(int row) const;
    Async::Revision revision() const { return m_revision; }
    void setSnapshot(const QVector<Track> &tracks, int currentIndex, int playNextBegin, int playNextEnd);
    void updateTrack(int row, const Track &track);
    void updateTrackRating(const QString &path, int rating0To100, bool hasUserRating,
                           bool useFileFallback = true, const QString &recordingSubject = {});
    void setTracks(const QVector<Track> &tracks);
    void setCurrentIndex(int index);
    void setPlaybackStall(const QString &occurrence, const QString &reason);
    QString playbackStallReason(const Track &track) const
    {
        return track.queueOccurrenceId == m_stalledOccurrence ? m_stallReason : QString{};
    }
    void setPlayNextRange(int begin, int end);

    const QVector<Track> &tracks() const { return m_tracks; }
    int currentIndex() const { return m_currentIndex; }
    int playNextBegin() const { return m_playNextBegin; }
    int playNextEnd() const { return m_playNextEnd; }
    bool canUndoEdit() const { return m_canUndoEdit; }
    bool canRedoEdit() const { return m_canRedoEdit; }
    QVector<Search::MatchDocument> searchDocuments() const;

signals:
    void tracksAboutToReset();
    void tracksReset();
    void trackChanged(int row);
    void currentIndexChanged(int currentIndex);
    void playNextRangeChanged(int begin, int end);

private:
    QString m_stalledOccurrence;
    QString m_stallReason;
    Async::Revision m_revision = 0;
    QVector<Track> m_tracks;
    int m_currentIndex = -1;
    int m_playNextBegin = -1;
    int m_playNextEnd = -1;
    bool m_canUndoEdit = false;
    bool m_canRedoEdit = false;
};

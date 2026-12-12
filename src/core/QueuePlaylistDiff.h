#pragma once

#include "core/Track.h"

#include <QSet>
#include <QString>
#include <QVector>

enum class PlaylistSyncMode {
    Staged,
    LiveMirror,
};

struct QueuePlaylistDiffHunk {
    enum class Kind {
        Added,
        Removed,
        Moved,
    };

    int id = 0;
    Kind kind = Kind::Added;
    Track track;
    QString occurrenceId;
    int baseIndex = -1;
    int liveIndex = -1;
    bool ephemeralDetour = false;
    QString detourReason;
};

struct QueuePlaylistDiffResult {
    QVector<QueuePlaylistDiffHunk> hunks;
    QVector<int> baseToLive;
    QVector<int> liveToBase;
    int addedCount = 0;
    int removedCount = 0;
    int movedCount = 0;
    int ephemeralCount = 0;

    bool hasSubstantiveChanges() const
    {
        return addedCount > 0 || removedCount > 0 || movedCount > 0;
    }

    bool isEmpty() const
    {
        return hunks.isEmpty();
    }

    QString compactSummary() const;
};

QString queuePlaylistCanonicalKey(const Track &track);

QueuePlaylistDiffResult computeQueuePlaylistDiff(const QVector<Track> &basePlaylist,
                                                 const QVector<Track> &liveQueue,
                                                 const QSet<QString> &ephemeralOccurrenceIds = {},
                                                 int playNextBegin = -1,
                                                 int playNextEnd = -1,
                                                 bool includeEphemeral = false,
                                                 bool exactOccurrences = false);

QVector<Track> applySelectedDiffHunks(const QVector<Track> &basePlaylist,
                                      const QVector<Track> &liveQueue,
                                      const QueuePlaylistDiffResult &diff,
                                      const QSet<int> &selectedHunkIds);

QVector<Track> revertSelectedDiffHunks(const QVector<Track> &basePlaylist,
                                       const QVector<Track> &liveQueue,
                                       const QueuePlaylistDiffResult &diff,
                                       const QSet<int> &selectedHunkIds);

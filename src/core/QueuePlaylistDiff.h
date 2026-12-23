#pragma once

#include "core/Track.h"

#include <string>
#include <unordered_set>
#include <vector>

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
    std::string occurrenceId;
    int baseIndex = -1;
    int liveIndex = -1;
    bool ephemeralDetour = false;
    std::string detourReason;
};

struct QueuePlaylistDiffResult {
    std::vector<QueuePlaylistDiffHunk> hunks;
    std::vector<int> baseToLive;
    std::vector<int> liveToBase;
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
        return hunks.empty();
    }

    std::string compactSummary() const;
};

std::string queuePlaylistCanonicalKey(const Track &track);

QueuePlaylistDiffResult computeQueuePlaylistDiff(const std::vector<Track> &basePlaylist,
                                                 const std::vector<Track> &liveQueue,
                                                 const std::unordered_set<std::string> &ephemeralOccurrenceIds = {},
                                                 int playNextBegin = -1,
                                                 int playNextEnd = -1,
                                                 bool includeEphemeral = false,
                                                 bool exactOccurrences = false);

std::vector<Track> applySelectedDiffHunks(const std::vector<Track> &basePlaylist,
                                          const std::vector<Track> &liveQueue,
                                          const QueuePlaylistDiffResult &diff,
                                          const std::unordered_set<int> &selectedHunkIds);

std::vector<Track> revertSelectedDiffHunks(const std::vector<Track> &basePlaylist,
                                           const std::vector<Track> &liveQueue,
                                           const QueuePlaylistDiffResult &diff,
                                           const std::unordered_set<int> &selectedHunkIds);

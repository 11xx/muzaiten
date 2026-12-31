#pragma once

#include "core/Track.h"

#include <string>
#include <unordered_map>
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

// `order` is the new order of a playlist and `stored` the present one. An entry that `leftOut` names
// never was in the queue, so its absence is no removal: it stays after the entry it followed.
template <typename Id, typename LeftOut>
std::vector<Id> keepEntriesLeftOut(const std::vector<Id> &order, const std::vector<Id> &stored, LeftOut leftOut)
{
    const std::unordered_set<Id> placed(order.begin(), order.end());
    std::unordered_map<Id, std::vector<Id>> followers;
    std::vector<Id> result;
    std::vector<Id> *anchor = &result;
    for (const Id &id : stored) {
        if (placed.contains(id)) anchor = &followers[id];
        else if (leftOut(id)) anchor->push_back(id);
    }
    for (const Id &id : order) {
        result.push_back(id);
        if (const auto it = followers.find(id); it != followers.end())
            result.insert(result.end(), it->second.begin(), it->second.end());
    }
    return result;
}

// Playlist rows with an occurrence in `leftOut` never were in the queue. Their absence is no change.
QueuePlaylistDiffResult computeQueuePlaylistDiff(const std::vector<Track> &basePlaylist,
                                                 const std::vector<Track> &liveQueue,
                                                 const std::unordered_set<std::string> &ephemeralOccurrenceIds = {},
                                                 int playNextBegin = -1,
                                                 int playNextEnd = -1,
                                                 bool includeEphemeral = false,
                                                 bool exactOccurrences = false,
                                                 const std::unordered_set<std::string> &leftOut = {});

std::vector<Track> applySelectedDiffHunks(const std::vector<Track> &basePlaylist,
                                          const std::vector<Track> &liveQueue,
                                          const QueuePlaylistDiffResult &diff,
                                          const std::unordered_set<int> &selectedHunkIds);

std::vector<Track> revertSelectedDiffHunks(const std::vector<Track> &basePlaylist,
                                           const std::vector<Track> &liveQueue,
                                           const QueuePlaylistDiffResult &diff,
                                           const std::unordered_set<int> &selectedHunkIds);

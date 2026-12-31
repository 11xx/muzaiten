#include "core/QueuePlaylistDiff.h"

#include <algorithm>
#include <unordered_map>
#include <vector>

namespace {

struct MatchedPair {
    int baseIndex = -1;
    int liveIndex = -1;
};

// Returns the indices within `pairs` (already sorted by ascending liveIndex)
// that form a longest strictly increasing subsequence of baseIndex values.
std::unordered_set<int> longestIncreasingBaseSubsequence(const std::vector<MatchedPair> &pairs)
{
    const int n = static_cast<int>(pairs.size());
    if (n == 0) {
        return {};
    }
    std::vector<int> tails;
    std::vector<int> tailPairIdx;
    std::vector<int> parent(static_cast<std::size_t>(n), -1);
    tails.reserve(static_cast<std::size_t>(n));
    tailPairIdx.reserve(static_cast<std::size_t>(n));

    for (int i = 0; i < n; ++i) {
        const int value = pairs[static_cast<std::size_t>(i)].baseIndex;
        const auto it = std::lower_bound(tails.begin(), tails.end(), value);
        const std::size_t pos = static_cast<std::size_t>(std::distance(tails.begin(), it));
        if (it == tails.end()) {
            tails.push_back(value);
            tailPairIdx.push_back(i);
        } else {
            *it = value;
            tailPairIdx[pos] = i;
        }
        if (pos > 0) {
            parent[static_cast<std::size_t>(i)] = tailPairIdx[pos - 1];
        }
    }

    std::unordered_set<int> inLis;
    int cursor = tailPairIdx.back();
    while (cursor >= 0) {
        inLis.insert(cursor);
        cursor = parent[static_cast<std::size_t>(cursor)];
    }
    return inLis;
}

void matchBaseAndLive(const std::vector<Track> &basePlaylist,
                      const std::vector<Track> &liveQueue,
                      std::vector<int> &baseToLive,
                      std::vector<int> &liveToBase, bool exactOccurrences)
{
    const int baseCount = static_cast<int>(basePlaylist.size());
    const int liveCount = static_cast<int>(liveQueue.size());
    baseToLive.assign(static_cast<std::size_t>(baseCount), -1);
    liveToBase.assign(static_cast<std::size_t>(liveCount), -1);

    // Pass 1: exact occurrence-ID match when both sides preserve occurrence IDs.
    std::unordered_map<std::string, int> baseByOcc;
    baseByOcc.reserve(static_cast<std::size_t>(baseCount));
    for (int i = 0; i < baseCount; ++i) {
        const std::string &occ = basePlaylist[static_cast<std::size_t>(i)].queueOccurrenceId;
        if (!occ.empty() && !baseByOcc.contains(occ)) {
            baseByOcc.emplace(occ, i);
        }
    }
    for (int j = 0; j < liveCount; ++j) {
        const std::string &occ = liveQueue[static_cast<std::size_t>(j)].queueOccurrenceId;
        if (occ.empty()) {
            continue;
        }
        const auto it = baseByOcc.find(occ);
        if (it != baseByOcc.end() && baseToLive[static_cast<std::size_t>(it->second)] < 0) {
            baseToLive[static_cast<std::size_t>(it->second)] = j;
            liveToBase[static_cast<std::size_t>(j)] = it->second;
        }
    }

    if (exactOccurrences) return;

    // Pass 2: ordinal-preserving canonical track identity match (supports duplicate tracks).
    std::unordered_map<std::string, std::vector<int>> unmatchedBaseByKey;
    for (int i = 0; i < baseCount; ++i) {
        if (baseToLive[static_cast<std::size_t>(i)] >= 0) {
            continue;
        }
        unmatchedBaseByKey[queuePlaylistCanonicalKey(basePlaylist[static_cast<std::size_t>(i)])].push_back(i);
    }
    std::unordered_map<std::string, std::size_t> cursorByKey;
    for (int j = 0; j < liveCount; ++j) {
        if (liveToBase[static_cast<std::size_t>(j)] >= 0) {
            continue;
        }
        const std::string key = queuePlaylistCanonicalKey(liveQueue[static_cast<std::size_t>(j)]);
        const auto it = unmatchedBaseByKey.find(key);
        if (it == unmatchedBaseByKey.end()) {
            continue;
        }
        std::size_t &cursor = cursorByKey[key];
        if (cursor < it->second.size()) {
            const int baseIdx = it->second[cursor];
            ++cursor;
            baseToLive[static_cast<std::size_t>(baseIdx)] = j;
            liveToBase[static_cast<std::size_t>(j)] = baseIdx;
        }
    }
}

} // namespace

std::string queuePlaylistCanonicalKey(const Track &track)
{
    if (track.localCatalogue && !track.localCatalogue->recording.empty()) {
        return "rec:" + track.localCatalogue->recording;
    }
    return "path:" + track.path;
}

std::string QueuePlaylistDiffResult::compactSummary() const
{
    std::string out;
    const auto appendPart = [&](std::string part) {
        if (!out.empty()) out.push_back(' ');
        out += part;
    };
    if (addedCount > 0) {
        appendPart("+" + std::to_string(addedCount));
    }
    if (removedCount > 0) {
        appendPart("-" + std::to_string(removedCount));
    }
    if (movedCount > 0) {
        appendPart("\xE2\x86\x95" + std::to_string(movedCount));
    }
    return out;
}

QueuePlaylistDiffResult computeQueuePlaylistDiff(const std::vector<Track> &basePlaylist,
                                                 const std::vector<Track> &liveQueue,
                                                 const std::unordered_set<std::string> &ephemeralOccurrenceIds,
                                                 int playNextBegin,
                                                 int playNextEnd,
                                                 bool includeEphemeral, bool exactOccurrences,
                                                 const std::unordered_set<std::string> &leftOut)
{
    QueuePlaylistDiffResult result;
    auto &baseToLive = result.baseToLive;
    auto &liveToBase = result.liveToBase;
    matchBaseAndLive(basePlaylist, liveQueue, baseToLive, liveToBase, exactOccurrences);

    std::vector<MatchedPair> matchedInLiveOrder;
    matchedInLiveOrder.reserve(std::min(basePlaylist.size(), liveQueue.size()));
    for (std::size_t j = 0; j < liveQueue.size(); ++j) {
        if (liveToBase[j] >= 0) {
            matchedInLiveOrder.push_back({liveToBase[j], static_cast<int>(j)});
        }
    }
    const std::unordered_set<int> lisIndices = longestIncreasingBaseSubsequence(matchedInLiveOrder);

    int nextId = 1;

    // 1. Removed entries (in base order).
    for (std::size_t i = 0; i < basePlaylist.size(); ++i) {
        if (baseToLive[i] >= 0 || leftOut.contains(basePlaylist[i].queueOccurrenceId)) {
            continue;
        }
        QueuePlaylistDiffHunk hunk;
        hunk.id = nextId++;
        hunk.kind = QueuePlaylistDiffHunk::Kind::Removed;
        hunk.track = basePlaylist[i];
        hunk.occurrenceId = basePlaylist[i].queueOccurrenceId;
        hunk.baseIndex = static_cast<int>(i);
        result.hunks.push_back(std::move(hunk));
        ++result.removedCount;
    }

    // 2. Moved entries (matched pairs outside the LIS, in live order).
    for (std::size_t p = 0; p < matchedInLiveOrder.size(); ++p) {
        if (lisIndices.contains(static_cast<int>(p))) {
            continue;
        }
        const MatchedPair pair = matchedInLiveOrder[p];
        QueuePlaylistDiffHunk hunk;
        hunk.id = nextId++;
        hunk.kind = QueuePlaylistDiffHunk::Kind::Moved;
        hunk.track = basePlaylist[static_cast<std::size_t>(pair.baseIndex)];
        hunk.occurrenceId = basePlaylist[static_cast<std::size_t>(pair.baseIndex)].queueOccurrenceId;
        hunk.baseIndex = pair.baseIndex;
        hunk.liveIndex = pair.liveIndex;
        result.hunks.push_back(std::move(hunk));
        ++result.movedCount;
    }

    // 3. Added entries (unmatched live rows, flagging temporary Play Next & radio/autoplay detours).
    for (std::size_t j = 0; j < liveQueue.size(); ++j) {
        if (liveToBase[j] >= 0) {
            continue;
        }
        const Track &track = liveQueue[j];
        const int liveIdx = static_cast<int>(j);
        bool ephemeral = false;
        std::string reason;
        if (!track.queueOccurrenceId.empty() && ephemeralOccurrenceIds.contains(track.queueOccurrenceId)) {
            ephemeral = true;
            reason = "Radio / temporary injection";
        } else if (playNextBegin >= 0 && playNextEnd > playNextBegin && liveIdx >= playNextBegin && liveIdx < playNextEnd) {
            ephemeral = true;
            reason = "Play Next detour";
        }
        if (ephemeral) {
            ++result.ephemeralCount;
            if (!includeEphemeral) {
                continue;
            }
        }
        QueuePlaylistDiffHunk hunk;
        hunk.id = nextId++;
        hunk.kind = QueuePlaylistDiffHunk::Kind::Added;
        hunk.track = track;
        hunk.occurrenceId = track.queueOccurrenceId;
        hunk.liveIndex = liveIdx;
        hunk.ephemeralDetour = ephemeral;
        hunk.detourReason = std::move(reason);
        result.hunks.push_back(std::move(hunk));
        if (!ephemeral) {
            ++result.addedCount;
        }
    }

    return result;
}

std::vector<Track> applySelectedDiffHunks(const std::vector<Track> &basePlaylist,
                                          const std::vector<Track> &liveQueue,
                                          const QueuePlaylistDiffResult &diff,
                                          const std::unordered_set<int> &selectedHunkIds)
{
    if (selectedHunkIds.empty()) {
        return basePlaylist;
    }

    const auto &baseToLive = diff.baseToLive;
    const int baseSize = static_cast<int>(basePlaylist.size());
    const int liveSize = static_cast<int>(liveQueue.size());

    std::unordered_set<int> removedBase;
    std::unordered_set<int> movedBase;
    struct PositionedItem {
        int liveIndex = -1;
        Track track;
    };
    std::vector<PositionedItem> positioned;

    for (const QueuePlaylistDiffHunk &hunk : diff.hunks) {
        if (!selectedHunkIds.contains(hunk.id)) {
            continue;
        }
        switch (hunk.kind) {
        case QueuePlaylistDiffHunk::Kind::Removed:
            if (hunk.baseIndex >= 0 && hunk.baseIndex < baseSize) {
                removedBase.insert(hunk.baseIndex);
            }
            break;
        case QueuePlaylistDiffHunk::Kind::Moved:
            if (hunk.baseIndex >= 0 && hunk.baseIndex < baseSize
                && hunk.liveIndex >= 0 && hunk.liveIndex < liveSize) {
                movedBase.insert(hunk.baseIndex);
                positioned.push_back({hunk.liveIndex, basePlaylist[static_cast<std::size_t>(hunk.baseIndex)]});
            }
            break;
        case QueuePlaylistDiffHunk::Kind::Added:
            if (hunk.liveIndex >= 0 && hunk.liveIndex < liveSize) {
                positioned.push_back({hunk.liveIndex, liveQueue[static_cast<std::size_t>(hunk.liveIndex)]});
            }
            break;
        }
    }

    // Start from surviving unmoved base entries in canonical base order.
    struct OutEntry {
        int liveIndex = -1; // >= 0 when present in liveQueue
        Track track;
    };
    std::vector<OutEntry> out;
    out.reserve(basePlaylist.size() + positioned.size());
    for (int i = 0; i < baseSize; ++i) {
        if (removedBase.contains(i) || movedBase.contains(i)) {
            continue;
        }
        out.push_back({baseToLive[static_cast<std::size_t>(i)], basePlaylist[static_cast<std::size_t>(i)]});
    }

    // Sort moved/added entries by ascending liveIndex so ties preserve live order.
    std::sort(positioned.begin(), positioned.end(), [](const PositionedItem &a, const PositionedItem &b) {
        return a.liveIndex < b.liveIndex;
    });

    for (const PositionedItem &item : positioned) {
        // Insert before the earliest surviving entry whose liveIndex is strictly greater.
        std::size_t insertAt = out.size();
        int bestFollowingLive = liveSize + 1;
        for (std::size_t pos = 0; pos < out.size(); ++pos) {
            const int candidateLive = out[pos].liveIndex;
            if (candidateLive > item.liveIndex && candidateLive < bestFollowingLive) {
                bestFollowingLive = candidateLive;
                insertAt = pos;
            }
        }
        out.insert(out.begin() + static_cast<std::ptrdiff_t>(insertAt), {item.liveIndex, item.track});
    }

    std::vector<Track> result;
    result.reserve(out.size());
    for (OutEntry &entry : out) {
        result.push_back(std::move(entry.track));
    }
    return result;
}

std::vector<Track> revertSelectedDiffHunks(const std::vector<Track> &basePlaylist,
                                           const std::vector<Track> &liveQueue,
                                           const QueuePlaylistDiffResult &diff,
                                           const std::unordered_set<int> &selectedHunkIds)
{
    if (selectedHunkIds.empty()) {
        return liveQueue;
    }

    const auto &liveToBase = diff.liveToBase;
    const int baseSize = static_cast<int>(basePlaylist.size());
    const int liveSize = static_cast<int>(liveQueue.size());

    std::unordered_set<int> dropLive;
    struct RestoredItem {
        int baseIndex = -1;
        Track track;
    };
    std::vector<RestoredItem> restored;

    for (const QueuePlaylistDiffHunk &hunk : diff.hunks) {
        if (!selectedHunkIds.contains(hunk.id)) {
            continue;
        }
        switch (hunk.kind) {
        case QueuePlaylistDiffHunk::Kind::Added:
            if (hunk.liveIndex >= 0 && hunk.liveIndex < liveSize) {
                dropLive.insert(hunk.liveIndex);
            }
            break;
        case QueuePlaylistDiffHunk::Kind::Moved:
            if (hunk.liveIndex >= 0 && hunk.liveIndex < liveSize
                && hunk.baseIndex >= 0 && hunk.baseIndex < baseSize) {
                dropLive.insert(hunk.liveIndex);
                restored.push_back({hunk.baseIndex, liveQueue[static_cast<std::size_t>(hunk.liveIndex)]});
            }
            break;
        case QueuePlaylistDiffHunk::Kind::Removed:
            if (hunk.baseIndex >= 0 && hunk.baseIndex < baseSize) {
                restored.push_back({hunk.baseIndex, basePlaylist[static_cast<std::size_t>(hunk.baseIndex)]});
            }
            break;
        }
    }

    struct OutEntry {
        int baseIndex = -1;
        Track track;
    };
    std::vector<OutEntry> out;
    out.reserve(liveQueue.size() + restored.size());
    for (int j = 0; j < liveSize; ++j) {
        if (dropLive.contains(j)) {
            continue;
        }
        out.push_back({liveToBase[static_cast<std::size_t>(j)], liveQueue[static_cast<std::size_t>(j)]});
    }

    std::sort(restored.begin(), restored.end(), [](const RestoredItem &a, const RestoredItem &b) {
        return a.baseIndex < b.baseIndex;
    });

    for (const RestoredItem &item : restored) {
        std::size_t insertAt = out.size();
        int bestFollowingBase = baseSize + 1;
        for (std::size_t pos = 0; pos < out.size(); ++pos) {
            const int candidateBase = out[pos].baseIndex;
            if (candidateBase > item.baseIndex && candidateBase < bestFollowingBase) {
                bestFollowingBase = candidateBase;
                insertAt = pos;
            }
        }
        out.insert(out.begin() + static_cast<std::ptrdiff_t>(insertAt), {item.baseIndex, item.track});
    }

    std::vector<Track> result;
    result.reserve(out.size());
    for (OutEntry &entry : out) {
        result.push_back(std::move(entry.track));
    }
    return result;
}

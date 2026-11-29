#include "core/QueuePlaylistDiff.h"

#include <QHash>
#include <QStringList>

#include <algorithm>
#include <vector>

namespace {

struct MatchedPair {
    int baseIndex = -1;
    int liveIndex = -1;
};

// Returns the indices within `pairs` (already sorted by ascending liveIndex)
// that form a longest strictly increasing subsequence of baseIndex values.
QSet<int> longestIncreasingBaseSubsequence(const QVector<MatchedPair> &pairs)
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
        const int value = pairs.at(i).baseIndex;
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

    QSet<int> inLis;
    int cursor = tailPairIdx.back();
    while (cursor >= 0) {
        inLis.insert(cursor);
        cursor = parent[static_cast<std::size_t>(cursor)];
    }
    return inLis;
}

void matchBaseAndLive(const QVector<Track> &basePlaylist,
                      const QVector<Track> &liveQueue,
                      QVector<int> &baseToLive,
                      QVector<int> &liveToBase)
{
    const int baseCount = static_cast<int>(basePlaylist.size());
    const int liveCount = static_cast<int>(liveQueue.size());
    baseToLive.fill(-1, baseCount);
    liveToBase.fill(-1, liveCount);

    // Pass 1: exact occurrence-ID match when both sides preserve occurrence IDs.
    QHash<QString, int> baseByOcc;
    baseByOcc.reserve(baseCount);
    for (int i = 0; i < baseCount; ++i) {
        const QString &occ = basePlaylist.at(i).queueOccurrenceId;
        if (!occ.isEmpty() && !baseByOcc.contains(occ)) {
            baseByOcc.insert(occ, i);
        }
    }
    for (int j = 0; j < liveCount; ++j) {
        const QString &occ = liveQueue.at(j).queueOccurrenceId;
        if (occ.isEmpty()) {
            continue;
        }
        const auto it = baseByOcc.constFind(occ);
        if (it != baseByOcc.cend() && baseToLive.at(it.value()) < 0) {
            baseToLive[it.value()] = j;
            liveToBase[j] = it.value();
        }
    }

    // Pass 2: ordinal-preserving canonical track identity match (supports duplicate tracks).
    QHash<QString, QVector<int>> unmatchedBaseByKey;
    for (int i = 0; i < baseCount; ++i) {
        if (baseToLive.at(i) >= 0) {
            continue;
        }
        unmatchedBaseByKey[queuePlaylistCanonicalKey(basePlaylist.at(i))].push_back(i);
    }
    QHash<QString, int> cursorByKey;
    for (int j = 0; j < liveCount; ++j) {
        if (liveToBase.at(j) >= 0) {
            continue;
        }
        const QString key = queuePlaylistCanonicalKey(liveQueue.at(j));
        const auto it = unmatchedBaseByKey.constFind(key);
        if (it == unmatchedBaseByKey.cend()) {
            continue;
        }
        int &cursor = cursorByKey[key];
        if (cursor < it.value().size()) {
            const int baseIdx = it.value().at(cursor);
            ++cursor;
            baseToLive[baseIdx] = j;
            liveToBase[j] = baseIdx;
        }
    }
}

} // namespace

QString queuePlaylistCanonicalKey(const Track &track)
{
    if (track.localCatalogue && !track.localCatalogue->recording.isEmpty()) {
        return QStringLiteral("rec:") + track.localCatalogue->recording;
    }
    return QStringLiteral("path:") + track.path;
}

QString QueuePlaylistDiffResult::compactSummary() const
{
    QStringList parts;
    if (addedCount > 0) {
        parts << QStringLiteral("+%1").arg(addedCount);
    }
    if (removedCount > 0) {
        parts << QStringLiteral("-%1").arg(removedCount);
    }
    if (movedCount > 0) {
        parts << QStringLiteral("↕%1").arg(movedCount);
    }
    return parts.join(QLatin1Char(' '));
}

QueuePlaylistDiffResult computeQueuePlaylistDiff(const QVector<Track> &basePlaylist,
                                                 const QVector<Track> &liveQueue,
                                                 const QSet<QString> &ephemeralOccurrenceIds,
                                                 int playNextBegin,
                                                 int playNextEnd,
                                                 bool includeEphemeral)
{
    QueuePlaylistDiffResult result;
    QVector<int> baseToLive;
    QVector<int> liveToBase;
    matchBaseAndLive(basePlaylist, liveQueue, baseToLive, liveToBase);

    QVector<MatchedPair> matchedInLiveOrder;
    matchedInLiveOrder.reserve(std::min(basePlaylist.size(), liveQueue.size()));
    for (int j = 0; j < liveQueue.size(); ++j) {
        if (liveToBase.at(j) >= 0) {
            matchedInLiveOrder.push_back({liveToBase.at(j), j});
        }
    }
    const QSet<int> lisIndices = longestIncreasingBaseSubsequence(matchedInLiveOrder);

    int nextId = 1;

    // 1. Removed entries (in base order).
    for (int i = 0; i < basePlaylist.size(); ++i) {
        if (baseToLive.at(i) >= 0) {
            continue;
        }
        QueuePlaylistDiffHunk hunk;
        hunk.id = nextId++;
        hunk.kind = QueuePlaylistDiffHunk::Kind::Removed;
        hunk.track = basePlaylist.at(i);
        hunk.occurrenceId = basePlaylist.at(i).queueOccurrenceId;
        hunk.baseIndex = i;
        result.hunks.push_back(std::move(hunk));
        ++result.removedCount;
    }

    // 2. Moved entries (matched pairs outside the LIS, in live order).
    for (int p = 0; p < matchedInLiveOrder.size(); ++p) {
        if (lisIndices.contains(p)) {
            continue;
        }
        const MatchedPair pair = matchedInLiveOrder.at(p);
        QueuePlaylistDiffHunk hunk;
        hunk.id = nextId++;
        hunk.kind = QueuePlaylistDiffHunk::Kind::Moved;
        hunk.track = basePlaylist.at(pair.baseIndex);
        hunk.occurrenceId = basePlaylist.at(pair.baseIndex).queueOccurrenceId;
        hunk.baseIndex = pair.baseIndex;
        hunk.liveIndex = pair.liveIndex;
        result.hunks.push_back(std::move(hunk));
        ++result.movedCount;
    }

    // 3. Added entries (unmatched live rows, flagging temporary Play Next & radio/autoplay detours).
    for (int j = 0; j < liveQueue.size(); ++j) {
        if (liveToBase.at(j) >= 0) {
            continue;
        }
        const Track &track = liveQueue.at(j);
        bool ephemeral = false;
        QString reason;
        if (!track.queueOccurrenceId.isEmpty() && ephemeralOccurrenceIds.contains(track.queueOccurrenceId)) {
            ephemeral = true;
            reason = QStringLiteral("Radio / temporary injection");
        } else if (playNextBegin >= 0 && playNextEnd > playNextBegin && j >= playNextBegin && j < playNextEnd) {
            ephemeral = true;
            reason = QStringLiteral("Play Next detour");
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
        hunk.liveIndex = j;
        hunk.ephemeralDetour = ephemeral;
        hunk.detourReason = reason;
        result.hunks.push_back(std::move(hunk));
        if (!ephemeral) {
            ++result.addedCount;
        }
    }

    return result;
}

QVector<Track> applySelectedDiffHunks(const QVector<Track> &basePlaylist,
                                      const QVector<Track> &liveQueue,
                                      const QueuePlaylistDiffResult &diff,
                                      const QSet<int> &selectedHunkIds)
{
    if (selectedHunkIds.isEmpty()) {
        return basePlaylist;
    }

    QVector<int> baseToLive;
    QVector<int> liveToBase;
    matchBaseAndLive(basePlaylist, liveQueue, baseToLive, liveToBase);

    QSet<int> removedBase;
    QSet<int> movedBase;
    struct PositionedItem {
        int liveIndex = -1;
        Track track;
    };
    QVector<PositionedItem> positioned;

    for (const QueuePlaylistDiffHunk &hunk : diff.hunks) {
        if (!selectedHunkIds.contains(hunk.id)) {
            continue;
        }
        switch (hunk.kind) {
        case QueuePlaylistDiffHunk::Kind::Removed:
            if (hunk.baseIndex >= 0 && hunk.baseIndex < basePlaylist.size()) {
                removedBase.insert(hunk.baseIndex);
            }
            break;
        case QueuePlaylistDiffHunk::Kind::Moved:
            if (hunk.baseIndex >= 0 && hunk.baseIndex < basePlaylist.size()
                && hunk.liveIndex >= 0 && hunk.liveIndex < liveQueue.size()) {
                movedBase.insert(hunk.baseIndex);
                positioned.push_back({hunk.liveIndex, basePlaylist.at(hunk.baseIndex)});
            }
            break;
        case QueuePlaylistDiffHunk::Kind::Added:
            if (hunk.liveIndex >= 0 && hunk.liveIndex < liveQueue.size()) {
                positioned.push_back({hunk.liveIndex, liveQueue.at(hunk.liveIndex)});
            }
            break;
        }
    }

    // Start from surviving unmoved base entries in canonical base order.
    struct OutEntry {
        int liveIndex = -1; // >= 0 when present in liveQueue
        Track track;
    };
    QVector<OutEntry> out;
    out.reserve(basePlaylist.size() + positioned.size());
    for (int i = 0; i < basePlaylist.size(); ++i) {
        if (removedBase.contains(i) || movedBase.contains(i)) {
            continue;
        }
        out.push_back({baseToLive.at(i), basePlaylist.at(i)});
    }

    // Sort moved/added entries by ascending liveIndex so ties preserve live order.
    std::sort(positioned.begin(), positioned.end(), [](const PositionedItem &a, const PositionedItem &b) {
        return a.liveIndex < b.liveIndex;
    });

    for (const PositionedItem &item : positioned) {
        // Insert before the earliest surviving entry whose liveIndex is strictly greater.
        int insertAt = static_cast<int>(out.size());
        int bestFollowingLive = static_cast<int>(liveQueue.size()) + 1;
        for (int pos = 0; pos < out.size(); ++pos) {
            const int candidateLive = out.at(pos).liveIndex;
            if (candidateLive > item.liveIndex && candidateLive < bestFollowingLive) {
                bestFollowingLive = candidateLive;
                insertAt = pos;
            }
        }
        out.insert(insertAt, {item.liveIndex, item.track});
    }

    QVector<Track> result;
    result.reserve(out.size());
    for (OutEntry &entry : out) {
        result.push_back(std::move(entry.track));
    }
    return result;
}

QVector<Track> revertSelectedDiffHunks(const QVector<Track> &basePlaylist,
                                       const QVector<Track> &liveQueue,
                                       const QueuePlaylistDiffResult &diff,
                                       const QSet<int> &selectedHunkIds)
{
    if (selectedHunkIds.isEmpty()) {
        return liveQueue;
    }

    QVector<int> baseToLive;
    QVector<int> liveToBase;
    matchBaseAndLive(basePlaylist, liveQueue, baseToLive, liveToBase);

    QSet<int> dropLive;
    struct RestoredItem {
        int baseIndex = -1;
        Track track;
    };
    QVector<RestoredItem> restored;

    for (const QueuePlaylistDiffHunk &hunk : diff.hunks) {
        if (!selectedHunkIds.contains(hunk.id)) {
            continue;
        }
        switch (hunk.kind) {
        case QueuePlaylistDiffHunk::Kind::Added:
            if (hunk.liveIndex >= 0 && hunk.liveIndex < liveQueue.size()) {
                dropLive.insert(hunk.liveIndex);
            }
            break;
        case QueuePlaylistDiffHunk::Kind::Moved:
            if (hunk.liveIndex >= 0 && hunk.liveIndex < liveQueue.size()
                && hunk.baseIndex >= 0 && hunk.baseIndex < basePlaylist.size()) {
                dropLive.insert(hunk.liveIndex);
                restored.push_back({hunk.baseIndex, liveQueue.at(hunk.liveIndex)});
            }
            break;
        case QueuePlaylistDiffHunk::Kind::Removed:
            if (hunk.baseIndex >= 0 && hunk.baseIndex < basePlaylist.size()) {
                restored.push_back({hunk.baseIndex, basePlaylist.at(hunk.baseIndex)});
            }
            break;
        }
    }

    struct OutEntry {
        int baseIndex = -1;
        Track track;
    };
    QVector<OutEntry> out;
    out.reserve(liveQueue.size() + restored.size());
    for (int j = 0; j < liveQueue.size(); ++j) {
        if (dropLive.contains(j)) {
            continue;
        }
        out.push_back({liveToBase.at(j), liveQueue.at(j)});
    }

    std::sort(restored.begin(), restored.end(), [](const RestoredItem &a, const RestoredItem &b) {
        return a.baseIndex < b.baseIndex;
    });

    for (const RestoredItem &item : restored) {
        int insertAt = static_cast<int>(out.size());
        int bestFollowingBase = static_cast<int>(basePlaylist.size()) + 1;
        for (int pos = 0; pos < out.size(); ++pos) {
            const int candidateBase = out.at(pos).baseIndex;
            if (candidateBase > item.baseIndex && candidateBase < bestFollowingBase) {
                bestFollowingBase = candidateBase;
                insertAt = pos;
            }
        }
        out.insert(insertAt, {item.baseIndex, item.track});
    }

    QVector<Track> result;
    result.reserve(out.size());
    for (OutEntry &entry : out) {
        result.push_back(std::move(entry.track));
    }
    return result;
}

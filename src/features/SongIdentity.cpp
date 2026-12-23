#include "features/SongIdentity.h"

#include "core/FoldKey.h"
#include "native/Utf8.h"

#include <algorithm>
#include <limits>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace {

class UnionFind {
public:
    explicit UnionFind(std::size_t size)
        : m_parent(size)
        , m_rank(size, 0)
    {
        for (std::size_t i = 0; i < size; ++i) {
            m_parent[i] = static_cast<int>(i);
        }
    }

    int find(int value)
    {
        const auto idx = static_cast<std::size_t>(value);
        if (m_parent[idx] != value) {
            m_parent[idx] = find(m_parent[idx]);
        }
        return m_parent[idx];
    }

    void unite(int left, int right)
    {
        int leftRoot = find(left);
        int rightRoot = find(right);
        if (leftRoot == rightRoot) {
            return;
        }
        if (m_rank[static_cast<std::size_t>(leftRoot)] < m_rank[static_cast<std::size_t>(rightRoot)]) {
            std::swap(leftRoot, rightRoot);
        }
        m_parent[static_cast<std::size_t>(rightRoot)] = leftRoot;
        if (m_rank[static_cast<std::size_t>(leftRoot)] == m_rank[static_cast<std::size_t>(rightRoot)]) {
            ++m_rank[static_cast<std::size_t>(leftRoot)];
        }
    }

private:
    std::vector<int> m_parent;
    std::vector<int> m_rank;
};

std::string contentGroupKey(std::int64_t groupId)
{
    return "cg:" + std::to_string(groupId);
}

} // namespace

namespace SongIdentity {

std::unordered_map<std::string, std::string> resolvedSongKeys(const std::vector<TrackIdentity> &tracks)
{
    std::unordered_map<std::string, std::string> result;
    if (tracks.empty()) {
        return result;
    }

    UnionFind unions(tracks.size());
    std::unordered_map<std::int64_t, int> firstByGroup;
    std::unordered_map<std::string, int> firstByMbid;
    std::unordered_map<std::string, int> firstByCanonical;
    std::unordered_map<std::string, int> firstByFallback;
    firstByGroup.reserve(tracks.size());
    firstByMbid.reserve(tracks.size() / 4);
    firstByCanonical.reserve(tracks.size());
    firstByFallback.reserve(tracks.size());

    std::vector<std::string> fallbacks(tracks.size());
    for (std::size_t i = 0; i < tracks.size(); ++i) {
        const TrackIdentity &track = tracks[i];
        const int index = static_cast<int>(i);
        if (track.contentGroupId >= 0) {
            const auto [it, inserted] = firstByGroup.emplace(track.contentGroupId, index);
            if (!inserted) {
                unions.unite(it->second, index);
            }
        }
        if (!track.canonicalRecording.empty()) {
            const auto [it, inserted] = firstByCanonical.emplace(track.canonicalRecording, index);
            if (!inserted) {
                unions.unite(it->second, index);
            }
        }
        if (!track.mbRecordingId.empty()) {
            const auto [it, inserted] = firstByMbid.emplace(track.mbRecordingId, index);
            if (!inserted) {
                unions.unite(it->second, index);
            }
        } else {
            const bool hasFallbackText = !FoldKey::fold(track.artist).empty()
                || !FoldKey::fold(track.title).empty();
            if (hasFallbackText) {
                std::string fallback = FoldKey::songKey({}, track.artist, track.title);
                const auto [it, inserted] = firstByFallback.emplace(fallback, index);
                if (!inserted) {
                    unions.unite(it->second, index);
                }
                fallbacks[i] = std::move(fallback);
            }
        }
    }

    struct Representative {
        std::int64_t groupId = std::numeric_limits<std::int64_t>::max();
        std::string mbRecordingId;
        std::string canonicalRecording;
        std::string fallbackKey;
    };
    std::unordered_map<int, Representative> representatives;
    representatives.reserve(tracks.size());
    for (std::size_t i = 0; i < tracks.size(); ++i) {
        const TrackIdentity &track = tracks[i];
        Representative &representative = representatives[unions.find(static_cast<int>(i))];
        if (track.contentGroupId >= 0) {
            representative.groupId = std::min(representative.groupId, track.contentGroupId);
        }
        if (!track.mbRecordingId.empty()
            && (representative.mbRecordingId.empty() || track.mbRecordingId < representative.mbRecordingId)) {
            representative.mbRecordingId = track.mbRecordingId;
        }
        if (!track.canonicalRecording.empty()
            && (representative.canonicalRecording.empty()
                || track.canonicalRecording < representative.canonicalRecording)) {
            representative.canonicalRecording = track.canonicalRecording;
        }
        if (track.mbRecordingId.empty()) {
            const std::string &fallback = fallbacks[i];
            if (!fallback.empty()
                && (representative.fallbackKey.empty() || fallback < representative.fallbackKey)) {
                representative.fallbackKey = fallback;
            }
        }
    }

    result.reserve(tracks.size());
    for (std::size_t i = 0; i < tracks.size(); ++i) {
        const TrackIdentity &track = tracks[i];
        if (track.path.empty()) {
            continue;
        }
        const auto repIt = representatives.find(unions.find(static_cast<int>(i)));
        const Representative &representative = repIt->second;
        if (representative.groupId != std::numeric_limits<std::int64_t>::max()) {
            result[track.path] = contentGroupKey(representative.groupId);
        } else if (!representative.mbRecordingId.empty()) {
            result[track.path] = "mbid:" + representative.mbRecordingId;
        } else if (!representative.fallbackKey.empty()) {
            result[track.path] = representative.fallbackKey;
        } else if (!representative.canonicalRecording.empty()) {
            result[track.path] = "rec:" + representative.canonicalRecording;
        } else {
            result[track.path] = "path:" + track.path;
        }
    }
    return result;
}

std::vector<std::string> pathsConnectedToTrack(const std::vector<TrackIdentity> &tracks, const std::string &targetPath)
{
    if (tracks.empty() || targetPath.empty()) {
        return {};
    }

    std::unordered_map<std::string, int> indexByPath;
    std::unordered_map<std::int64_t, std::vector<int>> indicesByGroup;
    std::unordered_map<std::string, std::vector<int>> indicesByCanonical;
    std::unordered_map<std::string, std::vector<int>> indicesByMbid;
    std::unordered_map<std::string, std::vector<int>> indicesByFallback;
    indexByPath.reserve(tracks.size());
    for (std::size_t i = 0; i < tracks.size(); ++i) {
        const TrackIdentity &track = tracks[i];
        const int index = static_cast<int>(i);
        if (!track.path.empty()) {
            indexByPath[track.path] = index;
        }
        if (track.contentGroupId >= 0) {
            indicesByGroup[track.contentGroupId].push_back(index);
        }
        if (!track.canonicalRecording.empty()) {
            indicesByCanonical[track.canonicalRecording].push_back(index);
        }
        if (!track.mbRecordingId.empty()) {
            indicesByMbid[track.mbRecordingId].push_back(index);
        } else if (!FoldKey::fold(track.artist).empty() || !FoldKey::fold(track.title).empty()) {
            indicesByFallback[FoldKey::songKey({}, track.artist, track.title)].push_back(index);
        }
    }

    const auto target = indexByPath.find(targetPath);
    if (target == indexByPath.end()) {
        return {};
    }

    std::vector<int> pending{target->second};
    std::unordered_set<int> visited{target->second};
    std::unordered_set<std::int64_t> expandedGroups;
    std::unordered_set<std::string> expandedCanonicals;
    std::unordered_set<std::string> expandedMbids;
    std::unordered_set<std::string> expandedFallbacks;
    const auto enqueue = [&pending, &visited](const std::vector<int> &indices) {
        for (const int index : indices) {
            if (visited.insert(index).second) {
                pending.push_back(index);
            }
        }
    };

    for (std::size_t cursor = 0; cursor < pending.size(); ++cursor) {
        const TrackIdentity &track = tracks[static_cast<std::size_t>(pending[cursor])];
        if (track.contentGroupId >= 0 && expandedGroups.insert(track.contentGroupId).second) {
            if (const auto it = indicesByGroup.find(track.contentGroupId); it != indicesByGroup.end()) {
                enqueue(it->second);
            }
        }
        if (!track.canonicalRecording.empty() && expandedCanonicals.insert(track.canonicalRecording).second) {
            if (const auto it = indicesByCanonical.find(track.canonicalRecording); it != indicesByCanonical.end()) {
                enqueue(it->second);
            }
        }
        if (!track.mbRecordingId.empty()) {
            if (expandedMbids.insert(track.mbRecordingId).second) {
                if (const auto it = indicesByMbid.find(track.mbRecordingId); it != indicesByMbid.end()) {
                    enqueue(it->second);
                }
            }
        } else if (!FoldKey::fold(track.artist).empty() || !FoldKey::fold(track.title).empty()) {
            const std::string fallback = FoldKey::songKey({}, track.artist, track.title);
            if (expandedFallbacks.insert(fallback).second) {
                if (const auto it = indicesByFallback.find(fallback); it != indicesByFallback.end()) {
                    enqueue(it->second);
                }
            }
        }
    }

    std::vector<std::string> paths;
    std::unordered_set<std::string> seenPaths;
    paths.reserve(visited.size());
    for (const int index : visited) {
        const std::string &path = tracks[static_cast<std::size_t>(index)].path;
        if (!path.empty() && seenPaths.insert(path).second) {
            paths.push_back(path);
        }
    }
    std::sort(paths.begin(), paths.end(), [](const std::string &a, const std::string &b) {
        const std::string la = muzaiten::native::toLowerUnicode(a);
        const std::string lb = muzaiten::native::toLowerUnicode(b);
        return la != lb ? la < lb : a < b;
    });
    return paths;
}

} // namespace SongIdentity

#include "projections/HistoryAffinityProjection.h"

#include "app/AppPaths.h"
#include "core/AllocatorTuning.h"
#include "musicdata/ReaderRules.h"
#include "native/Json.h"
#include "projections/CatalogueSnapshot.h"
#include "reco/RadioHistory.h"
#include "reco/WeightLearnerData.h"

#include <algorithm>
#include <cstring>
#include <filesystem>
#include <limits>
#include <mutex>

namespace muzaiten::projections {

using namespace muzaiten::domain;
using namespace muzaiten::musicdata;

namespace {

template <typename T>
std::span<const std::byte> asBytes(const std::vector<T> &vec) noexcept
{
    if (vec.empty()) return {};
    return std::as_bytes(std::span<const T>(vec.data(), vec.size()));
}

class HistStringPool {
public:
    HistStringPool() { m_data.push_back('\0'); }

    HistStringRef intern(std::string_view s)
    {
        if (s.empty()) return {0, 0};
        const std::uint64_t h = xxh64(s);
        const auto [first, last] = m_index.equal_range(h);
        for (auto it = first; it != last; ++it) {
            const HistStringRef ref = it->second;
            if (ref.len == s.size() && std::memcmp(m_data.data() + ref.off, s.data(), ref.len) == 0)
                return ref;
        }
        const std::size_t off = m_data.size();
        if (off > std::numeric_limits<std::uint32_t>::max()
            || s.size() > std::numeric_limits<std::uint32_t>::max() - off) {
            m_overflow = true;
            return {0, 0};
        }
        m_data.insert(m_data.end(), s.begin(), s.end());
        const HistStringRef ref{static_cast<std::uint32_t>(off), static_cast<std::uint32_t>(s.size())};
        m_index.emplace(h, ref);
        return ref;
    }

    std::string_view view(HistStringRef ref) const noexcept
    {
        if (ref.len == 0 || ref.off > m_data.size() || ref.len > m_data.size() - ref.off) return {};
        return std::string_view(m_data.data() + ref.off, ref.len);
    }

    bool overflowed() const noexcept { return m_overflow; }
    const std::vector<char> &bytes() const noexcept { return m_data; }

private:
    std::vector<char> m_data;
    std::unordered_multimap<std::uint64_t, HistStringRef> m_index;
    bool m_overflow = false;
};

struct AffinityAccum {
    std::string canonicalRecording;
    std::uint32_t listenCount = 0;
    std::uint32_t finished = 0;
    std::uint32_t skipped = 0;
    std::uint32_t playEvents = 0;
    std::uint32_t baselineMax = 0;
    std::int64_t lastPlayedAtSecs = 0;

    void mergeInto(TrackScorer::Affinity &dst) const noexcept
    {
        dst.playEvents += static_cast<int>(std::min<std::uint32_t>(playEvents, std::numeric_limits<int>::max()));
        dst.finished += static_cast<int>(std::min<std::uint32_t>(finished, std::numeric_limits<int>::max()));
        dst.skipped += static_cast<int>(std::min<std::uint32_t>(skipped, std::numeric_limits<int>::max()));
        dst.listenCount += static_cast<int>(std::min<std::uint32_t>(listenCount, std::numeric_limits<int>::max()));
        dst.baselineMax = std::max(dst.baselineMax,
                                   static_cast<int>(std::min<std::uint32_t>(baselineMax, std::numeric_limits<int>::max())));
        dst.lastPlayedAtSecs = std::max<std::int64_t>(dst.lastPlayedAtSecs, lastPlayedAtSecs);
    }
};

void mergePacked(TrackScorer::Affinity &dst, const PackedAffinityEntry &src) noexcept
{
    dst.playEvents += static_cast<int>(std::min<std::uint32_t>(src.playEvents, std::numeric_limits<int>::max()));
    dst.finished += static_cast<int>(std::min<std::uint32_t>(src.finished, std::numeric_limits<int>::max()));
    dst.skipped += static_cast<int>(std::min<std::uint32_t>(src.skipped, std::numeric_limits<int>::max()));
    dst.listenCount += static_cast<int>(std::min<std::uint32_t>(src.listenCount, std::numeric_limits<int>::max()));
    dst.baselineMax = std::max(dst.baselineMax,
                               static_cast<int>(std::min<std::uint32_t>(src.baselineMax, std::numeric_limits<int>::max())));
    dst.lastPlayedAtSecs = std::max<std::int64_t>(dst.lastPlayedAtSecs, src.lastPlayedAtSecs);
}

void mergeAffinity(TrackScorer::Affinity &dst, const TrackScorer::Affinity &src) noexcept
{
    dst.playEvents += src.playEvents;
    dst.finished += src.finished;
    dst.skipped += src.skipped;
    dst.listenCount += src.listenCount;
    dst.baselineMax = std::max(dst.baselineMax, src.baselineMax);
    dst.lastPlayedAtSecs = std::max(dst.lastPlayedAtSecs, src.lastPlayedAtSecs);
}

std::int64_t cborNumber(const Value *value)
{
    const auto *n = value ? std::get_if<std::uint64_t>(&value->data) : nullptr;
    return n && std::in_range<std::int64_t>(*n) ? static_cast<std::int64_t>(*n) : 0;
}

struct RegistryEntry {
    std::shared_ptr<const HistoryAffinitySnapshot> snapshot;
    std::shared_ptr<HistoryAffinityDelta> delta;
};

struct RegistryState {
    std::mutex mutex;
    std::unordered_map<std::string, RegistryEntry> entries;
};

RegistryState &registryState()
{
    static RegistryState state;
    return state;
}

std::optional<PackedAffinityEntry> binarySearchEntry(std::span<const PackedAffinityEntry> table,
                                                     std::span<const char> strings,
                                                     std::string_view keyUtf8) noexcept
{
    if (table.empty() || keyUtf8.empty()) return std::nullopt;
    const auto viewOf = [&](HistStringRef ref) noexcept -> std::string_view {
        if (ref.len == 0 || ref.off > strings.size() || ref.len > strings.size() - ref.off) return {};
        return std::string_view(strings.data() + ref.off, ref.len);
    };
    const std::uint64_t h = xxh64(keyUtf8);
    auto it = std::lower_bound(table.begin(), table.end(), h,
        [](const PackedAffinityEntry &e, std::uint64_t target) { return e.keyHash < target; });
    while (it != table.end() && it->keyHash == h) {
        const std::string_view candidate = viewOf(it->key);
        if (candidate == keyUtf8) return *it;
        if (candidate > keyUtf8) break;
        ++it;
    }
    return std::nullopt;
}

void applyLiveDelta(std::unordered_map<std::string, TrackScorer::Affinity> &result,
                    std::span<const AffinityTrackTarget> tracks,
                    const std::unordered_set<std::string> &noLearnPaths,
                    const std::unordered_map<std::string, std::string> &fileToPath,
                    const std::unordered_map<std::string, std::vector<std::size_t>> &recToTracks,
                    const std::unordered_map<std::string, std::size_t> &pathToTrack,
                    const HistoryAffinityDelta &delta)
{
    const auto snap = delta.snapshot();
    const auto pathCutoff = [&](const std::string &path) -> HistoryAffinityDelta::LiveCutoff {
        const auto it = snap.pathCutoffs.find(path);
        return it != snap.pathCutoffs.end() ? it->second : HistoryAffinityDelta::LiveCutoff{};
    };
    const auto recCutoff = [&](const std::string &rec) -> HistoryAffinityDelta::LiveCutoff {
        const auto it = snap.recordingCutoffs.find(rec);
        return it != snap.recordingCutoffs.end() ? it->second : HistoryAffinityDelta::LiveCutoff{};
    };

    // If live forget-behavior events arrived during this session, clear any
    // pre-existing snapshot rows suppressed by a live cutoff on that path/recording.
    if (!snap.pathCutoffs.empty() || !snap.recordingCutoffs.empty()) {
        for (const auto &t : tracks) {
            const bool forgotPath = snap.pathCutoffs.contains(t.path);
            const bool forgotRec = (!t.canonicalRecording.empty() && snap.recordingCutoffs.contains(t.canonicalRecording))
                || (!t.observedCanonicalRecording.empty() && snap.recordingCutoffs.contains(t.observedCanonicalRecording));
            if (forgotPath || forgotRec) {
                auto it = result.find(t.path);
                if (it != result.end()) {
                    const auto pc = pathCutoff(t.path);
                    const auto rc1 = t.canonicalRecording.empty()
                        ? HistoryAffinityDelta::LiveCutoff{} : recCutoff(t.canonicalRecording);
                    const auto rc2 = t.observedCanonicalRecording.empty()
                        ? HistoryAffinityDelta::LiveCutoff{} : recCutoff(t.observedCanonicalRecording);
                    const std::int64_t playCut = std::max({pc.play, rc1.play, rc2.play});
                    const std::int64_t impCut = std::max({pc.imported, rc1.imported, rc2.imported});
                    if (it->second.lastPlayedAtSecs <= playCut) {
                        it->second.playEvents = 0;
                        it->second.finished = 0;
                        it->second.skipped = 0;
                        if (impCut >= playCut && it->second.lastPlayedAtSecs <= impCut) {
                            it->second.listenCount = 0;
                            it->second.lastPlayedAtSecs = 0;
                        }
                    }
                    if (it->second.playEvents == 0 && it->second.listenCount == 0 && it->second.baselineMax == 0) {
                        result.erase(it);
                    }
                }
            }
        }
    }

    for (const auto &ev : snap.events) {
        std::string resolvedPath = ev.path;
        if (!ev.fileId.empty()) {
            const auto it = fileToPath.find(ev.fileId);
            resolvedPath = it != fileToPath.end() ? it->second : std::string{};
        }
        const auto addTo = [&](const std::string &targetPath) {
            auto &row = result[targetPath];
            if (ev.isPlay) {
                ++row.playEvents;
                if (ev.finished) ++row.finished;
                if (ev.earlySkip) ++row.skipped;
            }
            row.listenCount += static_cast<int>(ev.listenDelta);
            if (ev.atSecs > 0) row.lastPlayedAtSecs = std::max<std::int64_t>(row.lastPlayedAtSecs, ev.atSecs);
        };
        const auto passesCutoffs = [&](const std::string &candPath, const std::string &subj) {
            const auto pc = pathCutoff(candPath);
            const auto rc = subj.empty() ? HistoryAffinityDelta::LiveCutoff{} : recCutoff(subj);
            if (ev.isPlay) return ev.atSecs > std::max(pc.play, rc.play);
            if (ev.isImported) return ev.atSecs > std::max(pc.imported, rc.imported);
            return true;
        };

        if (!resolvedPath.empty()) {
            const auto ptIt = pathToTrack.find(resolvedPath);
            if (ptIt != pathToTrack.end()) {
                const auto &target = tracks[ptIt->second];
                if (!noLearnPaths.contains(target.path)) {
                    const std::string &subj = !ev.canonicalRecording.empty()
                        ? ev.canonicalRecording : target.observedCanonicalRecording;
                    if (passesCutoffs(resolvedPath, subj)) addTo(target.path);
                }
                continue;
            }
            const auto pc = pathCutoff(resolvedPath);
            if ((ev.isPlay && ev.atSecs <= pc.play) || (ev.isImported && ev.atSecs <= pc.imported)) continue;
        }
        if (ev.canonicalRecording.empty()) continue;
        const auto recIt = recToTracks.find(ev.canonicalRecording);
        if (recIt == recToTracks.end()) continue;
        std::unordered_set<std::string> seenSongs;
        for (const std::size_t idx : recIt->second) {
            const auto &target = tracks[idx];
            if (noLearnPaths.contains(target.path)) continue;
            const std::string &songKey = target.songKey.empty() ? target.path : target.songKey;
            if (seenSongs.contains(songKey)) continue;
            if (!passesCutoffs(target.path, ev.canonicalRecording)) continue;
            seenSongs.insert(songKey);
            addTo(target.path);
        }
    }
}

} // namespace

// ---- HistoryAffinityDelta --------------------------------------------------

void HistoryAffinityDelta::recordPlay(std::string_view pathUtf8, std::string_view fileIdUtf8,
                                      std::string_view canonicalRecordingUtf8, std::int64_t startedAtSecs,
                                      bool finished, bool earlySkip)
{
    std::unique_lock lock(m_mutex);
    m_events.push_back({
        std::string(pathUtf8),
        std::string(fileIdUtf8),
        std::string(canonicalRecordingUtf8),
        startedAtSecs,
        /*isPlay=*/true,
        /*isImported=*/false,
        finished,
        earlySkip,
        0,
    });
    m_empty.store(false, std::memory_order_release);
    m_version.fetch_add(1, std::memory_order_release);
}

void HistoryAffinityDelta::recordListen(std::string_view fileIdUtf8, std::string_view canonicalRecordingUtf8,
                                        std::int64_t atSecs, bool isImported)
{
    std::unique_lock lock(m_mutex);
    m_events.push_back({
        {},
        std::string(fileIdUtf8),
        std::string(canonicalRecordingUtf8),
        atSecs,
        /*isPlay=*/false,
        isImported,
        false,
        false,
        1,
    });
    m_empty.store(false, std::memory_order_release);
    m_version.fetch_add(1, std::memory_order_release);
}

void HistoryAffinityDelta::recordForget(std::span<const std::string> pathsUtf8,
                                        std::span<const std::string> canonicalRecordingsUtf8,
                                        std::int64_t occurredAtSecs, bool includeImported)
{
    std::unique_lock lock(m_mutex);
    const auto bump = [&](LiveCutoff &c) {
        c.play = std::max(c.play, occurredAtSecs);
        if (includeImported) c.imported = std::max(c.imported, occurredAtSecs);
    };
    for (const auto &p : pathsUtf8) {
        if (!p.empty()) bump(m_pathCutoffs[p]);
    }
    for (const auto &r : canonicalRecordingsUtf8) {
        if (!r.empty()) bump(m_recordingCutoffs[r]);
    }
    m_empty.store(false, std::memory_order_release);
    m_version.fetch_add(1, std::memory_order_release);
}

void HistoryAffinityDelta::clear()
{
    std::unique_lock lock(m_mutex);
    m_events.clear();
    m_pathCutoffs.clear();
    m_recordingCutoffs.clear();
    m_empty.store(true, std::memory_order_release);
    m_version.fetch_add(1, std::memory_order_release);
}

bool HistoryAffinityDelta::clearIfVersion(std::uint64_t expectedVersion)
{
    std::unique_lock lock(m_mutex);
    if (m_version.load(std::memory_order_acquire) != expectedVersion) {
        return false;
    }
    m_events.clear();
    m_pathCutoffs.clear();
    m_recordingCutoffs.clear();
    m_empty.store(true, std::memory_order_release);
    m_version.fetch_add(1, std::memory_order_release);
    return true;
}

HistoryAffinityDelta::SnapshotCopy HistoryAffinityDelta::snapshot() const
{
    std::shared_lock lock(m_mutex);
    return {m_events, m_pathCutoffs, m_recordingCutoffs};
}

// ---- HistoryAffinitySnapshot -----------------------------------------------

std::shared_ptr<const HistoryAffinitySnapshot> HistoryAffinitySnapshot::open(const std::string &path,
                                                                             std::string_view expectedStamp,
                                                                             OpenOptions options,
                                                                             OpenFailure *failureOut)
{
    if (!expectedStamp.empty()) options.expectedStamp = expectedStamp;
    auto opened = openMappedProjection(path, kHistoryAffinityMagic, kHistoryAffinityFormatVersion, options);
    if (failureOut) *failureOut = opened.failure;
    if (!opened) return nullptr;

    const auto &snap = *opened.snapshot;
    const auto metaSpan = snap.sectionAs<PackedHistoryAffinityMeta>(HistSecMeta);
    const auto strings = snap.sectionAs<char>(HistSecStrings);
    const auto recEntries = snap.sectionAs<PackedAffinityEntry>(HistSecRecordingEntries);
    const auto fileEntries = snap.sectionAs<PackedAffinityEntry>(HistSecFileEntries);
    const auto pathEntries = snap.sectionAs<PackedAffinityEntry>(HistSecPathEntries);
    const auto cutoffs = snap.sectionAs<PackedForgetCutoff>(HistSecCutoffs);

    if (!metaSpan || metaSpan->size() != 1 || !strings || !recEntries || !fileEntries || !pathEntries || !cutoffs) {
        if (failureOut) *failureOut = OpenFailure::CorruptSectionTable;
        return nullptr;
    }

    std::shared_ptr<HistoryAffinitySnapshot> out(new HistoryAffinitySnapshot());
    out->m_snapshot = std::move(opened.snapshot);
    out->m_meta = (*metaSpan)[0];
    out->m_strings = *strings;
    out->m_recordingEntries = *recEntries;
    out->m_fileEntries = *fileEntries;
    out->m_pathEntries = *pathEntries;
    out->m_cutoffs = *cutoffs;
    return out;
}

std::string_view HistoryAffinitySnapshot::string(HistStringRef ref) const noexcept
{
    if (ref.len == 0 || ref.off > m_strings.size() || ref.len > m_strings.size() - ref.off) return {};
    return std::string_view(m_strings.data() + ref.off, ref.len);
}

std::optional<PackedAffinityEntry> HistoryAffinitySnapshot::findRecording(std::string_view keyUtf8) const noexcept
{
    return binarySearchEntry(m_recordingEntries, m_strings, keyUtf8);
}

std::optional<PackedAffinityEntry> HistoryAffinitySnapshot::findFile(std::string_view keyUtf8) const noexcept
{
    return binarySearchEntry(m_fileEntries, m_strings, keyUtf8);
}

std::optional<PackedAffinityEntry> HistoryAffinitySnapshot::findPath(std::string_view keyUtf8) const noexcept
{
    return binarySearchEntry(m_pathEntries, m_strings, keyUtf8);
}

std::optional<PackedForgetCutoff> HistoryAffinitySnapshot::findCutoff(ForgetCutoffKind kind,
                                                                      std::string_view keyUtf8) const noexcept
{
    if (m_cutoffs.empty() || keyUtf8.empty()) return std::nullopt;
    const std::uint32_t k = static_cast<std::uint32_t>(kind);
    const std::uint64_t h = xxh64(keyUtf8);
    auto it = std::lower_bound(m_cutoffs.begin(), m_cutoffs.end(), std::pair(k, h),
        [](const PackedForgetCutoff &c, std::pair<std::uint32_t, std::uint64_t> target) {
            if (c.kind != target.first) return c.kind < target.first;
            return c.keyHash < target.second;
        });
    while (it != m_cutoffs.end() && it->kind == k && it->keyHash == h) {
        const std::string_view candidate = string(it->key);
        if (candidate == keyUtf8) return *it;
        if (candidate > keyUtf8) break;
        ++it;
    }
    return std::nullopt;
}

std::unordered_map<std::string, TrackScorer::Affinity> HistoryAffinitySnapshot::resolveForLibrary(
    std::span<const AffinityTrackTarget> tracks,
    const std::unordered_set<std::string> &noLearnPaths,
    const HistoryAffinityDelta *delta) const
{
    std::unordered_map<std::string, TrackScorer::Affinity> result;
    if (tracks.empty()) return result;

    std::unordered_map<std::string, std::string> fileToPath;
    std::unordered_map<std::string, std::size_t> pathToTrack;
    std::unordered_map<std::string, std::vector<std::size_t>> recToTracks;
    fileToPath.reserve(tracks.size());
    pathToTrack.reserve(tracks.size());
    recToTracks.reserve(tracks.size());

    for (std::size_t i = 0; i < tracks.size(); ++i) {
        const auto &t = tracks[i];
        pathToTrack.emplace(t.path, i);
        if (!t.fileId.empty()) fileToPath.emplace(t.fileId, t.path);
        if (!t.observedCanonicalRecording.empty()) recToTracks[t.observedCanonicalRecording].push_back(i);
        if (!t.canonicalRecording.empty() && t.canonicalRecording != t.observedCanonicalRecording) {
            recToTracks[t.canonicalRecording].push_back(i);
        }
    }

    // 1. File-scoped entries: direct match to the file's track (unless NoLearn).
    for (const PackedAffinityEntry &entry : m_fileEntries) {
        const std::string_view fid = string(entry.key);
        const auto it = fileToPath.find(std::string(fid));
        if (it != fileToPath.end()) {
            if (!noLearnPaths.contains(it->second)) mergePacked(result[it->second], entry);
            continue;
        }
        // Fallback when fileId is no longer in the local library: contribute by
        // canonical recording once per song key, matching RadioPreparation::assign().
        const std::string_view canon = string(entry.canonicalRecording);
        if (canon.empty()) continue;
        const auto recIt = recToTracks.find(std::string(canon));
        if (recIt == recToTracks.end()) continue;
        std::unordered_set<std::string> seenSongs;
        for (const std::size_t idx : recIt->second) {
            const auto &t = tracks[idx];
            if (noLearnPaths.contains(t.path)) continue;
            const std::string &songKey = t.songKey.empty() ? t.path : t.songKey;
            if (seenSongs.contains(songKey)) continue;
            seenSongs.insert(songKey);
            mergePacked(result[t.path], entry);
        }
    }

    // 2. Path-scoped entries (without fileId): direct match to path (unless NoLearn).
    for (const PackedAffinityEntry &entry : m_pathEntries) {
        const std::string_view p = string(entry.key);
        const auto it = pathToTrack.find(std::string(p));
        if (it != pathToTrack.end()) {
            const std::string &targetPath = tracks[it->second].path;
            if (!noLearnPaths.contains(targetPath)) mergePacked(result[targetPath], entry);
            continue;
        }
        const std::string_view canon = string(entry.canonicalRecording);
        if (canon.empty()) continue;
        const auto recIt = recToTracks.find(std::string(canon));
        if (recIt == recToTracks.end()) continue;
        std::unordered_set<std::string> seenSongs;
        for (const std::size_t idx : recIt->second) {
            const auto &t = tracks[idx];
            if (noLearnPaths.contains(t.path)) continue;
            const std::string &songKey = t.songKey.empty() ? t.path : t.songKey;
            if (seenSongs.contains(songKey)) continue;
            seenSongs.insert(songKey);
            mergePacked(result[t.path], entry);
        }
    }

    // 3. Recording-scoped entries: contribute once per distinct song key.
    for (const PackedAffinityEntry &entry : m_recordingEntries) {
        const std::string_view canon = string(entry.key);
        const auto recIt = recToTracks.find(std::string(canon));
        if (recIt == recToTracks.end()) continue;
        std::unordered_set<std::string> seenSongs;
        for (const std::size_t idx : recIt->second) {
            const auto &t = tracks[idx];
            if (noLearnPaths.contains(t.path)) continue;
            const std::string &songKey = t.songKey.empty() ? t.path : t.songKey;
            if (seenSongs.contains(songKey)) continue;
            seenSongs.insert(songKey);
            mergePacked(result[t.path], entry);
        }
    }

    if (delta && !delta->isEmpty()) {
        applyLiveDelta(result, tracks, noLearnPaths, fileToPath, recToTracks, pathToTrack, *delta);
    }
    return result;
}

std::unordered_map<std::string, TrackScorer::Affinity> HistoryAffinitySnapshot::resolveForCatalogue(
    const CatalogueSnapshot &catalogue,
    const std::unordered_map<std::string, std::string> &songKeys,
    const std::unordered_set<std::string> &noLearnPaths,
    const std::map<std::string, std::string, std::less<>> *sameAsAliases,
    const HistoryAffinityDelta *delta) const
{
    std::unordered_map<std::string, TrackScorer::Affinity> result;
    const auto tracks = catalogue.tracks();
    if (tracks.empty()) return result;

    const bool hasDelta = delta != nullptr && !delta->isEmpty();
    if (m_fileEntries.empty() && m_pathEntries.empty() && m_recordingEntries.empty() && !hasDelta) {
        return result;
    }

    // Build reverse SameAs alias expansion (canon -> alias members) only if any
    // SameAs aliases exist in Core (typically empty or a small set).
    std::unordered_map<std::string, std::vector<std::string>> canonToMembers;
    if (sameAsAliases && !sameAsAliases->empty()) {
        canonToMembers.reserve(sameAsAliases->size());
        for (const auto &[member, canon] : *sameAsAliases) {
            canonToMembers[canon].push_back(member);
        }
    }

    const auto isRadioLocal = [](const PackedTrack &tr) noexcept {
        return !(tr.flags & TrackFlagMpd)
            && (tr.flags & TrackFlagSupportedAudio)
            && !(tr.flags & TrackFlagHasScanError)
            && (tr.flags & TrackFlagHasLocalFile)
            && (tr.flags & TrackFlagHasLocalCatalogue);
    };

    const auto forEachRecordingMatch = [&](std::string_view canonRec, const auto &fn) {
        if (canonRec.empty()) return;
        std::vector<std::uint32_t> indices;
        const auto collect = [&](std::string_view key) {
            catalogue.forEachTrackByRecording(key, [&](std::uint32_t idx) {
                if (idx < tracks.size() && isRadioLocal(tracks[idx])) {
                    indices.push_back(idx);
                }
            });
        };
        collect(canonRec);
        if (!canonToMembers.empty()) {
            if (const auto it = canonToMembers.find(std::string(canonRec)); it != canonToMembers.end()) {
                for (const std::string &member : it->second) {
                    collect(member);
                }
            }
        }
        if (indices.empty()) return;
        std::sort(indices.begin(), indices.end());
        indices.erase(std::unique(indices.begin(), indices.end()), indices.end());
        std::unordered_set<std::string> seenPaths;
        std::unordered_set<std::string> seenSongs;
        for (const std::uint32_t idx : indices) {
            const std::string path = catalogue.str(tracks[idx].path);
            if (seenPaths.contains(path) || noLearnPaths.contains(path)) continue;
            seenPaths.insert(path);
            const auto skit = songKeys.find(path);
            const std::string &songKey = (skit != songKeys.end() && !skit->second.empty()) ? skit->second : path;
            if (seenSongs.contains(songKey)) continue;
            seenSongs.insert(songKey);
            fn(path);
        }
    };

    // 1. File-scoped entries: scan catalogue tracks once against sorted m_fileEntries
    //    (zero heap allocations for unplayed tracks) and record matched entry indices
    //    so orphaned file entries fall back by canonical recording.
    if (!m_fileEntries.empty()) {
        std::vector<std::uint8_t> matched(m_fileEntries.size(), 0);
        for (std::size_t i = 0; i < tracks.size(); ++i) {
            const PackedTrack &tr = tracks[i];
            if (!isRadioLocal(tr)) continue;
            if (i > 0 && tr.path == tracks[i - 1].path) continue;
            const std::string_view fid = catalogue.string(tr.fileId);
            if (fid.empty()) continue;
            const std::uint64_t h = xxh64(fid);
            auto it = std::lower_bound(m_fileEntries.begin(), m_fileEntries.end(), h,
                [](const PackedAffinityEntry &e, std::uint64_t target) { return e.keyHash < target; });
            while (it != m_fileEntries.end() && it->keyHash == h) {
                const std::string_view cand = string(it->key);
                if (cand == fid) {
                    matched[static_cast<std::size_t>(it - m_fileEntries.begin())] = 1;
                    const std::string path = catalogue.str(tr.path);
                    if (!noLearnPaths.contains(path)) {
                        mergePacked(result[path], *it);
                    }
                    break;
                }
                if (cand > fid) break;
                ++it;
            }
        }
        for (std::size_t idx = 0; idx < m_fileEntries.size(); ++idx) {
            if (matched[idx]) continue;
            const PackedAffinityEntry &entry = m_fileEntries[idx];
            const std::string_view canon = string(entry.canonicalRecording);
            if (canon.empty()) continue;
            forEachRecordingMatch(canon, [&](const std::string &path) {
                mergePacked(result[path], entry);
            });
        }
    }

    // 2. Path-scoped entries: O(H_path * log N) lookup directly into catalogue pathIndex.
    for (const PackedAffinityEntry &entry : m_pathEntries) {
        const std::string_view p = string(entry.key);
        if (const auto idx = catalogue.findFirstTrackByPath(p);
            idx && *idx < tracks.size() && isRadioLocal(tracks[*idx])) {
            const std::string path = catalogue.str(tracks[*idx].path);
            if (!noLearnPaths.contains(path)) mergePacked(result[path], entry);
            continue;
        }
        const std::string_view canon = string(entry.canonicalRecording);
        if (canon.empty()) continue;
        forEachRecordingMatch(canon, [&](const std::string &path) {
            mergePacked(result[path], entry);
        });
    }

    // 3. Recording-scoped entries: O(H_rec * log N) lookup directly into catalogue recordingIndex.
    for (const PackedAffinityEntry &entry : m_recordingEntries) {
        const std::string_view canon = string(entry.key);
        forEachRecordingMatch(canon, [&](const std::string &path) {
            mergePacked(result[path], entry);
        });
    }

    // 4. Optional live session delta (tiny: only events recorded in-session before next rebuild).
    if (hasDelta) {
        const auto snap = delta->snapshot();
        // Scrub pre-existing snapshot rows suppressed by live forget-behavior
        // cutoffs on matching path or recording keys, matching applyLiveDelta.
        if (!snap.pathCutoffs.empty() || !snap.recordingCutoffs.empty()) {
            const auto lookupRecCut = [&](std::string_view key, HistoryAffinityDelta::LiveCutoff &acc, bool &matched) {
                if (key.empty()) return;
                const std::string k(key);
                if (const auto it = snap.recordingCutoffs.find(k); it != snap.recordingCutoffs.end()) {
                    matched = true;
                    acc.play = std::max(acc.play, it->second.play);
                    acc.imported = std::max(acc.imported, it->second.imported);
                }
                if (sameAsAliases) {
                    if (const auto aliasIt = sameAsAliases->find(key); aliasIt != sameAsAliases->end()) {
                        if (const auto it = snap.recordingCutoffs.find(aliasIt->second);
                            it != snap.recordingCutoffs.end()) {
                            matched = true;
                            acc.play = std::max(acc.play, it->second.play);
                            acc.imported = std::max(acc.imported, it->second.imported);
                        }
                    }
                }
            };
            for (std::size_t i = 0; i < tracks.size(); ++i) {
                const PackedTrack &tr = tracks[i];
                if (!isRadioLocal(tr)) continue;
                const std::string path = catalogue.str(tr.path);
                auto it = result.find(path);
                if (it == result.end()) continue;
                bool forgot = false;
                HistoryAffinityDelta::LiveCutoff cut{};
                if (const auto pit = snap.pathCutoffs.find(path); pit != snap.pathCutoffs.end()) {
                    forgot = true;
                    cut.play = std::max(cut.play, pit->second.play);
                    cut.imported = std::max(cut.imported, pit->second.imported);
                }
                lookupRecCut(catalogue.string(tr.canonicalRecording), cut, forgot);
                lookupRecCut(catalogue.string(tr.observedRecording), cut, forgot);
                lookupRecCut(catalogue.string(tr.recording), cut, forgot);
                if (!forgot) continue;
                if (it->second.lastPlayedAtSecs <= cut.play) {
                    it->second.playEvents = 0;
                    it->second.finished = 0;
                    it->second.skipped = 0;
                    if (cut.imported >= cut.play && it->second.lastPlayedAtSecs <= cut.imported) {
                        it->second.listenCount = 0;
                        it->second.lastPlayedAtSecs = 0;
                    }
                }
                if (it->second.playEvents == 0 && it->second.listenCount == 0 && it->second.baselineMax == 0) {
                    result.erase(it);
                }
            }
        }
        // Map any referenced fileIds to paths in one pass only if needed.
        std::unordered_map<std::string, std::string> deltaFileToPath;
        for (const auto &ev : snap.events) {
            if (!ev.fileId.empty()) deltaFileToPath.emplace(ev.fileId, std::string{});
        }
        if (!deltaFileToPath.empty()) {
            for (std::size_t i = 0; i < tracks.size(); ++i) {
                const PackedTrack &tr = tracks[i];
                if (!isRadioLocal(tr)) continue;
                if (i > 0 && tr.path == tracks[i - 1].path) continue;
                const std::string_view fid = catalogue.string(tr.fileId);
                if (const auto it = deltaFileToPath.find(std::string(fid)); it != deltaFileToPath.end() && it->second.empty()) {
                    it->second = catalogue.str(tr.path);
                }
            }
        }
        const auto applyEv = [](TrackScorer::Affinity &dst, const HistoryAffinityDelta::LiveEvent &ev) {
            if (ev.isPlay) {
                ++dst.playEvents;
                if (ev.finished) ++dst.finished;
                if (ev.earlySkip) ++dst.skipped;
                if (ev.atSecs > dst.lastPlayedAtSecs) dst.lastPlayedAtSecs = ev.atSecs;
            }
            if (ev.listenDelta > 0) {
                dst.listenCount += static_cast<int>(ev.listenDelta);
                if (ev.atSecs > dst.lastPlayedAtSecs) dst.lastPlayedAtSecs = ev.atSecs;
            }
        };
        const auto passesDeltaCutoff = [&](const std::string &candPath, const std::string &canonRec,
                                           std::int64_t atSecs, bool isPlay, bool isImported) -> bool {
            if (!isPlay && !isImported) return true;
            std::int64_t cut = std::numeric_limits<std::int64_t>::min();
            if (const auto it = snap.pathCutoffs.find(candPath); it != snap.pathCutoffs.end()) {
                cut = std::max(cut, isPlay ? it->second.play : it->second.imported);
            }
            if (!canonRec.empty()) {
                if (const auto it = snap.recordingCutoffs.find(canonRec); it != snap.recordingCutoffs.end()) {
                    cut = std::max(cut, isPlay ? it->second.play : it->second.imported);
                }
            }
            return atSecs > cut;
        };
        for (const auto &ev : snap.events) {
            std::string targetPath;
            if (!ev.fileId.empty()) {
                if (const auto it = deltaFileToPath.find(ev.fileId); it != deltaFileToPath.end()) {
                    targetPath = it->second;
                }
            } else if (!ev.path.empty()) {
                if (const auto idx = catalogue.findFirstTrackByPath(ev.path);
                    idx && *idx < tracks.size() && isRadioLocal(tracks[*idx])) {
                    targetPath = catalogue.str(tracks[*idx].path);
                }
            }
            if (!targetPath.empty()) {
                if (!noLearnPaths.contains(targetPath)
                    && passesDeltaCutoff(targetPath, ev.canonicalRecording, ev.atSecs, ev.isPlay, ev.isImported)) {
                    applyEv(result[targetPath], ev);
                }
                continue;
            }
            if (!ev.canonicalRecording.empty()) {
                forEachRecordingMatch(ev.canonicalRecording, [&](const std::string &path) {
                    if (passesDeltaCutoff(path, ev.canonicalRecording, ev.atSecs, ev.isPlay, ev.isImported)) {
                        applyEv(result[path], ev);
                    }
                });
            }
        }
    }

    return result;
}

// ---- Registry & Stamping ---------------------------------------------------

std::string historyAffinityProjectionPath(const HistoryPath &path)
{
    const std::string cacheDir = AppPaths::cacheDir(path.corePath().profilePaths(), true);
    const std::filesystem::path dest = std::filesystem::path(cacheDir)
        / "projections"
        / ("history-affinity-" + path.corePath().generationId().text() + ".idx");
    return dest.string();
}

std::string buildHistoryAffinityStamp(const HistoryPath &historyPath,
                                      const CoreStore &core,
                                      const std::function<bool()> &cancelled)
{
    const std::string histFileStamp = sqliteFileStamp(historyPath.filePath());
    if (histFileStamp.empty()) return {};
    const auto aliasStamp = core.sameAsAliasStamp(cancelled);
    if (!aliasStamp) return {};
    std::string stamp;
    stamp.reserve(histFileStamp.size() + aliasStamp->size() + 64);
    stamp.append("hist1|");
    stamp.append(histFileStamp);
    stamp.append("|sameas=");
    stamp.append(*aliasStamp);
    return stamp;
}

std::shared_ptr<const HistoryAffinitySnapshot> HistoryAffinityRegistry::openCached(const std::string &cachePath,
                                                                                   std::string_view expectedStamp,
                                                                                   OpenOptions options,
                                                                                   OpenFailure *failureOut)
{
    if (cachePath.empty()) {
        if (failureOut) *failureOut = OpenFailure::NotFound;
        return nullptr;
    }
    if (!expectedStamp.empty() && !options.verifyPayloadChecksum && !options.forceRejectFilesystem) {
        auto &st = registryState();
        std::scoped_lock lock(st.mutex);
        if (const auto it = st.entries.find(cachePath); it != st.entries.end() && it->second.snapshot) {
            if (it->second.snapshot->stamp() == expectedStamp) {
                if (failureOut) *failureOut = OpenFailure::None;
                return it->second.snapshot;
            }
        }
    }

    auto opened = HistoryAffinitySnapshot::open(cachePath, expectedStamp, options, failureOut);
    if (opened && !expectedStamp.empty()) {
        auto &st = registryState();
        std::scoped_lock lock(st.mutex);
        auto &entry = st.entries[cachePath];
        entry.snapshot = opened;
        if (!entry.delta) entry.delta = std::make_shared<HistoryAffinityDelta>();
    }
    return opened;
}

void HistoryAffinityRegistry::publishCached(const std::string &cachePath,
                                            std::shared_ptr<const HistoryAffinitySnapshot> snapshot,
                                            std::optional<std::uint64_t> clearDeltaIfVersion)
{
    if (cachePath.empty()) return;
    auto &st = registryState();
    std::scoped_lock lock(st.mutex);
    auto &entry = st.entries[cachePath];
    entry.snapshot = std::move(snapshot);
    if (!entry.delta) entry.delta = std::make_shared<HistoryAffinityDelta>();
    else if (clearDeltaIfVersion) entry.delta->clearIfVersion(*clearDeltaIfVersion);
    else entry.delta->clear();
}

void HistoryAffinityRegistry::invalidate(const std::string &cachePath)
{
    if (cachePath.empty()) return;
    auto &st = registryState();
    std::scoped_lock lock(st.mutex);
    if (const auto it = st.entries.find(cachePath); it != st.entries.end()) {
        it->second.snapshot.reset();
        if (it->second.delta) it->second.delta->clear();
    }
}

std::shared_ptr<HistoryAffinityDelta> HistoryAffinityRegistry::deltaFor(const std::string &cachePath)
{
    auto &st = registryState();
    std::scoped_lock lock(st.mutex);
    auto &entry = st.entries[cachePath];
    if (!entry.delta) entry.delta = std::make_shared<HistoryAffinityDelta>();
    return entry.delta;
}

// ---- Compiler --------------------------------------------------------------

HistoryAffinityCompileResult compileHistoryAffinityProjection(
    const HistoryPath &historyPath,
    const CoreStore &core,
    const std::unordered_map<std::string, std::string> *pathToFileId,
    const std::function<bool()> &cancelled,
    bool writeProjectionFile)
{
    const auto isCancelled = [&cancelled] { return cancelled && cancelled(); };
    HistoryAffinityCompileResult out;
    const std::string destPath = historyAffinityProjectionPath(historyPath);
    const std::uint64_t deltaVersionBefore = HistoryAffinityRegistry::deltaFor(destPath)->version();

    const auto aliasMapRes = core.allRecordingAliases(cancelled);
    if (!aliasMapRes) {
        out.error = aliasMapRes.error().detail;
        return out;
    }
    const auto aliasStampRes = core.sameAsAliasStamp(cancelled);
    if (!aliasStampRes) {
        out.error = aliasStampRes.error().detail;
        return out;
    }
    const auto coreInstall = core.installation();
    if (!coreInstall) {
        out.error = coreInstall.error().detail;
        return out;
    }

    auto historyOpt = std::optional<HistoryStore>{};
    {
        auto opened = HistoryStore::open(historyPath);
        if (!opened) {
            out.error = opened.error().detail;
            return out;
        }
        historyOpt.emplace(std::move(*opened));
    }
    auto &history = *historyOpt;
    const auto histInstall = history.installation();
    if (!histInstall) {
        out.error = histInstall.error().detail;
        return out;
    }

    const std::string histFileStamp = sqliteFileStamp(historyPath.filePath());
    if (!histFileStamp.empty()) {
        out.stamp = "hist1|" + histFileStamp + "|sameas=" + *aliasStampRes;
    }

    const auto canonicalOf = [&aliasMapRes](std::string_view rec) -> std::string {
        if (rec.empty()) return {};
        const auto it = aliasMapRes->find(rec);
        return it != aliasMapRes->end() ? it->second : std::string(rec);
    };

    // 1. Collect all forget-behavior/1 cutoffs first so plays & listens filter
    //    accurately in a single pass.
    struct Cutoff {
        std::int64_t play = std::numeric_limits<std::int64_t>::min();
        std::int64_t imported = std::numeric_limits<std::int64_t>::min();
    };
    std::unordered_map<std::string, Cutoff> byPathCutoff;
    std::unordered_map<std::string, Cutoff> byFileCutoff;
    std::unordered_map<std::string, Cutoff> byRecordingCutoff;

    const auto forgotRes = RadioHistory::visitRuntime(history, "org.muzaiten.forget-behavior/1",
        [&](const muzaiten::native::Json &body) {
            const std::int64_t ts = muzaiten::native::getInt64(body, "occurred_at", 0);
            const bool imported = muzaiten::native::getBool(body, "include_imported", false);
            const auto bump = [&](Cutoff &c) {
                c.play = std::max(c.play, ts);
                if (imported) c.imported = std::max(c.imported, ts);
            };
            if (const auto *paths = muzaiten::native::getArray(body, "paths")) {
                for (const auto &pv : *paths) {
                    if (!pv.is_string()) continue;
                    const std::string p = pv.get<std::string>();
                    if (!p.empty()) bump(byPathCutoff[p]);
                }
            }
            for (const char *field : {"recording", "observed_recording"}) {
                const std::string r = canonicalOf(muzaiten::native::getString(body, field));
                if (!r.empty()) bump(byRecordingCutoff[r]);
            }
        });
    if (!forgotRes) {
        out.error = forgotRes.error().detail;
        return out;
    }
    if (isCancelled()) return out;

    // Resolve any path-scoped forget cutoffs to their managed fileId (typically
    // 0-10 paths) so fileId-keyed native listens obey path-only forgets too.
    for (const auto &[forgottenPath, cutoff] : byPathCutoff) {
        if (pathToFileId) {
            if (const auto it = pathToFileId->find(forgottenPath); it != pathToFileId->end() && !it->second.empty()) {
                auto &fc = byFileCutoff[it->second];
                fc.play = std::max(fc.play, cutoff.play);
                fc.imported = std::max(fc.imported, cutoff.imported);
                continue;
            }
        }
        (void)core.visitLocalCatalogueFile(forgottenPath, std::nullopt,
            [&](const LocalDirectoryFile &f, const std::vector<LocalCatalogueFile::Membership> &) {
                if (!f.id.empty()) {
                    auto &fc = byFileCutoff[std::string(f.id)];
                    fc.play = std::max(fc.play, cutoff.play);
                    fc.imported = std::max(fc.imported, cutoff.imported);
                }
            });
    }

    std::unordered_map<std::string, AffinityAccum> byRecording;
    std::unordered_map<std::string, AffinityAccum> byFile;
    std::unordered_map<std::string, AffinityAccum> byPath;

    const auto passesCutoff = [&](std::string_view path, std::string_view fileId,
                                  std::string_view canonRec, std::int64_t atSecs,
                                  bool isPlay, bool isImported) -> bool {
        if (!isPlay && !isImported) return true;
        std::int64_t cut = std::numeric_limits<std::int64_t>::min();
        if (!path.empty()) {
            if (const auto it = byPathCutoff.find(std::string(path)); it != byPathCutoff.end()) {
                cut = std::max(cut, isPlay ? it->second.play : it->second.imported);
            }
        }
        if (!fileId.empty()) {
            if (const auto it = byFileCutoff.find(std::string(fileId)); it != byFileCutoff.end()) {
                cut = std::max(cut, isPlay ? it->second.play : it->second.imported);
            }
        }
        if (!canonRec.empty()) {
            if (const auto it = byRecordingCutoff.find(std::string(canonRec)); it != byRecordingCutoff.end()) {
                cut = std::max(cut, isPlay ? it->second.play : it->second.imported);
            }
        }
        return atSecs > cut;
    };

    const auto selectBucket = [&](std::string_view path, std::string_view fileId,
                                  const std::string &canonRec) -> AffinityAccum * {
        if (!fileId.empty()) {
            auto &acc = byFile[std::string(fileId)];
            if (acc.canonicalRecording.empty() && !canonRec.empty()) acc.canonicalRecording = canonRec;
            return &acc;
        }
        if (!path.empty()) {
            auto &acc = byPath[std::string(path)];
            if (acc.canonicalRecording.empty() && !canonRec.empty()) acc.canonicalRecording = canonRec;
            return &acc;
        }
        if (!canonRec.empty()) {
            return &byRecording[canonRec];
        }
        return nullptr;
    };

    // 2. Native & bridged play-event/1 rows.
    const auto playsRes = RadioHistory::visitPlays(history, [&](const RadioHistory::Play &ev) {
        const std::string canon = canonicalOf(ev.recording);
        if (!passesCutoff(ev.path, ev.file, canon, ev.started, /*isPlay=*/true, /*isImported=*/false)) return;
        if (AffinityAccum *acc = selectBucket(ev.path, ev.file, canon)) {
            ++acc->playEvents;
            if (ev.outcome == "finished") ++acc->finished;
            if (WeightLearnerData::isEarlySkip(ev.outcome, ev.playedMs, ev.durationMs)) ++acc->skipped;
            if (ev.started > 0) {
                acc->lastPlayedAtSecs = std::max<std::int64_t>(acc->lastPlayedAtSecs, ev.started);
            }
        }
    });
    if (!playsRes) {
        out.error = playsRes.error().detail;
        return out;
    }
    if (isCancelled()) return out;

    // 3. All native, imported, and bridge history_listen rows (zero CBOR decode
    //    on native/imported rows; updates lastPlayedAtSecs for Rediscovery/recency!).
    const auto listensRes = history.visitRadioListenSummaries([&](const HistoryStore::RadioListenSummary &l) {
        const bool isImported = l.lineage == "imported";
        const std::string canon = canonicalOf(l.recordingId);
        if (!passesCutoff({}, l.fileId, canon, l.atSecs, /*isPlay=*/false, isImported)) return;
        if (AffinityAccum *acc = selectBucket({}, l.fileId, canon)) {
            ++acc->listenCount;
            if (l.atSecs > 0) acc->lastPlayedAtSecs = std::max(acc->lastPlayedAtSecs, l.atSecs);
        }
    }, cancelled);
    if (!listensRes) {
        out.error = listensRes.error().detail;
        return out;
    }
    if (isCancelled()) return out;

    // 4. aggregate-count/1 baseline rows (max across services).
    const auto baseRes = history.visitRadioEvidence("aggregate-count/1", [&](const Value &evidence) {
        const auto *value = member(evidence, "value");
        if (!value) return;
        std::string rec(textMember(*value, "recording"));
        const std::string_view subject = textMember(evidence, "subject");
        if (rec.empty() && subject.starts_with("recording_")) rec.assign(subject);
        const std::string canon = canonicalOf(rec);
        const auto count = static_cast<std::uint32_t>(
            std::clamp<std::int64_t>(cborNumber(member(*value, "count")), 0, std::numeric_limits<int>::max()));
        const auto *source = member(*value, "source");
        const std::string_view fid = source ? textMember(*source, "file") : std::string_view{};
        if (AffinityAccum *acc = selectBucket({}, fid, canon)) {
            acc->baselineMax = std::max(acc->baselineMax, count);
        }
    });
    if (!baseRes) {
        out.error = baseRes.error().detail;
        return out;
    }
    if (isCancelled()) return out;

    // Close history.sqlite promptly before packing & writing mmap projection.
    historyOpt.reset();

    if (writeProjectionFile && !out.stamp.empty() && isPathMmapSafe(destPath)) {
        HistStringPool strings;
        const auto packMap = [&](const std::unordered_map<std::string, AffinityAccum> &src,
                                 bool includeCanonical) {
            std::vector<PackedAffinityEntry> entries;
            entries.reserve(src.size());
            for (const auto &[k, acc] : src) {
                if (acc.playEvents == 0 && acc.listenCount == 0 && acc.baselineMax == 0) continue;
                PackedAffinityEntry e;
                e.keyHash = xxh64(k);
                e.key = strings.intern(k);
                if (includeCanonical) e.canonicalRecording = strings.intern(acc.canonicalRecording);
                e.listenCount = acc.listenCount;
                e.finished = acc.finished;
                e.skipped = acc.skipped;
                e.playEvents = acc.playEvents;
                e.baselineMax = acc.baselineMax;
                e.lastPlayedAtSecs = acc.lastPlayedAtSecs;
                entries.push_back(e);
            }
            std::sort(entries.begin(), entries.end(), [&](const PackedAffinityEntry &a, const PackedAffinityEntry &b) {
                if (a.keyHash != b.keyHash) return a.keyHash < b.keyHash;
                return strings.view(a.key) < strings.view(b.key);
            });
            return entries;
        };

        auto recEntries = packMap(byRecording, false);
        auto fileEntries = packMap(byFile, true);
        auto pathEntries = packMap(byPath, true);

        std::vector<PackedForgetCutoff> cutoffs;
        cutoffs.reserve(byPathCutoff.size() + byRecordingCutoff.size());
        for (const auto &[k, c] : byPathCutoff) {
            cutoffs.push_back({xxh64(k), strings.intern(k), static_cast<std::uint32_t>(ForgetCutoffKind::Path), 0, c.play, c.imported});
        }
        for (const auto &[k, c] : byRecordingCutoff) {
            cutoffs.push_back({xxh64(k), strings.intern(k), static_cast<std::uint32_t>(ForgetCutoffKind::Recording), 0, c.play, c.imported});
        }
        std::sort(cutoffs.begin(), cutoffs.end(), [&](const PackedForgetCutoff &a, const PackedForgetCutoff &b) {
            if (a.kind != b.kind) return a.kind < b.kind;
            if (a.keyHash != b.keyHash) return a.keyHash < b.keyHash;
            return strings.view(a.key) < strings.view(b.key);
        });

        PackedHistoryAffinityMeta meta{};
        meta.historyFrontier = histInstall->frontier;
        meta.coreFrontier = coreInstall->frontier;
        meta.historyGeneration = strings.intern(histInstall->localGeneration);
        meta.coreSameAsStamp = strings.intern(*aliasStampRes);

        if (!strings.overflowed() && !isCancelled()) {
            const std::array<PackedHistoryAffinityMeta, 1> metaArr = {meta};
            const std::array<SectionSpec, 6> sections = {{
                {HistSecMeta, 8, std::as_bytes(std::span(metaArr))},
                {HistSecStrings, 8, asBytes(strings.bytes())},
                {HistSecRecordingEntries, 8, asBytes(recEntries)},
                {HistSecFileEntries, 8, asBytes(fileEntries)},
                {HistSecPathEntries, 8, asBytes(pathEntries)},
                {HistSecCutoffs, 8, asBytes(cutoffs)},
            }};
            if (writeMappedProjection(destPath, kHistoryAffinityMagic, kHistoryAffinityFormatVersion,
                                      out.stamp, sections)) {
                auto mapped = HistoryAffinitySnapshot::open(destPath, out.stamp);
                if (mapped) {
                    HistoryAffinityRegistry::publishCached(destPath, mapped, deltaVersionBefore);
                    out.snapshot = std::move(mapped);
                    out.ok = true;
                    AllocatorTuning::reclaimUnusedMemory();
                    return out;
                }
            }
        }
    }

    if (isCancelled()) return out;
    auto fb = std::make_shared<HistoryAffinityCompileResult::FallbackData>();
    const auto fold = [](const std::unordered_map<std::string, AffinityAccum> &src, const auto &emplace) {
        for (const auto &[k, acc] : src) {
            if (acc.playEvents == 0 && acc.listenCount == 0 && acc.baselineMax == 0) continue;
            TrackScorer::Affinity aff;
            acc.mergeInto(aff);
            emplace(k, aff, acc.canonicalRecording);
        }
    };
    fold(byRecording, [&](const auto &k, const auto &aff, const auto &) { fb->byRecording.emplace(k, aff); });
    fold(byFile, [&](const auto &k, const auto &aff, const auto &canon) {
        fb->byFile.emplace(k, HistoryAffinityCompileResult::FallbackData::Scoped{aff, canon});
    });
    fold(byPath, [&](const auto &k, const auto &aff, const auto &canon) {
        fb->byPath.emplace(k, HistoryAffinityCompileResult::FallbackData::Scoped{aff, canon});
    });
    out.fallback = std::move(fb);
    out.ok = true;
    AllocatorTuning::reclaimUnusedMemory();
    return out;
}

HistoryAffinityCompileResult openOrCompileHistoryAffinity(
    const HistoryPath &historyPath,
    const CoreStore &core,
    const std::unordered_map<std::string, std::string> *pathToFileId,
    const std::function<bool()> &cancelled)
{
    HistoryAffinityCompileResult out;
    const std::string destPath = historyAffinityProjectionPath(historyPath);
    out.stamp = buildHistoryAffinityStamp(historyPath, core, cancelled);
    if (!out.stamp.empty()) {
        auto cached = HistoryAffinityRegistry::openCached(destPath, out.stamp);
        if (cached) {
            out.snapshot = std::move(cached);
            out.ok = true;
            out.fromCache = true;
            return out;
        }
    }
    return compileHistoryAffinityProjection(historyPath, core, pathToFileId, cancelled, /*writeProjectionFile=*/true);
}

std::unordered_map<std::string, TrackScorer::Affinity> resolveHistoryAffinityFallback(
    const HistoryAffinityCompileResult::FallbackData &fallback,
    std::span<const AffinityTrackTarget> tracks,
    const std::unordered_set<std::string> &noLearnPaths,
    const HistoryAffinityDelta *delta)
{
    std::unordered_map<std::string, TrackScorer::Affinity> result;
    if (tracks.empty()) return result;

    std::unordered_map<std::string, std::string> fileToPath;
    std::unordered_map<std::string, std::size_t> pathToTrack;
    std::unordered_map<std::string, std::vector<std::size_t>> recToTracks;
    fileToPath.reserve(tracks.size());
    pathToTrack.reserve(tracks.size());
    recToTracks.reserve(tracks.size());

    for (std::size_t i = 0; i < tracks.size(); ++i) {
        const auto &t = tracks[i];
        pathToTrack.emplace(t.path, i);
        if (!t.fileId.empty()) fileToPath.emplace(t.fileId, t.path);
        if (!t.observedCanonicalRecording.empty()) recToTracks[t.observedCanonicalRecording].push_back(i);
        if (!t.canonicalRecording.empty() && t.canonicalRecording != t.observedCanonicalRecording) {
            recToTracks[t.canonicalRecording].push_back(i);
        }
    }

    const auto contributeByRecording = [&](const std::string &canon, const TrackScorer::Affinity &aff) {
        if (canon.empty()) return;
        const auto recIt = recToTracks.find(canon);
        if (recIt == recToTracks.end()) return;
        std::unordered_set<std::string> seenSongs;
        for (const std::size_t idx : recIt->second) {
            const auto &t = tracks[idx];
            if (noLearnPaths.contains(t.path)) continue;
            const std::string &songKey = t.songKey.empty() ? t.path : t.songKey;
            if (!seenSongs.insert(songKey).second) continue;
            mergeAffinity(result[t.path], aff);
        }
    };

    // A file or path that has left the library still counts for its recording.
    // Each recording is handed to its songs once, however many files it had.
    std::unordered_map<std::string, TrackScorer::Affinity> unmatched;
    for (const auto &[fid, entry] : fallback.byFile) {
        if (const auto it = fileToPath.find(fid); it != fileToPath.end()) {
            if (!noLearnPaths.contains(it->second)) mergeAffinity(result[it->second], entry.affinity);
            continue;
        }
        mergeAffinity(unmatched[entry.canonicalRecording], entry.affinity);
    }
    for (const auto &[p, entry] : fallback.byPath) {
        if (const auto it = pathToTrack.find(p); it != pathToTrack.end()) {
            const std::string &targetPath = tracks[it->second].path;
            if (!noLearnPaths.contains(targetPath)) mergeAffinity(result[targetPath], entry.affinity);
            continue;
        }
        mergeAffinity(unmatched[entry.canonicalRecording], entry.affinity);
    }
    for (const auto &[canon, aff] : fallback.byRecording) mergeAffinity(unmatched[canon], aff);
    for (const auto &[canon, aff] : unmatched) contributeByRecording(canon, aff);

    if (delta && !delta->isEmpty()) {
        applyLiveDelta(result, tracks, noLearnPaths, fileToPath, recToTracks, pathToTrack, *delta);
    }
    return result;
}

} // namespace muzaiten::projections

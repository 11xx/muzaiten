#pragma once

#include "domain/CoreStore.h"
#include "domain/HistoryStore.h"
#include "projections/MappedProjection.h"
#include "reco/TrackScorer.h"

#include <array>
#include <atomic>
#include <cstdint>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <shared_mutex>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace muzaiten::projections {

class CatalogueSnapshot;

inline constexpr std::array<char, 8> kHistoryAffinityMagic = {'M', 'Z', 'T', 'H', 'I', 'S', 'T', '\0'};
inline constexpr std::uint32_t kHistoryAffinityFormatVersion = 1;

enum HistoryAffinitySectionId : std::uint32_t {
    HistSecMeta = 1,
    HistSecStrings = 2,
    HistSecRecordingEntries = 3,
    HistSecFileEntries = 4,
    HistSecPathEntries = 5,
    HistSecCutoffs = 6,
};

struct HistStringRef {
    std::uint32_t off = 0;
    std::uint32_t len = 0;

    bool empty() const noexcept { return len == 0; }
    bool operator==(const HistStringRef &) const noexcept = default;
};
static_assert(std::is_trivially_copyable_v<HistStringRef> && sizeof(HistStringRef) == 8);

struct PackedHistoryAffinityMeta {
    std::uint64_t historyFrontier = 0;
    std::uint64_t coreFrontier = 0;
    HistStringRef historyGeneration;
    HistStringRef coreSameAsStamp;
};
static_assert(std::is_trivially_copyable_v<PackedHistoryAffinityMeta>);

struct PackedAffinityEntry {
    std::uint64_t keyHash = 0;
    HistStringRef key;
    HistStringRef canonicalRecording; // for file/path-scoped rows; empty for recording-only rows
    std::uint32_t listenCount = 0;
    std::uint32_t finished = 0;
    std::uint32_t skipped = 0;
    std::uint32_t playEvents = 0;
    std::uint32_t baselineMax = 0;
    std::uint32_t _pad = 0;
    std::int64_t lastPlayedAtSecs = 0;
};
static_assert(std::is_trivially_copyable_v<PackedAffinityEntry> && sizeof(PackedAffinityEntry) == 56);

enum class ForgetCutoffKind : std::uint32_t {
    Path = 1,
    Recording = 2,
};

struct PackedForgetCutoff {
    std::uint64_t keyHash = 0;
    HistStringRef key;
    std::uint32_t kind = 0;
    std::uint32_t _pad = 0;
    std::int64_t playCutoff = std::numeric_limits<std::int64_t>::min();
    std::int64_t importedCutoff = std::numeric_limits<std::int64_t>::min();
};
static_assert(std::is_trivially_copyable_v<PackedForgetCutoff> && sizeof(PackedForgetCutoff) == 40);

// Descriptor for one library track passed to HistoryAffinitySnapshot::resolveForLibrary().
struct AffinityTrackTarget {
    std::string path;
    std::string fileId;
    std::string canonicalRecording;
    std::string observedCanonicalRecording;
    std::string songKey;
};

// Lightweight thread-safe live overlay recording session plays, skips, listens,
// and forget-behavior events before the next background projection rebuild.
class HistoryAffinityDelta final {
public:
    struct LiveEvent {
        std::string path;
        std::string fileId;
        std::string canonicalRecording;
        std::int64_t atSecs = 0;
        bool isPlay = false;
        bool isImported = false;
        bool finished = false;
        bool earlySkip = false;
        std::uint32_t listenDelta = 0;
    };

    struct LiveCutoff {
        std::int64_t play = std::numeric_limits<std::int64_t>::min();
        std::int64_t imported = std::numeric_limits<std::int64_t>::min();
    };

    void recordPlay(std::string_view pathUtf8, std::string_view fileIdUtf8,
                    std::string_view canonicalRecordingUtf8, std::int64_t startedAtSecs,
                    bool finished, bool earlySkip);
    void recordListen(std::string_view fileIdUtf8, std::string_view canonicalRecordingUtf8,
                      std::int64_t atSecs, bool isImported);
    void recordForget(std::span<const std::string> pathsUtf8,
                      std::span<const std::string> canonicalRecordingsUtf8,
                      std::int64_t occurredAtSecs, bool includeImported);
    void clear();
    bool clearIfVersion(std::uint64_t expectedVersion);

    bool isEmpty() const noexcept { return m_empty.load(std::memory_order_acquire); }
    std::uint64_t version() const noexcept { return m_version.load(std::memory_order_acquire); }

    struct SnapshotCopy {
        std::vector<LiveEvent> events;
        std::unordered_map<std::string, LiveCutoff> pathCutoffs;
        std::unordered_map<std::string, LiveCutoff> recordingCutoffs;
    };
    SnapshotCopy snapshot() const;

private:
    mutable std::shared_mutex m_mutex;
    std::vector<LiveEvent> m_events;
    std::unordered_map<std::string, LiveCutoff> m_pathCutoffs;
    std::unordered_map<std::string, LiveCutoff> m_recordingCutoffs;
    std::atomic<bool> m_empty{true};
    std::atomic<std::uint64_t> m_version{0};
};

// Zero-copy read-only snapshot over history-affinity.idx.
class HistoryAffinitySnapshot final {
public:
    static std::shared_ptr<const HistoryAffinitySnapshot> open(const std::string &path,
                                                               std::string_view expectedStamp = {},
                                                               OpenOptions options = {},
                                                               OpenFailure *failureOut = nullptr);

    std::string_view stamp() const noexcept { return m_snapshot->stamp(); }
    std::size_t totalBytes() const noexcept { return m_snapshot->totalBytes(); }
    const PackedHistoryAffinityMeta &meta() const noexcept { return m_meta; }

    std::string_view string(HistStringRef ref) const noexcept;
    std::span<const PackedAffinityEntry> recordingEntries() const noexcept { return m_recordingEntries; }
    std::span<const PackedAffinityEntry> fileEntries() const noexcept { return m_fileEntries; }
    std::span<const PackedAffinityEntry> pathEntries() const noexcept { return m_pathEntries; }
    std::span<const PackedForgetCutoff> cutoffs() const noexcept { return m_cutoffs; }

    std::optional<PackedAffinityEntry> findRecording(std::string_view canonicalRecordingUtf8) const noexcept;
    std::optional<PackedAffinityEntry> findFile(std::string_view fileIdUtf8) const noexcept;
    std::optional<PackedAffinityEntry> findPath(std::string_view pathUtf8) const noexcept;
    std::optional<PackedForgetCutoff> findCutoff(ForgetCutoffKind kind, std::string_view keyUtf8) const noexcept;

    // Resolves per-path TrackScorer::Affinity across library tracks, applying
    // file/path/recording provenance rules, NoLearn exclusions, forget-behavior
    // cutoffs, and any live HistoryAffinityDelta events.
    std::unordered_map<std::string, TrackScorer::Affinity> resolveForLibrary(
        std::span<const AffinityTrackTarget> tracks,
        const std::unordered_set<std::string> &noLearnPaths,
        const HistoryAffinityDelta *delta = nullptr) const;

    // Zero-materialization resolver directly over a mapped CatalogueSnapshot.
    // Avoids building full library map structures when resolving affinities for
    // Radio start.
    std::unordered_map<std::string, TrackScorer::Affinity> resolveForCatalogue(
        const CatalogueSnapshot &catalogue,
        const std::unordered_map<std::string, std::string> &songKeys,
        const std::unordered_set<std::string> &noLearnPaths,
        const std::map<std::string, std::string, std::less<>> *sameAsAliases = nullptr,
        const HistoryAffinityDelta *delta = nullptr) const;

private:
    HistoryAffinitySnapshot() = default;

    std::shared_ptr<const MappedSnapshot> m_snapshot;
    PackedHistoryAffinityMeta m_meta{};
    std::span<const char> m_strings;
    std::span<const PackedAffinityEntry> m_recordingEntries;
    std::span<const PackedAffinityEntry> m_fileEntries;
    std::span<const PackedAffinityEntry> m_pathEntries;
    std::span<const PackedForgetCutoff> m_cutoffs;
};

// Resolves <cacheDir>/projections/history-affinity-<gen>.idx for a HistoryPath.
std::string historyAffinityProjectionPath(const domain::HistoryPath &path);

// Computes a fast (<25 us) freshness stamp without opening history.sqlite.
std::string buildHistoryAffinityStamp(const domain::HistoryPath &historyPath,
                                      const domain::CoreStore &core,
                                      const std::function<bool()> &cancelled = {});

// Process-wide shared cache of open HistoryAffinitySnapshot instances + live
// HistoryAffinityDelta overlays keyed by projection path.
class HistoryAffinityRegistry final {
public:
    static std::shared_ptr<const HistoryAffinitySnapshot> openCached(const std::string &cachePath,
                                                                     std::string_view expectedStamp,
                                                                     OpenOptions options = {},
                                                                     OpenFailure *failureOut = nullptr);
    static void publishCached(const std::string &cachePath,
                              std::shared_ptr<const HistoryAffinitySnapshot> snapshot,
                              std::optional<std::uint64_t> clearDeltaIfVersion = std::nullopt);
    static void invalidate(const std::string &cachePath);
    static std::shared_ptr<HistoryAffinityDelta> deltaFor(const std::string &cachePath);
};

struct HistoryAffinityCompileResult {
    bool ok = false;
    bool fromCache = false;
    std::string stamp;
    std::string error;
    std::shared_ptr<const HistoryAffinitySnapshot> snapshot;
    // Fallback in-memory resolution tables when mmap is unavailable/disabled.
    struct FallbackData {
        struct Scoped {
            TrackScorer::Affinity affinity;
            std::string canonicalRecording;
        };
        std::unordered_map<std::string, TrackScorer::Affinity> byRecording;
        std::unordered_map<std::string, Scoped> byFile;
        std::unordered_map<std::string, Scoped> byPath;
    };
    std::shared_ptr<FallbackData> fallback;
};

// Compiles history-affinity.idx in a single bulk pass over HistoryStore + Core
// SameAs aliases (using HistoryStore::visitRadioListenSummaries without CBOR
// decode of native/imported listen records), atomically publishes it, and maps
// it back. Falls back to FallbackData when mmap is disabled or non-local.
HistoryAffinityCompileResult compileHistoryAffinityProjection(
    const domain::HistoryPath &historyPath,
    const domain::CoreStore &core,
    const std::unordered_map<std::string, std::string> *pathToFileId = nullptr,
    const std::function<bool()> &cancelled = {},
    bool writeProjectionFile = true);

// Fast path: returns cached/mapped HistoryAffinitySnapshot if fresh (without
// opening history.sqlite!), otherwise compiles and publishes it.
HistoryAffinityCompileResult openOrCompileHistoryAffinity(
    const domain::HistoryPath &historyPath,
    const domain::CoreStore &core,
    const std::unordered_map<std::string, std::string> *pathToFileId = nullptr,
    const std::function<bool()> &cancelled = {});

// Fallback resolver matching HistoryAffinitySnapshot::resolveForLibrary when
// mmap is unavailable/disabled.
std::unordered_map<std::string, TrackScorer::Affinity> resolveHistoryAffinityFallback(
    const HistoryAffinityCompileResult::FallbackData &fallback,
    std::span<const AffinityTrackTarget> tracks,
    const std::unordered_set<std::string> &noLearnPaths,
    const HistoryAffinityDelta *delta = nullptr);

} // namespace muzaiten::projections

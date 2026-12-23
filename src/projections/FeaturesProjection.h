#pragma once

#include "features/FeatureStore.h"
#include "projections/MappedProjection.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace muzaiten::projections {

// IEEE-754 binary16 helpers for compact mapped CLAP embeddings.
std::uint16_t floatToHalf(float value) noexcept;
float halfToFloat(std::uint16_t bits) noexcept;
float dotHalfWithFloat(const std::uint16_t *halfVec, const float *floatVec, std::size_t dim) noexcept;

// Packed CSR neighbor edge: 8 bytes per edge (vs ~150 bytes in SQLite).
struct PackedNeighbor {
    std::uint32_t neighborGroupIdx = 0;
    float sim = 0.0F;

    double cosine() const noexcept { return static_cast<double>(sim); }
};
static_assert(sizeof(PackedNeighbor) == 8);

// Read-only memory-mapped projection of features.sqlite (`features.idx`).
// Exposes zero-copy access to DSP scalars, L2-normalized float16 CLAP
// embeddings, CSR neighbor graph, and sorted path/version/content_key tables.
class FeaturesProjection final {
public:
    static constexpr std::array<char, 8> kMagic = {'M', 'Z', 'T', 'F', 'E', 'A', 'T', '\0'};
    static constexpr std::uint32_t kFormatVersion = 1;

    struct PathMatch {
        std::uint32_t groupIdx = 0;
        std::int64_t groupId = -1;
        std::string_view fileVersion;
        std::string_view contentKey;
    };

    struct RankedGroup {
        std::int64_t groupId = -1;
        std::uint32_t groupIdx = 0;
        float score = 0.0F;
    };

    static std::string defaultIndexPath(const std::string &featuresDbPath, const std::string &cacheDir = {});
    static std::string computeStamp(const std::string &featuresDbPath, bool qualifiedMode);

    // Compiles features.sqlite into an atomically published features.idx file.
    // Fails cleanly without replacing the existing index if features.sqlite
    // changes concurrently during compilation.
    static bool build(const std::string &featuresDbPath,
                      const std::string &indexPath,
                      bool qualifiedMode,
                      std::string *errorOut = nullptr);

    // Opens and validates features.idx against featuresDbPath's current stamp.
    // Returns nullptr when missing, stale, corrupt, or on a non-local FS.
    static std::shared_ptr<const FeaturesProjection> open(const std::string &featuresDbPath,
                                                          const std::string &indexPath,
                                                          bool qualifiedMode,
                                                          const OpenOptions &options = {},
                                                          OpenFailure *failureOut = nullptr);

    // Convenience: tries open(), builds on miss/stale, then re-opens.
    static std::shared_ptr<const FeaturesProjection> openOrBuild(const std::string &featuresDbPath,
                                                                 const std::string &indexPath,
                                                                 bool qualifiedMode,
                                                                 std::string *errorOut = nullptr);

    int schemaVersion() const noexcept { return m_schemaVersion; }
    bool qualified() const noexcept { return m_qualified; }
    FeatureStore::SemanticGeneration activeGeneration() const;
    std::size_t groupCount() const noexcept { return m_groupIds.size(); }
    std::size_t pathCount() const noexcept { return m_pathEntries.size(); }
    std::size_t embeddingCount() const noexcept { return m_embRowToGroupIdx.size(); }
    int vectorDimension() const noexcept { return m_vectorDim; }
    int neighborTopK() const noexcept { return m_neighborTopK; }
    std::size_t neighborEdgeCount() const noexcept { return m_neighborEdges.size(); }
    bool hasContentKeys() const noexcept { return !m_contentKeys.empty(); }

    std::optional<std::uint32_t> groupIndex(std::int64_t groupId) const noexcept;
    std::int64_t groupIdAt(std::uint32_t groupIdx) const noexcept { return m_groupIds[groupIdx]; }
    std::span<const std::int64_t> groupIds() const noexcept { return m_groupIds; }

    FeatureStore::Scalars scalarsForGroup(std::int64_t groupId) const noexcept;
    FeatureStore::Scalars scalarsForGroupIdx(std::uint32_t groupIdx) const noexcept;

    bool hasEmbeddingForGroupIdx(std::uint32_t groupIdx) const noexcept;
    std::vector<float> embeddingForGroup(std::int64_t groupId) const;
    std::vector<float> embeddingForGroupIdx(std::uint32_t groupIdx) const;

    std::span<const PackedNeighbor> rawNeighborsForGroupIdx(std::uint32_t groupIdx) const noexcept;
    std::vector<std::pair<std::int64_t, double>> neighborsOfGroup(std::int64_t groupId, int limit) const;

    std::optional<PathMatch> findPath(std::string_view utf8Path) const noexcept;
    std::vector<std::int64_t> groupsForContentKey(std::string_view contentKey) const;
    std::vector<std::string> pathsInGroup(std::int64_t groupId) const;
    std::span<const std::uint32_t> pathIndicesInGroupIdx(std::uint32_t groupIdx) const noexcept;
    std::string_view pathAt(std::uint32_t pathEntryIdx) const noexcept;

    // Linear scan over dense float16 embeddings against queryVector (automatically
    // L2-normalized), returning top `limit` groups by cosine similarity.
    // Optional `acceptGroup` predicate lets callers restrict to selected groups.
    std::vector<RankedGroup> rankQuery(std::span<const float> queryVector,
                                       int limit,
                                       const std::function<bool(std::int64_t)> &acceptGroup = {}) const;

    const std::shared_ptr<const MappedSnapshot> &snapshot() const noexcept { return m_snapshot; }

private:
    struct PackedScalars {
        float tempoBpm;
        float loudnessLufs;
        float energy;
        float brightness;
        std::uint8_t valid;
        std::uint8_t pad[3];
    };
    static_assert(sizeof(PackedScalars) == 20);

    struct PackedPathEntry {
        std::uint32_t pathOffset;
        std::uint32_t pathLen;
        std::uint32_t versionOffset;
        std::uint32_t versionLen;
        std::uint32_t contentKeyOffset;
        std::uint32_t contentKeyLen;
        std::uint32_t groupIdx;
        std::uint32_t flags;
    };
    static_assert(sizeof(PackedPathEntry) == 32);

    struct ContentKeySlot {
        std::uint64_t hash;
        std::uint32_t pathEntryIdx;
        std::uint32_t pad;
    };
    static_assert(sizeof(ContentKeySlot) == 16);

    FeaturesProjection() = default;
    std::string_view stringSlice(std::uint32_t offset, std::uint32_t len) const noexcept;

    std::shared_ptr<const MappedSnapshot> m_snapshot;
    int m_schemaVersion = 0;
    bool m_qualified = false;
    std::int64_t m_generationId = -1;
    int m_vectorDim = 0;
    int m_neighborTopK = 0;
    std::string_view m_capability;
    std::string_view m_model;
    std::string_view m_checkpointSha256;
    std::string_view m_featureRevision;

    std::span<const std::int64_t> m_groupIds;
    std::span<const PackedScalars> m_scalars;
    std::span<const std::int32_t> m_groupToEmbRow;
    std::span<const std::uint32_t> m_embRowToGroupIdx;
    std::span<const std::uint16_t> m_embeddingsF16;
    std::span<const std::uint64_t> m_neighborOffsets;
    std::span<const PackedNeighbor> m_neighborEdges;
    std::span<const PackedPathEntry> m_pathEntries;
    std::span<const std::uint32_t> m_groupPathOffsets;
    std::span<const std::uint32_t> m_groupPathIndices;
    std::span<const ContentKeySlot> m_contentKeys;
    std::span<const char> m_strings;
};

} // namespace muzaiten::projections

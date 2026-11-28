#pragma once

#include "features/FeatureStore.h"
#include "projections/MappedProjection.h"

#include <QList>
#include <QPair>
#include <QString>
#include <QStringList>
#include <QVector>

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>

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
        qint64 groupId = -1;
        std::string_view fileVersion;
        std::string_view contentKey;
    };

    struct RankedGroup {
        qint64 groupId = -1;
        std::uint32_t groupIdx = 0;
        float score = 0.0F;
    };

    static QString defaultIndexPath(const QString &featuresDbPath, const QString &cacheDir = {});
    static std::string computeStamp(const QString &featuresDbPath, bool qualifiedMode);

    // Compiles features.sqlite into an atomically published features.idx file.
    // Fails cleanly without replacing the existing index if features.sqlite
    // changes concurrently during compilation.
    static bool build(const QString &featuresDbPath,
                      const QString &indexPath,
                      bool qualifiedMode,
                      QString *errorOut = nullptr);

    // Opens and validates features.idx against featuresDbPath's current stamp.
    // Returns nullptr when missing, stale, corrupt, or on a non-local FS.
    static std::shared_ptr<const FeaturesProjection> open(const QString &featuresDbPath,
                                                          const QString &indexPath,
                                                          bool qualifiedMode,
                                                          const OpenOptions &options = {},
                                                          OpenFailure *failureOut = nullptr);

    // Convenience: tries open(), builds on miss/stale, then re-opens.
    static std::shared_ptr<const FeaturesProjection> openOrBuild(const QString &featuresDbPath,
                                                                 const QString &indexPath,
                                                                 bool qualifiedMode,
                                                                 QString *errorOut = nullptr);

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

    std::optional<std::uint32_t> groupIndex(qint64 groupId) const noexcept;
    qint64 groupIdAt(std::uint32_t groupIdx) const noexcept { return m_groupIds[groupIdx]; }
    std::span<const qint64> groupIds() const noexcept { return m_groupIds; }

    FeatureStore::Scalars scalarsForGroup(qint64 groupId) const noexcept;
    FeatureStore::Scalars scalarsForGroupIdx(std::uint32_t groupIdx) const noexcept;

    bool hasEmbeddingForGroupIdx(std::uint32_t groupIdx) const noexcept;
    QVector<float> embeddingForGroup(qint64 groupId) const;
    QVector<float> embeddingForGroupIdx(std::uint32_t groupIdx) const;

    std::span<const PackedNeighbor> rawNeighborsForGroupIdx(std::uint32_t groupIdx) const noexcept;
    QList<QPair<qint64, double>> neighborsOfGroup(qint64 groupId, int limit) const;

    std::optional<PathMatch> findPath(std::string_view utf8Path) const noexcept;
    QVector<qint64> groupsForContentKey(std::string_view contentKey) const;
    QStringList pathsInGroup(qint64 groupId) const;
    std::span<const std::uint32_t> pathIndicesInGroupIdx(std::uint32_t groupIdx) const noexcept;
    std::string_view pathAt(std::uint32_t pathEntryIdx) const noexcept;

    // Linear scan over dense float16 embeddings against queryVector (automatically
    // L2-normalized), returning top `limit` groups by cosine similarity.
    // Optional `acceptGroup` predicate lets callers restrict to selected groups.
    QVector<RankedGroup> rankQuery(std::span<const float> queryVector,
                                   int limit,
                                   const std::function<bool(qint64)> &acceptGroup = {}) const;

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
    qint64 m_generationId = -1;
    int m_vectorDim = 0;
    int m_neighborTopK = 0;
    std::string_view m_capability;
    std::string_view m_model;
    std::string_view m_checkpointSha256;
    std::string_view m_featureRevision;

    std::span<const qint64> m_groupIds;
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

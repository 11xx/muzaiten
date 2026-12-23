#pragma once

#include "core/ScanFile.h"
#include "native/SqliteDb.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace muzaiten::projections {
class FeaturesProjection;
}

class FeatureStore final {
public:
    static constexpr int maximumSchemaVersion = 5;
    struct Scalars {
        double tempoBpm = -1.0;
        double loudness = 0.0;
        double energy = -1.0;
        double brightness = -1.0;
        bool valid = false;
    };

    struct Status {
        std::int64_t files = 0;
        std::int64_t ok = 0;
        std::int64_t failed = 0;
        std::int64_t groups = 0;
        std::int64_t featured = 0;
        // Split of `featured` by row `version` against the DSP version this
        // binary expects; stale rows exist mid-migration (cancel/resume) or
        // when an old store meets a newer binary, and are never served as
        // current scalars.
        std::int64_t featuredFresh = 0;
        std::int64_t featuredStale = 0;
        std::string dspVersion;
        std::string expectedDspVersion;
        std::int64_t embeddedGroups = 0;
        std::string embeddingModel;
        std::string embeddingVersion;
        std::int64_t neighborRows = 0;
    };

    struct SemanticGeneration {
        std::int64_t id = -1;
        std::string capability;
        std::string model;
        std::string checkpointSha256;
        std::string featureRevision;
        int vectorDimension = 0;

        bool valid() const { return id >= 0 && vectorDimension > 0; }
    };

    struct SelectedFile {
        std::string path;
        ScanReadWitness captured;
    };

    struct SemanticRankMatch {
        std::int64_t groupId = -1;
        double score = 0.0;
    };

    explicit FeatureStore(const std::string &path);
    static std::unique_ptr<FeatureStore> openInspected(const std::string &path, std::string *error);
    static std::unique_ptr<FeatureStore> closed();
    // Owns a read snapshot of the analysis store and the qualified paths in
    // one selected catalogue cut. Open a new view for the next request.
    std::unique_ptr<FeatureStore> forSelectedFiles(const std::vector<SelectedFile> &files) const;
    // Returns the live qualified paths for every duplicate content group
    // witnessed by this selected view.
    std::unordered_map<std::int64_t, std::vector<std::string>> selectedGroupPeers() const;
    // Resolves the qualified content-group peers for a single selected file
    // without scanning the entire library.
    std::vector<std::string> selectedGroupPathsForFile(const SelectedFile &file,
        const std::function<std::optional<ScanReadWitness>(const std::string &)> &witnessForPath,
        const std::function<std::vector<std::string>(std::int64_t groupId, const std::vector<std::string> &contentKeys)> &extraPeersForGroup = {}) const;
    ~FeatureStore();

    FeatureStore(const FeatureStore &) = delete;
    FeatureStore &operator=(const FeatureStore &) = delete;

    bool isOpen() const;
    std::string databasePath() const;
    std::shared_ptr<const muzaiten::projections::FeaturesProjection> mappedProjection() const;
    void releaseCacheMemory();
    int schemaVersion() const;
    std::int64_t contentGroupForPath(const std::string &path) const;
    std::unordered_map<std::string, std::int64_t> contentGroupsForPaths(const std::vector<std::string> &paths) const;
    // Returns path -> content_group_id for SongIdentity clustering. In selected
    // mode, verifies live disk witnesses on multi-member duplicate groups while
    // avoiding upfront lstat() across singleton groups (which are verified
    // lazily when consumed for scoring or playback).
    std::unordered_map<std::string, std::int64_t> contentGroupsForSongIdentity() const;
    std::vector<std::int64_t> contentGroupIds(int minSize = 1) const;
    std::vector<std::string> pathsInGroup(std::int64_t groupId) const;
    Scalars scalarsForGroup(std::int64_t groupId) const;
    std::unordered_map<std::int64_t, Scalars> scalarsForGroups(const std::vector<std::int64_t> &groupIds) const;
    bool hasUsableEmbedding() const;
    std::vector<float> embeddingForGroup(std::int64_t groupId) const;
    std::unordered_map<std::int64_t, std::vector<float>> embeddingsForGroups(const std::vector<std::int64_t> &groupIds) const;
    std::vector<SemanticRankMatch> rankSemantic(const std::vector<float> &queryVector,
                                                int limit,
                                                std::size_t *embeddingCountOut = nullptr) const;
    std::vector<std::pair<std::int64_t, double>> neighborsOfGroup(std::int64_t groupId, int limit) const;
    SemanticGeneration activeSemanticGeneration() const;
    Status status() const;
    // FeatureStoreIndexes entries the store lacks, read from its schema; empty
    // when the store is closed.
    std::vector<std::string> missingIndexes() const;

private:
    FeatureStore() = default;
    void close();
    void attachMappedProjection(bool qualifiedMode);
    std::unordered_map<std::int64_t, std::vector<float>> readEmbeddings(const std::vector<std::int64_t> &groupIds, bool firstOnly) const;
    bool selectedPathCurrent(const std::string &path) const;

    mutable muzaiten::native::SqliteDb m_db;
    int m_schemaVersion = -1;
    bool m_hasTransaction = false;
    std::shared_ptr<const muzaiten::projections::FeaturesProjection> m_projection;
    struct SelectedPaths {
        std::unordered_map<std::string, std::int64_t> byPath;
        std::unordered_map<std::string, ScanReadWitness> witnessed;
        std::unordered_map<std::int64_t, std::vector<std::string>> byGroup;
        mutable std::unordered_map<std::string, bool> liveVerified;
    };
    std::optional<SelectedPaths> m_selected;
};

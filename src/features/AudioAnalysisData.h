#pragma once

#include "domain/CoreTypes.h"
#include "features/FeatureStore.h"

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

class Database;

namespace AudioAnalysisData {

struct StatusSummary {
    std::string path;
    bool found = false;
    bool open = false;
    int schemaVersion = -1;
    FeatureStore::Status status;
    std::string message;
    struct LastRun {
        bool present = false;
        std::int64_t finishedAt = 0;
        double elapsedSecs = 0.0;
        int scanned = 0;
        int skipped = 0;
        int failed = 0;
        double meanMsPerTrack = 0.0;
        std::string power;
    } lastRun;
};

struct LiveStatus {
    enum class Phase {
        Idle,
        AnalyzingFiles,
        Grouping,
        WritingFeatures,
        SemanticEmbeddings,
        SemanticNeighbors,
        ModelDownload,
        ModelConvert,
    };

    bool running = false;
    Phase phase = Phase::Idle;
    int analyzed = 0;
    int total = 0;
    double rate = -1.0;
    std::optional<std::int64_t> etaSecs;
    double elapsedSecs = 0.0;
    std::string power;
};

struct DuplicateCopy {
    std::int64_t groupId = -1;
    std::string path;
    std::string title;
    std::string artist;
    std::string album;
    std::string codec;
    int bitDepth = 0;
    int sampleRateHz = 0;
    int bitrateKbps = 0;
    std::vector<std::string> mediaTags;
    int qualityScore = 0;
    bool pinned = false;
    bool best = false;
    std::string qualitySummary;
    std::string fileId = {};
};

struct DuplicateGroup {
    std::int64_t groupId = -1;
    std::string pinnedPath;
    std::string bestPath;
    std::vector<DuplicateCopy> copies;
};

StatusSummary loadStatus(const std::string &featuresPath);
std::string compactDuration(std::int64_t seconds);
std::string clockDuration(std::int64_t seconds);
std::string spacedDuration(std::int64_t seconds);
std::string progressLabel(const LiveStatus &status);
std::string phaseLabel(LiveStatus::Phase phase);
std::string finalSummary(int scanned, int skipped, int failed, int groups, double elapsedSecs,
                         int featuresWritten = -1);
std::vector<DuplicateGroup> loadDuplicateGroups(Database &db, const FeatureStore &features,
                                                int minSize = 2, int limit = 200);
muzaiten::domain::CoreResult<std::vector<DuplicateGroup>> loadDuplicateGroups(
    const muzaiten::domain::CoreStore &core, const Database &config, const FeatureStore &features,
    int minSize = 2, int limit = 200);
std::string copyDisplayTitle(const DuplicateCopy &copy);

} // namespace AudioAnalysisData

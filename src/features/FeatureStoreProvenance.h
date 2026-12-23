#pragma once

#include "core/ScanFile.h"

#include <cstdint>
#include <string>
#include <vector>

namespace FeatureStoreProvenance {

struct WitnessEntry {
    std::string path;
    ScanReadWitness witness;
};

struct BackfillResult {
    bool attempted = false;
    bool skippedNative = false;
    bool skippedAlreadyDone = false;
    bool lockBusy = false;
    std::int64_t matchedFiles = 0;
    std::int64_t matchedScalars = 0;
    std::int64_t matchedEmbeddings = 0;
    bool matchedNeighborGraph = false;
    std::string error;
};

// Fast read-only probe: true when featuresPath holds pre-MDM ok files whose
// provenance tables have never been populated natively (meta.provenance_native
// != '1') or backfilled (meta.provenance_backfill_v1 != '1').
bool needsBackfill(const std::string &featuresPath);

// Acquires the feature store writer lock, re-checks eligibility, and matches
// existing files(path, mtime, size) against Core placement witnesses to
// populate analysis_file_sources, analysis_scalar_adoptions,
// analysis_embedding_sources, and analysis_neighbor_graph without re-running
// audio analysis or CLAP embeddings.
BackfillResult backfill(const std::string &featuresPath, const std::vector<WitnessEntry> &witnesses);

} // namespace FeatureStoreProvenance

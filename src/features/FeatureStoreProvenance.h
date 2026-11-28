#pragma once

#include "core/ScanFile.h"

#include <QList>
#include <QString>

namespace FeatureStoreProvenance {

struct WitnessEntry {
    QString path;
    ScanReadWitness witness;
};

struct BackfillResult {
    bool attempted = false;
    bool skippedNative = false;
    bool skippedAlreadyDone = false;
    bool lockBusy = false;
    qint64 matchedFiles = 0;
    qint64 matchedScalars = 0;
    qint64 matchedEmbeddings = 0;
    bool matchedNeighborGraph = false;
    QString error;
};

// Fast read-only probe: true when featuresPath holds pre-MDM ok files whose
// provenance tables have never been populated natively (meta.provenance_native
// != '1') or backfilled (meta.provenance_backfill_v1 != '1').
bool needsBackfill(const QString &featuresPath);

// Acquires the feature store writer lock, re-checks eligibility, and matches
// existing files(path, mtime, size) against Core placement witnesses to
// populate analysis_file_sources, analysis_scalar_adoptions,
// analysis_embedding_sources, and analysis_neighbor_graph without re-running
// audio analysis or CLAP embeddings.
BackfillResult backfill(const QString &featuresPath, const QList<WitnessEntry> &witnesses);

} // namespace FeatureStoreProvenance

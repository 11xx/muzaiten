#pragma once

#include "domain/CheckpointRestore.h"
#include "domain/PortableImport.h"

namespace muzaiten::domain::detail {

void restoreCheckpointIdentity(const Database &db, const PortableStage &stage,
    const OwnCheckpoint &choice, const PortableStop &stop);
void restoreCheckpointRecords(const Database &db, const PortableStage &stage,
    const OwnCheckpoint &choice, CatalogueCommit &catalogue, PortableImportOutcome &outcome, const PortableStop &stop);
void mergePriorGeneration(const Database &db, const OwnCheckpoint &choice,
    CatalogueCommit &catalogue, PortableImportOutcome &outcome, const PortableStop &stop);
void reconcileListener(const Database &db, const OwnCheckpoint &choice,
    CatalogueCommit &catalogue, const PortableStop &stop);
CheckpointRestorePreview evaluateRestorePreview(const Database &priorCore, const Database &priorHistory,
    const CoreInstallation &priorMeta, const PortableStage &stage, const CheckpointRecoveryPoint &selection,
    std::string_view explicitListener, const PortableStop &stop);

}

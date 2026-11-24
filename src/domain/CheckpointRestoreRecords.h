#pragma once

#include "domain/PortableImport.h"

namespace muzaiten::domain::detail {

void restoreCheckpointIdentity(const Database &db, const PortableStage &stage,
    const OwnCheckpoint &choice, const PortableStop &stop);
void restoreCheckpointRecords(const Database &db, const PortableStage &stage,
    const OwnCheckpoint &choice, CatalogueCommit &catalogue, PortableImportOutcome &outcome, const PortableStop &stop);

}

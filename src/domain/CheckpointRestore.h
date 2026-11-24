#pragma once

#include "domain/Checkpoint.h"

namespace muzaiten::domain {

struct RestoreCheckpoint {
    std::filesystem::path source, destination;
    CheckpointLineage lineage;
    musicdata::BundleRecoveryPoint point;
    std::string operation, listener;
    bool acceptPrefix = false;
};

struct CheckpointRestoreOutcome {
    std::string operation, listener;
    CheckpointLineage source, installed;
    musicdata::BundleRecoveryPoint point;
    bool replayed = false;
};

CoreResult<CheckpointRestoreOutcome> restoreCheckpoint(const RestoreCheckpoint &command,
    CheckpointLimits limits = {}, const std::function<bool()> &cancelled = {});

}

#pragma once

#include "domain/CheckpointSurvivor.h"
#include "native/Json.h"

namespace muzaiten::domain {

// Formats a survivor inspection report as compact-ready JSON for CLI and test
// callers while omitting private write-acknowledgement tokens and raw commands.
native::Json checkpointSurvivorReportJson(const SurvivorInspectionReport &report);

}

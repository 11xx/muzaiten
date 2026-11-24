#pragma once

#include "domain/CheckpointSurvivor.h"

#include <QJsonObject>

namespace muzaiten::domain {

// Formats a survivor inspection report as compact-ready JSON for CLI and test
// callers while omitting private write-acknowledgement tokens and raw commands.
QJsonObject checkpointSurvivorReportJson(const SurvivorInspectionReport &report);

}

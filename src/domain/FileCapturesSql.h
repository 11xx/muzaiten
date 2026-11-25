#pragma once

#include "domain/CoreSql.h"
#include "domain/DomainCommands.h"

namespace muzaiten::domain::detail {

enum class CaptureRecordingPolicy { Automatic, Preserve, Detach };

FileCaptureAdmission admitFileCapture(const Database &db, const CompleteFileCapture &command,
    const std::function<bool()> &cancelled, CatalogueCommit &commit,
    CaptureRecordingPolicy recordingPolicy = CaptureRecordingPolicy::Automatic);
void verifyFileRead(const Database &db, const CompleteFileCapture &command, bool verifyStoredRoot = false);
void deferFileCapture(const Database &db, const DeferFileCapture &command);
std::optional<RowId> finishFileScan(const Database &db, const FinishFileScan &command);

}

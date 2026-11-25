#pragma once

#include "domain/CoreSql.h"
#include "domain/DomainCommands.h"
#include "musicdata/TransformRecords.h"

#include <optional>
#include <string>

namespace muzaiten::domain::detail {

enum class CaptureRecordingPolicy { Automatic, Preserve, Reconcile };

struct CaptureReconcileTarget {
    std::string recording;
    std::optional<std::string> release;
    std::optional<std::string> track;
    std::optional<std::string> releaseGroup;
    std::optional<std::string> work;
    musicdata::Value subjectEvidence = musicdata::object();
};

FileCaptureAdmission admitFileCapture(const Database &db, const CompleteFileCapture &command,
    const std::function<bool()> &cancelled, CatalogueCommit &commit,
    CaptureRecordingPolicy recordingPolicy = CaptureRecordingPolicy::Automatic,
    const CaptureReconcileTarget *reconcile = nullptr);
void verifyFileRead(const Database &db, const CompleteFileCapture &command, bool verifyStoredRoot = false);
void deferFileCapture(const Database &db, const DeferFileCapture &command);
std::optional<RowId> finishFileScan(const Database &db, const FinishFileScan &command);

}

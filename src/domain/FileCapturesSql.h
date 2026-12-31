#pragma once

#include "domain/CoreSql.h"
#include "domain/DomainCommands.h"
#include "musicdata/TransformRecords.h"

#include <map>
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
    std::optional<RowId> evidenceRid;
    musicdata::Value subjectEvidence = musicdata::object();
};

struct WitnessedTrackSlot {
    std::string release;
    std::string track;
};

std::map<std::string, WitnessedTrackSlot, std::less<>> witnessedFileTrackSlots(const Database &db,
    RowId file, std::string_view recording, std::optional<RowId> maxCaptureEvidenceRid = {});

FileCaptureAdmission admitFileCapture(const Database &db, const CompleteFileCapture &command,
    const std::function<bool()> &cancelled, CatalogueCommit &commit,
    CaptureRecordingPolicy recordingPolicy = CaptureRecordingPolicy::Automatic,
    const CaptureReconcileTarget *reconcile = nullptr);
void verifyFileRead(const Database &db, const CompleteFileCapture &command, bool verifyStoredRoot = false);
void deferFileCapture(const Database &db, const DeferFileCapture &command);
std::optional<RowId> finishFileScan(const Database &db, const FinishFileScan &command);

// Tags an older library recorded for one file, from its library-row evidence.
std::optional<FileTagCapture> carriedTags(const musicdata::Value &evidence);
// Evidence IDs of older library rows under the enabled roots that have no
// placement yet and whose file and recording Core holds without dispute.
std::vector<std::string> legacyFilesToCarry(const Database &db, std::span<const std::string> enabledRoots,
    const std::function<bool()> &cancelled);
// Places the older library's file at this path under this root, so that a scan
// reads it under its own identity. A carried file moves here from another root.
bool carryLegacyFileAt(const Database &db, std::string_view root, std::string_view path);
// Places those files and returns the IDs of the ones placed.
std::vector<std::string> carryLegacyFiles(const Database &db, const CarryLegacyFiles &command,
    const std::function<bool()> &cancelled);

}

#pragma once

#include "domain/CoreSql.h"
#include "domain/DomainCommands.h"

namespace muzaiten::domain::detail {

inline constexpr std::string_view fileTagRule = "org.muzaiten.file-tag-identifiers/1";

void indexBindingCapture(const Database &db, RowId file);
void wakeBindingRoot(const Database &db, RowId root);
void queueBindingFile(const Database &db, std::string_view file);
void saveBindingContent(const Database &db, RowId file, RowId version, const CompleteFileCapture &command);
// Keeps the verified moves of a file current after the scanner read it again and
// kept its recording.
void advanceBindingMoves(const Database &db, RowId file, std::string_view priorEvidence, std::string_view evidence);
// Whether the stored content is still the one that the moves of the file were proven with.
bool bindingMovesHold(const Database &db, RowId file, std::string_view evidence);
// Ends the moves of a file whose content was replaced by some that has no digest.
void dropBindingMoves(const Database &db, RowId file, std::string_view evidence);
bool verifyAnchoredLocation(std::string_view rootPath, std::string_view relativePath,
    std::string_view rootDevice, std::string_view rootInode, const ScanReadWitness &witness,
    bool allowPersistedAnonymousRoot = false);
bool provisionalScannerRecording(const Database &db, RowId former, std::string_view recordingId,
    std::optional<std::string_view> captureTrack = {});
bool provisionalScannerTrack(const Database &db, RowId former, std::string_view trackId,
    std::string_view recordingId);
void recordBindingWalk(const Database &db, const FinishFileScan &command);
bool retiredScannerBinding(const Database &db, std::string_view file);
void recordBindingPlacement(const Database &db, const FileScanToken &scan, const FilePlacement &former,
    const FilePlacementHandle &current, bool present);
void queueBindingChanges(const Database &db, const CoreInvalidation &changed);
void verifyBindingSources(const Database &db, std::string_view command);
void setBindingInstallation(const Database &db);
bool checkBindingInstallation(const Database &db);
CoreCommandOutcome stageBindingRestore(const Database &db, const StageFileBindingRestore &command);
void backfillBindings(const Database &db, const std::function<bool()> &cancelled);
CoreCommandOutcome applyFileBindings(const Database &db, std::string_view id, const ApplyFileBindings &command,
    const std::function<bool()> &cancelled, CatalogueCommit &commit);

}

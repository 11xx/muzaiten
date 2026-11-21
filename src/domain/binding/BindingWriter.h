#pragma once

#include "domain/CoreSql.h"
#include "domain/DomainCommands.h"

namespace muzaiten::domain::detail {

inline constexpr std::string_view fileTagRule = "org.muzaiten.file-tag-identifiers/1";

void indexBindingCapture(const Database &db, RowId file);
void wakeBindingRoot(const Database &db, RowId root);
void queueBindingFile(const Database &db, std::string_view file);
void saveBindingContent(const Database &db, RowId file, RowId version, const CompleteFileCapture &command);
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

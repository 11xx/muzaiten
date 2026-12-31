#pragma once

#include "domain/CoreSql.h"

namespace muzaiten::domain::detail {

inline constexpr std::size_t maxScanPathBytes = 4096;

void checkScanPath(std::string_view path, bool absolute);
std::optional<ScanReadWitness> storedFileWitness(const Query &row, int first, const ScanFileSignature &signature);
std::optional<FileScanToken> findFileRoot(const Database &db, std::string_view absoluteRoot);
FileScanToken beginFileScan(const Database &db, const BeginFileScan &command);
std::vector<FilePlacement> readFilePlacements(const Database &db, RowId root, std::string_view after,
    unsigned limit, FilePlacementFilter filter, bool captureSchema, bool withWitness);
std::optional<FilePlacement> readFilePlacement(const Database &db, RowId root, std::string_view relativePath,
    bool captureSchema = true, bool withWitness = false);
std::vector<PendingFileRead> pendingFileReads(const Database &db, std::string_view directory, unsigned limit);
std::optional<PendingFileRead> pendingFileRead(const Database &db, std::string_view absolutePath);
int pendingFileCount(const Database &db);
// Clears one page of pending reads. False when none were left. Adds the files that
// are playable again, because their capture still matches.
bool clearPendingFileCaptures(const Database &db, std::vector<std::string> &playable,
    const std::function<bool()> &cancelled);
struct PlacementUpdate {
    bool changed = false;
    std::vector<FilePlacementHandle> handles;
    std::vector<std::string> changedLocalFiles;
};
void verifyPlacementRoot(const Database &db, const UpdateFilePlacements &command);
PlacementUpdate updateFilePlacements(const Database &db, const UpdateFilePlacements &command,
    const std::function<bool()> &cancelled);

// A File record of an earlier writer of this library, kept by a recovery point
// that holds no placements. It names the path it was read from.
struct UnplacedFile {
    RowId rid{};
    std::string file;
    musicdata::Value body;
};
std::vector<UnplacedFile> unplacedFilesAt(const Database &db, std::string_view absolutePath);
// The record describes another song than the file now at its path. A later
// capture compares it again, but it no longer asks for one.
void keepUnplacedFile(const Database &db, RowId file);
void forgetUnplacedFile(const Database &db, RowId file);

}

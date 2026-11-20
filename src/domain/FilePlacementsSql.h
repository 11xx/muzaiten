#pragma once

#include "domain/CoreSql.h"

namespace muzaiten::domain::detail {

inline constexpr std::size_t maxScanPathBytes = 4096;

void checkScanPath(std::string_view path, bool absolute);
std::optional<FileScanToken> findFileRoot(const Database &db, std::string_view absoluteRoot);
FileScanToken beginFileScan(const Database &db, const BeginFileScan &command);
std::vector<FilePlacement> readFilePlacements(const Database &db, RowId root, std::string_view after,
    unsigned limit, FilePlacementFilter filter);
std::optional<FilePlacement> readFilePlacement(const Database &db, RowId root, std::string_view relativePath);
struct PlacementUpdate {
    bool changed = false;
    std::vector<FilePlacementHandle> handles;
};
PlacementUpdate updateFilePlacements(const Database &db, const UpdateFilePlacements &command,
    const std::function<bool()> &cancelled);

}

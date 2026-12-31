#pragma once

#include "domain/CoreTypes.h"

#include <string>
#include <vector>

class Database;

namespace GenreCuration {

struct AliasValidation {
    std::string aliasFolded;
    std::string canonicalFolded;
    std::string error;

    bool ok() const { return error.empty(); }
};

struct ReportRow {
    std::string genre;
    int df = 0;
    double idf = 0.0;
    std::string canonical;
    std::string status;
    std::vector<std::string> sampleArtists;
    std::vector<std::string> flags;
};

AliasValidation validateAlias(const std::string &alias, const std::string &canonical);
muzaiten::domain::GenreSettings legacySettings(const Database &db);
std::string editLegacySettings(Database &db, const muzaiten::domain::GenreSettingsEdit &edit, std::string &error);
std::vector<ReportRow> buildReportRows(Database &db, int *taggedTrackTotal = nullptr);
muzaiten::domain::CoreResult<std::vector<ReportRow>> buildReportRows(
    const muzaiten::domain::CoreStore &core,
    const Database &library,
    const muzaiten::domain::GenreSettings &settings,
    int *taggedTrackTotal = nullptr);

} // namespace GenreCuration

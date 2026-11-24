#pragma once

#include "domain/CoreStore.h"

#include <functional>

#include <QVector>
#include <QString>
#include <QStringList>

class Database;

namespace GenreCuration {

struct AliasValidation {
    QString aliasFolded;
    QString canonicalFolded;
    QString error;

    bool ok() const { return error.isEmpty(); }
};

struct ReportRow {
    QString genre;
    int df = 0;
    double idf = 0.0;
    QString canonical;
    QString status;
    QStringList sampleArtists;
    QStringList flags;
};

AliasValidation validateAlias(const QString &alias, const QString &canonical);
muzaiten::domain::GenreSettings legacySettings(const Database &db);
QString editLegacySettings(Database &db, const muzaiten::domain::GenreSettingsEdit &edit, QString &error);
QVector<ReportRow> buildReportRows(Database &db, int *taggedTrackTotal = nullptr);
muzaiten::domain::CoreResult<QVector<ReportRow>> buildReportRows(const muzaiten::domain::CoreStore &core,
    const Database &library, const muzaiten::domain::GenreSettings &settings, int *taggedTrackTotal = nullptr);

} // namespace GenreCuration

#pragma once

#include "TestSqlUtilQt.h"
#include "native/SqliteDb.h"

#include <QStringList>

namespace FingerprintCursorFixture {

inline QStringList faultColumns(const muzaiten::native::SqliteDb &connection, const QString &source)
{
    QStringList columns;
    auto stmt = connection.prepare("PRAGMA table_info(tracks);");
    if (!stmt) return columns;
    while (true) {
        auto row = stmt->step();
        if (!row || !*row) break;
        const QString column = SqlUtil::columnStringQt(*stmt, 1);
        if (column == QLatin1String("file_mtime")) {
            columns.append(QStringLiteral(
                "CASE WHEN id = (SELECT MAX(id) FROM %1) "
                "THEN abs(-9223372036854775808) ELSE file_mtime END AS file_mtime").arg(source));
        } else {
            columns.append(SqlUtil::fromUtf8(
                muzaiten::native::quoteIdent(SqlUtil::toUtf8(column))));
        }
    }
    return columns;
}

// A connection-local view preserves the table's columns and COUNT queries.
// Reading file_mtime on the last row raises a SQLite integer overflow.
inline QString install(muzaiten::native::SqliteDb &connection)
{
    const QStringList columns = faultColumns(connection, QStringLiteral("main.tracks"));
    auto res = connection.exec(SqlUtil::toUtf8(
        QStringLiteral("CREATE TEMP VIEW tracks AS SELECT %1 FROM main.tracks ORDER BY id")
            .arg(columns.join(QLatin1Char(',')))));
    if (!res) return SqlUtil::fromUtf8(res.error());
    return {};
}

// The same fault for every connection to the file: the table moves aside
// behind a view of its name until removePersistent() puts it back.
inline QString installPersistent(muzaiten::native::SqliteDb &connection)
{
    const QStringList columns = faultColumns(connection, QStringLiteral("tracks_fault_base"));
    if (auto res = connection.exec("ALTER TABLE tracks RENAME TO tracks_fault_base"); !res) {
        return SqlUtil::fromUtf8(res.error());
    }
    if (auto res = connection.exec(SqlUtil::toUtf8(
            QStringLiteral("CREATE VIEW tracks AS SELECT %1 FROM tracks_fault_base ORDER BY id")
                .arg(columns.join(QLatin1Char(','))))); !res) {
        return SqlUtil::fromUtf8(res.error());
    }
    return {};
}

inline QString removePersistent(muzaiten::native::SqliteDb &connection)
{
    if (auto res = connection.exec("DROP VIEW tracks"); !res) {
        return SqlUtil::fromUtf8(res.error());
    }
    if (auto res = connection.exec("ALTER TABLE tracks_fault_base RENAME TO tracks"); !res) {
        return SqlUtil::fromUtf8(res.error());
    }
    return {};
}

} // namespace FingerprintCursorFixture

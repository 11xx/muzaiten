#pragma once

#include <QSqlDatabase>
#include <QSqlDriver>
#include <QSqlError>
#include <QSqlQuery>
#include <QSqlRecord>
#include <QStringList>

namespace FingerprintCursorFixture {

inline QStringList faultColumns(const QSqlDatabase &connection, const QString &source)
{
    const QSqlRecord record = connection.record(QStringLiteral("tracks"));
    QStringList columns;
    for (int i = 0; i < record.count(); ++i) {
        const QString column = record.fieldName(i);
        if (column == QLatin1String("file_mtime")) {
            columns.append(QStringLiteral(
                "CASE WHEN id = (SELECT MAX(id) FROM %1) "
                "THEN abs(-9223372036854775808) ELSE file_mtime END AS file_mtime").arg(source));
        } else {
            columns.append(connection.driver()->escapeIdentifier(column, QSqlDriver::FieldName));
        }
    }
    return columns;
}

// A connection-local view preserves the table's columns and COUNT queries.
// Reading file_mtime on the last row raises a SQLite integer overflow.
inline QString install(const QSqlDatabase &connection)
{
    const QStringList columns = faultColumns(connection, QStringLiteral("main.tracks"));
    QSqlQuery query(connection);
    if (!query.exec(QStringLiteral("CREATE TEMP VIEW tracks AS SELECT %1 FROM main.tracks ORDER BY id")
                        .arg(columns.join(QLatin1Char(','))))) {
        return query.lastError().text();
    }
    return {};
}

// The same fault for every connection to the file: the table moves aside
// behind a view of its name until removePersistent() puts it back.
inline QString installPersistent(const QSqlDatabase &connection)
{
    const QStringList columns = faultColumns(connection, QStringLiteral("tracks_fault_base"));
    QSqlQuery query(connection);
    if (!query.exec(QStringLiteral("ALTER TABLE tracks RENAME TO tracks_fault_base"))
        || !query.exec(QStringLiteral("CREATE VIEW tracks AS SELECT %1 FROM tracks_fault_base ORDER BY id")
                           .arg(columns.join(QLatin1Char(','))))) {
        return query.lastError().text();
    }
    return {};
}

inline QString removePersistent(const QSqlDatabase &connection)
{
    QSqlQuery query(connection);
    if (!query.exec(QStringLiteral("DROP VIEW tracks"))
        || !query.exec(QStringLiteral("ALTER TABLE tracks_fault_base RENAME TO tracks"))) {
        return query.lastError().text();
    }
    return {};
}

} // namespace FingerprintCursorFixture

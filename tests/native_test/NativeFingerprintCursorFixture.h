#pragma once

#include "native/SqliteDb.h"

#include <string>
#include <string_view>
#include <vector>

namespace nt::FingerprintCursorFixture {

inline std::vector<std::string> faultColumns(
    const muzaiten::native::SqliteDb &connection,
    std::string_view source)
{
    std::vector<std::string> columns;
    auto stmt = connection.prepare("PRAGMA table_info(tracks);");
    if (!stmt) {
        return columns;
    }
    while (true) {
        auto row = stmt->step();
        if (!row || !*row) {
            break;
        }
        const std::string_view column = stmt->columnTextView(1);
        if (column == "file_mtime") {
            columns.push_back(
                "CASE WHEN id = (SELECT MAX(id) FROM " + std::string(source)
                + ") THEN abs(-9223372036854775808) ELSE file_mtime END AS file_mtime");
        } else {
            columns.push_back(muzaiten::native::quoteIdent(column));
        }
    }
    return columns;
}

inline std::string joinColumns(const std::vector<std::string> &columns)
{
    std::string joined;
    for (std::size_t i = 0; i < columns.size(); ++i) {
        if (i > 0) {
            joined.push_back(',');
        }
        joined.append(columns[i]);
    }
    return joined;
}

// A connection-local view preserves the table's columns and COUNT queries.
// Reading file_mtime on the last row raises a SQLite integer overflow.
inline std::string install(muzaiten::native::SqliteDb &connection)
{
    const auto columns = faultColumns(connection, "main.tracks");
    auto res = connection.exec(
        "CREATE TEMP VIEW tracks AS SELECT " + joinColumns(columns) + " FROM main.tracks ORDER BY id");
    if (!res) {
        return res.error();
    }
    return {};
}

// The same fault for every connection to the file: the table moves aside
// behind a view of its name until removePersistent() puts it back.
inline std::string installPersistent(muzaiten::native::SqliteDb &connection)
{
    const auto columns = faultColumns(connection, "tracks_fault_base");
    if (auto res = connection.exec("ALTER TABLE tracks RENAME TO tracks_fault_base"); !res) {
        return res.error();
    }
    if (auto res = connection.exec(
            "CREATE VIEW tracks AS SELECT " + joinColumns(columns) + " FROM tracks_fault_base ORDER BY id");
        !res) {
        return res.error();
    }
    return {};
}

inline std::string removePersistent(muzaiten::native::SqliteDb &connection)
{
    if (auto res = connection.exec("DROP VIEW tracks"); !res) {
        return res.error();
    }
    if (auto res = connection.exec("ALTER TABLE tracks_fault_base RENAME TO tracks"); !res) {
        return res.error();
    }
    return {};
}

} // namespace nt::FingerprintCursorFixture

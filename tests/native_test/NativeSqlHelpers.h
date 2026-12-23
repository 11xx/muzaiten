#pragma once

#include "native/SqliteDb.h"

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

// Lightweight pure C++26 query helpers over muzaiten::native::SqliteDb for tests.
namespace nt::sql {

inline bool exec(muzaiten::native::SqliteDb &db, std::string_view sql, std::string *error = nullptr)
{
    auto res = db.exec(sql);
    if (!res) {
        if (error != nullptr) {
            *error = res.error();
        }
        return false;
    }
    return true;
}

[[nodiscard]] inline std::optional<std::int64_t> scalarInt64(
    const muzaiten::native::SqliteDb &db,
    std::string_view sql)
{
    auto stmt = db.prepare(sql);
    if (!stmt) {
        return std::nullopt;
    }
    auto row = stmt->step();
    if (!row || !*row || stmt->columnIsNull(0)) {
        return std::nullopt;
    }
    return stmt->columnInt64(0);
}

[[nodiscard]] inline std::optional<double> scalarDouble(
    const muzaiten::native::SqliteDb &db,
    std::string_view sql)
{
    auto stmt = db.prepare(sql);
    if (!stmt) {
        return std::nullopt;
    }
    auto row = stmt->step();
    if (!row || !*row || stmt->columnIsNull(0)) {
        return std::nullopt;
    }
    return stmt->columnDouble(0);
}

[[nodiscard]] inline std::optional<std::string> scalarText(
    const muzaiten::native::SqliteDb &db,
    std::string_view sql)
{
    auto stmt = db.prepare(sql);
    if (!stmt) {
        return std::nullopt;
    }
    auto row = stmt->step();
    if (!row || !*row || stmt->columnIsNull(0)) {
        return std::nullopt;
    }
    return std::string(stmt->columnTextView(0));
}

[[nodiscard]] inline std::optional<std::vector<std::uint8_t>> scalarBlob(
    const muzaiten::native::SqliteDb &db,
    std::string_view sql)
{
    auto stmt = db.prepare(sql);
    if (!stmt) {
        return std::nullopt;
    }
    auto row = stmt->step();
    if (!row || !*row || stmt->columnIsNull(0)) {
        return std::nullopt;
    }
    const auto view = stmt->columnBlobView(0);
    return std::vector<std::uint8_t>(view.begin(), view.end());
}

[[nodiscard]] inline std::vector<std::string> columnTextList(
    const muzaiten::native::SqliteDb &db,
    std::string_view sql)
{
    std::vector<std::string> out;
    auto stmt = db.prepare(sql);
    if (!stmt) {
        return out;
    }
    while (true) {
        auto row = stmt->step();
        if (!row || !*row) {
            break;
        }
        out.emplace_back(stmt->columnIsNull(0) ? std::string_view{} : stmt->columnTextView(0));
    }
    return out;
}

[[nodiscard]] inline std::vector<std::int64_t> columnInt64List(
    const muzaiten::native::SqliteDb &db,
    std::string_view sql)
{
    std::vector<std::int64_t> out;
    auto stmt = db.prepare(sql);
    if (!stmt) {
        return out;
    }
    while (true) {
        auto row = stmt->step();
        if (!row || !*row) {
            break;
        }
        out.push_back(stmt->columnInt64(0));
    }
    return out;
}

[[nodiscard]] inline bool tableExists(
    const muzaiten::native::SqliteDb &db,
    std::string_view tableName)
{
    auto stmt = db.prepare(
        "SELECT 1 FROM sqlite_master WHERE type IN ('table', 'view') AND name = ?1 LIMIT 1;");
    if (!stmt || !stmt->bind(1, tableName)) {
        return false;
    }
    auto row = stmt->step();
    return row && *row;
}

[[nodiscard]] inline std::optional<std::int64_t> rowCount(
    const muzaiten::native::SqliteDb &db,
    std::string_view tableName)
{
    return scalarInt64(db, "SELECT COUNT(*) FROM " + muzaiten::native::quoteIdent(tableName) + ";");
}

} // namespace nt::sql

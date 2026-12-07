#include "harness/SqliteScaleProbe.h"

#include <sqlite3.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <mutex>
#include <unordered_map>

namespace muzaiten::p4 {

namespace {

constexpr std::array<std::string_view, 10> kAllowlistedSmallTables{
    "sqlite_master",
    "sqlite_schema",
    "ops_file_root",
    "ops_genre_settings",
    "ops_binding_content_match_policy",
    "principal_trust",
    "app_settings",
    "settings",
    "playlist",
    "ops_queue_doc",
};

constexpr std::array<std::string_view, 16> kForbiddenLargeTables{
    "identity",
    "entity",
    "record",
    "claim",
    "link",
    "link_key",
    "annotation",
    "annotation_key",
    "ops_file_placement",
    "ops_file_capture",
    "ops_file_summary",
    "ops_source_group",
    "occurrence",
    "ops_queue_occurrence_hint",
    "listens",
    "listen_deliveries",
};

struct ActiveStmtCounters {
    std::uint64_t rowsEmitted = 0;
    std::uint64_t decodedColumnBytes = 0;
};

std::mutex g_probeMutex;
std::atomic<bool> g_installed{false};
std::atomic<bool> g_active{false};
std::vector<SqliteScaleProbe::StatementRecord> g_records;
std::unordered_map<sqlite3_stmt *, ActiveStmtCounters> g_inflight;

bool containsIdentifier(std::string_view loweredSql, std::string_view table)
{
    std::size_t pos = 0;
    while ((pos = loweredSql.find(table, pos)) != std::string_view::npos) {
        const bool leftBoundary = (pos == 0)
            || !(std::isalnum(static_cast<unsigned char>(loweredSql[pos - 1])) || loweredSql[pos - 1] == '_');
        const std::size_t end = pos + table.size();
        const bool rightBoundary = (end >= loweredSql.size())
            || !(std::isalnum(static_cast<unsigned char>(loweredSql[end])) || loweredSql[end] == '_');
        if (leftBoundary && rightBoundary) {
            return true;
        }
        pos += table.size();
    }
    return false;
}

int traceCallback(unsigned event, void *, void *rawStmt, void *)
{
    if (!g_active.load(std::memory_order_acquire) || !rawStmt) {
        return 0;
    }
    auto *stmt = static_cast<sqlite3_stmt *>(rawStmt);
    if (event == SQLITE_TRACE_STMT) {
        std::scoped_lock lock(g_probeMutex);
        g_inflight[stmt] = {};
        return 0;
    }
    if (event == SQLITE_TRACE_ROW) {
        std::uint64_t rowBytes = 0;
        const int cols = sqlite3_data_count(stmt);
        for (int c = 0; c < cols; ++c) {
            const int n = sqlite3_column_bytes(stmt, c);
            if (n > 0) rowBytes += static_cast<std::uint64_t>(n);
        }
        std::scoped_lock lock(g_probeMutex);
        auto &entry = g_inflight[stmt];
        ++entry.rowsEmitted;
        entry.decodedColumnBytes += rowBytes;
        return 0;
    }
    if (event == SQLITE_TRACE_PROFILE) {
        const char *sql = sqlite3_sql(stmt);
        SqliteScaleProbe::StatementRecord rec;
        rec.normalizedSql = SqliteScaleProbe::normalizeSql(sql ? std::string_view(sql) : std::string_view{});
        rec.fullscanSteps = static_cast<std::uint64_t>(
            std::max(0, sqlite3_stmt_status(stmt, SQLITE_STMTSTATUS_FULLSCAN_STEP, 0)));
        rec.vmSteps = static_cast<std::uint64_t>(
            std::max(0, sqlite3_stmt_status(stmt, SQLITE_STMTSTATUS_VM_STEP, 0)));
        rec.sortSteps = static_cast<std::uint64_t>(
            std::max(0, sqlite3_stmt_status(stmt, SQLITE_STMTSTATUS_SORT, 0)));
        rec.allowlisted = SqliteScaleProbe::isAllowlistedSql(rec.normalizedSql);

        std::scoped_lock lock(g_probeMutex);
        if (const auto it = g_inflight.find(stmt); it != g_inflight.end()) {
            rec.rowsEmitted = it->second.rowsEmitted;
            rec.decodedColumnBytes = it->second.decodedColumnBytes;
            g_inflight.erase(it);
        }
        g_records.push_back(std::move(rec));
    }
    return 0;
}

int autoExtensionInit(sqlite3 *db, char **, const sqlite3_api_routines *)
{
    return sqlite3_trace_v2(
        db,
        SQLITE_TRACE_STMT | SQLITE_TRACE_PROFILE | SQLITE_TRACE_ROW,
        traceCallback,
        nullptr);
}

} // namespace

SqliteScaleProbe::Scope::Scope()
{
    SqliteScaleProbe::install();
    SqliteScaleProbe::reset();
    SqliteScaleProbe::setActive(true);
}

SqliteScaleProbe::Scope::~Scope()
{
    SqliteScaleProbe::setActive(false);
}

bool SqliteScaleProbe::install()
{
    if (g_installed.exchange(true, std::memory_order_acq_rel)) {
        return true;
    }
    const int rc = sqlite3_auto_extension(reinterpret_cast<void (*)()>(autoExtensionInit));
    if (rc != SQLITE_OK) {
        g_installed.store(false, std::memory_order_release);
        return false;
    }
    return true;
}

void SqliteScaleProbe::uninstall()
{
    setActive(false);
    if (g_installed.exchange(false, std::memory_order_acq_rel)) {
        sqlite3_cancel_auto_extension(reinterpret_cast<void (*)()>(autoExtensionInit));
    }
}

void SqliteScaleProbe::setActive(bool active)
{
    g_active.store(active, std::memory_order_release);
}

bool SqliteScaleProbe::isActive()
{
    return g_active.load(std::memory_order_acquire);
}

void SqliteScaleProbe::reset()
{
    std::scoped_lock lock(g_probeMutex);
    g_records.clear();
    g_inflight.clear();
}

std::vector<SqliteScaleProbe::StatementRecord> SqliteScaleProbe::statements()
{
    std::scoped_lock lock(g_probeMutex);
    return g_records;
}

SqliteScaleProbe::Summary SqliteScaleProbe::summary()
{
    std::scoped_lock lock(g_probeMutex);
    Summary out;
    out.queryCount = g_records.size();
    for (const auto &rec : g_records) {
        out.totalFullscanSteps += rec.fullscanSteps;
        if (!rec.allowlisted) {
            out.nonAllowlistedFullscanSteps += rec.fullscanSteps;
        }
        out.totalVmSteps += rec.vmSteps;
        out.totalSortSteps += rec.sortSteps;
        out.totalRowsEmitted += rec.rowsEmitted;
        out.totalDecodedColumnBytes += rec.decodedColumnBytes;
    }
    return out;
}

std::string SqliteScaleProbe::normalizeSql(std::string_view rawSql)
{
    std::string out;
    out.reserve(rawSql.size());
    bool prevSpace = true;
    for (const char ch : rawSql) {
        if (std::isspace(static_cast<unsigned char>(ch))) {
            if (!prevSpace) {
                out.push_back(' ');
                prevSpace = true;
            }
        } else {
            out.push_back(ch);
            prevSpace = false;
        }
    }
    while (!out.empty() && out.back() == ' ') {
        out.pop_back();
    }
    return out;
}

bool SqliteScaleProbe::isAllowlistedSql(std::string_view normalizedSql)
{
    std::string lowered;
    lowered.reserve(normalizedSql.size());
    for (const char ch : normalizedSql) {
        lowered.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(ch))));
    }
    if (lowered.starts_with("pragma") || lowered.starts_with("begin")
        || lowered.starts_with("commit") || lowered.starts_with("rollback")
        || lowered.starts_with("savepoint") || lowered.starts_with("release")) {
        return true;
    }
    for (const auto forbidden : kForbiddenLargeTables) {
        if (containsIdentifier(lowered, forbidden)) {
            return false;
        }
    }
    for (const auto allowed : kAllowlistedSmallTables) {
        if (containsIdentifier(lowered, allowed)) {
            return true;
        }
    }
    return false;
}

} // namespace muzaiten::p4

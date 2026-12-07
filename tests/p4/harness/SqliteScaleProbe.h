#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace muzaiten::p4 {

// Reusable sqlite3_auto_extension + sqlite3_trace_v2 probe recording per-statement
// normalized SQL, FULLSCAN_STEP, VM_STEP, SORT, logical rows emitted, decoded
// column bytes, and small-table allowlist classification.
class SqliteScaleProbe final {
public:
    struct StatementRecord {
        std::string normalizedSql;
        std::uint64_t fullscanSteps = 0;
        std::uint64_t vmSteps = 0;
        std::uint64_t sortSteps = 0;
        std::uint64_t rowsEmitted = 0;
        std::uint64_t decodedColumnBytes = 0;
        bool allowlisted = false;
    };

    struct Summary {
        std::uint64_t queryCount = 0;
        std::uint64_t totalFullscanSteps = 0;
        std::uint64_t nonAllowlistedFullscanSteps = 0;
        std::uint64_t totalVmSteps = 0;
        std::uint64_t totalSortSteps = 0;
        std::uint64_t totalRowsEmitted = 0;
        std::uint64_t totalDecodedColumnBytes = 0;
    };

    class Scope final {
    public:
        Scope();
        ~Scope();
        Scope(const Scope &) = delete;
        Scope &operator=(const Scope &) = delete;
    };

    static bool install();
    static void uninstall();
    static void setActive(bool active);
    static bool isActive();
    static void reset();

    static std::vector<StatementRecord> statements();
    static Summary summary();
    static bool isAllowlistedSql(std::string_view normalizedSql);
    static std::string normalizeSql(std::string_view rawSql);
};

} // namespace muzaiten::p4

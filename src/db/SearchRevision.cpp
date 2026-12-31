#include "db/Database.h"
#include "db/SqlUtil.h"
#include "core/FileIdentity.h"
#include "core/ThreadGuard.h"
#include "native/Crypto.h"
#include "native/Utf8.h"
#include "scanner/DirectoryExclusion.h"

#include <charconv>
#include <cstdint>
#include <filesystem>
#include <limits>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <unordered_map>
#include <vector>

namespace {

// Monotonic counter plus a fresh 128-bit random token on every tracked mutation
// so restoring a backup in place and repeating writes cannot match a stale cache.
std::string revisionStepSql()
{
    return "revision=revision+1, revision_token=lower(hex(randomblob(16)))";
}

bool validRevisionToken(std::string_view token)
{
    if (token.size() != 32) return false;
    for (const char ch : token) {
        const bool hex = (ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f');
        if (!hex) return false;
    }
    return true;
}

bool parseInt64Strict(std::string_view text, std::int64_t &out)
{
    if (text.empty()) return false;
    const char *begin = text.data();
    const char *end = begin + text.size();
    const auto [ptr, ec] = std::from_chars(begin, end, out);
    return ec == std::errc{} && ptr == end;
}

std::string fileIdentitySuffix(const std::string &path)
{
    if (path.empty()) return {};
    struct stat st{};
    if (::stat(path.c_str(), &st) != 0) return {};
    const auto dev = static_cast<std::uint64_t>(st.st_dev);
    const auto fsid = muzaiten::fs_identity::isAnonymousDevice(dev)
        ? muzaiten::fs_identity::filesystemIdForPath(path.c_str())
        : 0;
    const auto volume = muzaiten::fs_identity::stableVolumeToken(dev, fsid);
    return ":" + volume + ":" + std::to_string(static_cast<std::uint64_t>(st.st_ino));
}

struct TrackedTable {
    std::string name;
    std::vector<std::string> columns;
};

const std::vector<TrackedTable> &trackedTables()
{
    // Keep these inputs aligned with the local/MPD search projections and visibility predicates,
    // and with the columns that order a track listing (MusicSort::TrackKeys).
    static const std::vector<TrackedTable> tables{
        {"tracks", {"path", "filename", "title", "artist_name", "album_artist_name", "album_title",
                    "date", "original_date", "duration_ms", "sample_rate_hz", "bitrate_kbps", "channels", "codec",
                    "rating_0_100", "track_number", "disc_number", "file_mtime", "file_size", "bit_depth",
                    "title_sort", "artist_sort", "album_artist_sort", "album_sort", "missing", "metadata_scanned"}},
        {"user_track_ratings", {"track_path", "rating_0_100"}},
        {"pending_track_rating_writes", {"track_path", "rating_0_100", "status"}},
        {"scan_roots", {"path", "library_enabled"}},
        {"mpd_tracks", {"uri", "title", "artist_name", "album_artist_name", "album_title", "date",
                        "duration_ms", "track_number", "disc_number"}},
    };
    return tables;
}

std::string triggerName(std::string_view table, std::string_view operation)
{
    return "search_revision_" + std::string(table) + "_" + muzaiten::native::toLowerAscii(operation);
}

std::string joinStrings(const std::vector<std::string> &parts, std::string_view sep)
{
    std::string out;
    for (std::size_t i = 0; i < parts.size(); ++i) {
        if (i > 0) out += sep;
        out += parts[i];
    }
    return out;
}

} // namespace

bool Database::ensureSearchRevision()
{
    MUZAITEN_ASSERT_NOT_GUI("Database::ensureSearchRevision");
    bool identityValid = false;
    if (auto stmt = m_db.prepare("SELECT database_id, revision, revision_token FROM search_content_state WHERE singleton=1;")) {
        if (auto row = stmt->step(); row && *row) {
            std::int64_t revision = -1;
            const bool ok = parseInt64Strict(SqlUtil::columnString(*stmt, 1), revision);
            const auto isValidNonNullUuid = [](std::string_view s) noexcept {
                if (s.size() == 38 && s.front() == '{' && s.back() == '}') {
                    s = s.substr(1, 36);
                }
                if (s.size() != 36) return false;
                bool anyNonZero = false;
                for (std::size_t i = 0; i < 36; ++i) {
                    const char u = s[i];
                    if (i == 8 || i == 13 || i == 18 || i == 23) {
                        if (u != '-') return false;
                        continue;
                    }
                    const bool hex = (u >= '0' && u <= '9') || (u >= 'a' && u <= 'f') || (u >= 'A' && u <= 'F');
                    if (!hex) return false;
                    if (u != '0') anyNonZero = true;
                }
                return anyNonZero;
            };
            identityValid = isValidNonNullUuid(SqlUtil::columnString(*stmt, 0)) && ok && revision >= 0
                && validRevisionToken(SqlUtil::columnString(*stmt, 2));
        }
    }
    bool mpdStateValid = false;
    std::int64_t existingMpdRevision = 0;
    if (auto stmt = m_db.prepare("SELECT revision, revision_token FROM search_mpd_state WHERE singleton=1;")) {
        if (auto row = stmt->step(); row && *row) {
            std::int64_t revision = -1;
            const bool ok = parseInt64Strict(SqlUtil::columnString(*stmt, 0), revision);
            mpdStateValid = ok && revision >= 0 && validRevisionToken(SqlUtil::columnString(*stmt, 1));
            if (mpdStateValid) existingMpdRevision = revision;
        }
    }
    std::unordered_map<std::string, std::string> installed;
    {
        auto stmt = SqlUtil::prepare(
            m_db,
            "SELECT name, sql FROM sqlite_master WHERE type='trigger' AND name LIKE 'search_revision_%';",
            &m_lastError);
        if (!stmt) return false;
        bool hadError = false;
        while (SqlUtil::stepChecked(*stmt, &hadError, &m_lastError)) {
            installed[SqlUtil::columnString(*stmt, 0)] = SqlUtil::columnString(*stmt, 1);
        }
        if (hadError) return false;
    }
    const std::string stepSql = revisionStepSql();
    const auto hasCurrentTrigger = [&](const std::string &name, const std::string &condition = {}) {
        const auto it = installed.find(name);
        return it != installed.end() && it->second.find(stepSql) != std::string::npos
            && it->second.find(condition) != std::string::npos;
    };
    const auto changeCondition = [](const TrackedTable &table) {
        std::vector<std::string> changed;
        changed.reserve(table.columns.size());
        for (const auto &column : table.columns) {
            changed.push_back("OLD." + column + " IS NOT NEW." + column);
        }
        return joinStrings(changed, " OR ");
    };
    const std::vector<std::string> operations{"INSERT", "UPDATE", "DELETE"};
    bool complete = identityValid;
    for (const auto &table : trackedTables()) {
        for (const auto &operation : operations) {
            complete = complete && hasCurrentTrigger(triggerName(table.name, operation),
                operation == "UPDATE" ? changeCondition(table) : std::string());
        }
    }
    bool haveMpdRevision = mpdStateValid;
    for (const auto &operation : operations) {
        haveMpdRevision = haveMpdRevision
            && hasCurrentTrigger(triggerName("mpd_content", operation))
            && hasCurrentTrigger(triggerName("mpd_scope", operation));
    }
    if (complete && haveMpdRevision) return true;

    SqlUtil::Savepoint migration(m_db, &m_lastError);
    if (!migration.active()) return false;
    const auto exec = [&](std::string_view sql) {
        return SqlUtil::exec(m_db, sql, &m_lastError);
    };
    if (!complete) {
        if (!exec("CREATE TABLE IF NOT EXISTS search_content_state (singleton INTEGER PRIMARY KEY CHECK(singleton=1), database_id TEXT NOT NULL, revision INTEGER NOT NULL CHECK(revision>=0), revision_token TEXT NOT NULL DEFAULT '')")) return false;
        if (!SqlUtil::tableHasColumn(m_db, "search_content_state", "revision_token")) {
            if (!exec("ALTER TABLE search_content_state ADD COLUMN revision_token TEXT NOT NULL DEFAULT ''")) return false;
        }
        if (!exec("DELETE FROM search_content_state")) return false;
        {
            auto ins = SqlUtil::prepare(
                m_db,
                "INSERT INTO search_content_state (singleton, database_id, revision, revision_token) VALUES(1, ?, 0, lower(hex(randomblob(16))));",
                &m_lastError);
            if (!ins) return false;
            ins->bind(1, muzaiten::native::randomUuidV4());
            if (!SqlUtil::execStmt(*ins, &m_lastError)) return false;
        }
        for (const auto &table : trackedTables()) {
            for (const auto &operation : operations) {
                const std::string name = triggerName(table.name, operation);
                if (!exec("DROP TRIGGER IF EXISTS " + name)) return false;
                const std::string when = operation == "UPDATE"
                    ? " WHEN " + changeCondition(table) : std::string();
                if (!exec("CREATE TRIGGER " + name + " AFTER " + operation + " ON " + table.name + when
                          + " BEGIN UPDATE search_content_state SET " + stepSql + " WHERE singleton=1; END")) {
                    return false;
                }
            }
        }
    }
    if (!haveMpdRevision) {
        if (!exec("CREATE TABLE IF NOT EXISTS search_mpd_state (singleton INTEGER PRIMARY KEY CHECK(singleton=1), revision INTEGER NOT NULL, revision_token TEXT NOT NULL DEFAULT '')")) return false;
        if (!SqlUtil::tableHasColumn(m_db, "search_mpd_state", "revision_token")) {
            if (!exec("ALTER TABLE search_mpd_state ADD COLUMN revision_token TEXT NOT NULL DEFAULT ''")) return false;
        }
        const std::int64_t repairedMpdRevision =
            (mpdStateValid && existingMpdRevision < std::numeric_limits<std::int64_t>::max())
                ? (existingMpdRevision + 1)
                : 0;
        if (!exec("DELETE FROM search_mpd_state")) return false;
        {
            auto ins = SqlUtil::prepare(
                m_db,
                "INSERT INTO search_mpd_state (singleton, revision, revision_token) VALUES(1, ?, lower(hex(randomblob(16))));",
                &m_lastError);
            if (!ins) return false;
            ins->bind(1, repairedMpdRevision);
            if (!SqlUtil::execStmt(*ins, &m_lastError)) return false;
        }
        for (const auto &operation : operations) {
            const std::string trackCondition = operation == "UPDATE"
                ? " WHEN OLD.source_id IS NOT NEW.source_id OR " + changeCondition(trackedTables().back()) : std::string();
            const std::string sourceCondition = operation == "UPDATE"
                ? " WHEN (OLD.kind='mpd' OR NEW.kind='mpd') AND "
                  "(OLD.enabled IS NOT NEW.enabled OR OLD.kind IS NOT NEW.kind OR OLD.id IS NOT NEW.id)"
                : operation == "INSERT" ? " WHEN NEW.kind='mpd'"
                                        : " WHEN OLD.kind='mpd'";
            const auto create = [&](std::string_view name, std::string_view table, const std::string &condition) {
                const std::string fullName = triggerName(name, operation);
                return exec("DROP TRIGGER IF EXISTS " + fullName)
                    && exec("CREATE TRIGGER " + fullName + " AFTER " + operation + " ON " + std::string(table)
                            + condition + " BEGIN UPDATE search_mpd_state SET " + stepSql + " WHERE singleton=1; END");
            };
            if (!create("mpd_content", "mpd_tracks", trackCondition)
                || !create("mpd_scope", "media_sources", sourceCondition)) return false;
        }
    }
    return migration.commit();
}

Database::SearchContentState Database::searchContentState(bool mpdOnly) const
{
    MUZAITEN_ASSERT_NOT_GUI("Database::searchContentState");
    SearchContentState state;
    const std::string_view sql = mpdOnly
        ? "SELECT c.database_id, m.revision, m.revision_token FROM search_content_state c CROSS JOIN search_mpd_state m "
          "WHERE c.singleton=1 AND m.singleton=1;"
        : "SELECT database_id, revision, revision_token FROM search_content_state WHERE singleton=1;";
    auto stmt = SqlUtil::prepare(m_db, sql);
    if (!stmt || !SqlUtil::step(*stmt)) return state;
    const bool ok = parseInt64Strict(SqlUtil::columnString(*stmt, 1), state.revision);
    state.revisionToken = SqlUtil::columnString(*stmt, 2);
    if (!ok || state.revision < 0 || !validRevisionToken(state.revisionToken)) return {};
    if (!mpdOnly) {
        const std::string excludedKey =
            muzaiten::scanner::DirectoryExclusionMatcher::canonicalKey(effectiveExcludedDirectories());
        std::string tokenInput = state.revisionToken;
        tokenInput.push_back('|');
        tokenInput.append(excludedKey);
        const std::string digestHex = muzaiten::native::sha256Hex(tokenInput);
        state.revisionToken = digestHex.substr(0, 32);
    }
    std::error_code ec;
    std::filesystem::path resolved = std::filesystem::canonical(m_db.path(), ec);
    if (ec) {
        ec.clear();
        resolved = std::filesystem::absolute(m_db.path(), ec).lexically_normal();
    }
    state.databasePath = (ec ? m_db.path() : resolved).string();
    state.databaseId = SqlUtil::columnString(*stmt, 0) + fileIdentitySuffix(state.databasePath);
    return state;
}

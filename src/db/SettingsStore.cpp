#include "db/SettingsStore.h"
#include "db/SettingsMirror.h"
#include "core/ThreadGuard.h"
#include "db/SqlUtil.h"
#include "native/Fs.h"

#include <charconv>
#include <cstdint>
#include <filesystem>
#include <string_view>
#include <unordered_map>
#include <utility>

namespace {

bool parseStrictNonNegativeInt64(std::string_view text, std::int64_t &out) noexcept
{
    while (!text.empty() && (text.front() == ' ' || text.front() == '\t' || text.front() == '\r' || text.front() == '\n')) {
        text.remove_prefix(1);
    }
    while (!text.empty() && (text.back() == ' ' || text.back() == '\t' || text.back() == '\r' || text.back() == '\n')) {
        text.remove_suffix(1);
    }
    if (text.empty()) return false;
    std::int64_t value = 0;
    const auto [ptr, ec] = std::from_chars(text.data(), text.data() + text.size(), value);
    if (ec != std::errc{} || ptr != text.data() + text.size() || value < 0) return false;
    out = value;
    return true;
}

} // namespace

SettingsStore::PreparedOpen SettingsStore::openStorage(const std::string &path)
{
    MUZAITEN_ASSERT_NOT_GUI("SettingsStore::open");
    PreparedOpen result;
    result.path = path;

    std::error_code ec;
    const std::filesystem::path parent = std::filesystem::absolute(std::filesystem::path(path), ec).parent_path();
    if (!parent.empty()) {
        (void)muzaiten::native::ensureDir(parent);
    }

    muzaiten::native::SqliteOpenOptions opts;
    opts.readOnly = false;
    opts.createIfMissing = true;
    opts.walMode = false;
    opts.foreignKeys = false;
    opts.synchronousNormal = false;
    opts.busyTimeoutMs = 5000;
    auto opened = muzaiten::native::SqliteDb::open(std::filesystem::path(path), opts);
    if (!opened) {
        result.lastError = opened.error();
        return result;
    }
    result.db = std::move(*opened);

    if (!SqlUtil::exec(result.db, "PRAGMA synchronous = NORMAL;", &result.lastError)
        || !SqlUtil::enableWal(result.db, &result.lastError)) {
        return result;
    }

    bool schemaCurrent = false;
    if (auto verStmt = result.db.prepare("SELECT value FROM meta WHERE key = 'schemaVersion';")) {
        auto row = verStmt->step();
        if (!row) {
            result.lastError = row.error();
            return result;
        }
        if (*row && !verStmt->columnIsNull(0)) {
            std::int64_t version = 0;
            if (!parseStrictNonNegativeInt64(verStmt->columnTextView(0), version)) {
                result.lastError = "Invalid schema version metadata";
                return result;
            }
            if (version > currentSchemaVersion) {
                result.lastError = "Unsupported schema version " + std::to_string(version)
                    + " (maximum supported: " + std::to_string(currentSchemaVersion) + ")";
                return result;
            }
            schemaCurrent = (version == currentSchemaVersion);
        }
    } else {
        if (!SqlUtil::validateSchemaVersion(result.db, "meta", "schemaVersion",
                                            currentSchemaVersion, &result.lastError)) {
            return result;
        }
    }

    if (schemaCurrent) {
        if (auto snapshot = result.db.prepare("SELECT key, value FROM settings;")) {
            bool hadError = false;
            while (SqlUtil::stepChecked(*snapshot, &hadError, &result.lastError)) {
                result.values[SqlUtil::columnString(*snapshot, 0)] = SqlUtil::columnString(*snapshot, 1);
            }
            if (hadError) {
                return result;
            }
            result.ready = true;
            return result;
        }
    }

    // The statements below change nothing in a finished schema, so a connection
    // that waited here for another one repeats them safely.
    SqlUtil::Savepoint migration(result.db, &result.lastError, SqlUtil::Savepoint::Lock::Immediate);
    if (!migration.active()) return result;

    static constexpr const char kCreateSql[] =
        "CREATE TABLE IF NOT EXISTS settings (key TEXT PRIMARY KEY, value TEXT NOT NULL, updated_at TEXT NOT NULL);"
        "CREATE TABLE IF NOT EXISTS meta (key TEXT PRIMARY KEY, value TEXT NOT NULL);"
        "INSERT INTO meta(key, value) VALUES('schemaVersion', '1') ON CONFLICT(key) DO NOTHING;";
    static_assert(currentSchemaVersion == 1);
    if (!SqlUtil::exec(result.db, kCreateSql, &result.lastError)
        || !SqlUtil::exec(result.db, "SELECT key, value, updated_at FROM settings LIMIT 0;", &result.lastError)) {
        return result;
    }
    if (!migration.commit()) return result;

    auto snapshot = SqlUtil::prepare(result.db, "SELECT key, value FROM settings;", &result.lastError);
    if (!snapshot) return result;
    bool hadError = false;
    while (SqlUtil::stepChecked(*snapshot, &hadError, &result.lastError)) {
        result.values[SqlUtil::columnString(*snapshot, 0)] = SqlUtil::columnString(*snapshot, 1);
    }
    if (hadError) return result;
    result.ready = true;
    return result;
}

SettingsStore::SettingsStore(PreparedOpen prepared)
    : m_ready(prepared.ready)
    , m_lastError(std::move(prepared.lastError))
    , m_db(std::move(prepared.db))
{
    if (!m_ready) return;
    m_mirror = SettingsMirror::acquire(prepared.path, SettingsMirror::Table::State, std::move(prepared.values));
}

SettingsStore::SettingsStore(const std::string &path)
    : SettingsStore(openStorage(path))
{
}

SettingsStore::~SettingsStore()
{
    m_db.close();
}

bool SettingsStore::isOpen() const
{
    return m_ready && bool(m_mirror);
}

void SettingsStore::releaseCacheMemory()
{
    if (m_mirror) m_mirror->releaseCacheMemory();
    if (!m_db.isOpen()) return;
    MUZAITEN_ASSERT_NOT_GUI("SettingsStore::releaseCacheMemory");
    (void)m_db.exec("PRAGMA shrink_memory;");
}

bool SettingsStore::disableAutoCheckpoint()
{
    if (!m_db.isOpen()) return false;
    MUZAITEN_ASSERT_NOT_GUI("SettingsStore::disableAutoCheckpoint");
    return m_ready && m_mirror && SqlUtil::disableAutoCheckpoint(m_db)
        && m_mirror->disableAutoCheckpoint();
}

SettingsStore::SettingsStore(std::shared_ptr<SettingsMirror> mirror)
    : m_ready(bool(mirror)), m_mirror(std::move(mirror))
{
}

std::string SettingsStore::setting(const std::string &key, const std::string &fallback) const
{
    return m_mirror ? m_mirror->setting(key, fallback) : fallback;
}

bool SettingsStore::setSetting(const std::string &key, const std::string &value)
{
    return m_mirror && m_mirror->setSetting(key, value);
}

bool SettingsStore::removeSetting(const std::string &key)
{
    return m_mirror && m_mirror->removeSetting(key);
}

#include "db/PlaylistDatabase.h"
#include "core/ThreadGuard.h"
#include "db/SqlUtil.h"
#include "native/Fs.h"
#include "native/Json.h"

#include <algorithm>
#include <charconv>
#include <chrono>
#include <filesystem>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace {

std::string statusToString(PlaylistItemStatus status)
{
    switch (status) {
    case PlaylistItemStatus::Matched:     return "matched";
    case PlaylistItemStatus::Missing:     return "missing";
    case PlaylistItemStatus::Pending:     return "pending";
    case PlaylistItemStatus::MultiMatch:  return "multi";
    case PlaylistItemStatus::Approximate: return "approx";
    }
    return "matched";
}

PlaylistItemStatus statusFromString(std::string_view value)
{
    if (value == "missing") return PlaylistItemStatus::Missing;
    if (value == "pending") return PlaylistItemStatus::Pending;
    if (value == "multi")   return PlaylistItemStatus::MultiMatch;
    if (value == "approx")  return PlaylistItemStatus::Approximate;
    return PlaylistItemStatus::Matched;
}

std::int64_t nowSecs()
{
    return std::chrono::duration_cast<std::chrono::seconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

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

std::string sqliteFileUri(const std::string &path, std::string_view query)
{
    std::error_code ec;
    const std::filesystem::path fsPath(path);
    std::filesystem::path abs = std::filesystem::absolute(fsPath, ec);
    const std::string raw = (ec ? fsPath : abs).lexically_normal().string();
    std::string encoded = "file://";
    encoded.reserve(raw.size() + 16 + query.size());
    static constexpr char kHex[] = "0123456789ABCDEF";
    for (unsigned char ch : raw) {
        const bool unreserved = (ch >= 'A' && ch <= 'Z')
            || (ch >= 'a' && ch <= 'z')
            || (ch >= '0' && ch <= '9')
            || ch == '-' || ch == '.' || ch == '_' || ch == '~' || ch == '/';
        if (unreserved) {
            encoded.push_back(static_cast<char>(ch));
        } else {
            encoded.push_back('%');
            encoded.push_back(kHex[(ch >> 4) & 0x0F]);
            encoded.push_back(kHex[ch & 0x0F]);
        }
    }
    encoded.append(query);
    return encoded;
}

// candidates column <-> std::vector<std::string>. Stored as a JSON array of paths.
std::string candidatesToJson(const std::vector<std::string> &paths)
{
    if (paths.empty()) {
        return {};
    }
    muzaiten::native::Json array = muzaiten::native::Json::array();
    for (const std::string &path : paths) {
        array.push_back(path);
    }
    return muzaiten::native::dumpJson(array);
}

std::vector<std::string> candidatesFromJson(std::string_view json)
{
    if (json.empty()) {
        return {};
    }
    const auto parsed = muzaiten::native::parseJson(json);
    if (!parsed || !parsed->is_array()) {
        return {};
    }
    std::vector<std::string> paths;
    for (const auto &value : *parsed) {
        if (value.is_string()) {
            const std::string &path = value.get_ref<const std::string &>();
            if (!path.empty()) {
                paths.push_back(path);
            }
        }
    }
    return paths;
}

} // namespace

PlaylistDatabase::PlaylistDatabase(std::string connectionName)
    : m_connectionName(std::move(connectionName))
{
}

PlaylistDatabase::~PlaylistDatabase()
{
    m_db.close();
}

bool PlaylistDatabase::open(const std::string &path)
{
    MUZAITEN_ASSERT_NOT_GUI("PlaylistDatabase::open");
    std::error_code ec;
    const std::filesystem::path fsPath(path);
    const std::filesystem::path parent = std::filesystem::absolute(fsPath, ec).parent_path();
    if (!parent.empty()) {
        (void)muzaiten::native::ensureDir(parent);
    }

    m_db.close();
    muzaiten::native::SqliteOpenOptions opts;
    opts.readOnly = false;
    opts.createIfMissing = true;
    opts.walMode = false;
    opts.foreignKeys = false;
    opts.synchronousNormal = false;
    opts.busyTimeoutMs = 5000;
    auto opened = muzaiten::native::SqliteDb::open(fsPath, opts);
    if (!opened) {
        m_lastError = opened.error();
        return false;
    }
    m_db = std::move(*opened);
    if (!SqlUtil::exec(m_db,
            "PRAGMA foreign_keys = ON;"
            "PRAGMA synchronous = NORMAL;",
            &m_lastError)
        || !SqlUtil::enableWal(m_db, &m_lastError)) {
        return false;
    }

    return migrate();
}

bool PlaylistDatabase::openReadOnly(const std::string &path)
{
    MUZAITEN_ASSERT_NOT_GUI("PlaylistDatabase::openReadOnly");
    std::error_code ec;
    const std::filesystem::path fsPath(path);
    if (!std::filesystem::is_regular_file(fsPath, ec) || ec) {
        m_lastError = "Playlist database not found";
        return false;
    }
    m_db.close();
    muzaiten::native::SqliteOpenOptions opts;
    opts.readOnly = true;
    opts.createIfMissing = false;
    opts.walMode = false;
    opts.foreignKeys = false;
    opts.synchronousNormal = false;
    opts.busyTimeoutMs = 5000;
    auto opened = muzaiten::native::SqliteDb::open(fsPath, opts);
    if (!opened) {
        m_lastError = opened.error();
        return false;
    }
    m_db = std::move(*opened);
    if (!SqlUtil::exec(m_db, "PRAGMA query_only=ON;", &m_lastError)) {
        m_lastError = "Playlist schema is not current";
        return false;
    }
    auto stmt = SqlUtil::prepare(m_db, "SELECT MAX(version) FROM schema_migrations;", &m_lastError);
    if (!stmt || !SqlUtil::step(*stmt, &m_lastError)
        || stmt->columnInt(0) < 4 || stmt->columnInt(0) > currentSchemaVersion) {
        m_lastError = "Playlist schema is not current";
        return false;
    }
    return true;
}

bool PlaylistDatabase::openForScan(const std::string &path, const std::string &libraryPath)
{
    MUZAITEN_ASSERT_NOT_GUI("PlaylistDatabase::openForScan");
    m_db.close();
    muzaiten::native::SqliteOpenOptions opts;
    opts.readOnly = false;
    opts.createIfMissing = false;
    opts.walMode = false;
    opts.foreignKeys = false;
    opts.synchronousNormal = false;
    opts.openUri = true;
    opts.busyTimeoutMs = 5000;
    const std::string uri = sqliteFileUri(path, "?mode=rw");
    auto opened = muzaiten::native::SqliteDb::open(std::filesystem::path(uri), opts);
    if (!opened) {
        m_lastError = opened.error();
        return false;
    }
    m_db = std::move(*opened);
    if (!SqlUtil::exec(m_db, "PRAGMA main.synchronous=NORMAL;", &m_lastError)) {
        return false;
    }
    auto attach = SqlUtil::prepare(m_db, "ATTACH DATABASE ? AS scan_library;", &m_lastError);
    if (!attach) return false;
    const std::string libUri = sqliteFileUri(libraryPath, "?mode=ro");
    attach->bind(1, libUri);
    return SqlUtil::execStmt(*attach, &m_lastError);
}

bool PlaylistDatabase::beginBatch()
{
    MUZAITEN_ASSERT_NOT_GUI("PlaylistDatabase::beginBatch");
    if (!SqlUtil::exec(m_db, "BEGIN IMMEDIATE;", &m_lastError)) {
        return false;
    }
    if (!SqlUtil::exec(m_db, "SAVEPOINT muzaiten_playlist_batch;", &m_lastError)) {
        (void)m_db.exec("ROLLBACK;");
        return false;
    }
    m_batchActive = true;
    return true;
}

bool PlaylistDatabase::commitBatch()
{
    MUZAITEN_ASSERT_NOT_GUI("PlaylistDatabase::commitBatch");
    if (!SqlUtil::exec(m_db, "RELEASE SAVEPOINT muzaiten_playlist_batch;", &m_lastError)) {
        return false;
    }
    if (!SqlUtil::exec(m_db, "COMMIT;", &m_lastError)) {
        return false;
    }
    m_batchActive = false;
    return true;
}

void PlaylistDatabase::rollbackBatch()
{
    MUZAITEN_ASSERT_NOT_GUI("PlaylistDatabase::rollbackBatch");
    if (!m_batchActive) return;
    (void)m_db.exec("ROLLBACK TO SAVEPOINT muzaiten_playlist_batch;");
    (void)m_db.exec("RELEASE SAVEPOINT muzaiten_playlist_batch;");
    (void)m_db.exec("ROLLBACK;");
    m_batchActive = false;
}

void PlaylistDatabase::releaseCacheMemory()
{
    MUZAITEN_ASSERT_NOT_GUI("PlaylistDatabase::releaseCacheMemory");
    if (!m_db.isOpen()) {
        return;
    }
    (void)m_db.exec("PRAGMA shrink_memory;");
}

bool PlaylistDatabase::migrate()
{
    MUZAITEN_ASSERT_NOT_GUI("PlaylistDatabase::migrate");
    bool hasMigrationsTable = false;
    bool schemaCurrent = false;
    const auto readSchema = [&]() -> bool {
        hasMigrationsTable = schemaCurrent = false;
        auto current = m_db.prepare("SELECT MAX(version), COUNT(*) FROM schema_migrations WHERE version > 0;");
        if (!current) {
            return SqlUtil::validateSchemaVersion(m_db, "schema_migrations", {}, currentSchemaVersion, &m_lastError);
        }
        hasMigrationsTable = true;
        auto row = current->step();
        if (!row) {
            m_lastError = row.error();
            return false;
        }
        if (!*row || current->columnIsNull(0)) return true;
        std::int64_t version = 0;
        if (!parseStrictNonNegativeInt64(current->columnTextView(0), version)) {
            m_lastError = "Invalid schema version metadata";
            return false;
        }
        if (version > currentSchemaVersion) {
            m_lastError = "Unsupported schema version " + std::to_string(version)
                + " (maximum supported: " + std::to_string(currentSchemaVersion) + ")";
            return false;
        }
        schemaCurrent = version == currentSchemaVersion && current->columnInt(1) == currentSchemaVersion
            && m_db.exec("SELECT id, name, comment, created_at, updated_at FROM playlists LIMIT 0;")
            && m_db.exec("SELECT scan_missing FROM playlist_items LIMIT 0;");
        return true;
    };
    if (!readSchema()) return false;
    if (schemaCurrent) {
        // Opening a current store writes nothing, and the WAL is removed
        // when the last connection closes: without a frame here, the
        // session's first playlist edit would pay the fresh WAL's syncs.
        return SqlUtil::writeWalFrame(m_db, &m_lastError);
    }

    // One connection changes the schema while the others wait here. They then
    // read it again under the write lock and find it finished.
    SqlUtil::Savepoint upgrade(m_db, &m_lastError, SqlUtil::Savepoint::Lock::Immediate);
    if (!upgrade.active() || !readSchema()) return false;
    if (schemaCurrent) return upgrade.commit();

    if (!hasMigrationsTable) {
        int existingTables = -1;
        if (auto cnt = SqlUtil::prepare(
                m_db,
                "SELECT COUNT(*) FROM sqlite_master WHERE type = 'table' AND name NOT LIKE 'sqlite_%';",
                &m_lastError)) {
            bool hadError = false;
            if (SqlUtil::stepChecked(*cnt, &hadError, &m_lastError)) {
                existingTables = cnt->columnInt(0);
            }
            if (hadError) return false;
        } else {
            return false;
        }
        if (existingTables == 0) {
            SqlUtil::Savepoint migration(m_db, &m_lastError);
            if (!migration.active()) return false;
            static constexpr const char kFreshPlaylistSql[] =
                "CREATE TABLE schema_migrations (version INTEGER PRIMARY KEY, applied_at TEXT NOT NULL);"
                "CREATE TABLE playlists ("
                "id INTEGER PRIMARY KEY AUTOINCREMENT, "
                "name TEXT NOT NULL, "
                "comment TEXT, "
                "created_at INTEGER NOT NULL, "
                "updated_at INTEGER NOT NULL);"
                "CREATE TABLE playlist_items ("
                "id INTEGER PRIMARY KEY AUTOINCREMENT, "
                "playlist_id INTEGER NOT NULL, "
                "ordinal INTEGER NOT NULL, "
                "track_path TEXT, "
                "title_snapshot TEXT, "
                "artist_snapshot TEXT, "
                "album_snapshot TEXT, "
                "duration_ms INTEGER NOT NULL DEFAULT 0, "
                "added_at INTEGER NOT NULL, "
                "modified_at INTEGER NOT NULL, "
                "comment TEXT, "
                "query TEXT, "
                "status TEXT NOT NULL DEFAULT 'matched', "
                "candidates TEXT, "
                "external_id TEXT, "
                "source_text TEXT, "
                "scan_missing INTEGER NOT NULL DEFAULT 0, "
                "FOREIGN KEY(playlist_id) REFERENCES playlists(id) ON DELETE CASCADE);"
                "CREATE INDEX idx_playlist_items_playlist ON playlist_items(playlist_id, ordinal);"
                "CREATE INDEX idx_playlist_items_path ON playlist_items(track_path);"
                "CREATE INDEX idx_playlist_items_scan_missing ON playlist_items(track_path) WHERE status = 'missing' AND scan_missing = 1;"
                "INSERT INTO schema_migrations(version, applied_at) VALUES"
                "(1,datetime('now')),(2,datetime('now')),(3,datetime('now')),(4,datetime('now')),(5,datetime('now'));";
            if (!SqlUtil::exec(m_db, kFreshPlaylistSql, &m_lastError)) {
                return false;
            }
            // Committing the fresh schema writes WAL frames directly.
            return migration.commit() && upgrade.commit();
        }
    }

    SqlUtil::Savepoint migration(m_db, &m_lastError);
    if (!migration.active()) return false;

    const char *const statements[] = {
        "CREATE TABLE IF NOT EXISTS schema_migrations (version INTEGER PRIMARY KEY, applied_at TEXT NOT NULL);",
        "CREATE TABLE IF NOT EXISTS playlists ("
        "id INTEGER PRIMARY KEY AUTOINCREMENT, "
        "name TEXT NOT NULL, "
        "comment TEXT, "
        "created_at INTEGER NOT NULL, "
        "updated_at INTEGER NOT NULL);",
        "CREATE TABLE IF NOT EXISTS playlist_items ("
        "id INTEGER PRIMARY KEY AUTOINCREMENT, "
        "playlist_id INTEGER NOT NULL, "
        "ordinal INTEGER NOT NULL, "
        "track_path TEXT, "
        "title_snapshot TEXT, "
        "artist_snapshot TEXT, "
        "album_snapshot TEXT, "
        "duration_ms INTEGER NOT NULL DEFAULT 0, "
        "added_at INTEGER NOT NULL, "
        "modified_at INTEGER NOT NULL, "
        "comment TEXT, "
        "query TEXT, "
        "status TEXT NOT NULL DEFAULT 'matched', "
        "candidates TEXT, "
        "external_id TEXT, "
        "source_text TEXT, "
        "FOREIGN KEY(playlist_id) REFERENCES playlists(id) ON DELETE CASCADE);",
        "CREATE INDEX IF NOT EXISTS idx_playlist_items_playlist ON playlist_items(playlist_id, ordinal);",
        "INSERT OR IGNORE INTO schema_migrations(version, applied_at) VALUES(1, datetime('now'));",
    };
    for (const char *statement : statements) {
        if (!SqlUtil::exec(m_db, statement, &m_lastError)) {
            return false;
        }
    }

    // v2: candidates column (JSON array of paths) for MultiMatch import items.
    // Fresh databases get it from the CREATE above; v1 databases need the ALTER.
    if (!SqlUtil::ensureColumn(m_db, "playlist_items", "candidates",
                               "candidates TEXT", &m_lastError)) {
        return false;
    }
    if (!SqlUtil::exec(m_db,
            "INSERT OR IGNORE INTO schema_migrations(version, applied_at) VALUES(2, datetime('now'));",
            &m_lastError)) {
        return false;
    }

    // v3: external_id column (import source id, e.g. "youtube:ID") for link-back
    // and idempotent re-import. Same column-presence self-heal as v2.
    if (!SqlUtil::ensureColumn(m_db, "playlist_items", "external_id",
                               "external_id TEXT", &m_lastError)) {
        return false;
    }
    if (!SqlUtil::exec(m_db,
            "INSERT OR IGNORE INTO schema_migrations(version, applied_at) VALUES(3, datetime('now'));",
            &m_lastError)) {
        return false;
    }

    // v4: source_text column: the original import string, kept immutable even when
    // the item is later matched/replaced. Same column-presence self-heal.
    if (!SqlUtil::ensureColumn(m_db, "playlist_items", "source_text",
                               "source_text TEXT", &m_lastError)) {
        return false;
    }
    if (!SqlUtil::exec(m_db,
            "INSERT OR IGNORE INTO schema_migrations(version, applied_at) VALUES(4, datetime('now'));",
            &m_lastError)) {
        return false;
    }
    // A scan mark can be reversed on sighting the same path. A missing
    // occurrence without that provenance requires explicit relinking.
    if (!SqlUtil::ensureColumn(m_db, "playlist_items", "scan_missing",
                               "scan_missing INTEGER NOT NULL DEFAULT 0", &m_lastError)) {
        return false;
    }
    if (!SqlUtil::exec(m_db, "CREATE INDEX IF NOT EXISTS idx_playlist_items_path ON playlist_items(track_path);", &m_lastError)
        || !SqlUtil::exec(m_db, "CREATE INDEX IF NOT EXISTS idx_playlist_items_scan_missing "
                                "ON playlist_items(track_path) WHERE status = 'missing' AND scan_missing = 1;", &m_lastError)
        || !SqlUtil::exec(m_db, "INSERT OR IGNORE INTO schema_migrations(version, applied_at) VALUES(5, datetime('now'));", &m_lastError)
        || !SqlUtil::exec(m_db, "SELECT id, name, comment, created_at, updated_at FROM playlists LIMIT 0;", &m_lastError)) {
        return false;
    }
    // A current store's migration rewrites nothing, and the WAL is removed when
    // the last connection closes: without a frame here, the session's first
    // playlist edit would pay the fresh WAL's syncs.
    if (!SqlUtil::writeWalFrame(m_db, &m_lastError)) return false;
    return migration.commit() && upgrade.commit();
}

bool PlaylistDatabase::touchPlaylist(std::int64_t playlistId)
{
    MUZAITEN_ASSERT_NOT_GUI("PlaylistDatabase::touchPlaylist");
    auto stmt = SqlUtil::prepare(m_db, "UPDATE playlists SET updated_at = ? WHERE id = ?;", &m_lastError);
    if (!stmt) return false;
    stmt->bind(1, nowSecs());
    stmt->bind(2, playlistId);
    return SqlUtil::execStmt(*stmt, &m_lastError);
}

std::vector<Playlist> PlaylistDatabase::playlists() const
{
    MUZAITEN_ASSERT_NOT_GUI("PlaylistDatabase::playlists");
    std::vector<Playlist> result;
    auto stmt = SqlUtil::prepare(
        m_db,
        "SELECT p.id, p.name, p.comment, p.created_at, p.updated_at, "
        "(SELECT COUNT(*) FROM playlist_items i WHERE i.playlist_id = p.id) "
        "FROM playlists p ORDER BY p.name COLLATE NOCASE;",
        &m_lastError);
    if (!stmt) return result;
    while (SqlUtil::step(*stmt, &m_lastError)) {
        Playlist playlist;
        playlist.id = stmt->columnInt64(0);
        playlist.name = SqlUtil::columnString(*stmt, 1);
        playlist.comment = SqlUtil::columnString(*stmt, 2);
        playlist.createdAt = stmt->columnInt64(3);
        playlist.updatedAt = stmt->columnInt64(4);
        playlist.itemCount = stmt->columnInt(5);
        result.push_back(std::move(playlist));
    }
    return result;
}

Playlist PlaylistDatabase::playlist(std::int64_t id) const
{
    MUZAITEN_ASSERT_NOT_GUI("PlaylistDatabase::playlist");
    Playlist playlist;
    // Mirror playlists(): carry the live item count so single-playlist lookups
    // (e.g. the selector badge during a streaming drop-import) stay current
    // instead of reporting a default 0.
    auto stmt = SqlUtil::prepare(
        m_db,
        "SELECT p.id, p.name, p.comment, p.created_at, p.updated_at, "
        "(SELECT COUNT(*) FROM playlist_items i WHERE i.playlist_id = p.id) "
        "FROM playlists p WHERE p.id = ?;",
        &m_lastError);
    if (!stmt) return playlist;
    stmt->bind(1, id);
    if (SqlUtil::step(*stmt, &m_lastError)) {
        playlist.id = stmt->columnInt64(0);
        playlist.name = SqlUtil::columnString(*stmt, 1);
        playlist.comment = SqlUtil::columnString(*stmt, 2);
        playlist.createdAt = stmt->columnInt64(3);
        playlist.updatedAt = stmt->columnInt64(4);
        playlist.itemCount = stmt->columnInt(5);
    }
    return playlist;
}

std::int64_t PlaylistDatabase::createPlaylist(const std::string &name, const std::string &comment)
{
    MUZAITEN_ASSERT_NOT_GUI("PlaylistDatabase::createPlaylist");
    const std::int64_t now = nowSecs();
    auto stmt = SqlUtil::prepare(
        m_db,
        "INSERT INTO playlists(name, comment, created_at, updated_at) VALUES(?, ?, ?, ?);",
        &m_lastError);
    if (!stmt) return 0;
    SqlUtil::bindText(*stmt, 1, name);
    SqlUtil::bindNullableText(*stmt, 2, comment);
    stmt->bind(3, now);
    stmt->bind(4, now);
    if (!SqlUtil::execStmt(*stmt, &m_lastError)) {
        return 0;
    }
    return m_db.lastInsertRowId();
}

bool PlaylistDatabase::renamePlaylist(std::int64_t id, const std::string &name)
{
    MUZAITEN_ASSERT_NOT_GUI("PlaylistDatabase::renamePlaylist");
    auto stmt = SqlUtil::prepare(m_db, "UPDATE playlists SET name = ?, updated_at = ? WHERE id = ?;", &m_lastError);
    if (!stmt) return false;
    SqlUtil::bindText(*stmt, 1, name);
    stmt->bind(2, nowSecs());
    stmt->bind(3, id);
    return SqlUtil::execStmt(*stmt, &m_lastError);
}

bool PlaylistDatabase::setPlaylistComment(std::int64_t id, const std::string &comment)
{
    MUZAITEN_ASSERT_NOT_GUI("PlaylistDatabase::setPlaylistComment");
    auto stmt = SqlUtil::prepare(m_db, "UPDATE playlists SET comment = ?, updated_at = ? WHERE id = ?;", &m_lastError);
    if (!stmt) return false;
    SqlUtil::bindNullableText(*stmt, 1, comment);
    stmt->bind(2, nowSecs());
    stmt->bind(3, id);
    return SqlUtil::execStmt(*stmt, &m_lastError);
}

bool PlaylistDatabase::deletePlaylist(std::int64_t id)
{
    MUZAITEN_ASSERT_NOT_GUI("PlaylistDatabase::deletePlaylist");
    auto stmt = SqlUtil::prepare(m_db, "DELETE FROM playlists WHERE id = ?;", &m_lastError);
    if (!stmt) return false;
    stmt->bind(1, id);
    // ON DELETE CASCADE removes the items (foreign_keys pragma is on).
    return SqlUtil::execStmt(*stmt, &m_lastError);
}

std::vector<PlaylistItem> PlaylistDatabase::items(std::int64_t playlistId) const
{
    return readItems(playlistId).value_or(std::vector<PlaylistItem>{});
}

std::optional<std::vector<PlaylistItem>> PlaylistDatabase::readItems(std::int64_t playlistId) const
{
    MUZAITEN_ASSERT_NOT_GUI("PlaylistDatabase::readItems");
    auto map = itemsForPlaylists({playlistId});
    // A read that succeeds has an entry for every playlist, also for an empty one.
    const auto it = map.find(playlistId);
    if (it == map.end()) return std::nullopt;
    return std::move(it->second);
}

std::unordered_map<std::int64_t, std::vector<PlaylistItem>> PlaylistDatabase::itemsForPlaylists(
    const std::vector<std::int64_t> &playlistIds) const
{
    MUZAITEN_ASSERT_NOT_GUI("PlaylistDatabase::itemsForPlaylists");
    std::unordered_map<std::int64_t, std::vector<PlaylistItem>> result;
    std::vector<std::int64_t> uniqueIds;
    for (const auto id : playlistIds) {
        if (!result.contains(id)) {
            result.emplace(id, std::vector<PlaylistItem>{});
            uniqueIds.push_back(id);
        }
    }
    constexpr std::size_t chunkSize = 500;
    for (std::size_t start = 0; start < uniqueIds.size(); start += chunkSize) {
        const auto count = std::min(chunkSize, uniqueIds.size() - start);
        const std::string sql =
            "SELECT id, playlist_id, ordinal, track_path, title_snapshot, artist_snapshot, "
            "album_snapshot, duration_ms, added_at, modified_at, comment, query, status, candidates, external_id, source_text "
            "FROM playlist_items WHERE playlist_id IN (" + SqlUtil::sqlPlaceholders(count)
            + ") ORDER BY playlist_id,ordinal,id";
        auto stmt = SqlUtil::prepare(m_db, sql, &m_lastError);
        if (!stmt) return {};
        for (std::size_t i = 0; i < count; ++i) {
            stmt->bind(static_cast<int>(i) + 1, uniqueIds[start + i]);
        }
        bool hadError = false;
        while (SqlUtil::stepChecked(*stmt, &hadError, &m_lastError)) {
            PlaylistItem item;
            item.id = stmt->columnInt64(0);
            item.playlistId = stmt->columnInt64(1);
            item.ordinal = stmt->columnInt(2);
            item.trackPath = SqlUtil::columnString(*stmt, 3);
            item.titleSnapshot = SqlUtil::columnString(*stmt, 4);
            item.artistSnapshot = SqlUtil::columnString(*stmt, 5);
            item.albumSnapshot = SqlUtil::columnString(*stmt, 6);
            item.durationMs = stmt->columnInt64(7);
            item.addedAt = stmt->columnInt64(8);
            item.modifiedAt = stmt->columnInt64(9);
            item.comment = SqlUtil::columnString(*stmt, 10);
            item.query = SqlUtil::columnString(*stmt, 11);
            item.status = statusFromString(SqlUtil::columnString(*stmt, 12));
            item.candidatePaths = candidatesFromJson(SqlUtil::columnString(*stmt, 13));
            item.externalId = SqlUtil::columnString(*stmt, 14);
            item.sourceText = SqlUtil::columnString(*stmt, 15);
            result[item.playlistId].push_back(std::move(item));
        }
        if (hadError) return {};
    }
    return result;
}

std::int64_t PlaylistDatabase::addItem(std::int64_t playlistId, const PlaylistItem &item)
{
    MUZAITEN_ASSERT_NOT_GUI("PlaylistDatabase::addItem");
    const auto ids = appendItems(playlistId, {item});
    return ids.empty() ? 0 : ids.front();
}

std::vector<std::int64_t> PlaylistDatabase::appendItems(std::int64_t playlistId, const std::vector<PlaylistItem> &items)
{
    MUZAITEN_ASSERT_NOT_GUI("PlaylistDatabase::appendItems");
    const auto rows = appendItemsWithRows(playlistId, items);
    std::vector<std::int64_t> ids;
    ids.reserve(rows.size());
    for (const auto &row : rows) ids.push_back(row.id);
    return ids;
}

std::vector<PlaylistItem> PlaylistDatabase::appendItemsWithRows(
    std::int64_t playlistId, const std::vector<PlaylistItem> &items, bool restoreIds)
{
    MUZAITEN_ASSERT_NOT_GUI("PlaylistDatabase::appendItemsWithRows");
    if (items.empty()) return {};
    // Outside a batch this is the outermost transaction, so it takes the write
    // lock up front instead of upgrading after the ordinal read.
    SqlUtil::Savepoint transaction(m_db, &m_lastError,
        m_batchActive ? SqlUtil::Savepoint::Lock::Deferred : SqlUtil::Savepoint::Lock::Immediate);
    if (!transaction.active()) return {};
    int ordinal = 0;
    {
        auto maxQuery = SqlUtil::prepare(
            m_db,
            "SELECT COALESCE(MAX(ordinal)+1,0) FROM playlist_items WHERE playlist_id=?;",
            &m_lastError);
        if (!maxQuery) return {};
        maxQuery->bind(1, playlistId);
        if (!SqlUtil::step(*maxQuery, &m_lastError)) return {};
        ordinal = maxQuery->columnInt(0);
    }
    const auto now = nowSecs();
    auto stmt = SqlUtil::prepare(
        m_db,
        "INSERT INTO playlist_items(playlist_id, ordinal, track_path, title_snapshot, "
        "artist_snapshot, album_snapshot, duration_ms, added_at, modified_at, comment, query, status, candidates, external_id, source_text, id) "
        "VALUES(?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?);",
        &m_lastError);
    if (!stmt) return {};
    std::vector<PlaylistItem> rows;
    rows.reserve(items.size());
    for (const auto &source : items) {
        PlaylistItem item = source;
        item.playlistId = playlistId;
        item.ordinal = ordinal++;
        item.addedAt = item.addedAt > 0 ? item.addedAt : now;
        item.modifiedAt = now;
        stmt->resetAndClear();
        stmt->bind(1, playlistId);
        stmt->bind(2, item.ordinal);
        SqlUtil::bindNullableText(*stmt, 3, item.trackPath);
        SqlUtil::bindNullableText(*stmt, 4, item.titleSnapshot);
        SqlUtil::bindNullableText(*stmt, 5, item.artistSnapshot);
        SqlUtil::bindNullableText(*stmt, 6, item.albumSnapshot);
        stmt->bind(7, item.durationMs);
        stmt->bind(8, item.addedAt);
        stmt->bind(9, item.modifiedAt);
        SqlUtil::bindNullableText(*stmt, 10, item.comment);
        SqlUtil::bindNullableText(*stmt, 11, item.query);
        SqlUtil::bindText(*stmt, 12, statusToString(item.status));
        SqlUtil::bindNullableText(*stmt, 13, candidatesToJson(item.candidatePaths));
        SqlUtil::bindNullableText(*stmt, 14, item.externalId);
        SqlUtil::bindNullableText(*stmt, 15, item.sourceText);
        if (restoreIds) {
            stmt->bind(16, item.id);
        } else {
            stmt->bindNull(16);
        }
        if (!SqlUtil::execStmt(*stmt, &m_lastError)) return {};
        item.id = m_db.lastInsertRowId();
        rows.push_back(std::move(item));
    }
    stmt.reset();
    auto touch = SqlUtil::prepare(m_db, "UPDATE playlists SET updated_at=? WHERE id=?;", &m_lastError);
    if (!touch) return {};
    touch->bind(1, now);
    touch->bind(2, playlistId);
    if (!SqlUtil::execStmt(*touch, &m_lastError)) return {};
    touch.reset();
    if (!transaction.commit()) return {};
    return rows;
}

bool PlaylistDatabase::updateItem(const PlaylistItem &item)
{
    MUZAITEN_ASSERT_NOT_GUI("PlaylistDatabase::updateItem");
    auto stmt = SqlUtil::prepare(
        m_db,
        "UPDATE playlist_items SET track_path = ?, title_snapshot = ?, artist_snapshot = ?, "
        "album_snapshot = ?, duration_ms = ?, modified_at = ?, comment = ?, query = ?, status = ?, "
        "candidates = ?, external_id = ?, source_text = ?, "
        "scan_missing = CASE WHEN track_path IS ? AND status = 'missing' AND ? = 'missing' "
        "THEN scan_missing ELSE 0 END WHERE id = ?;",
        &m_lastError);
    if (!stmt) return false;
    const std::string statusStr = statusToString(item.status);
    SqlUtil::bindNullableText(*stmt, 1, item.trackPath);
    SqlUtil::bindNullableText(*stmt, 2, item.titleSnapshot);
    SqlUtil::bindNullableText(*stmt, 3, item.artistSnapshot);
    SqlUtil::bindNullableText(*stmt, 4, item.albumSnapshot);
    stmt->bind(5, item.durationMs);
    stmt->bind(6, nowSecs());
    SqlUtil::bindNullableText(*stmt, 7, item.comment);
    SqlUtil::bindNullableText(*stmt, 8, item.query);
    SqlUtil::bindText(*stmt, 9, statusStr);
    SqlUtil::bindNullableText(*stmt, 10, candidatesToJson(item.candidatePaths));
    SqlUtil::bindNullableText(*stmt, 11, item.externalId);
    SqlUtil::bindNullableText(*stmt, 12, item.sourceText);
    SqlUtil::bindNullableText(*stmt, 13, item.trackPath);
    SqlUtil::bindText(*stmt, 14, statusStr);
    stmt->bind(15, item.id);
    if (!SqlUtil::execStmt(*stmt, &m_lastError)) {
        return false;
    }
    stmt.reset();
    if (item.playlistId > 0) {
        touchPlaylist(item.playlistId);
    }
    return true;
}

bool PlaylistDatabase::removeItem(std::int64_t itemId)
{
    MUZAITEN_ASSERT_NOT_GUI("PlaylistDatabase::removeItem");
    // The caller answers a listener's command, so a long write elsewhere fails
    // the removal soon instead of holding up every other command.
    struct ShortWait {
        muzaiten::native::SqliteDb *db;
        ~ShortWait() { if (db) (void)db->exec("PRAGMA busy_timeout=5000;"); }
    } wait{m_batchActive ? nullptr : &m_db};
    if (wait.db) (void)m_db.exec("PRAGMA busy_timeout=500;");
    // The lookup below reads first, so outside a batch the write lock is taken
    // up front: a read that turns into a write never waits for another writer.
    SqlUtil::Savepoint transaction(m_db, &m_lastError,
        m_batchActive ? SqlUtil::Savepoint::Lock::Deferred : SqlUtil::Savepoint::Lock::Immediate);
    if (!transaction.active()) {
        return false;
    }
    // Find the owning playlist first so its ordinals can be compacted and its
    // updated_at bumped atomically within the same savepoint.
    std::int64_t playlistId = 0;
    int ordinal = 0;
    {
        auto lookup = SqlUtil::prepare(m_db, "SELECT playlist_id, ordinal FROM playlist_items WHERE id = ?;", &m_lastError);
        if (!lookup) return false;
        lookup->bind(1, itemId);
        if (SqlUtil::step(*lookup, &m_lastError)) {
            playlistId = lookup->columnInt64(0);
            ordinal = lookup->columnInt(1);
        } else {
            return false;
        }
    }

    {
        auto del = SqlUtil::prepare(m_db, "DELETE FROM playlist_items WHERE id = ?;", &m_lastError);
        if (!del) return false;
        del->bind(1, itemId);
        if (!SqlUtil::execStmt(*del, &m_lastError)) {
            return false;
        }
    }
    // Close the gap so ordinals stay contiguous.
    {
        auto compact = SqlUtil::prepare(
            m_db,
            "UPDATE playlist_items SET ordinal = ordinal - 1 WHERE playlist_id = ? AND ordinal > ?;",
            &m_lastError);
        if (!compact) return false;
        compact->bind(1, playlistId);
        compact->bind(2, ordinal);
        if (!SqlUtil::execStmt(*compact, &m_lastError)) {
            return false;
        }
    }
    if (!touchPlaylist(playlistId)) {
        return false;
    }
    return transaction.commit();
}

int PlaylistDatabase::markItemsMissing(const std::vector<std::string> &paths)
{
    return updateAvailability(paths, Availability::Removed);
}

int PlaylistDatabase::setItemsScanMissing(const std::vector<std::string> &paths, bool missing)
{
    return updateAvailability(paths, missing ? Availability::ScanMissing : Availability::ScanPresent);
}

std::optional<std::vector<std::string>> PlaylistDatabase::scanPresenceMismatches(
    const std::string &after, const std::string &before, bool missing, int limit) const
{
    MUZAITEN_ASSERT_NOT_GUI("PlaylistDatabase::scanPresenceMismatches");
    // The two directions start from different sparse indexes. Checking the
    // other store is an exact path lookup for each candidate.
    const std::string_view sql = missing
        ? "SELECT path FROM scan_library.tracks INDEXED BY idx_tracks_missing_path "
          "WHERE missing = 1 AND path > ? AND path < ? "
          "AND EXISTS (SELECT 1 FROM main.playlist_items INDEXED BY idx_playlist_items_path "
          "WHERE track_path = tracks.path AND status = 'matched') "
          "ORDER BY path LIMIT ?;"
        : "SELECT DISTINCT track_path FROM main.playlist_items INDEXED BY idx_playlist_items_scan_missing "
          "WHERE status = 'missing' AND scan_missing = 1 AND track_path > ? AND track_path < ? "
          "AND EXISTS (SELECT 1 FROM scan_library.tracks INDEXED BY idx_tracks_path "
          "WHERE path = playlist_items.track_path AND missing = 0) "
          "ORDER BY track_path LIMIT ?;";
    auto stmt = SqlUtil::prepare(m_db, sql, &m_lastError);
    if (!stmt) return std::nullopt;
    SqlUtil::bindText(*stmt, 1, after);
    SqlUtil::bindText(*stmt, 2, before);
    stmt->bind(3, limit);
    std::vector<std::string> paths;
    bool hadError = false;
    while (SqlUtil::stepChecked(*stmt, &hadError, &m_lastError)) {
        paths.push_back(SqlUtil::columnString(*stmt, 0));
    }
    if (hadError) return std::nullopt;
    return paths;
}

int PlaylistDatabase::reconcileScanPresence(const std::vector<std::string> &paths, bool missing)
{
    return updateAvailability(paths, missing ? Availability::ScanMissing : Availability::ScanPresent, true);
}

int PlaylistDatabase::updateAvailability(const std::vector<std::string> &paths, Availability change, bool checkLibrary)
{
    MUZAITEN_ASSERT_NOT_GUI("PlaylistDatabase::updateAvailability");
    if (paths.empty()) return 0;

    std::string update;
    std::string predicate;
    switch (change) {
    case Availability::ScanMissing:
        update = "status = 'missing', scan_missing = 1";
        predicate = "status = 'matched'";
        break;
    case Availability::ScanPresent:
        update = "status = 'matched', scan_missing = 0";
        predicate = "status = 'missing' AND scan_missing = 1";
        break;
    case Availability::Removed:
        update = "status = 'missing', scan_missing = 0";
        predicate = "(status = 'matched' OR scan_missing = 1)";
        break;
    }
    if (checkLibrary) {
        // Recheck committed availability inside the playlist write. A
        // candidate can become obsolete between discovery and application.
        predicate +=
            " AND EXISTS (SELECT 1 FROM scan_library.tracks INDEXED BY idx_tracks_path "
            "WHERE path = playlist_items.track_path AND missing = "
            + std::string(change == Availability::ScanMissing ? "1" : "0") + ")";
    }
    constexpr std::size_t chunkSize = 500;
    int changed = 0;
    SqlUtil::Savepoint transaction(m_db, &m_lastError);
    if (!transaction.active()) return -1;
    for (std::size_t start = 0; start < paths.size(); start += chunkSize) {
        const auto count = std::min(chunkSize, paths.size() - start);
        auto stmt = SqlUtil::prepare(
            m_db,
            "UPDATE playlist_items SET " + update + ", modified_at = ? WHERE " + predicate
                + " AND track_path IN (" + SqlUtil::sqlPlaceholders(count) + ")",
            &m_lastError);
        if (!stmt) return -1;
        stmt->bind(1, nowSecs());
        for (std::size_t i = 0; i < count; ++i) {
            SqlUtil::bindText(*stmt, static_cast<int>(i) + 2, paths[start + i]);
        }
        if (!SqlUtil::execStmt(*stmt, &m_lastError)) return -1;
        changed += m_db.changes();
    }
    return transaction.commit() ? changed : -1;
}

bool PlaylistDatabase::reorderItems(std::int64_t playlistId, const std::vector<std::int64_t> &orderedItemIds)
{
    MUZAITEN_ASSERT_NOT_GUI("PlaylistDatabase::reorderItems");
    SqlUtil::Savepoint transaction(m_db, &m_lastError);
    if (!transaction.active()) return false;
    {
        auto stmt = SqlUtil::prepare(
            m_db,
            "UPDATE playlist_items SET ordinal = ? WHERE id = ? AND playlist_id = ?;",
            &m_lastError);
        if (!stmt) return false;
        int ordinal = 0;
        for (const std::int64_t itemId : orderedItemIds) {
            stmt->resetAndClear();
            stmt->bind(1, ordinal++);
            stmt->bind(2, itemId);
            stmt->bind(3, playlistId);
            if (!SqlUtil::execStmt(*stmt, &m_lastError)) return false;
        }
    }
    touchPlaylist(playlistId);
    return transaction.commit();
}

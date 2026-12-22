#include "db/PlaylistDatabase.h"
#include "core/ThreadGuard.h"
#include "db/SqlUtil.h"

#include <QDateTime>
#include <QDir>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonValue>
#include <QSqlError>
#include <QSqlQuery>
#include <QUrl>
#include <QVariant>

#include <utility>

namespace {

QString statusToString(PlaylistItemStatus status)
{
    switch (status) {
    case PlaylistItemStatus::Matched:     return QStringLiteral("matched");
    case PlaylistItemStatus::Missing:     return QStringLiteral("missing");
    case PlaylistItemStatus::Pending:     return QStringLiteral("pending");
    case PlaylistItemStatus::MultiMatch:  return QStringLiteral("multi");
    case PlaylistItemStatus::Approximate: return QStringLiteral("approx");
    }
    return QStringLiteral("matched");
}

PlaylistItemStatus statusFromString(const QString &value)
{
    if (value == QStringLiteral("missing")) return PlaylistItemStatus::Missing;
    if (value == QStringLiteral("pending")) return PlaylistItemStatus::Pending;
    if (value == QStringLiteral("multi"))   return PlaylistItemStatus::MultiMatch;
    if (value == QStringLiteral("approx"))  return PlaylistItemStatus::Approximate;
    return PlaylistItemStatus::Matched;
}

qint64 nowSecs()
{
    return QDateTime::currentSecsSinceEpoch();
}

// candidates column ↔ QStringList. Stored as a JSON array of paths.
QString candidatesToJson(const QStringList &paths)
{
    if (paths.isEmpty()) {
        return QString();
    }
    return QString::fromUtf8(QJsonDocument(QJsonArray::fromStringList(paths))
                                 .toJson(QJsonDocument::Compact));
}

QStringList candidatesFromJson(const QString &json)
{
    if (json.isEmpty()) {
        return {};
    }
    QStringList paths;
    const QJsonArray array = QJsonDocument::fromJson(json.toUtf8()).array();
    for (const QJsonValue &value : array) {
        const QString path = value.toString();
        if (!path.isEmpty()) {
            paths.append(path);
        }
    }
    return paths;
}

} // namespace

PlaylistDatabase::PlaylistDatabase(QString connectionName)
    : m_connectionName(std::move(connectionName))
{
}

PlaylistDatabase::~PlaylistDatabase()
{
    if (m_db.isValid()) {
        m_db.close();
    }
    m_db = QSqlDatabase();
    QSqlDatabase::removeDatabase(m_connectionName);
}

bool PlaylistDatabase::open(const QString &path)
{
    MUZAITEN_ASSERT_NOT_GUI("PlaylistDatabase::open");
    QFileInfo info(path);
    QDir().mkpath(info.absolutePath());

    m_db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), m_connectionName);
    m_db.setDatabaseName(path);
    m_db.setConnectOptions(QStringLiteral("QSQLITE_BUSY_TIMEOUT=5000"));
    if (!m_db.open()) {
        m_lastError = m_db.lastError().text();
        return false;
    }

    SqlUtil::Query pragma(m_db);
    if (!pragma.exec(QStringLiteral("PRAGMA busy_timeout=5000"))
        || !pragma.exec(QStringLiteral("PRAGMA journal_mode=WAL"))
        || !pragma.exec(QStringLiteral("PRAGMA synchronous=NORMAL"))
        || !pragma.exec(QStringLiteral("PRAGMA foreign_keys=ON"))) {
        m_lastError = pragma.lastError().text();
        return false;
    }

    return migrate();
}

bool PlaylistDatabase::openReadOnly(const QString &path)
{
    MUZAITEN_ASSERT_NOT_GUI("PlaylistDatabase::openReadOnly");
    if (!QFileInfo(path).isFile()) { m_lastError = QStringLiteral("Playlist database not found"); return false; }
    m_db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), m_connectionName);
    m_db.setDatabaseName(path);
    m_db.setConnectOptions(QStringLiteral("QSQLITE_OPEN_READONLY;QSQLITE_BUSY_TIMEOUT=5000"));
    if (!m_db.open()) { m_lastError = m_db.lastError().text(); return false; }
    SqlUtil::Query query(m_db);
    if (!query.exec(QStringLiteral("PRAGMA query_only=ON"))
        || !query.exec(QStringLiteral("SELECT MAX(version) FROM schema_migrations")) || !query.next()
        || query.value(0).toInt() < 4 || query.value(0).toInt() > currentSchemaVersion) {
        m_lastError = QStringLiteral("Playlist schema is not current");
        return false;
    }
    return true;
}

bool PlaylistDatabase::openForScan(const QString &path, const QString &libraryPath)
{
    MUZAITEN_ASSERT_NOT_GUI("PlaylistDatabase::openForScan");
    m_db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), m_connectionName);
    m_db.setConnectOptions(QStringLiteral("QSQLITE_OPEN_URI;QSQLITE_BUSY_TIMEOUT=5000"));
    m_db.setDatabaseName(QUrl::fromLocalFile(path).toString(QUrl::FullyEncoded) + QStringLiteral("?mode=rw"));
    if (!m_db.open()) {
        m_lastError = m_db.lastError().text();
        return false;
    }
    SqlUtil::Query query(m_db);
    if (query.exec(QStringLiteral("PRAGMA main.synchronous=NORMAL"))
        && query.prepare(QStringLiteral("ATTACH DATABASE ? AS scan_library"))) {
        query.addBindValue(QUrl::fromLocalFile(libraryPath).toString(QUrl::FullyEncoded) + QStringLiteral("?mode=ro"));
        if (query.exec()) return true;
    }
    m_lastError = query.lastError().text();
    return false;
}

bool PlaylistDatabase::beginBatch()
{
    MUZAITEN_ASSERT_NOT_GUI("PlaylistDatabase::beginBatch");
    SqlUtil::Query query(m_db);
    if (!query.exec(QStringLiteral("BEGIN IMMEDIATE"))) {
        m_lastError = query.lastError().text();
        return false;
    }
    if (!query.exec(QStringLiteral("SAVEPOINT muzaiten_playlist_batch"))) {
        m_lastError = query.lastError().text();
        SqlUtil::Query rollback(m_db);
        rollback.exec(QStringLiteral("ROLLBACK"));
        return false;
    }
    m_batchActive = true;
    return true;
}

bool PlaylistDatabase::commitBatch()
{
    MUZAITEN_ASSERT_NOT_GUI("PlaylistDatabase::commitBatch");
    SqlUtil::Query query(m_db);
    if (!query.exec(QStringLiteral("RELEASE SAVEPOINT muzaiten_playlist_batch"))) {
        m_lastError = query.lastError().text();
        return false;
    }
    if (!query.exec(QStringLiteral("COMMIT"))) {
        m_lastError = query.lastError().text();
        return false;
    }
    m_batchActive = false;
    return true;
}

void PlaylistDatabase::rollbackBatch()
{
    MUZAITEN_ASSERT_NOT_GUI("PlaylistDatabase::rollbackBatch");
    if (!m_batchActive) return;
    SqlUtil::Query query(m_db);
    query.exec(QStringLiteral("ROLLBACK TO SAVEPOINT muzaiten_playlist_batch"));
    query.exec(QStringLiteral("RELEASE SAVEPOINT muzaiten_playlist_batch"));
    query.exec(QStringLiteral("ROLLBACK"));
    m_batchActive = false;
}

void PlaylistDatabase::releaseCacheMemory()
{
    MUZAITEN_ASSERT_NOT_GUI("PlaylistDatabase::releaseCacheMemory");
    if (!m_db.isOpen()) {
        return;
    }

    SqlUtil::Query pragma(m_db);
    pragma.exec(QStringLiteral("PRAGMA shrink_memory"));
}

bool PlaylistDatabase::migrate()
{
    MUZAITEN_ASSERT_NOT_GUI("PlaylistDatabase::migrate");
    if (!SqlUtil::validateSchemaVersion(m_db, QStringLiteral("schema_migrations"), {}, currentSchemaVersion, &m_lastError)) return false;
    SqlUtil::Savepoint migration(m_db, &m_lastError);
    if (!migration.active()) return false;
    SqlUtil::Query query(m_db);
    const QStringList statements = {
        QStringLiteral("CREATE TABLE IF NOT EXISTS schema_migrations (version INTEGER PRIMARY KEY, applied_at TEXT NOT NULL)"),
        QStringLiteral("CREATE TABLE IF NOT EXISTS playlists ("
                       "id INTEGER PRIMARY KEY AUTOINCREMENT, "
                       "name TEXT NOT NULL, "
                       "comment TEXT, "
                       "created_at INTEGER NOT NULL, "
                       "updated_at INTEGER NOT NULL)"),
        QStringLiteral("CREATE TABLE IF NOT EXISTS playlist_items ("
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
                       "FOREIGN KEY(playlist_id) REFERENCES playlists(id) ON DELETE CASCADE)"),
        QStringLiteral("CREATE INDEX IF NOT EXISTS idx_playlist_items_playlist ON playlist_items(playlist_id, ordinal)"),
        QStringLiteral("INSERT OR IGNORE INTO schema_migrations(version, applied_at) VALUES(1, datetime('now'))"),
    };
    for (const QString &statement : statements) {
        if (!query.exec(statement)) {
            m_lastError = query.lastError().text();
            return false;
        }
    }

    // v2: candidates column (JSON array of paths) for MultiMatch import items.
    // Fresh databases get it from the CREATE above; v1 databases need the ALTER.
    if (!SqlUtil::ensureColumn(m_db, QStringLiteral("playlist_items"), QStringLiteral("candidates"),
                               QStringLiteral("candidates TEXT"), &m_lastError)) {
        return false;
    }
    if (!query.exec(QStringLiteral(
            "INSERT OR IGNORE INTO schema_migrations(version, applied_at) VALUES(2, datetime('now'))"))) {
        m_lastError = query.lastError().text();
        return false;
    }

    // v3: external_id column (import source id, e.g. "youtube:ID") for link-back
    // and idempotent re-import. Same column-presence self-heal as v2.
    if (!SqlUtil::ensureColumn(m_db, QStringLiteral("playlist_items"), QStringLiteral("external_id"),
                               QStringLiteral("external_id TEXT"), &m_lastError)) {
        return false;
    }
    if (!query.exec(QStringLiteral(
            "INSERT OR IGNORE INTO schema_migrations(version, applied_at) VALUES(3, datetime('now'))"))) {
        m_lastError = query.lastError().text();
        return false;
    }

    // v4: source_text column — the original import string, kept immutable even when
    // the item is later matched/replaced. Same column-presence self-heal.
    if (!SqlUtil::ensureColumn(m_db, QStringLiteral("playlist_items"), QStringLiteral("source_text"),
                               QStringLiteral("source_text TEXT"), &m_lastError)) {
        return false;
    }
    if (!query.exec(QStringLiteral(
            "INSERT OR IGNORE INTO schema_migrations(version, applied_at) VALUES(4, datetime('now'))"))) {
        m_lastError = query.lastError().text();
        return false;
    }
    // A scan mark can be reversed on sighting the same path. A missing
    // occurrence without that provenance requires explicit relinking.
    if (!SqlUtil::ensureColumn(m_db, QStringLiteral("playlist_items"), QStringLiteral("scan_missing"),
                               QStringLiteral("scan_missing INTEGER NOT NULL DEFAULT 0"), &m_lastError)) {
        return false;
    }
    if (!query.exec(QStringLiteral("CREATE INDEX IF NOT EXISTS idx_playlist_items_path ON playlist_items(track_path)"))
        || !query.exec(QStringLiteral("CREATE INDEX IF NOT EXISTS idx_playlist_items_scan_missing "
                                      "ON playlist_items(track_path) WHERE status = 'missing' AND scan_missing = 1"))
        || !query.exec(QStringLiteral(
            "INSERT OR IGNORE INTO schema_migrations(version, applied_at) VALUES(5, datetime('now'))"))) {
        m_lastError = query.lastError().text();
        return false;
    }
    if (!query.exec(QStringLiteral("SELECT id, name, comment, created_at, updated_at FROM playlists LIMIT 0"))) {
        m_lastError = query.lastError().text();
        return false;
    }
    query.finish();
    // A current store's migration rewrites nothing, and the WAL is removed when
    // the last connection closes: without a frame here, the session's first
    // playlist edit would pay the fresh WAL's syncs.
    if (!SqlUtil::writeWalFrame(m_db, &m_lastError)) return false;
    return migration.commit();
}

bool PlaylistDatabase::touchPlaylist(qint64 playlistId)
{
    MUZAITEN_ASSERT_NOT_GUI("PlaylistDatabase::touchPlaylist");
    SqlUtil::Query query(m_db);
    query.prepare(QStringLiteral("UPDATE playlists SET updated_at = ? WHERE id = ?"));
    query.addBindValue(nowSecs());
    query.addBindValue(playlistId);
    if (!query.exec()) {
        m_lastError = query.lastError().text();
        return false;
    }
    return true;
}

QVector<Playlist> PlaylistDatabase::playlists() const
{
    MUZAITEN_ASSERT_NOT_GUI("PlaylistDatabase::playlists");
    QVector<Playlist> result;
    SqlUtil::Query query(m_db);
    if (!query.exec(QStringLiteral(
            "SELECT p.id, p.name, p.comment, p.created_at, p.updated_at, "
            "(SELECT COUNT(*) FROM playlist_items i WHERE i.playlist_id = p.id) "
            "FROM playlists p ORDER BY p.name COLLATE NOCASE"))) {
        m_lastError = query.lastError().text();
        return result;
    }
    while (query.next()) {
        Playlist playlist;
        playlist.id = query.value(0).toLongLong();
        playlist.name = query.value(1).toString();
        playlist.comment = query.value(2).toString();
        playlist.createdAt = query.value(3).toLongLong();
        playlist.updatedAt = query.value(4).toLongLong();
        playlist.itemCount = query.value(5).toInt();
        result.push_back(playlist);
    }
    return result;
}

Playlist PlaylistDatabase::playlist(qint64 id) const
{
    MUZAITEN_ASSERT_NOT_GUI("PlaylistDatabase::playlist");
    Playlist playlist;
    SqlUtil::Query query(m_db);
    // Mirror playlists(): carry the live item count so single-playlist lookups
    // (e.g. the selector badge during a streaming drop-import) stay current
    // instead of reporting a default 0.
    query.prepare(QStringLiteral(
        "SELECT p.id, p.name, p.comment, p.created_at, p.updated_at, "
        "(SELECT COUNT(*) FROM playlist_items i WHERE i.playlist_id = p.id) "
        "FROM playlists p WHERE p.id = ?"));
    query.addBindValue(id);
    if (query.exec() && query.next()) {
        playlist.id = query.value(0).toLongLong();
        playlist.name = query.value(1).toString();
        playlist.comment = query.value(2).toString();
        playlist.createdAt = query.value(3).toLongLong();
        playlist.updatedAt = query.value(4).toLongLong();
        playlist.itemCount = query.value(5).toInt();
    }
    return playlist;
}

qint64 PlaylistDatabase::createPlaylist(const QString &name, const QString &comment)
{
    MUZAITEN_ASSERT_NOT_GUI("PlaylistDatabase::createPlaylist");
    const qint64 now = nowSecs();
    SqlUtil::Query query(m_db);
    query.prepare(QStringLiteral(
        "INSERT INTO playlists(name, comment, created_at, updated_at) VALUES(?, ?, ?, ?)"));
    query.addBindValue(name);
    query.addBindValue(comment);
    query.addBindValue(now);
    query.addBindValue(now);
    if (!query.exec()) {
        m_lastError = query.lastError().text();
        return 0;
    }
    return query.lastInsertId().toLongLong();
}

bool PlaylistDatabase::renamePlaylist(qint64 id, const QString &name)
{
    MUZAITEN_ASSERT_NOT_GUI("PlaylistDatabase::renamePlaylist");
    SqlUtil::Query query(m_db);
    query.prepare(QStringLiteral("UPDATE playlists SET name = ?, updated_at = ? WHERE id = ?"));
    query.addBindValue(name);
    query.addBindValue(nowSecs());
    query.addBindValue(id);
    if (!query.exec()) {
        m_lastError = query.lastError().text();
        return false;
    }
    return true;
}

bool PlaylistDatabase::setPlaylistComment(qint64 id, const QString &comment)
{
    MUZAITEN_ASSERT_NOT_GUI("PlaylistDatabase::setPlaylistComment");
    SqlUtil::Query query(m_db);
    query.prepare(QStringLiteral("UPDATE playlists SET comment = ?, updated_at = ? WHERE id = ?"));
    query.addBindValue(comment);
    query.addBindValue(nowSecs());
    query.addBindValue(id);
    if (!query.exec()) {
        m_lastError = query.lastError().text();
        return false;
    }
    return true;
}

bool PlaylistDatabase::deletePlaylist(qint64 id)
{
    MUZAITEN_ASSERT_NOT_GUI("PlaylistDatabase::deletePlaylist");
    SqlUtil::Query query(m_db);
    query.prepare(QStringLiteral("DELETE FROM playlists WHERE id = ?"));
    query.addBindValue(id);
    if (!query.exec()) {
        m_lastError = query.lastError().text();
        return false;
    }
    // ON DELETE CASCADE removes the items (foreign_keys pragma is on).
    return true;
}

QVector<PlaylistItem> PlaylistDatabase::items(qint64 playlistId) const
{
    MUZAITEN_ASSERT_NOT_GUI("PlaylistDatabase::items");
    return itemsForPlaylists({playlistId}).value(playlistId);
}

QHash<qint64, QVector<PlaylistItem>> PlaylistDatabase::itemsForPlaylists(const QVector<qint64> &playlistIds) const
{
    MUZAITEN_ASSERT_NOT_GUI("PlaylistDatabase::itemsForPlaylists");
    QHash<qint64, QVector<PlaylistItem>> result;
    QVector<qint64> uniqueIds;
    for (const auto id : playlistIds) {
        if (!result.contains(id)) {
            result.insert(id, {});
            uniqueIds.push_back(id);
        }
    }
    constexpr qsizetype chunkSize = 500;
    for (qsizetype start = 0; start < uniqueIds.size(); start += chunkSize) {
        const auto count = std::min(chunkSize, uniqueIds.size() - start);
        SqlUtil::Query query(m_db);
        query.prepare(QStringLiteral(
            "SELECT id, playlist_id, ordinal, track_path, title_snapshot, artist_snapshot, "
            "album_snapshot, duration_ms, added_at, modified_at, comment, query, status, candidates, external_id, source_text "
            "FROM playlist_items WHERE playlist_id IN (%1) ORDER BY playlist_id,ordinal,id")
            .arg(SqlUtil::sqlPlaceholders(count)));
        for (qsizetype i = 0; i < count; ++i) query.addBindValue(uniqueIds.at(start + i));
        if (!query.exec()) { m_lastError = query.lastError().text(); return {}; }
        while (query.next()) {
            PlaylistItem item;
            item.id = query.value(0).toLongLong();
            item.playlistId = query.value(1).toLongLong();
            item.ordinal = query.value(2).toInt();
            item.trackPath = query.value(3).toString();
            item.titleSnapshot = query.value(4).toString();
            item.artistSnapshot = query.value(5).toString();
            item.albumSnapshot = query.value(6).toString();
            item.durationMs = query.value(7).toLongLong();
            item.addedAt = query.value(8).toLongLong();
            item.modifiedAt = query.value(9).toLongLong();
            item.comment = query.value(10).toString();
            item.query = query.value(11).toString();
            item.status = statusFromString(query.value(12).toString());
            item.candidatePaths = candidatesFromJson(query.value(13).toString());
            item.externalId = query.value(14).toString();
            item.sourceText = query.value(15).toString();
            result[item.playlistId].push_back(std::move(item));
        }
        if (query.lastError().isValid()) { m_lastError = query.lastError().text(); return {}; }
    }
    return result;
}

qint64 PlaylistDatabase::addItem(qint64 playlistId, const PlaylistItem &item)
{
    MUZAITEN_ASSERT_NOT_GUI("PlaylistDatabase::addItem");
    const auto ids = appendItems(playlistId, {item});
    return ids.isEmpty() ? 0 : ids.first();
}

QVector<qint64> PlaylistDatabase::appendItems(qint64 playlistId, const QVector<PlaylistItem> &items)
{
    MUZAITEN_ASSERT_NOT_GUI("PlaylistDatabase::appendItems");
    const auto rows = appendItemsWithRows(playlistId, items);
    QVector<qint64> ids;
    ids.reserve(rows.size());
    for (const auto &row : rows) ids.push_back(row.id);
    return ids;
}

QVector<PlaylistItem> PlaylistDatabase::appendItemsWithRows(qint64 playlistId, const QVector<PlaylistItem> &items, bool restoreIds)
{
    MUZAITEN_ASSERT_NOT_GUI("PlaylistDatabase::appendItemsWithRows");
    if (items.isEmpty()) return {};
    // Outside a batch this is the outermost transaction, so it takes the write
    // lock up front instead of upgrading after the ordinal read.
    SqlUtil::Savepoint transaction(m_db, &m_lastError,
        m_batchActive ? SqlUtil::Savepoint::Lock::Deferred : SqlUtil::Savepoint::Lock::Immediate);
    if (!transaction.active()) return {};
    SqlUtil::Query maxQuery(m_db);
    maxQuery.prepare(QStringLiteral("SELECT COALESCE(MAX(ordinal)+1,0) FROM playlist_items WHERE playlist_id=?"));
    maxQuery.addBindValue(playlistId);
    if (!maxQuery.exec() || !maxQuery.next()) { m_lastError = maxQuery.lastError().text(); return {}; }
    int ordinal = maxQuery.value(0).toInt();
    maxQuery.finish();
    const auto now = nowSecs();
    SqlUtil::Query query(m_db);
    if (!query.prepare(QStringLiteral(
        "INSERT INTO playlist_items(playlist_id, ordinal, track_path, title_snapshot, "
        "artist_snapshot, album_snapshot, duration_ms, added_at, modified_at, comment, query, status, candidates, external_id, source_text, id) "
        "VALUES(?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?)"))) {
        m_lastError = query.lastError().text();
        return {};
    }
    QVector<PlaylistItem> rows;
    rows.reserve(items.size());
    for (const auto &source : items) {
        PlaylistItem item = source;
        item.playlistId = playlistId;
        item.ordinal = ordinal++;
        item.addedAt = item.addedAt > 0 ? item.addedAt : now;
        item.modifiedAt = now;
        query.bindValue(0, playlistId);
        query.bindValue(1, item.ordinal);
        query.bindValue(2, item.trackPath);
        query.bindValue(3, item.titleSnapshot);
        query.bindValue(4, item.artistSnapshot);
        query.bindValue(5, item.albumSnapshot);
        query.bindValue(6, item.durationMs);
        query.bindValue(7, item.addedAt);
        query.bindValue(8, item.modifiedAt);
        query.bindValue(9, item.comment);
        query.bindValue(10, item.query);
        query.bindValue(11, statusToString(item.status));
        query.bindValue(12, candidatesToJson(item.candidatePaths));
        query.bindValue(13, item.externalId);
        query.bindValue(14, item.sourceText);
        query.bindValue(15, restoreIds ? QVariant(item.id) : QVariant{});
        if (!query.exec()) { m_lastError = query.lastError().text(); return {}; }
        item.id = query.lastInsertId().toLongLong();
        rows.push_back(std::move(item));
        query.finish();
    }
    SqlUtil::Query touch(m_db);
    touch.prepare(QStringLiteral("UPDATE playlists SET updated_at=? WHERE id=?"));
    touch.addBindValue(now);
    touch.addBindValue(playlistId);
    if (!touch.exec()) { m_lastError = touch.lastError().text(); return {}; }
    if (!transaction.commit()) return {};
    return rows;
}

bool PlaylistDatabase::updateItem(const PlaylistItem &item)
{
    MUZAITEN_ASSERT_NOT_GUI("PlaylistDatabase::updateItem");
    SqlUtil::Query query(m_db);
    query.prepare(QStringLiteral(
        "UPDATE playlist_items SET track_path = ?, title_snapshot = ?, artist_snapshot = ?, "
        "album_snapshot = ?, duration_ms = ?, modified_at = ?, comment = ?, query = ?, status = ?, "
        "candidates = ?, external_id = ?, source_text = ?, "
        "scan_missing = CASE WHEN track_path IS ? AND status = 'missing' AND ? = 'missing' "
        "THEN scan_missing ELSE 0 END WHERE id = ?"));
    query.addBindValue(item.trackPath);
    query.addBindValue(item.titleSnapshot);
    query.addBindValue(item.artistSnapshot);
    query.addBindValue(item.albumSnapshot);
    query.addBindValue(item.durationMs);
    query.addBindValue(nowSecs());
    query.addBindValue(item.comment);
    query.addBindValue(item.query);
    query.addBindValue(statusToString(item.status));
    query.addBindValue(candidatesToJson(item.candidatePaths));
    query.addBindValue(item.externalId);
    query.addBindValue(item.sourceText);
    query.addBindValue(item.trackPath);
    query.addBindValue(statusToString(item.status));
    query.addBindValue(item.id);
    if (!query.exec()) {
        m_lastError = query.lastError().text();
        return false;
    }
    if (item.playlistId > 0) {
        touchPlaylist(item.playlistId);
    }
    return true;
}

bool PlaylistDatabase::removeItem(qint64 itemId)
{
    MUZAITEN_ASSERT_NOT_GUI("PlaylistDatabase::removeItem");
    SqlUtil::Savepoint transaction(m_db, &m_lastError);
    if (!transaction.active()) {
        return false;
    }
    // Find the owning playlist first so its ordinals can be compacted and its
    // updated_at bumped atomically within the same savepoint.
    qint64 playlistId = 0;
    int ordinal = 0;
    {
        SqlUtil::Query lookup(m_db);
        lookup.prepare(QStringLiteral("SELECT playlist_id, ordinal FROM playlist_items WHERE id = ?"));
        lookup.addBindValue(itemId);
        if (lookup.exec() && lookup.next()) {
            playlistId = lookup.value(0).toLongLong();
            ordinal = lookup.value(1).toInt();
        } else {
            return false;
        }
    }

    SqlUtil::Query del(m_db);
    del.prepare(QStringLiteral("DELETE FROM playlist_items WHERE id = ?"));
    del.addBindValue(itemId);
    if (!del.exec()) {
        m_lastError = del.lastError().text();
        return false;
    }
    // Close the gap so ordinals stay contiguous.
    SqlUtil::Query compact(m_db);
    compact.prepare(QStringLiteral(
        "UPDATE playlist_items SET ordinal = ordinal - 1 WHERE playlist_id = ? AND ordinal > ?"));
    compact.addBindValue(playlistId);
    compact.addBindValue(ordinal);
    if (!compact.exec()) {
        m_lastError = compact.lastError().text();
        return false;
    }
    if (!touchPlaylist(playlistId)) {
        return false;
    }
    return transaction.commit();
}

int PlaylistDatabase::markItemsMissing(const QStringList &paths)
{
    return updateAvailability(paths, Availability::Removed);
}

int PlaylistDatabase::setItemsScanMissing(const QStringList &paths, bool missing)
{
    return updateAvailability(paths, missing ? Availability::ScanMissing : Availability::ScanPresent);
}

std::optional<QStringList> PlaylistDatabase::scanPresenceMismatches(const QString &after, const QString &before,
                                                                  bool missing, int limit) const
{
    MUZAITEN_ASSERT_NOT_GUI("PlaylistDatabase::scanPresenceMismatches");
    // The two directions start from different sparse indexes. Checking the
    // other store is an exact path lookup for each candidate.
    const auto sql = missing
        ? QStringLiteral(
            "SELECT path FROM scan_library.tracks INDEXED BY idx_tracks_missing_path "
            "WHERE missing = 1 AND path > ? AND path < ? "
            "AND EXISTS (SELECT 1 FROM main.playlist_items INDEXED BY idx_playlist_items_path "
            "WHERE track_path = tracks.path AND status = 'matched') "
            "ORDER BY path LIMIT ?")
        : QStringLiteral(
            "SELECT DISTINCT track_path FROM main.playlist_items INDEXED BY idx_playlist_items_scan_missing "
            "WHERE status = 'missing' AND scan_missing = 1 AND track_path > ? AND track_path < ? "
            "AND EXISTS (SELECT 1 FROM scan_library.tracks INDEXED BY idx_tracks_path "
            "WHERE path = playlist_items.track_path AND missing = 0) "
            "ORDER BY track_path LIMIT ?");
    SqlUtil::Query query(m_db);
    if (query.prepare(sql)) {
        query.addBindValue(after);
        query.addBindValue(before);
        query.addBindValue(limit);
        if (query.exec()) {
            QStringList paths;
            while (query.next()) paths.append(query.value(0).toString());
            if (!query.lastError().isValid()) return paths;
        }
    }
    m_lastError = query.lastError().text();
    return std::nullopt;
}

int PlaylistDatabase::reconcileScanPresence(const QStringList &paths, bool missing)
{
    return updateAvailability(paths, missing ? Availability::ScanMissing : Availability::ScanPresent, true);
}

int PlaylistDatabase::updateAvailability(const QStringList &paths, Availability change, bool checkLibrary)
{
    MUZAITEN_ASSERT_NOT_GUI("PlaylistDatabase::updateAvailability");
    if (paths.isEmpty()) return 0;

    QString update;
    QString predicate;
    switch (change) {
    case Availability::ScanMissing:
        update = QStringLiteral("status = 'missing', scan_missing = 1");
        predicate = QStringLiteral("status = 'matched'");
        break;
    case Availability::ScanPresent:
        update = QStringLiteral("status = 'matched', scan_missing = 0");
        predicate = QStringLiteral("status = 'missing' AND scan_missing = 1");
        break;
    case Availability::Removed:
        update = QStringLiteral("status = 'missing', scan_missing = 0");
        predicate = QStringLiteral("(status = 'matched' OR scan_missing = 1)");
        break;
    }
    if (checkLibrary) {
        // Recheck committed availability inside the playlist write. A
        // candidate can become obsolete between discovery and application.
        predicate += QStringLiteral(
            " AND EXISTS (SELECT 1 FROM scan_library.tracks INDEXED BY idx_tracks_path "
            "WHERE path = playlist_items.track_path AND missing = %1)")
            .arg(change == Availability::ScanMissing ? 1 : 0);
    }
    constexpr qsizetype chunkSize = 500;
    int changed = 0;
    SqlUtil::Savepoint transaction(m_db, &m_lastError);
    if (!transaction.active()) return -1;
    for (qsizetype start = 0; start < paths.size(); start += chunkSize) {
        const auto count = std::min(chunkSize, paths.size() - start);
        SqlUtil::Query query(m_db);
        if (!query.prepare(QStringLiteral(
            "UPDATE playlist_items SET %1, modified_at = ? WHERE %2 AND track_path IN (%3)")
            .arg(update, predicate, SqlUtil::sqlPlaceholders(count)))) {
            m_lastError = query.lastError().text();
            return -1;
        }
        query.addBindValue(nowSecs());
        for (qsizetype i = 0; i < count; ++i) query.addBindValue(paths.at(start + i));
        if (!query.exec()) {
            m_lastError = query.lastError().text();
            return -1;
        }
        changed += query.numRowsAffected();
    }
    return transaction.commit() ? changed : -1;
}

bool PlaylistDatabase::reorderItems(qint64 playlistId, const QVector<qint64> &orderedItemIds)
{
    MUZAITEN_ASSERT_NOT_GUI("PlaylistDatabase::reorderItems");
    SqlUtil::Savepoint transaction(m_db, &m_lastError);
    if (!transaction.active()) return false;
    int ordinal = 0;
    for (const qint64 itemId : orderedItemIds) {
        SqlUtil::Query query(m_db);
        query.prepare(QStringLiteral(
            "UPDATE playlist_items SET ordinal = ? WHERE id = ? AND playlist_id = ?"));
        query.addBindValue(ordinal++);
        query.addBindValue(itemId);
        query.addBindValue(playlistId);
        if (!query.exec()) {
            m_lastError = query.lastError().text();
            return false;
        }
    }
    touchPlaylist(playlistId);
    return transaction.commit();
}

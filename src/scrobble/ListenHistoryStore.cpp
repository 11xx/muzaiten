#include "scrobble/ListenHistoryStore.h"
#include "core/ThreadGuard.h"
#include "db/SqlUtil.h"
#include <QSqlError>

#include <QDir>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMetaType>
#include <QSet>
#include <QScopeGuard>
#include <QSqlQuery>
#include <QStringList>
#include <QVariant>

namespace {


// Marks the one-time move from the fixed owed_*/sent_* columns to row-based
// delivery state. Its own key rather than the schema version, because the
// version is rewritten unconditionally on every open and so cannot say whether
// a particular one-time conversion has already run.
constexpr auto kDeliveryMigrationKey = "deliveriesMigratedFromLegacyFlags";

void insertIfPresent(QJsonObject &object, const QString &key, const QString &value)
{
    if (!value.isEmpty()) {
        object.insert(key, value);
    }
}

void insertIfPositive(QJsonObject &object, const QString &key, qint64 value)
{
    if (value > 0) {
        object.insert(key, value);
    }
}

// Full track snapshot, so the history stays meaningful even if the file later
// leaves the library (the row columns only carry the scrobble-relevant core).
QJsonObject trackToJson(const Track &track)
{
    QJsonObject json;
    insertIfPresent(json, QStringLiteral("path"), track.path);
    insertIfPresent(json, QStringLiteral("filename"), track.filename);
    insertIfPresent(json, QStringLiteral("title"), track.title);
    insertIfPresent(json, QStringLiteral("artist"), track.artistName);
    insertIfPresent(json, QStringLiteral("albumArtist"), track.albumArtistName);
    insertIfPresent(json, QStringLiteral("album"), track.albumTitle);
    insertIfPresent(json, QStringLiteral("date"), track.date);
    insertIfPresent(json, QStringLiteral("originalDate"), track.originalDate);
    insertIfPositive(json, QStringLiteral("trackNumber"), track.trackNumber);
    insertIfPositive(json, QStringLiteral("trackTotal"), track.trackTotal);
    insertIfPositive(json, QStringLiteral("discNumber"), track.discNumber);
    insertIfPositive(json, QStringLiteral("discTotal"), track.discTotal);
    insertIfPositive(json, QStringLiteral("durationMs"), track.durationMs);
    insertIfPresent(json, QStringLiteral("mbArtistId"), track.musicBrainz.artistId);
    insertIfPresent(json, QStringLiteral("mbAlbumArtistId"), track.musicBrainz.albumArtistId);
    insertIfPresent(json, QStringLiteral("mbReleaseId"), track.musicBrainz.releaseId);
    insertIfPresent(json, QStringLiteral("mbReleaseGroupId"), track.musicBrainz.releaseGroupId);
    insertIfPresent(json, QStringLiteral("mbRecordingId"), track.musicBrainz.recordingId);
    insertIfPresent(json, QStringLiteral("mbTrackId"), track.musicBrainz.trackId);
    insertIfPresent(json, QStringLiteral("mbWorkId"), track.musicBrainz.workId);
    insertIfPresent(json, QStringLiteral("codec"), track.codec);
    insertIfPositive(json, QStringLiteral("sampleRateHz"), track.sampleRateHz);
    insertIfPositive(json, QStringLiteral("bitrateKbps"), track.bitrateKbps);
    insertIfPositive(json, QStringLiteral("channels"), track.channels);
    insertIfPositive(json, QStringLiteral("bitDepth"), track.bitDepth);
    return json;
}

Track trackFromJson(const QJsonObject &json)
{
    Track track;
    track.path = json.value(QStringLiteral("path")).toString();
    track.filename = json.value(QStringLiteral("filename")).toString();
    track.title = json.value(QStringLiteral("title")).toString();
    track.artistName = json.value(QStringLiteral("artist")).toString();
    track.albumArtistName = json.value(QStringLiteral("albumArtist")).toString();
    track.albumTitle = json.value(QStringLiteral("album")).toString();
    track.date = json.value(QStringLiteral("date")).toString();
    track.originalDate = json.value(QStringLiteral("originalDate")).toString();
    track.trackNumber = json.value(QStringLiteral("trackNumber")).toInt();
    track.trackTotal = json.value(QStringLiteral("trackTotal")).toInt();
    track.discNumber = json.value(QStringLiteral("discNumber")).toInt();
    track.discTotal = json.value(QStringLiteral("discTotal")).toInt();
    track.durationMs = static_cast<qint64>(json.value(QStringLiteral("durationMs")).toDouble());
    track.musicBrainz.artistId = json.value(QStringLiteral("mbArtistId")).toString();
    track.musicBrainz.albumArtistId = json.value(QStringLiteral("mbAlbumArtistId")).toString();
    track.musicBrainz.releaseId = json.value(QStringLiteral("mbReleaseId")).toString();
    track.musicBrainz.releaseGroupId = json.value(QStringLiteral("mbReleaseGroupId")).toString();
    track.musicBrainz.recordingId = json.value(QStringLiteral("mbRecordingId")).toString();
    track.musicBrainz.trackId = json.value(QStringLiteral("mbTrackId")).toString();
    track.musicBrainz.workId = json.value(QStringLiteral("mbWorkId")).toString();
    track.codec = json.value(QStringLiteral("codec")).toString();
    track.sampleRateHz = json.value(QStringLiteral("sampleRateHz")).toInt();
    track.bitrateKbps = json.value(QStringLiteral("bitrateKbps")).toInt();
    track.channels = json.value(QStringLiteral("channels")).toInt();
    track.bitDepth = json.value(QStringLiteral("bitDepth")).toInt();
    return track;
}

QString placeholders(qsizetype count)
{
    QStringList marks;
    marks.reserve(count);
    for (qsizetype i = 0; i < count; ++i) {
        marks << QStringLiteral("?");
    }
    return marks.join(QStringLiteral(", "));
}

QString componentsToJson(const QVector<ListenHistoryStore::RadioPickComponent> &components)
{
    QJsonArray array;
    for (const ListenHistoryStore::RadioPickComponent &component : components) {
        QJsonObject object;
        object.insert(QStringLiteral("name"), component.name);
        object.insert(QStringLiteral("value"), component.value);
        array.push_back(object);
    }
    return QString::fromUtf8(QJsonDocument(array).toJson(QJsonDocument::Compact));
}

QVector<ListenHistoryStore::RadioPickComponent> componentsFromJson(const QByteArray &json)
{
    QVector<ListenHistoryStore::RadioPickComponent> components;
    const QJsonDocument document = QJsonDocument::fromJson(json);
    if (!document.isArray()) {
        return components;
    }
    const QJsonArray array = document.array();
    components.reserve(array.size());
    for (const QJsonValue &value : array) {
        const QJsonObject object = value.toObject();
        const QString name = object.value(QStringLiteral("name")).toString();
        if (name.isEmpty() || !object.value(QStringLiteral("value")).isDouble()) {
            continue;
        }
        components.push_back({name, object.value(QStringLiteral("value")).toDouble()});
    }
    return components;
}

int deleteByPaths(QSqlDatabase database, const QString &table, const QString &column, const QStringList &paths)
{
    if (paths.isEmpty()) {
        return 0;
    }

    SqlUtil::Query query(database);
    query.prepare(QStringLiteral("DELETE FROM %1 WHERE %2 IN (%3)")
                      .arg(table, column, placeholders(paths.size())));
    for (const QString &path : paths) {
        query.addBindValue(path);
    }
    if (!query.exec()) {
        return 0;
    }
    return query.numRowsAffected();
}

} // namespace

const QString ListenHistoryStore::LastFm = QStringLiteral("lastfm");
const QString ListenHistoryStore::ListenBrainz = QStringLiteral("listenbrainz");

QJsonObject ListenHistoryStore::trackSnapshot(const Track &track) { return trackToJson(track); }
Track ListenHistoryStore::trackFromSnapshot(const QJsonObject &snapshot) { return trackFromJson(snapshot); }

ListenHistoryStore::ListenHistoryStore(const QString &path, Access access)
    : m_connectionName(QStringLiteral("muzaiten-history-%1").arg(reinterpret_cast<quintptr>(this)))
{
    MUZAITEN_ASSERT_NOT_GUI("ListenHistoryStore::ListenHistoryStore");
    if (path.isEmpty()) {
        m_lastError = QStringLiteral("Legacy history store is unavailable");
        return;
    }
    if (access == Access::ReadOnly) {
        if (!QFileInfo(path).isFile()) {
            m_lastError = QStringLiteral("Listening history not found");
            return;
        }
        m_db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), m_connectionName);
        m_db.setDatabaseName(path);
        m_db.setConnectOptions(QStringLiteral("QSQLITE_OPEN_READONLY;QSQLITE_BUSY_TIMEOUT=5000"));
        if (!m_db.open()) {
            m_lastError = m_db.lastError().text();
            return;
        }
        SqlUtil::Query query(m_db);
        query.exec(QStringLiteral("PRAGMA query_only=ON"));
        if (!query.exec(QStringLiteral("SELECT value FROM meta WHERE key = 'schemaVersion'")) || !query.next()
            || (query.value(0).toInt() != 8 && query.value(0).toInt() != currentSchemaVersion)) {
            m_lastError = QStringLiteral("Unsupported listening history schema");
            return;
        }
        m_ready = true;
        return;
    }

    QDir().mkpath(QFileInfo(path).absolutePath());

    m_db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), m_connectionName);
    m_db.setDatabaseName(path);
    if (!m_db.open()) {
        m_lastError = m_db.lastError().text();
        return;
    }

    SqlUtil::Query pragma(m_db);
    pragma.exec(QStringLiteral("PRAGMA journal_mode=WAL"));
    pragma.exec(QStringLiteral("PRAGMA synchronous=NORMAL"));
    pragma.exec(QStringLiteral("PRAGMA busy_timeout=5000"));

    // Reserve the writer before inspecting schema: concurrent opens must wait,
    // not attempt to upgrade an obsolete WAL read snapshot.
    if (!pragma.exec(QStringLiteral("BEGIN IMMEDIATE"))) {
        m_lastError = pragma.lastError().text();
        return;
    }
    const auto rollback = qScopeGuard([this] { if (!m_ready) m_db.rollback(); });
    if (!SqlUtil::validateSchemaVersion(m_db, QStringLiteral("meta"), QStringLiteral("schemaVersion"), currentSchemaVersion, &m_lastError)) return;
    SqlUtil::Query create(m_db);
    if (!create.exec(QStringLiteral(
        "CREATE TABLE IF NOT EXISTS listens ("
        " id INTEGER PRIMARY KEY,"
        " listened_at INTEGER NOT NULL,"  // epoch secs, the second the track started playing
        " title TEXT NOT NULL,"
        " artist TEXT NOT NULL,"
        " album TEXT,"
        " path TEXT,"
        " duration_ms INTEGER,"
        " track_json TEXT NOT NULL,"
        " owed_lastfm INTEGER NOT NULL DEFAULT 0,"
        " sent_lastfm INTEGER NOT NULL DEFAULT 0,"
        " owed_listenbrainz INTEGER NOT NULL DEFAULT 0,"
        " sent_listenbrainz INTEGER NOT NULL DEFAULT 0,"
        " UNIQUE(listened_at, artist, title))"))) {
        m_lastError = create.lastError().text();
        return;
    }
    // Delivery state, one row per (listen, destination) obligation. The row
    // existing means the listen is owed there; `sent` means it arrived. This is
    // what makes the destination set open-ended: adding one adds rows, removing
    // one deletes only its own, and no destination can stall another.
    //
    // The legacy owed_*/sent_* columns above are deliberately left in place but
    // no longer written. Dropping them would mean rewriting the `listens` table,
    // and they cost nothing where they sit.
    if (!create.exec(QStringLiteral(
        "CREATE TABLE IF NOT EXISTS listen_deliveries ("
        " listen_id INTEGER NOT NULL,"
        " destination_id TEXT NOT NULL,"
        " sent INTEGER NOT NULL DEFAULT 0,"
        " PRIMARY KEY(listen_id, destination_id)) WITHOUT ROWID"))) {
        m_lastError = create.lastError().text();
        return;
    }
    // Draining a backlog is always "oldest pending listen for this destination".
    if (!create.exec(QStringLiteral(
        "CREATE INDEX IF NOT EXISTS idx_listen_deliveries_pending "
        "ON listen_deliveries(destination_id, listen_id) WHERE sent = 0"))) {
        m_lastError = create.lastError().text();
        return;
    }
    if (!create.exec(QStringLiteral(
        "CREATE INDEX IF NOT EXISTS idx_listen_deliveries_listen ON listen_deliveries(listen_id)"))) {
        m_lastError = create.lastError().text();
        return;
    }
    if (!create.exec(QStringLiteral(
        "CREATE TABLE IF NOT EXISTS play_events ("
        " id INTEGER PRIMARY KEY,"
        " started_at INTEGER NOT NULL,"        // epoch secs the track started
        " ended_at INTEGER,"                   // epoch secs the event finalized
        " played_ms INTEGER NOT NULL,"         // accumulated wall-clock playback time
        " duration_ms INTEGER,"
        " completion REAL,"                    // played_ms/duration_ms capped at 1.0; NULL when duration unknown
        " outcome TEXT NOT NULL,"              // finished | skipped | navigated | stopped | session_end
        " user_initiated INTEGER NOT NULL DEFAULT 0,"  // track start was an explicit user pick
        " source TEXT NOT NULL,"               // queue_manual | queue_auto | library_shuffle | resume
        " shuffle_mode TEXT,"
        " track_path TEXT NOT NULL,"
        " mb_recording_id TEXT,"
        " previous_track_path TEXT,"
        " session_id TEXT NOT NULL,"
        " track_json TEXT NOT NULL)"))) {
        m_lastError = create.lastError().text();
        return;
    }
    if (!create.exec(QStringLiteral(
        "CREATE INDEX IF NOT EXISTS idx_play_events_track ON play_events(track_path, started_at)"))) {
        m_lastError = create.lastError().text();
        return;
    }
    if (!create.exec(QStringLiteral(
        "CREATE INDEX IF NOT EXISTS idx_play_events_session ON play_events(session_id)"))) {
        m_lastError = create.lastError().text();
        return;
    }
    if (!create.exec(QStringLiteral(
        "CREATE TABLE IF NOT EXISTS rating_events ("
        " id INTEGER PRIMARY KEY AUTOINCREMENT,"
        " occurred_at INTEGER NOT NULL,"
        " track_path TEXT NOT NULL,"
        " mb_recording_id TEXT,"
        " old_user_rating INTEGER,"
        " old_effective_rating INTEGER,"
        " new_rating INTEGER,"
        " source_surface TEXT NOT NULL,"
        " playing_track_path TEXT,"
        " playing_source TEXT,"
        " radio_active INTEGER NOT NULL DEFAULT 0,"
        " track_json TEXT)"))) {
        m_lastError = create.lastError().text();
        return;
    }
    if (!create.exec(QStringLiteral(
        "CREATE TABLE IF NOT EXISTS queue_removals ("
        " id INTEGER PRIMARY KEY AUTOINCREMENT,"
        " occurred_at INTEGER NOT NULL,"
        " track_path TEXT NOT NULL,"
        " mb_recording_id TEXT,"
        " was_radio_pick INTEGER NOT NULL,"
        " was_unheard INTEGER NOT NULL,"
        " radio_active INTEGER NOT NULL)"))) {
        m_lastError = create.lastError().text();
        return;
    }
    if (!create.exec(QStringLiteral(
        "CREATE TABLE IF NOT EXISTS radio_picks ("
        " id INTEGER PRIMARY KEY AUTOINCREMENT,"
        " occurred_at INTEGER NOT NULL,"
        " track_path TEXT NOT NULL,"
        " mb_recording_id TEXT,"
        " session_kind TEXT NOT NULL,"
        " exploration INTEGER NOT NULL,"
        " weights_json TEXT NOT NULL,"
        " components_json TEXT NOT NULL,"
        " score REAL NOT NULL)"))) {
        m_lastError = create.lastError().text();
        return;
    }
    if (!create.exec(QStringLiteral("CREATE TABLE IF NOT EXISTS meta (key TEXT PRIMARY KEY, value TEXT NOT NULL)"))) {
        m_lastError = create.lastError().text();
        return;
    }

    const auto imported = QStringLiteral("imported_listens");
    const bool migrateImports = SqlUtil::tableHasColumn(m_db, imported, QStringLiteral("id"))
        && !SqlUtil::tableHasColumn(m_db, imported, QStringLiteral("provider_row"));
    if (migrateImports && !create.exec(QStringLiteral(
        "ALTER TABLE imported_listens RENAME TO old_imported_listens"))) {
        m_lastError = create.lastError().text();
        return;
    }
    // Provider observations live apart from local listens and delivery obligations.
    if (!create.exec(QStringLiteral(
        "CREATE TABLE IF NOT EXISTS imported_listens ("
        " id INTEGER PRIMARY KEY,"
        " source TEXT NOT NULL,"
        " listened_at INTEGER NOT NULL,"
        " title TEXT NOT NULL,"
        " artist TEXT NOT NULL,"
        " album TEXT,"
        " mb_recording_id TEXT,"
        " matched_track_path TEXT,"
        " provider_account TEXT,"
        " provider_row TEXT,"
        " provider_evidence BLOB,"
        " CHECK((provider_account IS NULL) = (provider_row IS NULL)),"
        " UNIQUE(source, provider_account, provider_row))"))) {
        m_lastError = create.lastError().text();
        return;
    }
    if (migrateImports && (!create.exec(QStringLiteral(
        "INSERT INTO imported_listens(id, source, listened_at, title, artist, album, mb_recording_id, matched_track_path) "
        "SELECT id, source, listened_at, title, artist, album, mb_recording_id, matched_track_path FROM old_imported_listens"))
        || !create.exec(QStringLiteral("DROP TABLE old_imported_listens")))) {
        m_lastError = create.lastError().text();
        return;
    }
    if (!create.exec(QStringLiteral(
        "CREATE INDEX IF NOT EXISTS idx_imported_listens_track ON imported_listens(matched_track_path, listened_at)"))
        || !create.exec(QStringLiteral(
        "CREATE UNIQUE INDEX IF NOT EXISTS idx_imported_listens_unkeyed "
        "ON imported_listens(source, listened_at, artist, title) WHERE provider_row IS NULL"))) {
        m_lastError = create.lastError().text();
        return;
    }
    // Per-service, per-track playcount snapshots (MusicBee-style count sync).
    // artist/title are the service-side identity, kept verbatim for re-matching.
    if (!create.exec(QStringLiteral(
        "CREATE TABLE IF NOT EXISTS playcount_baselines ("
        " source TEXT NOT NULL,"
        " artist TEXT NOT NULL,"              // service-side identity, verbatim
        " title TEXT NOT NULL,"
        " mb_recording_id TEXT,"
        " matched_track_path TEXT,"
        " count INTEGER NOT NULL,"
        " synced_at INTEGER NOT NULL,"
        " PRIMARY KEY(source, artist, title))"))) {
        m_lastError = create.lastError().text();
        return;
    }

    SqlUtil::Query version(m_db);
    version.prepare(QStringLiteral(
        "INSERT INTO meta(key, value) VALUES('schemaVersion', ?) "
        "ON CONFLICT(key) DO UPDATE SET value = excluded.value"));
    version.addBindValue(QString::number(currentSchemaVersion));
    if (!version.exec()) {
        m_lastError = version.lastError().text();
        return;
    }
    if (!migrateLegacyDeliveries()) return;
    // On a current store the schema statements rewrite nothing, and the WAL is
    // removed when the last connection closes: without a frame here, the
    // session's first write would pay the fresh WAL's syncs.
    if (!SqlUtil::writeWalFrame(m_db, &m_lastError)) return;
    m_ready = m_db.commit();
    if (!m_ready) m_lastError = m_db.lastError().text();
    if (!m_ready) m_lastError = m_db.lastError().text();
}

bool ListenHistoryStore::migrateLegacyDeliveries()
{
    MUZAITEN_ASSERT_NOT_GUI("ListenHistoryStore::migrateLegacyDeliveries");
    if (!m_db.isOpen() || metaValue(QString::fromLatin1(kDeliveryMigrationKey)) == QLatin1String("1")) {
        return m_db.isOpen();
    }

    // One transaction covering both services and the marker, so an interrupted
    // run leaves the store either fully converted or wholly untouched. Rerunning
    // is a no-op regardless: the marker short-circuits, and the inserts below
    // ignore rows that already exist.
    SqlUtil::Savepoint migration(m_db, &m_lastError);
    if (!migration.active()) return false;

    const auto convert = [this](const QString &owedColumn, const QString &sentColumn, const QString &destinationId) {
        SqlUtil::Query query(m_db);
        query.prepare(QStringLiteral("INSERT OR IGNORE INTO listen_deliveries(listen_id, destination_id, sent) "
                                     "SELECT id, ?, %1 FROM listens WHERE %2 = 1")
                          .arg(sentColumn, owedColumn));
        query.addBindValue(destinationId);
        if (!query.exec()) {
            m_lastError = query.lastError().text();
            return false;
        }
        return true;
    };

    const bool converted =
        convert(QStringLiteral("owed_lastfm"), QStringLiteral("sent_lastfm"), LastFm)
        && convert(QStringLiteral("owed_listenbrainz"), QStringLiteral("sent_listenbrainz"), ListenBrainz);
    if (!converted) {
        return false;
    }

    SqlUtil::Query marker(m_db);
    marker.prepare(QStringLiteral("INSERT INTO meta(key, value) VALUES(?, '1') "
                                  "ON CONFLICT(key) DO UPDATE SET value = excluded.value"));
    marker.addBindValue(QString::fromLatin1(kDeliveryMigrationKey));
    if (!marker.exec()) {
        m_lastError = marker.lastError().text();
        return false;
    }
    return migration.commit();
}

ListenHistoryStore::~ListenHistoryStore()
{
    if (m_db.isValid()) {
        m_db.close();
    }
    m_db = QSqlDatabase();
    QSqlDatabase::removeDatabase(m_connectionName);
}

bool ListenHistoryStore::isOpen() const
{
    MUZAITEN_ASSERT_NOT_GUI("ListenHistoryStore::isOpen");
    return m_ready && m_db.isOpen();
}

bool ListenHistoryStore::beginBatch()
{
    MUZAITEN_ASSERT_NOT_GUI("ListenHistoryStore::beginBatch");
    SqlUtil::Query query(m_db);
    if (query.exec(QStringLiteral("SAVEPOINT muzaiten_history_batch"))) return true;
    m_lastError = query.lastError().text();
    return false;
}

bool ListenHistoryStore::commitBatch()
{
    MUZAITEN_ASSERT_NOT_GUI("ListenHistoryStore::commitBatch");
    SqlUtil::Query query(m_db);
    if (query.exec(QStringLiteral("RELEASE SAVEPOINT muzaiten_history_batch"))) return true;
    m_lastError = query.lastError().text();
    return false;
}

void ListenHistoryStore::rollbackBatch()
{
    MUZAITEN_ASSERT_NOT_GUI("ListenHistoryStore::rollbackBatch");
    SqlUtil::Query query(m_db);
    query.exec(QStringLiteral("ROLLBACK TO SAVEPOINT muzaiten_history_batch"));
    query.exec(QStringLiteral("RELEASE SAVEPOINT muzaiten_history_batch"));
}

void ListenHistoryStore::releaseCacheMemory()
{
    MUZAITEN_ASSERT_NOT_GUI("ListenHistoryStore::releaseCacheMemory");
    if (!m_db.isOpen()) {
        return;
    }

    SqlUtil::Query pragma(m_db);
    pragma.exec(QStringLiteral("PRAGMA shrink_memory"));
}

bool ListenHistoryStore::disableAutoCheckpoint()
{
    MUZAITEN_ASSERT_NOT_GUI("ListenHistoryStore::disableAutoCheckpoint");
    return isOpen() && SqlUtil::disableAutoCheckpoint(m_db);
}

qint64 ListenHistoryStore::recordListen(const Track &track, qint64 listenedAtSecs,
                                        const QStringList &destinationIds)
{
    MUZAITEN_ASSERT_NOT_GUI("ListenHistoryStore::recordListen");
    const QString title = track.title.trimmed().isEmpty() ? track.filename : track.title.trimmed();
    const QString artist = track.artistName.trimmed().isEmpty() ? track.albumArtistName.trimmed() : track.artistName.trimmed();
    if (!m_db.isOpen() || listenedAtSecs <= 0 || title.isEmpty()) {
        return -1;
    }

    SqlUtil::Savepoint transaction(m_db, &m_lastError);
    if (!transaction.active())
        return -1;

    SqlUtil::Query query(m_db);
    if (!query.prepare(QStringLiteral(
        "INSERT OR IGNORE INTO listens(listened_at, title, artist, album, path, duration_ms, track_json) "
        "VALUES(?, ?, ?, ?, ?, ?, ?)"))) {
        return -1;
    }
    query.addBindValue(listenedAtSecs);
    query.addBindValue(title);
    // A null QString binds as SQL NULL, which the NOT NULL constraint rejects
    // (and INSERT OR IGNORE then swallows); force a real empty string.
    query.addBindValue(artist.isNull() ? QStringLiteral("") : artist);
    query.addBindValue(track.albumTitle.trimmed());
    query.addBindValue(track.path);
    query.addBindValue(track.durationMs);
    query.addBindValue(QString::fromUtf8(QJsonDocument(trackToJson(track)).toJson(QJsonDocument::Compact)));
    if (!query.exec() || query.numRowsAffected() <= 0) {
        return -1;
    }

    const qint64 listenId = query.lastInsertId().toLongLong();
    if (listenId <= 0) {
        return -1;
    }
    QSet<QString> uniqueDestinations;
    for (const QString &destinationId : destinationIds) {
        const QString normalizedId = destinationId.trimmed();
        if (!normalizedId.isEmpty()) {
            uniqueDestinations.insert(normalizedId);
        }
    }
    for (const QString &destinationId : uniqueDestinations) {
        SqlUtil::Query delivery(m_db);
        if (!delivery.prepare(QStringLiteral(
                "INSERT OR IGNORE INTO listen_deliveries(listen_id, destination_id, sent) VALUES(?, ?, 0)"))) {
            return -1;
        }
        delivery.addBindValue(listenId);
        delivery.addBindValue(destinationId);
        if (!delivery.exec()) {
            return -1;
        }
    }
    if (!transaction.commit())
        return -1;
    return listenId;
}

QList<ListenHistoryStore::Listen> ListenHistoryStore::unsent(const QString &destinationId, int limit) const
{
    MUZAITEN_ASSERT_NOT_GUI("ListenHistoryStore::unsent");
    QList<Listen> listens;
    if (!m_db.isOpen() || destinationId.isEmpty() || limit <= 0) {
        return listens;
    }

    SqlUtil::Query query(m_db);
    const auto bridge = m_bridgedDeliveries ? QStringLiteral(
        " AND NOT EXISTS(SELECT 1 FROM adopted.scrobble_delivery a WHERE a.generation_id='legacy-installation'"
        " AND a.listen_id='legacy:'||d.listen_id AND a.destination_id=d.destination_id)") : QString();
    query.prepare(QStringLiteral(
        "SELECT l.id, l.listened_at, l.track_json FROM listens l "
        "JOIN listen_deliveries d ON d.listen_id = l.id "
        "WHERE d.destination_id = ? AND d.sent = 0") + bridge + QStringLiteral(" ORDER BY l.listened_at,l.id LIMIT ?"));
    query.addBindValue(destinationId);
    query.addBindValue(limit);
    if (!query.exec()) {
        return listens;
    }
    while (query.next()) {
        Listen listen;
        listen.id = query.value(0).toLongLong();
        listen.listenedAtSecs = query.value(1).toLongLong();
        listen.track = trackFromJson(QJsonDocument::fromJson(query.value(2).toString().toUtf8()).object());
        listens.push_back(listen);
    }
    return listens;
}

bool ListenHistoryStore::bindBridgedDeliveries(const QString &file)
{
    if (!isOpen() || file.isEmpty()) {
        m_lastError = QStringLiteral("Legacy delivery ledger path is unavailable");
        return false;
    }
    SqlUtil::Query query(m_db);
    if (!query.prepare(QStringLiteral("ATTACH DATABASE ? AS adopted"))) {
        m_lastError = query.lastError().text();
        return false;
    }
    query.addBindValue(file);
    m_bridgedDeliveries = query.exec();
    if (!m_bridgedDeliveries) {
        m_lastError = query.lastError().text();
    }
    return m_bridgedDeliveries;
}

int ListenHistoryStore::pendingCount(const QString &destinationId) const
{
    MUZAITEN_ASSERT_NOT_GUI("ListenHistoryStore::pendingCount");
    return deliveryCount(destinationId, false);
}

int ListenHistoryStore::sentCount(const QString &destinationId) const
{
    MUZAITEN_ASSERT_NOT_GUI("ListenHistoryStore::sentCount");
    return deliveryCount(destinationId, true);
}

int ListenHistoryStore::deliveryCount(const QString &destinationId, bool sent) const
{
    MUZAITEN_ASSERT_NOT_GUI("ListenHistoryStore::deliveryCount");
    if (!m_db.isOpen() || destinationId.isEmpty()) {
        return 0;
    }
    SqlUtil::Query query(m_db);
    const auto bridge = m_bridgedDeliveries ? QStringLiteral(
        " AND NOT EXISTS(SELECT 1 FROM adopted.scrobble_delivery a WHERE a.generation_id='legacy-installation'"
        " AND a.listen_id='legacy:'||d.listen_id AND a.destination_id=d.destination_id)") : QString();
    query.prepare(QStringLiteral(
        "SELECT COUNT(*) FROM listen_deliveries d WHERE destination_id = ? AND sent = ?") + bridge);
    query.addBindValue(destinationId);
    query.addBindValue(sent ? 1 : 0);
    if (!query.exec() || !query.next()) {
        return 0;
    }
    const auto native = query.value(0).toInt();
    if (!m_bridgedDeliveries) return native;
    query.prepare(QStringLiteral("SELECT COUNT(*) FROM adopted.scrobble_delivery"
        " WHERE generation_id='legacy-installation' AND destination_id=? AND ready=1 AND sent=?"));
    query.addBindValue(destinationId);
    query.addBindValue(sent ? 1 : 0);
    return query.exec() && query.next() ? native + query.value(0).toInt() : native;
}

int ListenHistoryStore::totalCount() const
{
    MUZAITEN_ASSERT_NOT_GUI("ListenHistoryStore::totalCount");
    if (!m_db.isOpen()) {
        return 0;
    }
    SqlUtil::Query query(m_db);
    if (!query.exec(QStringLiteral("SELECT COUNT(*) FROM listens")) || !query.next()) {
        return 0;
    }
    return query.value(0).toInt();
}

void ListenHistoryStore::markSent(const QString &destinationId, const QList<qint64> &ids)
{
    MUZAITEN_ASSERT_NOT_GUI("ListenHistoryStore::markSent");
    if (!m_db.isOpen() || destinationId.isEmpty() || ids.isEmpty()) {
        return;
    }
    SqlUtil::Query query(m_db);
    query.prepare(QStringLiteral("UPDATE listen_deliveries SET sent = 1 "
                                 "WHERE destination_id = ? AND listen_id IN (%1)")
                      .arg(placeholders(ids.size())));
    query.addBindValue(destinationId);
    for (qint64 id : ids) {
        query.addBindValue(id);
    }
    query.exec();
}

int ListenHistoryStore::clearPending(const QString &destinationId)
{
    MUZAITEN_ASSERT_NOT_GUI("ListenHistoryStore::clearPending");
    if (!m_db.isOpen()) {
        return -1;
    }
    if (destinationId.isEmpty()) {
        return 0;
    }
    // Dropping the obligation, not the listen: local history is permanent and
    // deliveries already completed stay recorded as completed.
    SqlUtil::Savepoint transaction(m_db, &m_lastError);
    if (!transaction.active()) {
        return -1;
    }
    SqlUtil::Query query(m_db);
    int bridged = 0;
    if (m_bridgedDeliveries) {
        if (!query.prepare(QStringLiteral(
                "UPDATE adopted.scrobble_delivery SET ready=0 WHERE generation_id='legacy-installation'"
                " AND destination_id=? AND sent=0 AND ready=1"))) {
            m_lastError = query.lastError().text();
            return -1;
        }
        query.addBindValue(destinationId);
        if (!query.exec()) {
            m_lastError = query.lastError().text();
            return -1;
        }
        bridged = query.numRowsAffected();
    }
    const auto bridge = m_bridgedDeliveries ? QStringLiteral(
        " AND NOT EXISTS(SELECT 1 FROM adopted.scrobble_delivery a WHERE a.generation_id='legacy-installation'"
        " AND a.listen_id='legacy:'||listen_deliveries.listen_id AND a.destination_id=listen_deliveries.destination_id)") : QString();
    if (!query.prepare(QStringLiteral("DELETE FROM listen_deliveries WHERE destination_id = ? AND sent = 0") + bridge)) {
        m_lastError = query.lastError().text();
        return -1;
    }
    query.addBindValue(destinationId);
    if (!query.exec()) {
        m_lastError = query.lastError().text();
        return -1;
    }
    const int native = query.numRowsAffected();
    if (!transaction.commit()) {
        return -1;
    }
    return native + bridged;
}

int ListenHistoryStore::markOwed(const QString &destinationId, const QList<qint64> &ids)
{
    MUZAITEN_ASSERT_NOT_GUI("ListenHistoryStore::markOwed");
    if (!m_db.isOpen() || destinationId.isEmpty() || ids.isEmpty()) {
        return 0;
    }
    int enqueued = 0;
    SqlUtil::Savepoint transaction(m_db, &m_lastError);
    if (!transaction.active()) return 0;
    for (qint64 id : ids) {
        SqlUtil::Query query(m_db);
        query.prepare(QStringLiteral(
            "INSERT OR IGNORE INTO listen_deliveries(listen_id, destination_id, sent) "
            "SELECT id, ?, 0 FROM listens WHERE id = ?"));
        query.addBindValue(destinationId);
        query.addBindValue(id);
        if (!query.exec()) {
            m_lastError = query.lastError().text();
            return 0;
        }
        enqueued += query.numRowsAffected();
    }
    if (!transaction.commit()) return 0;
    return enqueued;
}

int ListenHistoryStore::forgetDestination(const QString &destinationId)
{
    MUZAITEN_ASSERT_NOT_GUI("ListenHistoryStore::forgetDestination");
    if (!m_db.isOpen() || destinationId.isEmpty()) {
        return -1;
    }
    SqlUtil::Savepoint transaction(m_db, &m_lastError);
    if (!transaction.active()) {
        return -1;
    }
    SqlUtil::Query query(m_db);
    int removed = 0;
    if (m_bridgedDeliveries) {
        if (!query.prepare(QStringLiteral("DELETE FROM adopted.scrobble_delivery WHERE destination_id = ?"))) {
            m_lastError = query.lastError().text();
            return -1;
        }
        query.addBindValue(destinationId);
        if (!query.exec()) {
            m_lastError = query.lastError().text();
            return -1;
        }
        removed += query.numRowsAffected();
    }
    if (!query.prepare(QStringLiteral("DELETE FROM listen_deliveries WHERE destination_id = ?"))) {
        m_lastError = query.lastError().text();
        return -1;
    }
    query.addBindValue(destinationId);
    if (!query.exec()) {
        m_lastError = query.lastError().text();
        return -1;
    }
    removed += query.numRowsAffected();
    if (!transaction.commit()) {
        return -1;
    }
    return removed;
}

int ListenHistoryStore::HistoryRow::sentCount() const
{
    int count = 0;
    for (const Delivery &delivery : deliveries) {
        count += delivery.sent ? 1 : 0;
    }
    return count;
}

bool ListenHistoryStore::HistoryRow::owedTo(const QString &destinationId) const
{
    for (const Delivery &delivery : deliveries) {
        if (delivery.destinationId == destinationId) {
            return true;
        }
    }
    return false;
}

bool ListenHistoryStore::HistoryRow::sentTo(const QString &destinationId) const
{
    for (const Delivery &delivery : deliveries) {
        if (delivery.destinationId == destinationId) {
            return delivery.sent;
        }
    }
    return false;
}

QList<ListenHistoryStore::HistoryRow> ListenHistoryStore::historyRows(int limit, int offset) const
{
    MUZAITEN_ASSERT_NOT_GUI("ListenHistoryStore::historyRows");
    QList<HistoryRow> rows;
    if (!m_db.isOpen() || limit <= 0 || offset < 0) {
        return rows;
    }

    SqlUtil::Query query(m_db);
    query.prepare(QStringLiteral(
        "SELECT id, listened_at, track_json "
        "FROM listens ORDER BY listened_at DESC, id DESC LIMIT ? OFFSET ?"));
    query.addBindValue(limit);
    query.addBindValue(offset);
    if (!query.exec()) {
        return rows;
    }
    QHash<qint64, qsizetype> rowByListenId;
    while (query.next()) {
        HistoryRow row;
        row.id = query.value(0).toLongLong();
        row.listenedAtSecs = query.value(1).toLongLong();
        row.track = trackFromJson(QJsonDocument::fromJson(query.value(2).toString().toUtf8()).object());
        rowByListenId.insert(row.id, rows.size());
        rows.push_back(row);
    }
    if (rows.isEmpty()) {
        return rows;
    }

    // Deliveries for exactly the page just read, in one pass, so the cost stays
    // proportional to the page rather than to the whole history.
    SqlUtil::Query deliveries(m_db);
    const auto projection = m_bridgedDeliveries ? QStringLiteral(
        "SELECT d.listen_id,d.destination_id,COALESCE(a.sent,d.sent) FROM listen_deliveries d "
        "LEFT JOIN adopted.scrobble_delivery a ON a.generation_id='legacy-installation'"
        " AND a.listen_id='legacy:'||d.listen_id AND a.destination_id=d.destination_id"
        " WHERE COALESCE(a.ready,1)=1 AND d.listen_id IN (%1) ORDER BY d.destination_id")
        : QStringLiteral("SELECT listen_id,destination_id,sent FROM listen_deliveries WHERE listen_id IN (%1)"
            " ORDER BY destination_id");
    deliveries.prepare(projection.arg(placeholders(rows.size())));
    for (const HistoryRow &row : rows) {
        deliveries.addBindValue(row.id);
    }
    if (deliveries.exec()) {
        while (deliveries.next()) {
            const auto position = rowByListenId.constFind(deliveries.value(0).toLongLong());
            if (position == rowByListenId.constEnd()) {
                continue;
            }
            Delivery delivery;
            delivery.destinationId = deliveries.value(1).toString();
            delivery.sent = deliveries.value(2).toInt() != 0;
            rows[*position].deliveries.push_back(delivery);
        }
    }
    return rows;
}

qint64 ListenHistoryStore::recordPlayEvent(const PlayEvent &event)
{
    MUZAITEN_ASSERT_NOT_GUI("ListenHistoryStore::recordPlayEvent");
    if (!m_db.isOpen() || event.outcome.isEmpty() || event.sessionId.isEmpty() || event.track.path.isEmpty()) {
        return -1;
    }

    SqlUtil::Query query(m_db);
    query.prepare(QStringLiteral(
        "INSERT INTO play_events(started_at, ended_at, played_ms, duration_ms, completion, outcome, "
        "user_initiated, source, shuffle_mode, track_path, mb_recording_id, previous_track_path, "
        "session_id, track_json) "
        "VALUES(?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?)"));
    query.addBindValue(event.startedAtSecs);
    // ended_at is nullable; a non-positive value means the event was never
    // finalized against the clock, so leave it NULL rather than storing 0.
    query.addBindValue(event.endedAtSecs > 0 ? QVariant(event.endedAtSecs) : QVariant(QMetaType(QMetaType::LongLong)));
    query.addBindValue(event.playedMs);
    query.addBindValue(event.durationMs > 0 ? QVariant(event.durationMs) : QVariant(QMetaType(QMetaType::LongLong)));
    // completion < 0 encodes "duration unknown" and is stored as SQL NULL.
    query.addBindValue(event.completion >= 0.0 ? QVariant(event.completion) : QVariant(QMetaType(QMetaType::Double)));
    query.addBindValue(event.outcome);
    query.addBindValue(event.userInitiated ? 1 : 0);
    query.addBindValue(event.source);
    query.addBindValue(event.shuffleMode.isEmpty() ? QVariant(QMetaType(QMetaType::QString)) : QVariant(event.shuffleMode));
    query.addBindValue(event.track.path);
    query.addBindValue(event.track.musicBrainz.recordingId);
    query.addBindValue(event.previousTrackPath);
    query.addBindValue(event.sessionId);
    query.addBindValue(QString::fromUtf8(QJsonDocument(trackToJson(event.track)).toJson(QJsonDocument::Compact)));
    if (!query.exec() || query.numRowsAffected() <= 0) {
        return -1;
    }
    return query.lastInsertId().toLongLong();
}

QList<ListenHistoryStore::PlayEvent> ListenHistoryStore::recentPlayEvents(int limit, int offset) const
{
    MUZAITEN_ASSERT_NOT_GUI("ListenHistoryStore::recentPlayEvents");
    QList<PlayEvent> events;
    if (!m_db.isOpen() || limit <= 0 || offset < 0) {
        return events;
    }

    SqlUtil::Query query(m_db);
    query.prepare(QStringLiteral(
        "SELECT id, started_at, ended_at, played_ms, duration_ms, completion, outcome, user_initiated, "
        "source, shuffle_mode, previous_track_path, session_id, track_json "
        "FROM play_events ORDER BY started_at DESC, id DESC LIMIT ? OFFSET ?"));
    query.addBindValue(limit);
    query.addBindValue(offset);
    if (!query.exec()) {
        return events;
    }
    while (query.next()) {
        PlayEvent event;
        event.id = query.value(0).toLongLong();
        event.startedAtSecs = query.value(1).toLongLong();
        event.endedAtSecs = query.value(2).toLongLong();
        event.playedMs = query.value(3).toLongLong();
        event.durationMs = query.value(4).toLongLong();
        // A NULL completion column round-trips back to the <0 "unknown" sentinel.
        event.completion = query.value(5).isNull() ? -1.0 : query.value(5).toDouble();
        event.outcome = query.value(6).toString();
        event.userInitiated = query.value(7).toInt() != 0;
        event.source = query.value(8).toString();
        event.shuffleMode = query.value(9).toString();
        event.previousTrackPath = query.value(10).toString();
        event.sessionId = query.value(11).toString();
        event.track = trackFromJson(QJsonDocument::fromJson(query.value(12).toString().toUtf8()).object());
        events.push_back(event);
    }
    return events;
}

int ListenHistoryStore::playEventCount() const
{
    MUZAITEN_ASSERT_NOT_GUI("ListenHistoryStore::playEventCount");
    if (!m_db.isOpen()) {
        return 0;
    }
    SqlUtil::Query query(m_db);
    if (!query.exec(QStringLiteral("SELECT COUNT(*) FROM play_events")) || !query.next()) {
        return 0;
    }
    return query.value(0).toInt();
}

bool ListenHistoryStore::recordRatingEvent(const RatingEvent &event)
{
    MUZAITEN_ASSERT_NOT_GUI("ListenHistoryStore::recordRatingEvent");
    if (!m_db.isOpen() || event.occurredAtSecs <= 0 || event.track.path.isEmpty() || event.sourceSurface.isEmpty()) {
        return false;
    }

    SqlUtil::Query query(m_db);
    query.prepare(QStringLiteral(
        "INSERT INTO rating_events(occurred_at, track_path, mb_recording_id, old_user_rating, "
        "old_effective_rating, new_rating, source_surface, playing_track_path, playing_source, "
        "radio_active, track_json) "
        "VALUES(?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?)"));
    query.addBindValue(event.occurredAtSecs);
    query.addBindValue(event.track.path);
    query.addBindValue(event.track.musicBrainz.recordingId);
    query.addBindValue(event.hasOldUserRating ? QVariant(event.oldUserRating0To100) : QVariant(QMetaType(QMetaType::Int)));
    query.addBindValue(event.oldEffectiveRating0To100 >= 0
                           ? QVariant(event.oldEffectiveRating0To100)
                           : QVariant(QMetaType(QMetaType::Int)));
    query.addBindValue(event.newRating0To100 >= 0
                           ? QVariant(event.newRating0To100)
                           : QVariant(QMetaType(QMetaType::Int)));
    query.addBindValue(event.sourceSurface);
    query.addBindValue(event.playingTrackPath.isEmpty()
                           ? QVariant(QMetaType(QMetaType::QString))
                           : QVariant(event.playingTrackPath));
    query.addBindValue(event.playingSource.isEmpty()
                           ? QVariant(QMetaType(QMetaType::QString))
                           : QVariant(event.playingSource));
    query.addBindValue(event.radioActive ? 1 : 0);
    query.addBindValue(QString::fromUtf8(QJsonDocument(trackToJson(event.track)).toJson(QJsonDocument::Compact)));
    return query.exec() && query.numRowsAffected() > 0;
}

QVector<ListenHistoryStore::RatingEvent> ListenHistoryStore::ratingEvents(int limit) const
{
    MUZAITEN_ASSERT_NOT_GUI("ListenHistoryStore::ratingEvents");
    QVector<RatingEvent> events;
    if (!m_db.isOpen() || limit == 0) {
        return events;
    }

    QString sql = QStringLiteral(
        "SELECT id, occurred_at, track_path, mb_recording_id, old_user_rating, old_effective_rating, new_rating, "
        "source_surface, playing_track_path, playing_source, radio_active, track_json "
        "FROM rating_events ORDER BY occurred_at ASC, id ASC");
    if (limit > 0) {
        sql += QStringLiteral(" LIMIT ?");
    }
    SqlUtil::Query query(m_db);
    query.prepare(sql);
    if (limit > 0) {
        query.addBindValue(limit);
    }
    if (!query.exec()) {
        return events;
    }
    while (query.next()) {
        RatingEvent event;
        event.id = query.value(0).toLongLong();
        event.occurredAtSecs = query.value(1).toLongLong();
        event.hasOldUserRating = !query.value(4).isNull();
        event.oldUserRating0To100 = event.hasOldUserRating ? query.value(4).toInt() : -1;
        event.oldEffectiveRating0To100 = query.value(5).isNull() ? -1 : query.value(5).toInt();
        event.newRating0To100 = query.value(6).isNull() ? -1 : query.value(6).toInt();
        event.sourceSurface = query.value(7).toString();
        event.playingTrackPath = query.value(8).toString();
        event.playingSource = query.value(9).toString();
        event.radioActive = query.value(10).toInt() != 0;
        event.track = trackFromJson(QJsonDocument::fromJson(query.value(11).toString().toUtf8()).object());
        if (event.track.path.isEmpty()) {
            event.track.path = query.value(2).toString();
        }
        if (event.track.musicBrainz.recordingId.isEmpty()) {
            event.track.musicBrainz.recordingId = query.value(3).toString();
        }
        events.push_back(event);
    }
    return events;
}

bool ListenHistoryStore::recordQueueRemoval(const QueueRemovalEvent &event)
{
    MUZAITEN_ASSERT_NOT_GUI("ListenHistoryStore::recordQueueRemoval");
    if (!m_db.isOpen() || event.occurredAtSecs <= 0 || event.track.path.isEmpty()) {
        return false;
    }

    SqlUtil::Query query(m_db);
    query.prepare(QStringLiteral(
        "INSERT INTO queue_removals(occurred_at, track_path, mb_recording_id, "
        "was_radio_pick, was_unheard, radio_active) "
        "VALUES(?, ?, ?, ?, ?, ?)"));
    query.addBindValue(event.occurredAtSecs);
    query.addBindValue(event.track.path);
    query.addBindValue(event.track.musicBrainz.recordingId.isEmpty()
                           ? QVariant(QMetaType(QMetaType::QString))
                           : QVariant(event.track.musicBrainz.recordingId));
    query.addBindValue(event.wasRadioPick ? 1 : 0);
    query.addBindValue(event.wasUnheard ? 1 : 0);
    query.addBindValue(event.radioActive ? 1 : 0);
    return query.exec() && query.numRowsAffected() > 0;
}

QVector<ListenHistoryStore::QueueRemovalEvent> ListenHistoryStore::queueRemovalEvents(int limit) const
{
    MUZAITEN_ASSERT_NOT_GUI("ListenHistoryStore::queueRemovalEvents");
    QVector<QueueRemovalEvent> events;
    if (!m_db.isOpen() || limit == 0) {
        return events;
    }

    QString sql = QStringLiteral(
        "SELECT id, occurred_at, track_path, mb_recording_id, was_radio_pick, was_unheard, radio_active "
        "FROM queue_removals ORDER BY occurred_at ASC, id ASC");
    if (limit > 0) {
        sql += QStringLiteral(" LIMIT ?");
    }
    SqlUtil::Query query(m_db);
    query.prepare(sql);
    if (limit > 0) {
        query.addBindValue(limit);
    }
    if (!query.exec()) {
        return events;
    }
    while (query.next()) {
        QueueRemovalEvent event;
        event.id = query.value(0).toLongLong();
        event.occurredAtSecs = query.value(1).toLongLong();
        event.track.path = query.value(2).toString();
        event.track.musicBrainz.recordingId = query.value(3).toString();
        event.wasRadioPick = query.value(4).toInt() != 0;
        event.wasUnheard = query.value(5).toInt() != 0;
        event.radioActive = query.value(6).toInt() != 0;
        events.push_back(event);
    }
    return events;
}

bool ListenHistoryStore::recordRadioPick(const RadioPickEvent &event)
{
    MUZAITEN_ASSERT_NOT_GUI("ListenHistoryStore::recordRadioPick");
    if (!m_db.isOpen() || event.occurredAtSecs <= 0 || event.track.path.isEmpty()
        || event.sessionKind.isEmpty() || event.weightsJson.trimmed().isEmpty()) {
        return false;
    }

    SqlUtil::Query query(m_db);
    query.prepare(QStringLiteral(
        "INSERT INTO radio_picks(occurred_at, track_path, mb_recording_id, session_kind, "
        "exploration, weights_json, components_json, score) "
        "VALUES(?, ?, ?, ?, ?, ?, ?, ?)"));
    query.addBindValue(event.occurredAtSecs);
    query.addBindValue(event.track.path);
    query.addBindValue(event.track.musicBrainz.recordingId.isEmpty()
                           ? QVariant(QMetaType(QMetaType::QString))
                           : QVariant(event.track.musicBrainz.recordingId));
    query.addBindValue(event.sessionKind);
    query.addBindValue(event.exploration0To100);
    query.addBindValue(QString::fromUtf8(event.weightsJson));
    query.addBindValue(componentsToJson(event.components));
    query.addBindValue(event.score);
    return query.exec() && query.numRowsAffected() > 0;
}

QVector<ListenHistoryStore::RadioPickEvent> ListenHistoryStore::radioPickEvents(int limit) const
{
    MUZAITEN_ASSERT_NOT_GUI("ListenHistoryStore::radioPickEvents");
    QVector<RadioPickEvent> events;
    if (!m_db.isOpen() || limit == 0) {
        return events;
    }

    QString sql = QStringLiteral(
        "SELECT id, occurred_at, track_path, mb_recording_id, session_kind, exploration, "
        "weights_json, components_json, score "
        "FROM radio_picks ORDER BY occurred_at ASC, id ASC");
    if (limit > 0) {
        sql += QStringLiteral(" LIMIT ?");
    }
    SqlUtil::Query query(m_db);
    query.prepare(sql);
    if (limit > 0) {
        query.addBindValue(limit);
    }
    if (!query.exec()) {
        return events;
    }
    while (query.next()) {
        RadioPickEvent event;
        event.id = query.value(0).toLongLong();
        event.occurredAtSecs = query.value(1).toLongLong();
        event.track.path = query.value(2).toString();
        event.track.musicBrainz.recordingId = query.value(3).toString();
        event.sessionKind = query.value(4).toString();
        event.exploration0To100 = query.value(5).toInt();
        event.weightsJson = query.value(6).toString().toUtf8();
        event.components = componentsFromJson(query.value(7).toString().toUtf8());
        event.score = query.value(8).toDouble();
        events.push_back(event);
    }
    return events;
}

int ListenHistoryStore::forgetTrackBehavior(const QStringList &paths, bool includeImportedListens)
{
    MUZAITEN_ASSERT_NOT_GUI("ListenHistoryStore::forgetTrackBehavior");
    if (!m_db.isOpen()) {
        return 0;
    }

    QStringList uniquePaths;
    for (const QString &path : paths) {
        if (!path.isEmpty() && !uniquePaths.contains(path)) {
            uniquePaths.push_back(path);
        }
    }
    if (uniquePaths.isEmpty()) {
        return 0;
    }

    SqlUtil::Savepoint transaction(m_db, &m_lastError);
    if (!transaction.active()) return 0;
    int removed = deleteByPaths(m_db, QStringLiteral("play_events"), QStringLiteral("track_path"), uniquePaths);
    if (includeImportedListens) {
        removed += deleteByPaths(m_db, QStringLiteral("imported_listens"), QStringLiteral("matched_track_path"), uniquePaths);
    }
    if (!transaction.commit()) return 0;
    return removed;
}

int ListenHistoryStore::recordImportedListens(const QList<ImportedListen> &rows)
{
    MUZAITEN_ASSERT_NOT_GUI("ListenHistoryStore::recordImportedListens");
    if (!m_db.isOpen()) return -1;
    if (rows.isEmpty()) return 0;

    SqlUtil::Query insert(m_db);
    if (!insert.prepare(QStringLiteral(
        "INSERT INTO imported_listens"
        "(source, listened_at, title, artist, album, mb_recording_id, matched_track_path,"
        " provider_account, provider_row, provider_evidence) "
        "VALUES(?, ?, ?, ?, ?, ?, ?, ?, ?, ?) ON CONFLICT DO NOTHING"))) {
        m_lastError = insert.lastError().text();
        return -1;
    }

    int inserted = 0;
    SqlUtil::Savepoint transaction(m_db, &m_lastError);
    if (!transaction.active()) return -1;
    for (const ImportedListen &row : rows) {
        const QString title = row.title.trimmed();
        const QString artist = row.artist.trimmed();
        if (row.source.isEmpty() || row.listenedAtSecs <= 0 || title.isEmpty() || artist.isEmpty()) {
            continue;
        }

        insert.addBindValue(row.source);
        insert.addBindValue(row.listenedAtSecs);
        insert.addBindValue(title);
        insert.addBindValue(artist);
        insert.addBindValue(row.album.trimmed().isEmpty() ? QVariant(QMetaType(QMetaType::QString))
                                                          : QVariant(row.album.trimmed()));
        insert.addBindValue(row.mbRecordingId.trimmed().isEmpty()
                                ? QVariant(QMetaType(QMetaType::QString))
                                : QVariant(row.mbRecordingId.trimmed()));
        insert.addBindValue(row.matchedTrackPath.isEmpty()
                                ? QVariant(QMetaType(QMetaType::QString))
                                : QVariant(row.matchedTrackPath));
        const bool keyed = !row.providerAccount.isEmpty();
        if (keyed != !row.providerRow.isEmpty()) {
            m_lastError = QStringLiteral("An imported listen needs both a provider account and row coordinate");
            return -1;
        }
        insert.addBindValue(keyed ? row.providerAccount : QString());
        insert.addBindValue(keyed ? row.providerRow : QString());
        insert.addBindValue(row.providerEvidence);
        if (!insert.exec()) {
            m_lastError = insert.lastError().text();
            return -1;
        }
        if (insert.numRowsAffected() > 0) ++inserted;
    }
    if (!transaction.commit()) return -1;
    return inserted;
}

bool ListenHistoryStore::upsertPlaycountBaseline(const PlaycountBaseline &row)
{
    MUZAITEN_ASSERT_NOT_GUI("ListenHistoryStore::upsertPlaycountBaseline");
    const QString artist = row.artist.trimmed();
    const QString title = row.title.trimmed();
    if (!m_db.isOpen() || row.source.isEmpty() || artist.isEmpty() || title.isEmpty()) {
        return false;
    }

    SqlUtil::Query query(m_db);
    query.prepare(QStringLiteral(
        "INSERT INTO playcount_baselines"
        "(source, artist, title, mb_recording_id, matched_track_path, count, synced_at) "
        "VALUES(?, ?, ?, ?, ?, ?, ?) "
        "ON CONFLICT(source, artist, title) DO UPDATE SET "
        "count = excluded.count, synced_at = excluded.synced_at, "
        "mb_recording_id = excluded.mb_recording_id, matched_track_path = excluded.matched_track_path"));
    query.addBindValue(row.source);
    query.addBindValue(artist);
    query.addBindValue(title);
    query.addBindValue(row.mbRecordingId.trimmed().isEmpty()
                           ? QVariant(QMetaType(QMetaType::QString))
                           : QVariant(row.mbRecordingId.trimmed()));
    query.addBindValue(row.matchedTrackPath.isEmpty()
                           ? QVariant(QMetaType(QMetaType::QString))
                           : QVariant(row.matchedTrackPath));
    query.addBindValue(row.count);
    query.addBindValue(row.syncedAtSecs);
    return query.exec();
}

QList<ListenHistoryStore::PlaycountBaseline> ListenHistoryStore::playcountBaselines(const QString &source) const
{
    MUZAITEN_ASSERT_NOT_GUI("ListenHistoryStore::playcountBaselines");
    QList<PlaycountBaseline> rows;
    if (!m_db.isOpen()) {
        return rows;
    }
    SqlUtil::Query query(m_db);
    query.prepare(QStringLiteral(
        "SELECT source, artist, title, mb_recording_id, matched_track_path, count, synced_at "
        "FROM playcount_baselines WHERE source = ? ORDER BY count DESC"));
    query.addBindValue(source);
    if (!query.exec()) {
        return rows;
    }
    while (query.next()) {
        PlaycountBaseline row;
        row.source = query.value(0).toString();
        row.artist = query.value(1).toString();
        row.title = query.value(2).toString();
        row.mbRecordingId = query.value(3).toString();
        row.matchedTrackPath = query.value(4).toString();
        row.count = query.value(5).toLongLong();
        row.syncedAtSecs = query.value(6).toLongLong();
        rows.push_back(row);
    }
    return rows;
}

int ListenHistoryStore::importedListenCount(const QString &source) const
{
    MUZAITEN_ASSERT_NOT_GUI("ListenHistoryStore::importedListenCount");
    if (!m_db.isOpen()) {
        return 0;
    }
    SqlUtil::Query query(m_db);
    query.prepare(QStringLiteral("SELECT COUNT(*) FROM imported_listens WHERE source = ?"));
    query.addBindValue(source);
    if (!query.exec() || !query.next()) {
        return 0;
    }
    return query.value(0).toInt();
}

QHash<QString, ListenHistoryStore::TrackAffinityRow> ListenHistoryStore::trackAffinities() const
{
    MUZAITEN_ASSERT_NOT_GUI("ListenHistoryStore::trackAffinities");
    QHash<QString, TrackAffinityRow> affinities;
    if (!m_db.isOpen()) {
        return affinities;
    }

    // play_events: spins, split by outcome, plus the most recent start.
    // A "skip" only counts as a dislike signal when it happened before the
    // scrobble threshold (half the duration, capped at 4 minutes — the same
    // rule ListenTracker uses). A skip past that point already produced a
    // listens row: the user heard the song and moved on, which is a listen,
    // not a rejection ("skipped near the end" must not read as dislike).
    SqlUtil::Query events(m_db);
    if (events.exec(QStringLiteral(
            "SELECT track_path, COUNT(*), "
            "SUM(outcome = 'finished'), "
            "SUM(outcome = 'skipped' AND played_ms < "
            " CASE WHEN duration_ms > 0 THEN MIN(duration_ms / 2, 240000) ELSE 240000 END), "
            "MAX(started_at) "
            "FROM play_events WHERE track_path <> '' GROUP BY track_path"))) {
        while (events.next()) {
            TrackAffinityRow &row = affinities[events.value(0).toString()];
            row.playEvents = events.value(1).toInt();
            row.finished = events.value(2).toInt();
            row.skipped = events.value(3).toInt();
            row.lastPlayedAtSecs = events.value(4).toLongLong();
        }
    }

    // Affinity uses one signal per path and coarse tuple. Local, imported
    // and overlapping account observations remain independent in storage.
    SqlUtil::Query listens(m_db);
    if (listens.exec(QStringLiteral(
            "SELECT path, COUNT(*) FROM ("
            " SELECT path, listened_at, artist, title FROM listens WHERE path IS NOT NULL AND path <> ''"
            " UNION SELECT matched_track_path, listened_at, artist, title FROM imported_listens"
            " WHERE matched_track_path IS NOT NULL AND matched_track_path <> ''"
            ") GROUP BY path"))) {
        while (listens.next()) {
            affinities[listens.value(0).toString()].listenCount += listens.value(1).toInt();
        }
    }

    // Playcount baselines: max across services (never summed — sources overlap).
    SqlUtil::Query baselines(m_db);
    if (baselines.exec(QStringLiteral(
            "SELECT matched_track_path, MAX(count) FROM playcount_baselines "
            "WHERE matched_track_path IS NOT NULL AND matched_track_path <> '' GROUP BY matched_track_path"))) {
        while (baselines.next()) {
            affinities[baselines.value(0).toString()].baselineMax = baselines.value(1).toInt();
        }
    }

    return affinities;
}

QString ListenHistoryStore::metaValue(const QString &key) const
{
    MUZAITEN_ASSERT_NOT_GUI("ListenHistoryStore::metaValue");
    if (!m_db.isOpen()) {
        return {};
    }
    SqlUtil::Query query(m_db);
    query.prepare(QStringLiteral("SELECT value FROM meta WHERE key = ?"));
    query.addBindValue(key);
    if (!query.exec() || !query.next()) {
        return {};
    }
    return query.value(0).toString();
}

bool ListenHistoryStore::setMetaValue(const QString &key, const QString &value)
{
    MUZAITEN_ASSERT_NOT_GUI("ListenHistoryStore::setMetaValue");
    if (!m_db.isOpen()) {
        return false;
    }
    SqlUtil::Query query(m_db);
    query.prepare(QStringLiteral(
        "INSERT INTO meta(key, value) VALUES(?, ?) "
        "ON CONFLICT(key) DO UPDATE SET value = excluded.value"));
    query.addBindValue(key);
    // A null QString() (used to clear a key, e.g. the backfill cursor/canceled
    // flag) binds as SQL NULL, which the column's NOT NULL constraint would
    // silently reject (exec() failing without anyone checking it here).
    // Normalize to a non-null empty string so "clear" round-trips through
    // metaValue() as "" like the rest of this API documents.
    query.addBindValue(value.isNull() ? QString(QLatin1String("")) : value);
    if (query.exec()) return true;
    m_lastError = query.lastError().text();
    return false;
}

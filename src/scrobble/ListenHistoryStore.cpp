#include "scrobble/ListenHistoryStore.h"
#include "scrobble/ScrobbleDeliveryStore.h"
#include "core/ThreadGuard.h"
#include "db/SqlUtil.h"
#include <QSqlError>

#include <QCryptographicHash>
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
#include <QUuid>
#include <QVariant>
#include <algorithm>
#include <atomic>
#include <cstdint>
#include <optional>
#include <utility>

namespace {


// Marks the one-time move from the fixed owed_*/sent_* columns to row-based
// delivery state. Its own key rather than the schema version, because the
// version is rewritten unconditionally on every open and so cannot say whether
// a particular one-time conversion has already run.
constexpr auto kDeliveryMigrationKey = "deliveriesMigratedFromLegacyFlags";

QString mainPendingAckKey(const QString &destinationId)
{
    return QStringLiteral("pending-ack/") + destinationId;
}

QString mainQueueEpochKey(const QString &destinationId)
{
    return QStringLiteral("queue-epoch/") + destinationId;
}

std::expected<qint64, QString> readMainQueueEpochInTx(QSqlDatabase &db, const QString &destinationId)
{
    SqlUtil::Query query(db);
    if (!query.prepare(QStringLiteral("SELECT value FROM meta WHERE key = ?"))) {
        return std::unexpected(query.lastError().text());
    }
    query.addBindValue(mainQueueEpochKey(destinationId));
    if (!query.exec()) {
        return std::unexpected(query.lastError().text());
    }
    if (!query.next()) {
        if (query.lastError().isValid()) return std::unexpected(query.lastError().text());
        return qint64(0);
    }
    bool ok = false;
    const qint64 epoch = query.value(0).toString().toLongLong(&ok);
    if (!ok || epoch < 0) {
        return std::unexpected(QStringLiteral("Invalid scrobble queue epoch"));
    }
    return epoch;
}

bool writeMainQueueEpochInTx(QSqlDatabase &db, const QString &destinationId, qint64 epoch, QString *error)
{
    const QString key = mainQueueEpochKey(destinationId);
    const QString value = QString::number(epoch);
    SqlUtil::Query query(db);
    if (!query.prepare(QStringLiteral(
            "INSERT INTO meta(key, value) VALUES(?, ?) "
            "ON CONFLICT(key) DO UPDATE SET value = excluded.value"))) {
        if (error) *error = query.lastError().text();
        return false;
    }
    query.addBindValue(key);
    query.addBindValue(value);
    if (!query.exec()) {
        if (error) *error = query.lastError().text();
        return false;
    }
    SqlUtil::Query verify(db);
    if (!verify.prepare(QStringLiteral("SELECT value FROM meta WHERE key = ?"))) {
        if (error) *error = verify.lastError().text();
        return false;
    }
    verify.addBindValue(key);
    if (!verify.exec() || !verify.next() || verify.value(0).toString() != value) {
        if (error) {
            *error = verify.lastError().isValid()
                ? verify.lastError().text()
                : QStringLiteral("Could not update scrobble queue epoch");
        }
        return false;
    }
    return true;
}

std::expected<qint64, QString> readAdoptedQueueEpochInTx(QSqlDatabase &adoptedDb, const QString &destinationId)
{
    QSqlQuery query(adoptedDb);
    if (!query.prepare(QStringLiteral(
            "SELECT value FROM scrobble_meta WHERE generation_id='legacy-installation' AND key = ?"))) {
        return std::unexpected(query.lastError().text());
    }
    query.addBindValue(mainQueueEpochKey(destinationId));
    if (!query.exec()) {
        return std::unexpected(query.lastError().text());
    }
    if (!query.next()) {
        if (query.lastError().isValid()) return std::unexpected(query.lastError().text());
        return qint64(0);
    }
    bool ok = false;
    const qint64 epoch = query.value(0).toString().toLongLong(&ok);
    if (!ok || epoch < 0) {
        return std::unexpected(QStringLiteral("Invalid bridged scrobble queue epoch"));
    }
    return epoch;
}

bool writeAdoptedQueueEpochInTx(QSqlDatabase &adoptedDb, const QString &destinationId, qint64 epoch, QString *error)
{
    const QString key = mainQueueEpochKey(destinationId);
    const QString value = QString::number(epoch);
    QSqlQuery query(adoptedDb);
    if (!query.prepare(QStringLiteral(
            "INSERT INTO scrobble_meta(generation_id, key, value) VALUES('legacy-installation', ?, ?) "
            "ON CONFLICT(generation_id, key) DO UPDATE SET value = excluded.value"))) {
        if (error) *error = query.lastError().text();
        return false;
    }
    query.addBindValue(key);
    query.addBindValue(value);
    if (!query.exec()) {
        if (error) *error = query.lastError().text();
        return false;
    }
    QSqlQuery verify(adoptedDb);
    if (!verify.prepare(QStringLiteral(
            "SELECT value FROM scrobble_meta WHERE generation_id='legacy-installation' AND key = ?"))) {
        if (error) *error = verify.lastError().text();
        return false;
    }
    verify.addBindValue(key);
    if (!verify.exec() || !verify.next() || verify.value(0).toString() != value) {
        if (error) {
            *error = verify.lastError().isValid()
                ? verify.lastError().text()
                : QStringLiteral("Could not update bridged scrobble queue epoch");
        }
        return false;
    }
    return true;
}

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
    const auto display = track.persistedDisplayFields(Track::Destination::Private);
    QJsonObject json;
    insertIfPresent(json, QStringLiteral("path"), track.path);
    insertIfPresent(json, QStringLiteral("filename"), track.filename);
    insertIfPresent(json, QStringLiteral("title"), display.title);
    insertIfPresent(json, QStringLiteral("artist"), display.artistName);
    insertIfPresent(json, QStringLiteral("albumArtist"), display.albumArtistName);
    insertIfPresent(json, QStringLiteral("album"), display.albumTitle);
    insertIfPresent(json, QStringLiteral("date"), track.date);
    insertIfPresent(json, QStringLiteral("originalDate"), track.originalDate);
    insertIfPositive(json, QStringLiteral("trackNumber"), track.trackNumber);
    insertIfPositive(json, QStringLiteral("trackTotal"), track.trackTotal);
    insertIfPositive(json, QStringLiteral("discNumber"), track.discNumber);
    insertIfPositive(json, QStringLiteral("discTotal"), track.discTotal);
    insertIfPositive(json, QStringLiteral("durationMs"), display.durationMs);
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

QString computePendingListenChecksum(const QList<qint64> &sortedIds)
{
    QByteArray canonical;
    canonical.reserve(sortedIds.size() * 8);
    for (qsizetype i = 0; i < sortedIds.size(); ++i) {
        if (i > 0) canonical.append(',');
        canonical.append(QByteArray::number(sortedIds.at(i)));
    }
    return QString::fromLatin1(QCryptographicHash::hash(canonical, QCryptographicHash::Sha256).toHex());
}

bool insertAndVerifyPendingOp(QSqlDatabase &adoptedDb, const QString &opId, const QString &kind,
                              const QString &destinationId, qint64 cutoffListenId,
                              std::optional<qint64> memberCount,
                              const std::optional<QString> &memberChecksum,
                              QString *error)
{
    QSqlQuery ins(adoptedDb);
    if (!ins.prepare(QStringLiteral(
            "INSERT INTO scrobble_bridge_pending_op("
            "op_id, kind, destination_id, cutoff_listen_id, "
            "adopted_applied, member_count, member_checksum) "
            "VALUES(?, ?, ?, ?, 1, ?, ?)"))) {
        if (error) *error = ins.lastError().text();
        return false;
    }
    ins.addBindValue(opId);
    ins.addBindValue(kind);
    ins.addBindValue(destinationId);
    ins.addBindValue(cutoffListenId);
    ins.addBindValue(memberCount ? QVariant(*memberCount) : QVariant(QMetaType(QMetaType::LongLong)));
    ins.addBindValue(memberChecksum ? QVariant(*memberChecksum) : QVariant(QMetaType(QMetaType::QString)));
    if (!ins.exec()) {
        if (error) *error = ins.lastError().text();
        return false;
    }
    QSqlQuery verify(adoptedDb);
    if (!verify.prepare(QStringLiteral(
            "SELECT kind, destination_id, cutoff_listen_id, adopted_applied, member_count, member_checksum "
            "FROM scrobble_bridge_pending_op WHERE op_id = ?"))) {
        if (error) *error = verify.lastError().text();
        return false;
    }
    verify.addBindValue(opId);
    if (!verify.exec() || !verify.next()) {
        if (error) *error = verify.lastError().isValid()
            ? verify.lastError().text()
            : QStringLiteral("Could not record pending bridged delivery operation");
        return false;
    }
    const bool matches = verify.value(0).toString() == kind
        && verify.value(1).toString() == destinationId
        && !verify.value(2).isNull() && verify.value(2).toLongLong() == cutoffListenId
        && !verify.value(3).isNull() && verify.value(3).toInt() == 1
        && (memberCount ? (!verify.value(4).isNull() && verify.value(4).toLongLong() == *memberCount)
                        : verify.value(4).isNull())
        && (memberChecksum ? (!verify.value(5).isNull() && verify.value(5).toString() == *memberChecksum)
                           : verify.value(5).isNull());
    if (!matches) {
        if (error) *error = QStringLiteral("Could not record pending bridged delivery operation");
        return false;
    }
    return true;
}

bool insertAndVerifyPendingListens(QSqlDatabase &adoptedDb, const QString &opId,
                                   const QString &destinationId, const QList<qint64> &sortedListenIds,
                                   const QString &expectedChecksum, QString *error)
{
    QSqlQuery ins(adoptedDb);
    if (!ins.prepare(QStringLiteral(
            "INSERT INTO scrobble_bridge_pending_listen(op_id, destination_id, listen_id) "
            "VALUES(?, ?, ?)"))) {
        if (error) *error = ins.lastError().text();
        return false;
    }
    QSqlQuery verifyOne(adoptedDb);
    if (!verifyOne.prepare(QStringLiteral(
            "SELECT COUNT(*) FROM scrobble_bridge_pending_listen "
            "WHERE op_id = ? AND destination_id = ? AND listen_id = ?"))) {
        if (error) *error = verifyOne.lastError().text();
        return false;
    }
    for (qint64 id : sortedListenIds) {
        ins.bindValue(0, opId);
        ins.bindValue(1, destinationId);
        ins.bindValue(2, id);
        if (!ins.exec()) {
            if (error) *error = ins.lastError().text();
            return false;
        }
        verifyOne.bindValue(0, opId);
        verifyOne.bindValue(1, destinationId);
        verifyOne.bindValue(2, id);
        if (!verifyOne.exec() || !verifyOne.next()) {
            if (error) *error = verifyOne.lastError().text();
            return false;
        }
        const int present = verifyOne.value(0).toInt();
        verifyOne.finish();
        if (present != 1) {
            if (error) *error = QStringLiteral("Could not record pending bridged listen member");
            return false;
        }
    }
    QSqlQuery verifyAll(adoptedDb);
    if (!verifyAll.prepare(QStringLiteral(
            "SELECT destination_id, listen_id FROM scrobble_bridge_pending_listen "
            "WHERE op_id = ? ORDER BY destination_id, listen_id"))) {
        if (error) *error = verifyAll.lastError().text();
        return false;
    }
    verifyAll.addBindValue(opId);
    if (!verifyAll.exec()) {
        if (error) *error = verifyAll.lastError().text();
        return false;
    }
    QList<qint64> persistedIds;
    persistedIds.reserve(sortedListenIds.size());
    while (verifyAll.next()) {
        if (verifyAll.value(0).toString() != destinationId) {
            if (error) *error = QStringLiteral("Could not verify pending bridged listen members");
            return false;
        }
        persistedIds.push_back(verifyAll.value(1).toLongLong());
    }
    if (persistedIds != sortedListenIds
        || computePendingListenChecksum(persistedIds) != expectedChecksum) {
        if (error) *error = QStringLiteral("Could not verify pending bridged listen members");
        return false;
    }
    return true;
}

bool deletePendingOpsInTx(QSqlDatabase &adoptedDb, const QStringList &opIds, QString *error)
{
    if (opIds.isEmpty()) return true;
    QSqlQuery delListens(adoptedDb);
    if (!delListens.prepare(QStringLiteral("DELETE FROM scrobble_bridge_pending_listen WHERE op_id = ?"))) {
        if (error) *error = delListens.lastError().text();
        return false;
    }
    QSqlQuery verifyListens(adoptedDb);
    if (!verifyListens.prepare(QStringLiteral("SELECT COUNT(*) FROM scrobble_bridge_pending_listen WHERE op_id = ?"))) {
        if (error) *error = verifyListens.lastError().text();
        return false;
    }
    QSqlQuery delOp(adoptedDb);
    if (!delOp.prepare(QStringLiteral("DELETE FROM scrobble_bridge_pending_op WHERE op_id = ?"))) {
        if (error) *error = delOp.lastError().text();
        return false;
    }
    QSqlQuery verifyOp(adoptedDb);
    if (!verifyOp.prepare(QStringLiteral("SELECT COUNT(*) FROM scrobble_bridge_pending_op WHERE op_id = ?"))) {
        if (error) *error = verifyOp.lastError().text();
        return false;
    }
    for (const QString &opId : opIds) {
        delListens.bindValue(0, opId);
        if (!delListens.exec()) {
            if (error) *error = delListens.lastError().text();
            return false;
        }
        verifyListens.bindValue(0, opId);
        if (!verifyListens.exec() || !verifyListens.next()) {
            if (error) *error = verifyListens.lastError().text();
            return false;
        }
        const int remainingListens = verifyListens.value(0).toInt();
        verifyListens.finish();
        if (remainingListens != 0) {
            if (error) *error = QStringLiteral("Could not retire pending bridged listen members");
            return false;
        }
        delOp.bindValue(0, opId);
        if (!delOp.exec()) {
            if (error) *error = delOp.lastError().text();
            return false;
        }
        verifyOp.bindValue(0, opId);
        if (!verifyOp.exec() || !verifyOp.next()) {
            if (error) *error = verifyOp.lastError().text();
            return false;
        }
        const int remainingOps = verifyOp.value(0).toInt();
        verifyOp.finish();
        if (remainingOps != 0) {
            if (error) *error = QStringLiteral("Could not retire pending bridged operation");
            return false;
        }
    }
    return true;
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

std::uint64_t nextHistoryConnectionId()
{
    static std::atomic<std::uint64_t> counter{0};
    return counter.fetch_add(1, std::memory_order_relaxed) + 1;
}

int deleteByPaths(QSqlDatabase database, const QString &table, const QString &column, const QStringList &paths,
                  QString *errorOut = nullptr)
{
    if (paths.isEmpty()) {
        return 0;
    }

    constexpr qsizetype kChunkSize = 400;
    int removed = 0;
    for (qsizetype offset = 0; offset < paths.size(); offset += kChunkSize) {
        const qsizetype count = std::min(kChunkSize, paths.size() - offset);
        SqlUtil::Query query(database);
        if (!query.prepare(QStringLiteral("DELETE FROM %1 WHERE %2 IN (%3)")
                               .arg(table, column, placeholders(count)))) {
            if (errorOut) *errorOut = query.lastError().text();
            return -1;
        }
        for (qsizetype i = 0; i < count; ++i) {
            query.addBindValue(paths.at(offset + i));
        }
        if (!query.exec()) {
            if (errorOut) *errorOut = query.lastError().text();
            return -1;
        }
        removed += query.numRowsAffected();
    }
    return removed;
}

} // namespace

const QString ListenHistoryStore::LastFm = QStringLiteral("lastfm");
const QString ListenHistoryStore::ListenBrainz = QStringLiteral("listenbrainz");

QJsonObject ListenHistoryStore::trackSnapshot(const Track &track) { return trackToJson(track); }
Track ListenHistoryStore::trackFromSnapshot(const QJsonObject &snapshot) { return trackFromJson(snapshot); }

ListenHistoryStore::ListenHistoryStore(const QString &path, Access access)
    : m_connectionName(QStringLiteral("muzaiten-history-%1").arg(nextHistoryConnectionId()))
    , m_adoptedConnectionName(QStringLiteral("muzaiten-history-adopted-%1").arg(nextHistoryConnectionId()))
    , m_readOnly(access == Access::ReadOnly)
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
    if (m_adoptedDb.isValid()) {
        m_adoptedDb.close();
    }
    m_adoptedDb = QSqlDatabase();
    QSqlDatabase::removeDatabase(m_adoptedConnectionName);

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
    if (!m_bridgedDeliveriesPath.isEmpty() && !m_readOnly && !ensureMainFullSync()) {
        return false;
    }
    SqlUtil::Query query(m_db);
    if (!query.exec(QStringLiteral("SAVEPOINT muzaiten_history_batch"))) {
        m_lastError = query.lastError().text();
        return false;
    }
    if (!m_readOnly && !m_bridgedDeliveriesPath.isEmpty() && !acquireMainWriteLock()) {
        QSqlQuery(m_db).exec(QStringLiteral("ROLLBACK TO SAVEPOINT muzaiten_history_batch"));
        QSqlQuery(m_db).exec(QStringLiteral("RELEASE SAVEPOINT muzaiten_history_batch"));
        return false;
    }
    m_inBatch = true;
    m_batchHasWrites = false;
    m_batchDirtiedMain = false;
    m_pendingBatchCleanupOps.clear();
    return true;
}

bool ListenHistoryStore::commitBatch()
{
    MUZAITEN_ASSERT_NOT_GUI("ListenHistoryStore::commitBatch");
    SqlUtil::Query query(m_db);
    if (query.exec(QStringLiteral("RELEASE SAVEPOINT muzaiten_history_batch"))) {
        m_inBatch = false;
        const bool dirtiedMain = std::exchange(m_batchDirtiedMain, false);
        m_batchHasWrites = false;
        if (!m_pendingBatchCleanupOps.isEmpty()) {
            const QStringList ops = std::exchange(m_pendingBatchCleanupOps, {});
            if ((!m_mainSyncFull || !dirtiedMain) && (!ensureMainFullSync() || !flushMainWalSync())) {
                return false;
            }
            clearPendingBridgedOps(ops, /*recordError=*/false);
        }
        return true;
    }
    m_lastError = query.lastError().text();
    return false;
}

void ListenHistoryStore::rollbackBatch()
{
    MUZAITEN_ASSERT_NOT_GUI("ListenHistoryStore::rollbackBatch");
    SqlUtil::Query query(m_db);
    query.exec(QStringLiteral("ROLLBACK TO SAVEPOINT muzaiten_history_batch"));
    query.exec(QStringLiteral("RELEASE SAVEPOINT muzaiten_history_batch"));
    m_inBatch = false;
    m_batchHasWrites = false;
    m_batchDirtiedMain = false;
    m_pendingBatchCleanupOps.clear();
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
    const auto display = track.persistedDisplayFields(Track::Destination::Private);
    const QString title = display.title.trimmed().isEmpty() ? track.filename : display.title.trimmed();
    const QString artist = display.artistName.trimmed().isEmpty() ? display.albumArtistName.trimmed() : display.artistName.trimmed();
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
    query.addBindValue(display.albumTitle.trimmed());
    query.addBindValue(track.path);
    query.addBindValue(display.durationMs);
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
    if (m_inBatch) {
        m_batchHasWrites = true;
        m_batchDirtiedMain = true;
    }
    return listenId;
}

QString ListenHistoryStore::bridgedPendingOpFilter(const QString &deliveryAlias, bool clearOnlyNonBridged,
                                                   const QString &adoptedAlias) const
{
    if (!m_bridgedDeliveries || !m_hasBridgedPendingOpsTable) {
        return {};
    }
    const QString clearGuard = clearOnlyNonBridged
        ? QStringLiteral(" AND %1.sent=0 AND %2.listen_id IS NULL").arg(deliveryAlias, adoptedAlias)
        : QStringLiteral(" AND %1.sent=0").arg(deliveryAlias);
    return QStringLiteral(
        " AND NOT EXISTS(SELECT 1 FROM adopted.scrobble_bridge_pending_op p"
        " WHERE p.destination_id=%1.destination_id AND %1.listen_id<=p.cutoff_listen_id"
        " AND (p.kind='forget_destination' OR (p.kind='clear_pending'%2)))")
        .arg(deliveryAlias, clearGuard);
}

std::expected<ListenHistoryStore::UnsentBatch, QString> ListenHistoryStore::readUnsentBatch(
    const QString &destinationId, int limit) const
{
    MUZAITEN_ASSERT_NOT_GUI("ListenHistoryStore::readUnsentBatch");
    if (!m_db.isOpen() || destinationId.isEmpty()) {
        return std::unexpected(QStringLiteral("Listen history store is not open"));
    }
    UnsentBatch result;
    QSqlDatabase &db = const_cast<QSqlDatabase &>(m_db);
    bool startedTx = false;
    if (!m_inBatch) {
        SqlUtil::Query begin(db);
        if (!begin.exec(QStringLiteral("BEGIN DEFERRED"))) {
            return std::unexpected(begin.lastError().text());
        }
        startedTx = true;
    }
    auto endTx = qScopeGuard([&db, startedTx] {
        if (startedTx) {
            QSqlQuery(db).exec(QStringLiteral("ROLLBACK"));
        }
    });

    const auto epoch = readMainQueueEpochInTx(db, destinationId);
    if (!epoch) {
        return std::unexpected(epoch.error());
    }
    result.legacyEpoch = *epoch;
    if (limit <= 0) {
        return result;
    }

    SqlUtil::Query query(db);
    const auto bridge = m_bridgedDeliveries ? QStringLiteral(
        " AND NOT EXISTS(SELECT 1 FROM adopted.scrobble_delivery a WHERE a.generation_id='legacy-installation'"
        " AND a.listen_id='legacy:'||d.listen_id AND a.destination_id=d.destination_id)") : QString();
    const bool includePendingMarkOwed = m_bridgedDeliveries && m_hasBridgedPendingOpsTable
        && m_hasBridgedPendingListensTable && m_hasBridgedPendingOpVerifiedCols;
    QString sql = QStringLiteral(
        "SELECT l.id, l.listened_at, l.track_json FROM listens l "
        "JOIN listen_deliveries d ON d.listen_id = l.id "
        "WHERE d.destination_id = ? AND d.sent = 0")
        + bridge + bridgedPendingOpFilter(QStringLiteral("d"));
    if (includePendingMarkOwed) {
        sql += QStringLiteral(
            " UNION "
            "SELECT l.id, l.listened_at, l.track_json FROM adopted.scrobble_bridge_pending_op p "
            "JOIN adopted.scrobble_bridge_pending_listen pl ON pl.op_id = p.op_id "
            "JOIN listens l ON l.id = pl.listen_id "
            "WHERE p.kind = 'mark_owed' AND p.adopted_applied = 1 AND p.destination_id = ?"
            " AND pl.destination_id = p.destination_id"
            " AND NOT EXISTS(SELECT 1 FROM adopted.scrobble_delivery a WHERE a.generation_id='legacy-installation'"
            "  AND a.listen_id='legacy:'||pl.listen_id AND a.destination_id=pl.destination_id)"
            " AND NOT EXISTS(SELECT 1 FROM listen_deliveries d2 WHERE d2.listen_id=pl.listen_id"
            "  AND d2.destination_id=pl.destination_id AND d2.sent=1)"
            " ORDER BY 2, 1 LIMIT ?");
    } else {
        sql += QStringLiteral(" ORDER BY l.listened_at,l.id LIMIT ?");
    }
    if (!query.prepare(sql)) {
        return std::unexpected(query.lastError().text());
    }
    query.addBindValue(destinationId);
    if (includePendingMarkOwed) {
        query.addBindValue(destinationId);
    }
    query.addBindValue(limit);
    if (!query.exec()) {
        return std::unexpected(query.lastError().text());
    }
    while (query.next()) {
        Listen listen;
        listen.id = query.value(0).toLongLong();
        listen.listenedAtSecs = query.value(1).toLongLong();
        listen.track = trackFromJson(QJsonDocument::fromJson(query.value(2).toString().toUtf8()).object());
        result.rows.push_back(listen);
    }
    if (query.lastError().isValid()) {
        return std::unexpected(query.lastError().text());
    }
    return result;
}

QList<ListenHistoryStore::Listen> ListenHistoryStore::unsent(const QString &destinationId, int limit) const
{
    MUZAITEN_ASSERT_NOT_GUI("ListenHistoryStore::unsent");
    if (!m_db.isOpen() || destinationId.isEmpty() || limit <= 0) {
        return {};
    }
    const auto batch = readUnsentBatch(destinationId, limit);
    return batch ? batch->rows : QList<Listen>{};
}

bool ListenHistoryStore::ensureBridgedPendingOpSchema(QSqlDatabase &database, QString *error)
{
    auto recordFailure = [error](const QString &message) {
        if (error) *error = message;
        SqlUtil::ErrorCapture::record(message);
        return false;
    };
    QSqlQuery query(database);
    if (!query.exec(QStringLiteral(
            "SELECT sql FROM sqlite_master WHERE type='table' AND name='scrobble_bridge_pending_op'"))) {
        return recordFailure(query.lastError().text());
    }
    if (!query.next()) {
        if (!query.exec(QStringLiteral(R"(CREATE TABLE IF NOT EXISTS scrobble_bridge_pending_op(
            op_id TEXT PRIMARY KEY,
            kind TEXT NOT NULL CHECK(kind IN('clear_pending','forget_destination','mark_owed')),
            destination_id TEXT NOT NULL,
            cutoff_listen_id INTEGER NOT NULL,
            adopted_applied INTEGER,
            member_count INTEGER,
            member_checksum TEXT) WITHOUT ROWID)"))) {
            return recordFailure(query.lastError().text());
        }
    } else {
        const QString ddl = query.value(0).toString();
        query.finish();
        if (!ddl.contains(QLatin1String("mark_owed"))) {
            if (!query.exec(QStringLiteral("BEGIN IMMEDIATE"))) {
                return recordFailure(query.lastError().text());
            }
            auto rollback = qScopeGuard([&] { QSqlQuery(database).exec(QStringLiteral("ROLLBACK")); });
            if (!query.exec(QStringLiteral(
                    "ALTER TABLE scrobble_bridge_pending_op RENAME TO scrobble_bridge_pending_op_old"))
                || !query.exec(QStringLiteral(R"(CREATE TABLE scrobble_bridge_pending_op(
                    op_id TEXT PRIMARY KEY,
                    kind TEXT NOT NULL CHECK(kind IN('clear_pending','forget_destination','mark_owed')),
                    destination_id TEXT NOT NULL,
                    cutoff_listen_id INTEGER NOT NULL,
                    adopted_applied INTEGER,
                    member_count INTEGER,
                    member_checksum TEXT) WITHOUT ROWID)"))
                || !query.exec(QStringLiteral(
                    "INSERT INTO scrobble_bridge_pending_op(op_id, kind, destination_id, cutoff_listen_id) "
                    "SELECT op_id, kind, destination_id, cutoff_listen_id FROM scrobble_bridge_pending_op_old"))
                || !query.exec(QStringLiteral("DROP TABLE scrobble_bridge_pending_op_old"))
                || !query.exec(QStringLiteral("COMMIT"))) {
                return recordFailure(query.lastError().text());
            }
            rollback.dismiss();
        } else if (!SqlUtil::tableHasColumn(database, QStringLiteral("scrobble_bridge_pending_op"),
                                            QStringLiteral("adopted_applied"))
                   || !SqlUtil::tableHasColumn(database, QStringLiteral("scrobble_bridge_pending_op"),
                                               QStringLiteral("member_count"))
                   || !SqlUtil::tableHasColumn(database, QStringLiteral("scrobble_bridge_pending_op"),
                                               QStringLiteral("member_checksum"))) {
            if (!query.exec(QStringLiteral("BEGIN IMMEDIATE"))) {
                return recordFailure(query.lastError().text());
            }
            auto rollback = qScopeGuard([&] { QSqlQuery(database).exec(QStringLiteral("ROLLBACK")); });
            QString colError;
            if (!SqlUtil::ensureColumn(database, QStringLiteral("scrobble_bridge_pending_op"),
                                       QStringLiteral("adopted_applied"),
                                       QStringLiteral("adopted_applied INTEGER"), &colError)
                || !SqlUtil::ensureColumn(database, QStringLiteral("scrobble_bridge_pending_op"),
                                          QStringLiteral("member_count"),
                                          QStringLiteral("member_count INTEGER"), &colError)
                || !SqlUtil::ensureColumn(database, QStringLiteral("scrobble_bridge_pending_op"),
                                          QStringLiteral("member_checksum"),
                                          QStringLiteral("member_checksum TEXT"), &colError)
                || !query.exec(QStringLiteral("COMMIT"))) {
                return recordFailure(!colError.isEmpty() ? colError : query.lastError().text());
            }
            rollback.dismiss();
        }
    }
    if (!query.exec(QStringLiteral(R"(CREATE TABLE IF NOT EXISTS scrobble_bridge_pending_listen(
        op_id TEXT NOT NULL,
        destination_id TEXT NOT NULL,
        listen_id INTEGER NOT NULL,
        PRIMARY KEY(op_id, destination_id, listen_id)) WITHOUT ROWID)"))) {
        return recordFailure(query.lastError().text());
    }
    return true;
}

bool ListenHistoryStore::ensureMainFullSync()
{
    if (m_readOnly || !m_db.isOpen()) {
        return false;
    }
    if (m_mainSyncFull) {
        return true;
    }
    if (m_inBatch) {
        m_lastError = QStringLiteral("Cannot change history synchronous mode inside an active batch");
        SqlUtil::ErrorCapture::record(m_lastError);
        return false;
    }
    SqlUtil::Query pragma(m_db);
    if (!pragma.exec(QStringLiteral("PRAGMA main.synchronous=FULL"))
        || !pragma.exec(QStringLiteral("PRAGMA main.synchronous"))
        || !pragma.next()
        || pragma.value(0).toInt() != 2) {
        m_lastError = pragma.lastError().isValid()
            ? pragma.lastError().text()
            : QStringLiteral("Could not enable full durability for history WAL");
        SqlUtil::ErrorCapture::record(m_lastError);
        return false;
    }
    m_mainSyncFull = true;
    return true;
}

bool ListenHistoryStore::acquireMainWriteLock()
{
    // A zero-row write against main before any read in the active savepoint
    // acquires only main's WAL write lock through busy_timeout without locking
    // an attached adopted ledger database.
    SqlUtil::Query lock(m_db);
    if (!lock.exec(QStringLiteral("UPDATE main.meta SET value = value WHERE 0"))) {
        m_lastError = lock.lastError().text();
        return false;
    }
    return true;
}

bool ListenHistoryStore::flushMainWalSync()
{
    if (m_readOnly || !m_db.isOpen() || m_inBatch || !ensureMainFullSync()) {
        return false;
    }
    const auto mainLock = m_bridgedDeliveries
        ? SqlUtil::Savepoint::Lock::Deferred : SqlUtil::Savepoint::Lock::Immediate;
    SqlUtil::Savepoint tx(m_db, &m_lastError, mainLock);
    if (!tx.active()) {
        return false;
    }
    if (m_bridgedDeliveries && !acquireMainWriteLock()) {
        return false;
    }
    if (!SqlUtil::writeWalFrame(m_db, &m_lastError)) {
        return false;
    }
    return tx.commit();
}

void ListenHistoryStore::setBridgedDeliveriesPath(const QString &file)
{
    m_bridgedDeliveriesPath = file;
    if (!m_readOnly && !file.isEmpty() && !m_inBatch && m_db.isOpen()) {
        ensureMainFullSync();
    }
}

bool ListenHistoryStore::ensureAdoptedWriteDb()
{
    if (m_readOnly || m_bridgedDeliveriesPath.isEmpty()) {
        m_lastError = QStringLiteral("Legacy delivery ledger path is unavailable");
        SqlUtil::ErrorCapture::record(m_lastError);
        return false;
    }
    if (m_adoptedDb.isValid() && m_adoptedDb.isOpen()) {
        return true;
    }
    const QFileInfo info(m_bridgedDeliveriesPath);
    if (!info.isFile() || !info.isReadable() || !info.isWritable()) {
        m_lastError = QStringLiteral("Could not open the legacy delivery ledger");
        SqlUtil::ErrorCapture::record(m_lastError);
        return false;
    }
    auto fail = [this](const QString &error) {
        m_lastError = error.isEmpty() ? QStringLiteral("Could not open the legacy delivery ledger") : error;
        SqlUtil::ErrorCapture::record(m_lastError);
        if (m_adoptedDb.isValid()) {
            m_adoptedDb.close();
        }
        m_adoptedDb = QSqlDatabase();
        QSqlDatabase::removeDatabase(m_adoptedConnectionName);
        return false;
    };
    m_adoptedDb = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), m_adoptedConnectionName);
    m_adoptedDb.setDatabaseName(m_bridgedDeliveriesPath);
    m_adoptedDb.setConnectOptions(QStringLiteral("QSQLITE_BUSY_TIMEOUT=5000"));
    if (!m_adoptedDb.open()) {
        return fail(m_adoptedDb.lastError().text());
    }
    QString setupError;
    {
        QSqlQuery query(m_adoptedDb);
        if (!query.exec(QStringLiteral("PRAGMA busy_timeout=5000"))
            || !query.exec(QStringLiteral("PRAGMA synchronous=FULL"))) {
            setupError = query.lastError().text();
        } else if (!query.exec(QStringLiteral("PRAGMA journal_mode")) || !query.next()) {
            setupError = query.lastError().text();
        } else if (query.value(0).toString() != QLatin1String("wal")
                   && (!query.exec(QStringLiteral("PRAGMA journal_mode=WAL")) || !query.next()
                       || query.value(0).toString() != QLatin1String("wal"))) {
            setupError = query.lastError().text();
        } else if (!query.exec(QStringLiteral(
                       "SELECT 1 FROM sqlite_master WHERE type='table' AND name='scrobble_delivery'"))
                   || !query.next()) {
            setupError = query.lastError().isValid() ? query.lastError().text()
                                                     : QStringLiteral("Invalid legacy delivery ledger schema");
        } else {
            query.finish();
            if (!ensureBridgedPendingOpSchema(m_adoptedDb, &setupError)) {
                if (setupError.isEmpty()) setupError = QStringLiteral("Could not initialize pending bridge op schema");
            }
        }
    }
    if (!setupError.isEmpty()) {
        return fail(setupError);
    }
    m_hasBridgedPendingOpsTable = true;
    m_hasBridgedPendingListensTable = true;
    m_hasBridgedPendingOpVerifiedCols = true;
    return true;
}

bool ListenHistoryStore::deleteLegacyDeliveriesByIds(const QString &destinationId, const QList<qint64> &ids,
                                                     int *deletedCount)
{
    if (deletedCount) *deletedCount = 0;
    if (ids.isEmpty()) return true;
    constexpr qsizetype kChunkSize = 400;
    for (qsizetype offset = 0; offset < ids.size(); offset += kChunkSize) {
        const qsizetype count = std::min(kChunkSize, ids.size() - offset);
        const QString marks = placeholders(count);
        SqlUtil::Query del(m_db);
        if (!del.prepare(QStringLiteral("DELETE FROM listen_deliveries WHERE destination_id = ? AND sent = 0 AND listen_id IN (%1)")
                             .arg(marks))) {
            m_lastError = del.lastError().text();
            return false;
        }
        del.addBindValue(destinationId);
        for (qsizetype i = 0; i < count; ++i) {
            del.addBindValue(ids.at(offset + i));
        }
        if (!del.exec()) {
            m_lastError = del.lastError().text();
            return false;
        }
        SqlUtil::Query verify(m_db);
        if (!verify.prepare(QStringLiteral(
                "SELECT COUNT(*) FROM listen_deliveries WHERE destination_id = ? AND sent = 0 AND listen_id IN (%1)")
                                .arg(marks))) {
            m_lastError = verify.lastError().text();
            return false;
        }
        verify.addBindValue(destinationId);
        for (qsizetype i = 0; i < count; ++i) {
            verify.addBindValue(ids.at(offset + i));
        }
        if (!verify.exec() || !verify.next()) {
            m_lastError = verify.lastError().text();
            return false;
        }
        if (verify.value(0).toInt() != 0) {
            m_lastError = QStringLiteral("Could not clear pending listen deliveries");
            SqlUtil::ErrorCapture::record(m_lastError);
            return false;
        }
        if (deletedCount) *deletedCount += del.numRowsAffected();
    }
    return true;
}

bool ListenHistoryStore::clearPendingBridgedOps(const QStringList &opIds, bool recordError)
{
    if (opIds.isEmpty()) {
        return true;
    }
    if (!m_adoptedDb.isValid() || !m_adoptedDb.isOpen()) {
        if (recordError) {
            m_lastError = QStringLiteral("Legacy delivery ledger is not open");
            SqlUtil::ErrorCapture::record(m_lastError);
        }
        return false;
    }
    QSqlQuery query(m_adoptedDb);
    auto fail = [&](const QString &error) {
        if (recordError) {
            m_lastError = error.isEmpty() ? QStringLiteral("Could not retire pending bridged operation") : error;
            SqlUtil::ErrorCapture::record(m_lastError);
        }
        return false;
    };
    if (!query.exec(QStringLiteral("BEGIN IMMEDIATE"))) {
        return fail(query.lastError().text());
    }
    auto rollback = qScopeGuard([&] { QSqlQuery(m_adoptedDb).exec(QStringLiteral("ROLLBACK")); });
    QString retireError;
    if (!deletePendingOpsInTx(m_adoptedDb, opIds, &retireError)) {
        return fail(retireError);
    }
    if (!query.exec(QStringLiteral("COMMIT"))) {
        return fail(query.lastError().text());
    }
    rollback.dismiss();
    return true;
}

bool ListenHistoryStore::reconcilePendingBridgedOps(const QStringList &targetDestinations,
                                                    QSet<QString> *isolatedDestinations)
{
    std::unique_ptr<SqlUtil::Savepoint> mainTx;
    return reconcileAndLockBridged(mainTx, /*keepCleanLocks=*/false, targetDestinations, isolatedDestinations);
}

bool ListenHistoryStore::reconcileAndLockBridged(std::unique_ptr<SqlUtil::Savepoint> &mainTx, bool keepCleanLocks,
                                                 const QStringList &targetDestinations,
                                                 QSet<QString> *isolatedDestinations)
{
    mainTx.reset();
    if (isolatedDestinations) isolatedDestinations->clear();
    if (m_readOnly || m_bridgedDeliveriesPath.isEmpty()) {
        return !keepCleanLocks;
    }
    if (!ensureAdoptedWriteDb()) {
        return false;
    }
    if (!m_inBatch && !ensureMainFullSync()) {
        return false;
    }

    QStringList scopedDestinations;
    if (!targetDestinations.isEmpty()) {
        QSet<QString> seen;
        scopedDestinations.reserve(targetDestinations.size());
        for (const QString &dest : targetDestinations) {
            if (!dest.isEmpty() && !seen.contains(dest)) {
                seen.insert(dest);
                scopedDestinations.push_back(dest);
            }
        }
    }

    // Acquire write locks in strict global order (main -> adopted) so bridged
    // mutations and concurrent recovery never invert lock order. Replayed
    // intents commit and FULL-sync main before releasing main and retiring the
    // intent rows on adopted.
    constexpr int kMaxAttempts = 64;
    for (int attempt = 0; attempt < kMaxAttempts; ++attempt) {
        if (!m_inBatch) {
            mainTx = std::make_unique<SqlUtil::Savepoint>(m_db, &m_lastError, SqlUtil::Savepoint::Lock::Deferred);
            if (!mainTx->active() || !acquireMainWriteLock()) {
                mainTx.reset();
                return false;
            }
        } else if (!acquireMainWriteLock()) {
            return false;
        }
        auto releaseMain = qScopeGuard([&mainTx] { mainTx.reset(); });

        QSqlQuery beginTx(m_adoptedDb);
        if (!beginTx.exec(QStringLiteral("BEGIN IMMEDIATE"))) {
            m_lastError = beginTx.lastError().text();
            SqlUtil::ErrorCapture::record(m_lastError);
            return false;
        }
        auto rollbackAdopted = qScopeGuard([this] { QSqlQuery(m_adoptedDb).exec(QStringLiteral("ROLLBACK")); });

        struct PendingOp {
            QString opId;
            QString kind;
            QString destinationId;
            qint64 cutoffListenId = 0;
            bool hasAdoptedApplied = false;
            int adoptedApplied = 0;
            bool hasMemberCount = false;
            qint64 memberCount = 0;
            bool hasMemberChecksum = false;
            QString memberChecksum;
        };
        QList<PendingOp> ops;
        {
            QSqlQuery pending(m_adoptedDb);
            if (scopedDestinations.isEmpty()) {
                if (!pending.exec(QStringLiteral(
                        "SELECT op_id, kind, destination_id, cutoff_listen_id, "
                        "adopted_applied, member_count, member_checksum "
                        "FROM scrobble_bridge_pending_op ORDER BY cutoff_listen_id, op_id"))) {
                    m_lastError = pending.lastError().text();
                    SqlUtil::ErrorCapture::record(m_lastError);
                    return false;
                }
            } else {
                const QString marks = placeholders(scopedDestinations.size());
                if (!pending.prepare(QStringLiteral(
                        "SELECT op_id, kind, destination_id, cutoff_listen_id, "
                        "adopted_applied, member_count, member_checksum "
                        "FROM scrobble_bridge_pending_op WHERE destination_id IN (%1) "
                        "ORDER BY cutoff_listen_id, op_id").arg(marks))) {
                    m_lastError = pending.lastError().text();
                    SqlUtil::ErrorCapture::record(m_lastError);
                    return false;
                }
                for (const QString &dest : scopedDestinations) {
                    pending.addBindValue(dest);
                }
                if (!pending.exec()) {
                    m_lastError = pending.lastError().text();
                    SqlUtil::ErrorCapture::record(m_lastError);
                    return false;
                }
            }
            while (pending.next()) {
                PendingOp op;
                op.opId = pending.value(0).toString();
                op.kind = pending.value(1).toString();
                op.destinationId = pending.value(2).toString();
                op.cutoffListenId = pending.value(3).toLongLong();
                op.hasAdoptedApplied = !pending.value(4).isNull();
                op.adoptedApplied = op.hasAdoptedApplied ? pending.value(4).toInt() : 0;
                op.hasMemberCount = !pending.value(5).isNull();
                op.memberCount = op.hasMemberCount ? pending.value(5).toLongLong() : 0;
                op.hasMemberChecksum = !pending.value(6).isNull();
                op.memberChecksum = op.hasMemberChecksum ? pending.value(6).toString() : QString();
                ops.push_back(std::move(op));
            }
            if (pending.lastError().isValid()) {
                m_lastError = pending.lastError().text();
                SqlUtil::ErrorCapture::record(m_lastError);
                return false;
            }
        }
        if (ops.isEmpty()) {
            if (keepCleanLocks) {
                rollbackAdopted.dismiss();
                releaseMain.dismiss();
            }
            return true;
        }

        if (m_inBatch) {
            if (m_batchHasWrites) {
                m_lastError = QStringLiteral("Pending bridged delivery recovery must finish before further batch writes");
                SqlUtil::ErrorCapture::record(m_lastError);
                return false;
            }
            if (!m_mainSyncFull) {
                m_lastError = QStringLiteral("Cannot flush history WAL under full sync inside an active batch");
                SqlUtil::ErrorCapture::record(m_lastError);
                return false;
            }
        }

        enum class OpOutcome {
            Applied,
            DestinationRejected,
            StorageError,
        };
        const auto applyOp = [&](const PendingOp &op, bool &wroteMain, QString &opError) -> OpOutcome {
            if (op.destinationId.isEmpty()) {
                opError = QStringLiteral("Invalid pending bridged delivery operation");
                return OpOutcome::StorageError;
            }
            if (op.hasAdoptedApplied && op.adoptedApplied != 1) {
                opError = QStringLiteral("Invalid pending bridged delivery operation");
                return OpOutcome::DestinationRejected;
            }
            const bool verifiedAdoptedApplied = op.hasAdoptedApplied && op.adoptedApplied == 1;
            if (op.kind == QLatin1String("forget_destination")) {
                if (op.cutoffListenId < 0 || op.hasMemberCount || op.hasMemberChecksum) {
                    opError = QStringLiteral("Invalid pending forget_destination recovery record");
                    return OpOutcome::DestinationRejected;
                }
                if (!verifiedAdoptedApplied) {
                    // Legacy records without adopted_applied cannot distinguish
                    // an unapplied Phase 1 delete from newer adopted deliveries.
                    // Accept replay only when adopted.scrobble_delivery is already empty.
                    QSqlQuery verifyAdopted(m_adoptedDb);
                    if (!verifyAdopted.prepare(QStringLiteral(
                            "SELECT COUNT(*) FROM scrobble_delivery WHERE destination_id = ?"))) {
                        opError = verifyAdopted.lastError().text();
                        return OpOutcome::StorageError;
                    }
                    verifyAdopted.addBindValue(op.destinationId);
                    if (!verifyAdopted.exec() || !verifyAdopted.next()) {
                        opError = verifyAdopted.lastError().text();
                        return OpOutcome::StorageError;
                    }
                    if (verifyAdopted.value(0).toInt() != 0) {
                        opError = QStringLiteral("Ambiguous legacy forget_destination recovery record");
                        return OpOutcome::DestinationRejected;
                    }
                }
                // Verified intents already deleted and checked adopted.scrobble_delivery
                // atomically during Phase 1; replay finishes only main.listen_deliveries
                // so newer adopted-generation deliveries are never erased.
                if (op.cutoffListenId > 0) {
                    SqlUtil::Query del(m_db);
                    if (!del.prepare(QStringLiteral(
                            "DELETE FROM listen_deliveries WHERE destination_id = ? AND listen_id <= ?"))) {
                        opError = del.lastError().text();
                        return OpOutcome::StorageError;
                    }
                    del.addBindValue(op.destinationId);
                    del.addBindValue(op.cutoffListenId);
                    if (!del.exec()) {
                        opError = del.lastError().text();
                        return OpOutcome::StorageError;
                    }
                    if (del.numRowsAffected() > 0) wroteMain = true;
                    SqlUtil::Query verify(m_db);
                    if (!verify.prepare(QStringLiteral(
                            "SELECT COUNT(*) FROM listen_deliveries WHERE destination_id = ? AND listen_id <= ?"))) {
                        opError = verify.lastError().text();
                        return OpOutcome::StorageError;
                    }
                    verify.addBindValue(op.destinationId);
                    verify.addBindValue(op.cutoffListenId);
                    if (!verify.exec() || !verify.next()) {
                        opError = verify.lastError().text();
                        return OpOutcome::StorageError;
                    }
                    if (verify.value(0).toInt() != 0) {
                        opError = QStringLiteral("Could not forget listen deliveries during recovery");
                        return OpOutcome::StorageError;
                    }
                }
                {
                    SqlUtil::Query delAck(m_db);
                    if (!delAck.prepare(QStringLiteral("DELETE FROM meta WHERE key = ?"))) {
                        opError = delAck.lastError().text();
                        return OpOutcome::StorageError;
                    }
                    delAck.addBindValue(mainPendingAckKey(op.destinationId));
                    if (!delAck.exec()) {
                        opError = delAck.lastError().text();
                        return OpOutcome::StorageError;
                    }
                    if (delAck.numRowsAffected() > 0) wroteMain = true;
                    const auto adoptedEpoch = readAdoptedQueueEpochInTx(m_adoptedDb, op.destinationId);
                    if (!adoptedEpoch) {
                        opError = adoptedEpoch.error();
                        return OpOutcome::StorageError;
                    }
                    const auto mainEpoch = readMainQueueEpochInTx(m_db, op.destinationId);
                    if (!mainEpoch) {
                        opError = mainEpoch.error();
                        return OpOutcome::StorageError;
                    }
                    if (*adoptedEpoch > *mainEpoch) {
                        if (!writeMainQueueEpochInTx(m_db, op.destinationId, *adoptedEpoch, &opError)) {
                            return OpOutcome::StorageError;
                        }
                        wroteMain = true;
                    }
                }
                return OpOutcome::Applied;
            }
            if (op.kind == QLatin1String("clear_pending")) {
                if (op.cutoffListenId < 0 || op.hasMemberCount || op.hasMemberChecksum) {
                    opError = QStringLiteral("Invalid pending clear_pending recovery record");
                    return OpOutcome::DestinationRejected;
                }
                if (!verifiedAdoptedApplied) {
                    // Legacy records without adopted_applied accept replay only when
                    // adopted.scrobble_delivery already has no unsent ready rows.
                    QSqlQuery verifyAdopted(m_adoptedDb);
                    if (!verifyAdopted.prepare(QStringLiteral(
                            "SELECT COUNT(*) FROM scrobble_delivery "
                            "WHERE generation_id='legacy-installation' AND destination_id = ? "
                            "AND sent = 0 AND ready = 1"))) {
                        opError = verifyAdopted.lastError().text();
                        return OpOutcome::StorageError;
                    }
                    verifyAdopted.addBindValue(op.destinationId);
                    if (!verifyAdopted.exec() || !verifyAdopted.next()) {
                        opError = verifyAdopted.lastError().text();
                        return OpOutcome::StorageError;
                    }
                    if (verifyAdopted.value(0).toInt() != 0) {
                        opError = QStringLiteral("Ambiguous legacy clear_pending recovery record");
                        return OpOutcome::DestinationRejected;
                    }
                }
                // Verified intents already cleared and checked adopted.scrobble_delivery
                // atomically during Phase 1; replay finishes only main.listen_deliveries.
                if (op.cutoffListenId > 0) {
                    QSet<qint64> bridgedIds;
                    QSqlQuery bridged(m_adoptedDb);
                    if (!bridged.prepare(QStringLiteral(
                            "SELECT listen_id FROM scrobble_delivery "
                            "WHERE generation_id='legacy-installation' AND destination_id = ?"))) {
                        opError = bridged.lastError().text();
                        return OpOutcome::StorageError;
                    }
                    bridged.addBindValue(op.destinationId);
                    if (!bridged.exec()) {
                        opError = bridged.lastError().text();
                        return OpOutcome::StorageError;
                    }
                    while (bridged.next()) {
                        const QString raw = bridged.value(0).toString();
                        if (raw.startsWith(QLatin1String("legacy:"))) {
                            bool ok = false;
                            const qint64 id = raw.mid(7).toLongLong(&ok);
                            if (ok && id > 0) bridgedIds.insert(id);
                        }
                    }
                    if (bridged.lastError().isValid()) {
                        opError = bridged.lastError().text();
                        return OpOutcome::StorageError;
                    }
                    QList<qint64> nativeToDelete;
                    SqlUtil::Query legacy(m_db);
                    if (!legacy.prepare(QStringLiteral(
                            "SELECT listen_id FROM listen_deliveries "
                            "WHERE destination_id = ? AND sent = 0 AND listen_id <= ?"))) {
                        opError = legacy.lastError().text();
                        return OpOutcome::StorageError;
                    }
                    legacy.addBindValue(op.destinationId);
                    legacy.addBindValue(op.cutoffListenId);
                    if (!legacy.exec()) {
                        opError = legacy.lastError().text();
                        return OpOutcome::StorageError;
                    }
                    while (legacy.next()) {
                        const qint64 id = legacy.value(0).toLongLong();
                        if (!bridgedIds.contains(id)) nativeToDelete.push_back(id);
                    }
                    if (legacy.lastError().isValid()) {
                        opError = legacy.lastError().text();
                        return OpOutcome::StorageError;
                    }
                    if (!nativeToDelete.isEmpty()) {
                        int deleted = 0;
                        if (!deleteLegacyDeliveriesByIds(op.destinationId, nativeToDelete, &deleted)) {
                            opError = m_lastError;
                            return OpOutcome::StorageError;
                        }
                        if (deleted > 0) wroteMain = true;
                    }
                }
                {
                    SqlUtil::Query delAck(m_db);
                    if (!delAck.prepare(QStringLiteral("DELETE FROM meta WHERE key = ?"))) {
                        opError = delAck.lastError().text();
                        return OpOutcome::StorageError;
                    }
                    delAck.addBindValue(mainPendingAckKey(op.destinationId));
                    if (!delAck.exec()) {
                        opError = delAck.lastError().text();
                        return OpOutcome::StorageError;
                    }
                    if (delAck.numRowsAffected() > 0) wroteMain = true;
                    const auto adoptedEpoch = readAdoptedQueueEpochInTx(m_adoptedDb, op.destinationId);
                    if (!adoptedEpoch) {
                        opError = adoptedEpoch.error();
                        return OpOutcome::StorageError;
                    }
                    const auto mainEpoch = readMainQueueEpochInTx(m_db, op.destinationId);
                    if (!mainEpoch) {
                        opError = mainEpoch.error();
                        return OpOutcome::StorageError;
                    }
                    if (*adoptedEpoch > *mainEpoch) {
                        if (!writeMainQueueEpochInTx(m_db, op.destinationId, *adoptedEpoch, &opError)) {
                            return OpOutcome::StorageError;
                        }
                        wroteMain = true;
                    }
                }
                return OpOutcome::Applied;
            }
            if (op.kind == QLatin1String("mark_owed")) {
                QList<qint64> listenIds;
                QSqlQuery listensQuery(m_adoptedDb);
                if (!listensQuery.prepare(QStringLiteral(
                        "SELECT destination_id, listen_id FROM scrobble_bridge_pending_listen "
                        "WHERE op_id = ? ORDER BY destination_id, listen_id"))) {
                    opError = listensQuery.lastError().text();
                    return OpOutcome::StorageError;
                }
                listensQuery.addBindValue(op.opId);
                if (!listensQuery.exec()) {
                    opError = listensQuery.lastError().text();
                    return OpOutcome::StorageError;
                }
                while (listensQuery.next()) {
                    const QString destId = listensQuery.value(0).toString();
                    const qint64 listenId = listensQuery.value(1).toLongLong();
                    if (destId != op.destinationId || listenId <= 0) {
                        opError = QStringLiteral("Invalid pending mark_owed recovery member");
                        return OpOutcome::DestinationRejected;
                    }
                    listenIds.push_back(listenId);
                }
                if (listensQuery.lastError().isValid()) {
                    opError = listensQuery.lastError().text();
                    return OpOutcome::StorageError;
                }
                if (listenIds.isEmpty() || op.cutoffListenId <= 0 || listenIds.last() != op.cutoffListenId) {
                    opError = QStringLiteral("Incomplete pending mark_owed recovery record");
                    return OpOutcome::DestinationRejected;
                }
                if (verifiedAdoptedApplied) {
                    if (!op.hasMemberCount || op.memberCount != listenIds.size()
                        || !op.hasMemberChecksum || op.memberChecksum.isEmpty()
                        || computePendingListenChecksum(listenIds) != op.memberChecksum) {
                        opError = QStringLiteral("Unverifiable pending mark_owed recovery record");
                        return OpOutcome::DestinationRejected;
                    }
                } else {
                    if (op.hasMemberCount || op.hasMemberChecksum) {
                        opError = QStringLiteral("Malformed legacy mark_owed recovery record");
                        return OpOutcome::DestinationRejected;
                    }
                    // Legacy mark_owed records carry no member digest. Accept replay
                    // only when adopted.scrobble_delivery already reflects Phase 1 and
                    // every unsent listen up to cutoff is accounted for in members.
                    const QSet<qint64> memberSet(listenIds.cbegin(), listenIds.cend());
                    QHash<qint64, int> adoptedSentById;
                    QSqlQuery adoptedRows(m_adoptedDb);
                    if (!adoptedRows.prepare(QStringLiteral(
                            "SELECT listen_id, ready, sent FROM scrobble_delivery "
                            "WHERE generation_id='legacy-installation' AND destination_id = ?"))) {
                        opError = adoptedRows.lastError().text();
                        return OpOutcome::StorageError;
                    }
                    adoptedRows.addBindValue(op.destinationId);
                    if (!adoptedRows.exec()) {
                        opError = adoptedRows.lastError().text();
                        return OpOutcome::StorageError;
                    }
                    while (adoptedRows.next()) {
                        const QString raw = adoptedRows.value(0).toString();
                        if (!raw.startsWith(QLatin1String("legacy:"))) continue;
                        bool ok = false;
                        const qint64 id = raw.mid(7).toLongLong(&ok);
                        if (!ok || id <= 0) continue;
                        const int ready = adoptedRows.value(1).toInt();
                        const int sent = adoptedRows.value(2).toInt();
                        adoptedSentById.insert(id, sent);
                        if (memberSet.contains(id) && sent == 0 && ready == 0) {
                            opError = QStringLiteral("Ambiguous legacy mark_owed recovery record");
                            return OpOutcome::DestinationRejected;
                        }
                        if (id <= op.cutoffListenId && sent == 0 && !memberSet.contains(id)) {
                            opError = QStringLiteral("Incomplete legacy mark_owed recovery record");
                            return OpOutcome::DestinationRejected;
                        }
                    }
                    if (adoptedRows.lastError().isValid()) {
                        opError = adoptedRows.lastError().text();
                        return OpOutcome::StorageError;
                    }
                    SqlUtil::Query mainListens(m_db);
                    if (!mainListens.prepare(QStringLiteral(
                            "SELECT l.id, COALESCE(d.sent, 0) FROM listens l "
                            "LEFT JOIN listen_deliveries d "
                            "  ON d.listen_id = l.id AND d.destination_id = ? "
                            "WHERE l.id <= ?"))) {
                        opError = mainListens.lastError().text();
                        return OpOutcome::StorageError;
                    }
                    mainListens.addBindValue(op.destinationId);
                    mainListens.addBindValue(op.cutoffListenId);
                    if (!mainListens.exec()) {
                        opError = mainListens.lastError().text();
                        return OpOutcome::StorageError;
                    }
                    while (mainListens.next()) {
                        const qint64 id = mainListens.value(0).toLongLong();
                        const int mainSent = mainListens.value(1).toInt();
                        const bool alreadySent = adoptedSentById.contains(id)
                            ? (adoptedSentById.value(id) != 0)
                            : (mainSent != 0);
                        if (!alreadySent && !memberSet.contains(id)) {
                            opError = QStringLiteral("Incomplete legacy mark_owed recovery record");
                            return OpOutcome::DestinationRejected;
                        }
                    }
                    if (mainListens.lastError().isValid()) {
                        opError = mainListens.lastError().text();
                        return OpOutcome::StorageError;
                    }
                }
                // Replay never mutates adopted.scrobble_delivery so subsequent
                // adopted-generation clears or settlements remain intact.
                SqlUtil::Query existing(m_db);
                if (!existing.prepare(QStringLiteral(
                        "SELECT 1 FROM listen_deliveries WHERE listen_id = ? AND destination_id = ?"))) {
                    opError = existing.lastError().text();
                    return OpOutcome::StorageError;
                }
                SqlUtil::Query ins(m_db);
                if (!ins.prepare(QStringLiteral(
                        "INSERT OR IGNORE INTO listen_deliveries(listen_id, destination_id, sent) "
                        "SELECT id, ?, 0 FROM listens WHERE id = ?"))) {
                    opError = ins.lastError().text();
                    return OpOutcome::StorageError;
                }
                SqlUtil::Query verify(m_db);
                if (!verify.prepare(QStringLiteral(
                        "SELECT COUNT(*) FROM listens l "
                        "WHERE l.id = ? AND NOT EXISTS("
                        "  SELECT 1 FROM listen_deliveries d "
                        "  WHERE d.listen_id = l.id AND d.destination_id = ? AND d.sent = 0)"))) {
                    opError = verify.lastError().text();
                    return OpOutcome::StorageError;
                }
                for (qint64 listenId : listenIds) {
                    existing.bindValue(0, listenId);
                    existing.bindValue(1, op.destinationId);
                    if (!existing.exec()) {
                        opError = existing.lastError().text();
                        return OpOutcome::StorageError;
                    }
                    const bool alreadyPresent = existing.next();
                    if (!alreadyPresent && existing.lastError().isValid()) {
                        opError = existing.lastError().text();
                        return OpOutcome::StorageError;
                    }
                    existing.finish();
                    if (alreadyPresent) continue;

                    ins.bindValue(0, op.destinationId);
                    ins.bindValue(1, listenId);
                    if (!ins.exec()) {
                        opError = ins.lastError().text();
                        return OpOutcome::StorageError;
                    }
                    if (ins.numRowsAffected() > 0) wroteMain = true;

                    verify.bindValue(0, listenId);
                    verify.bindValue(1, op.destinationId);
                    if (!verify.exec() || !verify.next()) {
                        opError = verify.lastError().text();
                        return OpOutcome::StorageError;
                    }
                    const int missing = verify.value(0).toInt();
                    verify.finish();
                    if (missing != 0) {
                        opError = QStringLiteral("Could not materialize pending owed listen delivery");
                        return OpOutcome::StorageError;
                    }
                }
                return OpOutcome::Applied;
            }
            opError = QStringLiteral("Unsupported pending bridged delivery operation");
            return OpOutcome::DestinationRejected;
        };

        bool mainCommittedWrite = false;
        QStringList completed;
        completed.reserve(ops.size());
        {
            SqlUtil::Savepoint applyTx(m_db, &m_lastError, SqlUtil::Savepoint::Lock::Deferred);
            if (!applyTx.active()) {
                return false;
            }
            if (!isolatedDestinations) {
                for (const PendingOp &op : ops) {
                    QString opError;
                    const OpOutcome outcome = applyOp(op, mainCommittedWrite, opError);
                    if (outcome != OpOutcome::Applied) {
                        m_lastError = opError;
                        SqlUtil::ErrorCapture::record(m_lastError);
                        return false;
                    }
                    completed.push_back(op.opId);
                }
            } else {
                // Group pending operations by destination so an ambiguous or
                // unreconcilable intent blocks only its own destination while
                // unrelated bridged destinations still reconcile and open cleanly.
                QStringList destOrder;
                QHash<QString, QList<const PendingOp *>> opsByDest;
                for (const PendingOp &op : ops) {
                    if (op.destinationId.isEmpty()) {
                        m_lastError = QStringLiteral("Invalid pending bridged delivery operation");
                        SqlUtil::ErrorCapture::record(m_lastError);
                        return false;
                    }
                    if (!opsByDest.contains(op.destinationId)) {
                        destOrder.push_back(op.destinationId);
                    }
                    opsByDest[op.destinationId].push_back(&op);
                }
                for (const QString &destId : destOrder) {
                    SqlUtil::Savepoint destTx(m_db, &m_lastError, SqlUtil::Savepoint::Lock::Deferred);
                    if (!destTx.active()) {
                        return false;
                    }
                    bool destWroteMain = false;
                    bool destRejected = false;
                    QStringList destCompleted;
                    const auto &destOps = opsByDest[destId];
                    destCompleted.reserve(destOps.size());
                    for (const PendingOp *op : destOps) {
                        QString opError;
                        const OpOutcome outcome = applyOp(*op, destWroteMain, opError);
                        if (outcome == OpOutcome::StorageError) {
                            m_lastError = opError;
                            SqlUtil::ErrorCapture::record(m_lastError);
                            return false;
                        }
                        if (outcome == OpOutcome::DestinationRejected) {
                            destRejected = true;
                            break;
                        }
                        destCompleted.push_back(op->opId);
                    }
                    if (destRejected) {
                        if (!destTx.rollback()) {
                            return false;
                        }
                        isolatedDestinations->insert(destId);
                        continue;
                    }
                    if (!destTx.commit()) {
                        return false;
                    }
                    if (destWroteMain) mainCommittedWrite = true;
                    completed.append(destCompleted);
                }
            }

            if (completed.isEmpty()) {
                return applyTx.rollback();
            }

            // Ensure history.sqlite-wal writes and FULL-syncs a frame before
            // retiring any pending intent, even when main rows were already in
            // their target state.
            if (!mainCommittedWrite && !SqlUtil::writeWalFrame(m_db, &m_lastError)) {
                return false;
            }
            if (!applyTx.commit()) {
                return false;
            }
        }

        // Commit and release main while keeping adopted locked so no concurrent
        // writer can observe a retired intent without the FULL-synced main WAL.
        bool suspendedBatch = false;
        if (!m_inBatch) {
            if (!mainTx->commit()) {
                return false;
            }
            mainTx.reset();
            releaseMain.dismiss();
        } else {
            SqlUtil::Query releaseBatch(m_db);
            if (!releaseBatch.exec(QStringLiteral("RELEASE SAVEPOINT muzaiten_history_batch"))) {
                m_lastError = releaseBatch.lastError().text();
                return false;
            }
            m_inBatch = false;
            suspendedBatch = true;
        }

        QString retireError;
        QSqlQuery commitAdopted(m_adoptedDb);
        const bool retired = deletePendingOpsInTx(m_adoptedDb, completed, &retireError)
            && commitAdopted.exec(QStringLiteral("COMMIT"));
        if (retired) {
            rollbackAdopted.dismiss();
        } else {
            QSqlQuery(m_adoptedDb).exec(QStringLiteral("ROLLBACK"));
            rollbackAdopted.dismiss();
            m_lastError = !retireError.isEmpty()
                ? retireError
                : (commitAdopted.lastError().isValid()
                    ? commitAdopted.lastError().text()
                    : QStringLiteral("Could not retire pending bridged operation"));
            SqlUtil::ErrorCapture::record(m_lastError);
        }

        // Release adopted before ever re-acquiring main so lock order stays
        // strictly main -> adopted even on failure.
        if (suspendedBatch) {
            SqlUtil::Query reopen(m_db);
            if (reopen.exec(QStringLiteral("SAVEPOINT muzaiten_history_batch")) && acquireMainWriteLock()) {
                m_inBatch = true;
                m_batchHasWrites = false;
                m_batchDirtiedMain = false;
            } else {
                QSqlQuery(m_db).exec(QStringLiteral("ROLLBACK TO SAVEPOINT muzaiten_history_batch"));
                QSqlQuery(m_db).exec(QStringLiteral("RELEASE SAVEPOINT muzaiten_history_batch"));
                if (m_lastError.isEmpty()) m_lastError = reopen.lastError().text();
                return false;
            }
        }
        if (!retired) {
            return false;
        }
        if (!keepCleanLocks) {
            return true;
        }
    }

    m_lastError = QStringLiteral("Pending bridged delivery operations did not settle");
    SqlUtil::ErrorCapture::record(m_lastError);
    return false;
}

bool ListenHistoryStore::bindBridgedDeliveries(const QString &file, const QString &destinationId,
                                               QSet<QString> *isolatedDestinations)
{
    if (isolatedDestinations) isolatedDestinations->clear();
    if (!isOpen() || file.isEmpty()) {
        m_lastError = QStringLiteral("Legacy delivery ledger path is unavailable");
        return false;
    }
    m_bridgedDeliveriesPath = file;
    if (!m_readOnly && !m_inBatch && !ensureMainFullSync()) {
        return false;
    }
    if (!m_bridgedDeliveries) {
        if (!QFileInfo(file).isFile()) {
            m_lastError = QStringLiteral("Legacy delivery ledger not found");
            return false;
        }
        SqlUtil::Query query(m_db);
        if (!query.prepare(QStringLiteral("ATTACH DATABASE ? AS adopted"))) {
            m_lastError = query.lastError().text();
            return false;
        }
        query.addBindValue(file);
        if (!query.exec()) {
            m_lastError = query.lastError().text();
            return false;
        }
        if (m_readOnly) {
            SqlUtil::Query check(m_db);
            if (check.exec(QStringLiteral(
                    "SELECT 1 FROM adopted.sqlite_master WHERE type='table' AND name='scrobble_bridge_pending_op'"))) {
                m_hasBridgedPendingOpsTable = check.next();
            }
            check.finish();
            if (check.exec(QStringLiteral(
                    "SELECT 1 FROM adopted.sqlite_master WHERE type='table' AND name='scrobble_bridge_pending_listen'"))) {
                m_hasBridgedPendingListensTable = check.next();
            }
            check.finish();
            m_hasBridgedPendingOpVerifiedCols = false;
            if (m_hasBridgedPendingOpsTable
                && check.exec(QStringLiteral("PRAGMA adopted.table_info(scrobble_bridge_pending_op)"))) {
                while (check.next()) {
                    if (check.value(1).toString() == QLatin1String("adopted_applied")) {
                        m_hasBridgedPendingOpVerifiedCols = true;
                        break;
                    }
                }
            }
        } else if (!ensureAdoptedWriteDb()) {
            QSqlQuery(m_db).exec(QStringLiteral("DETACH DATABASE adopted"));
            return false;
        }
        m_bridgedDeliveries = true;
    }
    const QStringList scope = destinationId.isEmpty() ? QStringList{} : QStringList{destinationId};
    if (!m_readOnly && !reconcilePendingBridgedOps(scope, isolatedDestinations)) {
        return false;
    }
    return true;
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
        "SELECT COUNT(*) FROM listen_deliveries d WHERE destination_id = ? AND sent = ?")
        + bridge + bridgedPendingOpFilter(QStringLiteral("d")));
    query.addBindValue(destinationId);
    query.addBindValue(sent ? 1 : 0);
    if (!query.exec() || !query.next()) {
        return 0;
    }
    int native = query.value(0).toInt();
    if (!m_bridgedDeliveries) return native;
    if (!sent && m_hasBridgedPendingOpsTable && m_hasBridgedPendingListensTable
        && m_hasBridgedPendingOpVerifiedCols) {
        SqlUtil::Query pendingOwed(m_db);
        pendingOwed.prepare(QStringLiteral(
            "SELECT COUNT(DISTINCT pl.listen_id) FROM adopted.scrobble_bridge_pending_op p "
            "JOIN adopted.scrobble_bridge_pending_listen pl ON pl.op_id = p.op_id "
            "JOIN listens l ON l.id = pl.listen_id "
            "WHERE p.kind = 'mark_owed' AND p.adopted_applied = 1 AND p.destination_id = ?"
            " AND pl.destination_id = p.destination_id"
            " AND NOT EXISTS(SELECT 1 FROM adopted.scrobble_delivery a WHERE a.generation_id='legacy-installation'"
            "  AND a.listen_id='legacy:'||pl.listen_id AND a.destination_id=pl.destination_id)"
            " AND NOT EXISTS(SELECT 1 FROM listen_deliveries d2 WHERE d2.listen_id=pl.listen_id"
            "  AND d2.destination_id=pl.destination_id)"));
        pendingOwed.addBindValue(destinationId);
        if (pendingOwed.exec() && pendingOwed.next()) {
            native += pendingOwed.value(0).toInt();
        }
    }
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

DeliverySettlement ListenHistoryStore::settleDeliveredImpl(const QString &destinationId, const QList<qint64> &ids,
                                                           bool requireAllPresent, int *settledCount,
                                                           std::optional<ScrobbleQueueEpoch> expectedQueueEpoch)
{
    MUZAITEN_ASSERT_NOT_GUI("ListenHistoryStore::settleDelivered");
    if (settledCount) *settledCount = 0;
    if (!m_db.isOpen() || m_readOnly || destinationId.isEmpty()) {
        return DeliverySettlement::Failed;
    }
    if (ids.isEmpty()) {
        return DeliverySettlement::Settled;
    }
    QList<qint64> uniqueIds;
    QSet<qint64> seen;
    uniqueIds.reserve(ids.size());
    for (qint64 id : ids) {
        if (id <= 0) {
            m_lastError = QStringLiteral("Invalid listen id for delivery acknowledgement");
            SqlUtil::ErrorCapture::record(m_lastError);
            return DeliverySettlement::Failed;
        }
        if (!seen.contains(id)) {
            seen.insert(id);
            uniqueIds.push_back(id);
        }
    }

    std::unique_ptr<SqlUtil::Savepoint> mainTx;
    bool holdingAdoptedLock = false;
    if (!m_bridgedDeliveriesPath.isEmpty()) {
        if (m_inBatch && !m_pendingBatchCleanupOps.isEmpty()) {
            m_lastError = QStringLiteral("Pending bridged delivery recovery must finish before further batch writes");
            SqlUtil::ErrorCapture::record(m_lastError);
            return DeliverySettlement::Failed;
        }
        if (!reconcileAndLockBridged(mainTx, /*keepCleanLocks=*/true, {destinationId})) {
            return DeliverySettlement::Failed;
        }
        holdingAdoptedLock = true;
    }
    auto releaseAdopted = qScopeGuard([this, &holdingAdoptedLock] {
        if (holdingAdoptedLock) {
            QSqlQuery(m_adoptedDb).exec(QStringLiteral("ROLLBACK"));
        }
    });

    const auto txLock = (m_inBatch || holdingAdoptedLock || m_bridgedDeliveries)
        ? SqlUtil::Savepoint::Lock::Deferred : SqlUtil::Savepoint::Lock::Immediate;
    SqlUtil::Savepoint tx(m_db, &m_lastError, txLock);
    if (!tx.active()) {
        return DeliverySettlement::Failed;
    }
    if (expectedQueueEpoch.has_value()) {
        const auto currentEpoch = readMainQueueEpochInTx(m_db, destinationId);
        if (!currentEpoch) {
            m_lastError = currentEpoch.error();
            SqlUtil::ErrorCapture::record(m_lastError);
            return DeliverySettlement::Failed;
        }
        if (*currentEpoch != expectedQueueEpoch->legacyEpoch) {
            return DeliverySettlement::StaleEpoch;
        }
        if (holdingAdoptedLock) {
            const auto currentAdoptedEpoch = readAdoptedQueueEpochInTx(m_adoptedDb, destinationId);
            if (!currentAdoptedEpoch) {
                m_lastError = currentAdoptedEpoch.error();
                SqlUtil::ErrorCapture::record(m_lastError);
                return DeliverySettlement::Failed;
            }
            if (*currentAdoptedEpoch != expectedQueueEpoch->deliveryEpoch) {
                return DeliverySettlement::StaleEpoch;
            }
        }
    }
    int updated = 0;
    int present = 0;
    int remainingUnsent = 0;
    constexpr qsizetype kChunkSize = 400;
    for (qsizetype offset = 0; offset < uniqueIds.size(); offset += kChunkSize) {
        const qsizetype count = std::min(kChunkSize, uniqueIds.size() - offset);
        const QString marks = placeholders(count);
        SqlUtil::Query query(m_db);
        if (!query.prepare(QStringLiteral("UPDATE listen_deliveries SET sent = 1 "
                                          "WHERE destination_id = ? AND sent = 0 AND listen_id IN (%1)")
                               .arg(marks))) {
            m_lastError = query.lastError().text();
            return DeliverySettlement::Failed;
        }
        query.addBindValue(destinationId);
        for (qsizetype i = 0; i < count; ++i) {
            query.addBindValue(uniqueIds.at(offset + i));
        }
        if (!query.exec()) {
            m_lastError = query.lastError().text();
            return DeliverySettlement::Failed;
        }
        updated += query.numRowsAffected();

        SqlUtil::Query verify(m_db);
        if (!verify.prepare(QStringLiteral("SELECT COUNT(*), COALESCE(SUM(CASE WHEN sent = 0 THEN 1 ELSE 0 END), 0) "
                                           "FROM listen_deliveries "
                                           "WHERE destination_id = ? AND listen_id IN (%1)")
                                .arg(marks))) {
            m_lastError = verify.lastError().text();
            return DeliverySettlement::Failed;
        }
        verify.addBindValue(destinationId);
        for (qsizetype i = 0; i < count; ++i) {
            verify.addBindValue(uniqueIds.at(offset + i));
        }
        if (!verify.exec() || !verify.next()) {
            m_lastError = verify.lastError().text();
            return DeliverySettlement::Failed;
        }
        present += verify.value(0).toInt();
        remainingUnsent += verify.value(1).toInt();
    }
    if (remainingUnsent > 0 || (requireAllPresent && present != uniqueIds.size())) {
        m_lastError = QStringLiteral("Could not persist scrobble delivery acknowledgement");
        SqlUtil::ErrorCapture::record(m_lastError);
        return DeliverySettlement::Failed;
    }
    if (!tx.commit()) {
        return DeliverySettlement::Failed;
    }
    if (mainTx && !mainTx->commit()) {
        return DeliverySettlement::Failed;
    }
    mainTx.reset();
    if (m_inBatch) {
        m_batchHasWrites = true;
        if (updated > 0) m_batchDirtiedMain = true;
    }
    if (settledCount) *settledCount = updated;
    return (present == uniqueIds.size() && updated == uniqueIds.size())
        ? DeliverySettlement::Settled
        : DeliverySettlement::ClearedOrAlreadySent;
}

DeliverySettlement ListenHistoryStore::settleDelivered(const QString &destinationId, const QList<qint64> &ids,
                                                       int *settledCount,
                                                       std::optional<ScrobbleQueueEpoch> expectedQueueEpoch)
{
    return settleDeliveredImpl(destinationId, ids, /*requireAllPresent=*/false, settledCount, expectedQueueEpoch);
}

bool ListenHistoryStore::markSent(const QString &destinationId, const QList<qint64> &ids)
{
    return settleDeliveredImpl(destinationId, ids, /*requireAllPresent=*/true, nullptr) != DeliverySettlement::Failed;
}

std::expected<qint64, QString> ListenHistoryStore::queueEpoch(const QString &destinationId) const
{
    MUZAITEN_ASSERT_NOT_GUI("ListenHistoryStore::queueEpoch");
    if (!m_db.isOpen() || destinationId.isEmpty()) {
        return std::unexpected(QStringLiteral("Listen history store is not open"));
    }
    return readMainQueueEpochInTx(const_cast<QSqlDatabase &>(m_db), destinationId);
}

std::expected<std::optional<ScrobblePendingAck>, QString> ListenHistoryStore::loadPendingAck(
    const QString &destinationId) const
{
    MUZAITEN_ASSERT_NOT_GUI("ListenHistoryStore::loadPendingAck");
    if (destinationId.isEmpty()) return std::nullopt;
    const auto raw = tryMetaValue(mainPendingAckKey(destinationId));
    if (!raw) return std::unexpected(raw.error());
    if (!*raw || (*raw)->isEmpty()) return std::nullopt;
    const auto parsed = ScrobbleDeliveryStore::parsePendingAck(**raw);
    if (!parsed) return std::unexpected(parsed.error());
    return *parsed;
}

PendingAckWriteResult ListenHistoryStore::savePendingAck(const QString &destinationId, const ScrobblePendingAck &ack)
{
    MUZAITEN_ASSERT_NOT_GUI("ListenHistoryStore::savePendingAck");
    if (!m_db.isOpen() || m_readOnly || destinationId.isEmpty() || ack.routeDigest.isEmpty()
        || !ack.queueEpoch.isValid() || ack.isEmpty()) {
        m_lastError = QStringLiteral("Invalid scrobble pending acknowledgement");
        return PendingAckWriteResult::Failed;
    }
    if (!ensureMainFullSync()) {
        return PendingAckWriteResult::Failed;
    }
    const auto lock = (m_inBatch || m_bridgedDeliveries)
        ? SqlUtil::Savepoint::Lock::Deferred : SqlUtil::Savepoint::Lock::Immediate;
    SqlUtil::Savepoint tx(m_db, &m_lastError, lock);
    if (!tx.active()) {
        return PendingAckWriteResult::Failed;
    }
    if (m_bridgedDeliveries && !acquireMainWriteLock()) {
        return PendingAckWriteResult::Failed;
    }
    const auto currentEpoch = readMainQueueEpochInTx(m_db, destinationId);
    if (!currentEpoch) {
        m_lastError = currentEpoch.error();
        SqlUtil::ErrorCapture::record(m_lastError);
        return PendingAckWriteResult::Failed;
    }
    if (*currentEpoch != ack.queueEpoch.legacyEpoch) {
        return PendingAckWriteResult::StaleEpoch;
    }
    const QString key = mainPendingAckKey(destinationId);
    const QString serialized = ScrobbleDeliveryStore::serializePendingAck(ack);
    SqlUtil::Query query(m_db);
    if (!query.prepare(QStringLiteral(
            "INSERT INTO meta(key, value) VALUES(?, ?) "
            "ON CONFLICT(key) DO UPDATE SET value = excluded.value"))) {
        m_lastError = query.lastError().text();
        return PendingAckWriteResult::Failed;
    }
    query.addBindValue(key);
    query.addBindValue(serialized);
    if (!query.exec()) {
        m_lastError = query.lastError().text();
        return PendingAckWriteResult::Failed;
    }
    SqlUtil::Query verify(m_db);
    if (!verify.prepare(QStringLiteral("SELECT value FROM meta WHERE key = ?"))) {
        m_lastError = verify.lastError().text();
        return PendingAckWriteResult::Failed;
    }
    verify.addBindValue(key);
    if (!verify.exec() || !verify.next() || verify.value(0).toString() != serialized) {
        m_lastError = verify.lastError().isValid()
            ? verify.lastError().text()
            : QStringLiteral("Could not persist scrobble acknowledgement receipt");
        SqlUtil::ErrorCapture::record(m_lastError);
        return PendingAckWriteResult::Failed;
    }
    verify.finish();
    if (!tx.commit()) {
        return PendingAckWriteResult::Failed;
    }
    if (m_inBatch) {
        m_batchHasWrites = true;
        m_batchDirtiedMain = true;
    }
    return PendingAckWriteResult::Saved;
}

bool ListenHistoryStore::clearPendingAck(const QString &destinationId)
{
    MUZAITEN_ASSERT_NOT_GUI("ListenHistoryStore::clearPendingAck");
    if (destinationId.isEmpty()) return true;
    if (!m_db.isOpen() || m_readOnly) return false;
    if (!ensureMainFullSync()) return false;
    const auto lock = (m_inBatch || m_bridgedDeliveries)
        ? SqlUtil::Savepoint::Lock::Deferred : SqlUtil::Savepoint::Lock::Immediate;
    SqlUtil::Savepoint tx(m_db, &m_lastError, lock);
    if (!tx.active()) return false;
    if (m_bridgedDeliveries && !acquireMainWriteLock()) return false;
    const QString key = mainPendingAckKey(destinationId);
    SqlUtil::Query del(m_db);
    if (!del.prepare(QStringLiteral("DELETE FROM meta WHERE key = ?"))) {
        m_lastError = del.lastError().text();
        return false;
    }
    del.addBindValue(key);
    if (!del.exec()) {
        m_lastError = del.lastError().text();
        return false;
    }
    const bool deletedRow = del.numRowsAffected() > 0;
    SqlUtil::Query verify(m_db);
    if (!verify.prepare(QStringLiteral("SELECT COUNT(*) FROM meta WHERE key = ?"))) {
        m_lastError = verify.lastError().text();
        return false;
    }
    verify.addBindValue(key);
    if (!verify.exec() || !verify.next() || verify.value(0).toInt() != 0) {
        m_lastError = verify.lastError().isValid()
            ? verify.lastError().text()
            : QStringLiteral("Could not clear scrobble acknowledgement receipt");
        return false;
    }
    verify.finish();
    if (!tx.commit()) return false;
    if (m_inBatch) {
        m_batchHasWrites = true;
        if (deletedRow) m_batchDirtiedMain = true;
    }
    return true;
}

int ListenHistoryStore::clearPending(const QString &destinationId)
{
    if (!m_db.isOpen()) {
        return -1;
    }
    if (destinationId.isEmpty()) {
        return 0;
    }
    return clearPending(QStringList{destinationId});
}

int ListenHistoryStore::clearPending(const QStringList &destinationIds)
{
    MUZAITEN_ASSERT_NOT_GUI("ListenHistoryStore::clearPending");
    if (!m_db.isOpen() || m_readOnly) {
        return -1;
    }
    QStringList uniqueDestinations;
    QSet<QString> seen;
    uniqueDestinations.reserve(destinationIds.size());
    for (const QString &destinationId : destinationIds) {
        if (!destinationId.isEmpty() && !seen.contains(destinationId)) {
            seen.insert(destinationId);
            uniqueDestinations.push_back(destinationId);
        }
    }
    if (uniqueDestinations.isEmpty()) {
        return 0;
    }
    // Dropping the obligation, not the listen: local history is permanent and
    // deliveries already completed stay recorded as completed.
    if (m_bridgedDeliveriesPath.isEmpty()) {
        SqlUtil::Savepoint transaction(m_db, &m_lastError);
        if (!transaction.active()) {
            return -1;
        }
        int native = 0;
        for (const QString &destinationId : uniqueDestinations) {
            SqlUtil::Query query(m_db);
            if (!query.prepare(QStringLiteral("DELETE FROM listen_deliveries WHERE destination_id = ? AND sent = 0"))) {
                m_lastError = query.lastError().text();
                return -1;
            }
            query.addBindValue(destinationId);
            if (!query.exec()) {
                m_lastError = query.lastError().text();
                return -1;
            }
            native += query.numRowsAffected();
            SqlUtil::Query verify(m_db);
            if (!verify.prepare(QStringLiteral(
                    "SELECT COUNT(*) FROM listen_deliveries WHERE destination_id = ? AND sent = 0"))) {
                m_lastError = verify.lastError().text();
                return -1;
            }
            verify.addBindValue(destinationId);
            if (!verify.exec() || !verify.next()) {
                m_lastError = verify.lastError().text();
                return -1;
            }
            if (verify.value(0).toInt() != 0) {
                m_lastError = QStringLiteral("Could not clear pending listen deliveries");
                SqlUtil::ErrorCapture::record(m_lastError);
                return -1;
            }
            SqlUtil::Query delAck(m_db);
            if (!delAck.prepare(QStringLiteral("DELETE FROM meta WHERE key = ?"))) {
                m_lastError = delAck.lastError().text();
                return -1;
            }
            delAck.addBindValue(mainPendingAckKey(destinationId));
            if (!delAck.exec()) {
                m_lastError = delAck.lastError().text();
                return -1;
            }
            const auto currentEpoch = readMainQueueEpochInTx(m_db, destinationId);
            if (!currentEpoch) {
                m_lastError = currentEpoch.error();
                SqlUtil::ErrorCapture::record(m_lastError);
                return -1;
            }
            if (!writeMainQueueEpochInTx(m_db, destinationId, *currentEpoch + 1, &m_lastError)) {
                SqlUtil::ErrorCapture::record(m_lastError);
                return -1;
            }
        }
        if (!transaction.commit()) {
            return -1;
        }
        if (m_inBatch) {
            m_batchHasWrites = true;
            m_batchDirtiedMain = true;
        }
        return native;
    }

    // Two-phase WAL-safe transition across the bridged ledger and legacy
    // history under global lock order (main -> adopted): stage main deletions
    // inside a savepoint, commit adopted changes with durable pending-cleanup
    // intents, commit and FULL-sync main, then retire the intents on adopted.
    if (m_inBatch && !m_pendingBatchCleanupOps.isEmpty()) {
        m_lastError = QStringLiteral("Pending bridged delivery recovery must finish before further batch writes");
        SqlUtil::ErrorCapture::record(m_lastError);
        return -1;
    }
    std::unique_ptr<SqlUtil::Savepoint> mainTx;
    if (!reconcileAndLockBridged(mainTx, /*keepCleanLocks=*/true, uniqueDestinations)) {
        return -1;
    }

    struct DestPlan {
        QString destinationId;
        QList<qint64> nativePendingIds;
        qint64 cutoffListenId = 0;
        qint64 nextEpoch = 1;
        QString opId;
    };
    QList<DestPlan> plans;
    plans.reserve(uniqueDestinations.size());
    bool anyNativeDeletes = false;
    QStringList createdOps;
    int bridgedCleared = 0;
    int nativeCleared = 0;

    auto rollbackAdopted = qScopeGuard([this] { QSqlQuery(m_adoptedDb).exec(QStringLiteral("ROLLBACK")); });

    for (const QString &destinationId : uniqueDestinations) {
        DestPlan plan;
        plan.destinationId = destinationId;

        const auto mainEpoch = readMainQueueEpochInTx(m_db, destinationId);
        if (!mainEpoch) {
            m_lastError = mainEpoch.error();
            SqlUtil::ErrorCapture::record(m_lastError);
            return -1;
        }
        const auto adoptedEpoch = readAdoptedQueueEpochInTx(m_adoptedDb, destinationId);
        if (!adoptedEpoch) {
            m_lastError = adoptedEpoch.error();
            SqlUtil::ErrorCapture::record(m_lastError);
            return -1;
        }
        plan.nextEpoch = std::max(*mainEpoch, *adoptedEpoch) + 1;

        QList<qint64> allLegacyPendingIds;
        {
            SqlUtil::Query legacy(m_db);
            if (!legacy.prepare(QStringLiteral(
                    "SELECT listen_id FROM listen_deliveries WHERE destination_id = ? AND sent = 0"))) {
                m_lastError = legacy.lastError().text();
                return -1;
            }
            legacy.addBindValue(destinationId);
            if (!legacy.exec()) {
                m_lastError = legacy.lastError().text();
                return -1;
            }
            while (legacy.next()) {
                allLegacyPendingIds.push_back(legacy.value(0).toLongLong());
            }
            if (legacy.lastError().isValid()) {
                m_lastError = legacy.lastError().text();
                return -1;
            }
        }

        QSet<qint64> bridgedIds;
        {
            QSqlQuery bridged(m_adoptedDb);
            if (!bridged.prepare(QStringLiteral(
                    "SELECT listen_id FROM scrobble_delivery "
                    "WHERE generation_id='legacy-installation' AND destination_id = ?"))) {
                m_lastError = bridged.lastError().text();
                SqlUtil::ErrorCapture::record(m_lastError);
                return -1;
            }
            bridged.addBindValue(destinationId);
            if (!bridged.exec()) {
                m_lastError = bridged.lastError().text();
                SqlUtil::ErrorCapture::record(m_lastError);
                return -1;
            }
            while (bridged.next()) {
                const QString raw = bridged.value(0).toString();
                if (raw.startsWith(QLatin1String("legacy:"))) {
                    bool ok = false;
                    const qint64 id = raw.mid(7).toLongLong(&ok);
                    if (ok && id > 0) bridgedIds.insert(id);
                }
            }
            if (bridged.lastError().isValid()) {
                m_lastError = bridged.lastError().text();
                SqlUtil::ErrorCapture::record(m_lastError);
                return -1;
            }
        }

        for (qint64 id : allLegacyPendingIds) {
            if (!bridgedIds.contains(id)) {
                plan.nativePendingIds.push_back(id);
                if (id > plan.cutoffListenId) plan.cutoffListenId = id;
            }
        }
        if (plan.cutoffListenId > 0) {
            plan.opId = QUuid::createUuid().toString(QUuid::WithoutBraces);
            anyNativeDeletes = true;
        }
        plans.push_back(std::move(plan));
    }

    // Stage main deletes inside a nested savepoint before committing adopted so
    // any main or adopted error leaves both databases untouched.
    SqlUtil::Savepoint mainChanges(m_db, &m_lastError, SqlUtil::Savepoint::Lock::Deferred);
    if (!mainChanges.active()) {
        return -1;
    }
    if (anyNativeDeletes) {
        for (const DestPlan &plan : plans) {
            if (plan.cutoffListenId <= 0) continue;
            int deleted = 0;
            if (!deleteLegacyDeliveriesByIds(plan.destinationId, plan.nativePendingIds, &deleted)) {
                return -1;
            }
            nativeCleared += deleted;
        }
    }
    for (const DestPlan &plan : plans) {
        SqlUtil::Query delAck(m_db);
        if (!delAck.prepare(QStringLiteral("DELETE FROM meta WHERE key = ?"))) {
            m_lastError = delAck.lastError().text();
            return -1;
        }
        delAck.addBindValue(mainPendingAckKey(plan.destinationId));
        if (!delAck.exec()) {
            m_lastError = delAck.lastError().text();
            return -1;
        }
        if (!writeMainQueueEpochInTx(m_db, plan.destinationId, plan.nextEpoch, &m_lastError)) {
            SqlUtil::ErrorCapture::record(m_lastError);
            return -1;
        }
    }

    QSqlQuery adopted(m_adoptedDb);
    for (const DestPlan &plan : plans) {
        if (!adopted.prepare(QStringLiteral(
                "UPDATE scrobble_delivery SET ready=0 WHERE generation_id='legacy-installation'"
                " AND destination_id=? AND sent=0 AND ready=1"))) {
            m_lastError = adopted.lastError().text();
            SqlUtil::ErrorCapture::record(m_lastError);
            return -1;
        }
        adopted.addBindValue(plan.destinationId);
        if (!adopted.exec()) {
            m_lastError = adopted.lastError().text();
            SqlUtil::ErrorCapture::record(m_lastError);
            return -1;
        }
        bridgedCleared += adopted.numRowsAffected();
        if (!adopted.prepare(QStringLiteral(
                "SELECT COUNT(*) FROM scrobble_delivery WHERE generation_id='legacy-installation'"
                " AND destination_id=? AND sent=0 AND ready=1"))) {
            m_lastError = adopted.lastError().text();
            SqlUtil::ErrorCapture::record(m_lastError);
            return -1;
        }
        adopted.addBindValue(plan.destinationId);
        if (!adopted.exec() || !adopted.next()) {
            m_lastError = adopted.lastError().text();
            SqlUtil::ErrorCapture::record(m_lastError);
            return -1;
        }
        if (adopted.value(0).toInt() != 0) {
            m_lastError = QStringLiteral("Could not clear bridged pending listen deliveries");
            SqlUtil::ErrorCapture::record(m_lastError);
            return -1;
        }
        adopted.finish();
        if (!adopted.prepare(QStringLiteral("DELETE FROM scrobble_meta WHERE key=?"))) {
            m_lastError = adopted.lastError().text();
            SqlUtil::ErrorCapture::record(m_lastError);
            return -1;
        }
        adopted.addBindValue(mainPendingAckKey(plan.destinationId));
        if (!adopted.exec()) {
            m_lastError = adopted.lastError().text();
            SqlUtil::ErrorCapture::record(m_lastError);
            return -1;
        }
        adopted.finish();
        if (!writeAdoptedQueueEpochInTx(m_adoptedDb, plan.destinationId, plan.nextEpoch, &m_lastError)) {
            SqlUtil::ErrorCapture::record(m_lastError);
            return -1;
        }
        if (plan.cutoffListenId > 0) {
            if (!insertAndVerifyPendingOp(m_adoptedDb, plan.opId, QStringLiteral("clear_pending"),
                                          plan.destinationId, plan.cutoffListenId,
                                          std::nullopt, std::nullopt, &m_lastError)) {
                SqlUtil::ErrorCapture::record(m_lastError);
                return -1;
            }
            createdOps.push_back(plan.opId);
        }
    }
    if (!adopted.exec(QStringLiteral("COMMIT"))) {
        m_lastError = adopted.lastError().text();
        SqlUtil::ErrorCapture::record(m_lastError);
        return -1;
    }
    rollbackAdopted.dismiss();

    if (!m_inBatch) {
        if (!createdOps.isEmpty() && nativeCleared == 0 && !SqlUtil::writeWalFrame(m_db, &m_lastError)) {
            return -1;
        }
        if (!mainChanges.commit() || !mainTx->commit()) {
            return -1;
        }
        mainTx.reset();
        if (!createdOps.isEmpty()) {
            clearPendingBridgedOps(createdOps, /*recordError=*/false);
        }
    } else {
        if (!mainChanges.commit()) {
            return -1;
        }
        if (!createdOps.isEmpty()) {
            m_batchHasWrites = true;
            if (nativeCleared > 0) m_batchDirtiedMain = true;
            m_pendingBatchCleanupOps.append(createdOps);
        }
    }
    return nativeCleared + bridgedCleared;
}

int ListenHistoryStore::markOwed(const QString &destinationId, const QList<qint64> &ids)
{
    if (!m_db.isOpen() || m_readOnly) {
        return -1;
    }
    if (destinationId.isEmpty() || ids.isEmpty()) {
        return 0;
    }
    return markOwed(QHash<QString, QList<qint64>>{{destinationId, ids}}, nullptr);
}

int ListenHistoryStore::markOwed(const QHash<QString, QList<qint64>> &idsByDestination,
                                 QHash<QString, int> *perDestinationCounts, bool requireAll)
{
    MUZAITEN_ASSERT_NOT_GUI("ListenHistoryStore::markOwed");
    if (perDestinationCounts) perDestinationCounts->clear();
    if (!m_db.isOpen() || m_readOnly) {
        return -1;
    }
    QStringList destinations = idsByDestination.keys();
    destinations.sort();

    struct RequestEntry {
        QString destinationId;
        QList<qint64> uniqueIds;
    };
    QList<RequestEntry> requests;
    for (const QString &destinationId : destinations) {
        if (destinationId.isEmpty()) continue;
        if (perDestinationCounts) perDestinationCounts->insert(destinationId, 0);
        const QList<qint64> &rawIds = idsByDestination.value(destinationId);
        QList<qint64> uniqueIds;
        QSet<qint64> seen;
        uniqueIds.reserve(rawIds.size());
        for (qint64 id : rawIds) {
            if (id > 0 && !seen.contains(id)) {
                seen.insert(id);
                uniqueIds.push_back(id);
            }
        }
        if (!uniqueIds.isEmpty()) {
            requests.push_back({destinationId, std::move(uniqueIds)});
        }
    }
    if (requests.isEmpty()) {
        return 0;
    }

    if (m_bridgedDeliveriesPath.isEmpty()) {
        int enqueued = 0;
        SqlUtil::Savepoint transaction(m_db, &m_lastError);
        if (!transaction.active()) return -1;
        for (const RequestEntry &req : requests) {
            int destAdded = 0;
            for (qint64 id : req.uniqueIds) {
                SqlUtil::Query existing(m_db);
                if (!existing.prepare(QStringLiteral(
                        "SELECT 1 FROM listen_deliveries WHERE listen_id = ? AND destination_id = ?"))) {
                    m_lastError = existing.lastError().text();
                    return -1;
                }
                existing.addBindValue(id);
                existing.addBindValue(req.destinationId);
                if (!existing.exec()) {
                    m_lastError = existing.lastError().text();
                    return -1;
                }
                if (existing.next()) continue;

                SqlUtil::Query query(m_db);
                if (!query.prepare(QStringLiteral(
                        "INSERT OR IGNORE INTO listen_deliveries(listen_id, destination_id, sent) "
                        "SELECT id, ?, 0 FROM listens WHERE id = ?"))) {
                    m_lastError = query.lastError().text();
                    return -1;
                }
                query.addBindValue(req.destinationId);
                query.addBindValue(id);
                if (!query.exec()) {
                    m_lastError = query.lastError().text();
                    return -1;
                }
                SqlUtil::Query verify(m_db);
                if (!verify.prepare(QStringLiteral(
                        "SELECT EXISTS(SELECT 1 FROM listen_deliveries d "
                        "WHERE d.listen_id = l.id AND d.destination_id = ? AND d.sent = 0) "
                        "FROM listens l WHERE l.id = ?"))) {
                    m_lastError = verify.lastError().text();
                    return -1;
                }
                verify.addBindValue(req.destinationId);
                verify.addBindValue(id);
                if (!verify.exec()) {
                    m_lastError = verify.lastError().text();
                    return -1;
                }
                const bool found = verify.next();
                if (verify.lastError().isValid() || (found ? !verify.value(0).toBool() : requireAll)) {
                    m_lastError = QStringLiteral("Could not mark listen owed for delivery");
                    SqlUtil::ErrorCapture::record(m_lastError);
                    return -1;
                }
                destAdded += query.numRowsAffected();
            }
            enqueued += destAdded;
            if (perDestinationCounts) perDestinationCounts->insert(req.destinationId, destAdded);
        }
        if (!transaction.commit()) return -1;
        if (m_inBatch) {
            m_batchHasWrites = true;
            if (enqueued > 0) m_batchDirtiedMain = true;
        }
        return enqueued;
    }

    if (m_inBatch && !m_pendingBatchCleanupOps.isEmpty()) {
        m_lastError = QStringLiteral("Pending bridged delivery recovery must finish before further batch writes");
        SqlUtil::ErrorCapture::record(m_lastError);
        return -1;
    }
    QStringList requestDestinations;
    requestDestinations.reserve(requests.size());
    for (const RequestEntry &req : requests) {
        requestDestinations.push_back(req.destinationId);
    }
    std::unique_ptr<SqlUtil::Savepoint> mainTx;
    if (!reconcileAndLockBridged(mainTx, /*keepCleanLocks=*/true, requestDestinations)) {
        return -1;
    }

    struct DestPlan {
        QString destinationId;
        QList<qint64> nativeToInsert;
        QList<qint64> bridgedToRestore;
        QList<qint64> allMainIds;
        qint64 maxMainListenId = 0;
        QString opId;
    };
    QList<DestPlan> plans;
    bool anyBridged = false;
    bool anyNative = false;
    QHash<QString, int> destCounts;
    QStringList createdOps;
    int bridgedRestored = 0;
    int nativeAdded = 0;
    int mainRowsInserted = 0;

    auto rollbackAdopted = qScopeGuard([this] { QSqlQuery(m_adoptedDb).exec(QStringLiteral("ROLLBACK")); });

    for (const RequestEntry &req : requests) {
        DestPlan plan;
        plan.destinationId = req.destinationId;
        for (qint64 id : req.uniqueIds) {
            SqlUtil::Query exists(m_db);
            if (!exists.prepare(QStringLiteral("SELECT 1 FROM listens WHERE id = ?"))) {
                m_lastError = exists.lastError().text();
                return -1;
            }
            exists.addBindValue(id);
            if (!exists.exec()) {
                m_lastError = exists.lastError().text();
                return -1;
            }
            if (!exists.next()) {
                if (requireAll || exists.lastError().isValid()) {
                    m_lastError = QStringLiteral("Selected listen is unavailable");
                    return -1;
                }
                continue;
            }

            QSqlQuery bridged(m_adoptedDb);
            if (!bridged.prepare(QStringLiteral(
                    "SELECT ready, sent FROM scrobble_delivery "
                    "WHERE generation_id='legacy-installation' AND listen_id = ? AND destination_id = ?"))) {
                m_lastError = bridged.lastError().text();
                SqlUtil::ErrorCapture::record(m_lastError);
                return -1;
            }
            bridged.addBindValue(QStringLiteral("legacy:") + QString::number(id));
            bridged.addBindValue(req.destinationId);
            if (!bridged.exec()) {
                m_lastError = bridged.lastError().text();
                SqlUtil::ErrorCapture::record(m_lastError);
                return -1;
            }
            if (bridged.next()) {
                const int ready = bridged.value(0).toInt();
                const int sent = bridged.value(1).toInt();
                if (sent == 0 && ready == 0) {
                    plan.bridgedToRestore.push_back(id);
                    plan.allMainIds.push_back(id);
                    if (id > plan.maxMainListenId) plan.maxMainListenId = id;
                    anyBridged = true;
                }
            } else {
                if (bridged.lastError().isValid()) {
                    m_lastError = bridged.lastError().text();
                    SqlUtil::ErrorCapture::record(m_lastError);
                    return -1;
                }
                SqlUtil::Query alreadyOwed(m_db);
                if (!alreadyOwed.prepare(QStringLiteral(
                        "SELECT 1 FROM listen_deliveries WHERE listen_id = ? AND destination_id = ?"))) {
                    m_lastError = alreadyOwed.lastError().text();
                    return -1;
                }
                alreadyOwed.addBindValue(id);
                alreadyOwed.addBindValue(req.destinationId);
                if (!alreadyOwed.exec()) {
                    m_lastError = alreadyOwed.lastError().text();
                    return -1;
                }
                if (!alreadyOwed.next()) {
                    if (alreadyOwed.lastError().isValid()) {
                        m_lastError = alreadyOwed.lastError().text();
                        return -1;
                    }
                    plan.nativeToInsert.push_back(id);
                    plan.allMainIds.push_back(id);
                    if (id > plan.maxMainListenId) plan.maxMainListenId = id;
                    anyNative = true;
                }
            }
        }
        if (!plan.bridgedToRestore.isEmpty() || !plan.nativeToInsert.isEmpty()) {
            if (!plan.allMainIds.isEmpty()) {
                std::sort(plan.allMainIds.begin(), plan.allMainIds.end());
                plan.maxMainListenId = plan.allMainIds.last();
                plan.opId = QUuid::createUuid().toString(QUuid::WithoutBraces);
            }
            plans.push_back(std::move(plan));
        }
    }

    if (!anyBridged && !anyNative) {
        return 0;
    }

    // Pure native additions need no adopted-ledger write and commit on main
    // under the strict main -> adopted lock pair.
    if (!anyBridged) {
        SqlUtil::Savepoint mainChanges(m_db, &m_lastError, SqlUtil::Savepoint::Lock::Deferred);
        if (!mainChanges.active()) return -1;
        for (const DestPlan &plan : plans) {
            int destAdded = 0;
            for (qint64 id : plan.nativeToInsert) {
                SqlUtil::Query query(m_db);
                if (!query.prepare(QStringLiteral(
                        "INSERT OR IGNORE INTO listen_deliveries(listen_id, destination_id, sent) VALUES(?, ?, 0)"))) {
                    m_lastError = query.lastError().text();
                    return -1;
                }
                query.addBindValue(id);
                query.addBindValue(plan.destinationId);
                if (!query.exec()) {
                    m_lastError = query.lastError().text();
                    return -1;
                }
                SqlUtil::Query verify(m_db);
                if (!verify.prepare(QStringLiteral(
                        "SELECT COUNT(*) FROM listen_deliveries WHERE listen_id = ? AND destination_id = ? AND sent = 0"))) {
                    m_lastError = verify.lastError().text();
                    return -1;
                }
                verify.addBindValue(id);
                verify.addBindValue(plan.destinationId);
                if (!verify.exec() || !verify.next()) {
                    m_lastError = verify.lastError().text();
                    return -1;
                }
                if (verify.value(0).toInt() != 1) {
                    m_lastError = QStringLiteral("Could not mark listen owed for delivery");
                    SqlUtil::ErrorCapture::record(m_lastError);
                    return -1;
                }
                destAdded += query.numRowsAffected();
            }
            nativeAdded += destAdded;
            if (perDestinationCounts) perDestinationCounts->insert(plan.destinationId, destAdded);
        }
        if (!mainChanges.commit()) return -1;
        if (mainTx && !mainTx->commit()) return -1;
        mainTx.reset();
        if (m_inBatch) {
            m_batchHasWrites = true;
            if (nativeAdded > 0) m_batchDirtiedMain = true;
        }
        return nativeAdded;
    }

    // Stage main listen_deliveries inserts inside a nested savepoint before
    // committing the adopted ledger so any error leaves both databases clean.
    SqlUtil::Savepoint mainChanges(m_db, &m_lastError, SqlUtil::Savepoint::Lock::Deferred);
    if (!mainChanges.active()) return -1;
    for (const DestPlan &plan : plans) {
        for (qint64 id : plan.nativeToInsert) {
            SqlUtil::Query query(m_db);
            if (!query.prepare(QStringLiteral(
                    "INSERT OR IGNORE INTO listen_deliveries(listen_id, destination_id, sent) VALUES(?, ?, 0)"))) {
                m_lastError = query.lastError().text();
                return -1;
            }
            query.addBindValue(id);
            query.addBindValue(plan.destinationId);
            if (!query.exec()) {
                m_lastError = query.lastError().text();
                return -1;
            }
            SqlUtil::Query verify(m_db);
            if (!verify.prepare(QStringLiteral(
                    "SELECT COUNT(*) FROM listen_deliveries WHERE listen_id = ? AND destination_id = ? AND sent = 0"))) {
                m_lastError = verify.lastError().text();
                return -1;
            }
            verify.addBindValue(id);
            verify.addBindValue(plan.destinationId);
            if (!verify.exec() || !verify.next()) {
                m_lastError = verify.lastError().text();
                return -1;
            }
            if (verify.value(0).toInt() != 1) {
                m_lastError = QStringLiteral("Could not mark listen owed for delivery");
                SqlUtil::ErrorCapture::record(m_lastError);
                return -1;
            }
            const int added = query.numRowsAffected();
            nativeAdded += added;
            mainRowsInserted += added;
            destCounts[plan.destinationId] += added;
        }
        for (qint64 id : plan.bridgedToRestore) {
            SqlUtil::Query query(m_db);
            if (!query.prepare(QStringLiteral(
                    "INSERT OR IGNORE INTO listen_deliveries(listen_id, destination_id, sent) VALUES(?, ?, 0)"))) {
                m_lastError = query.lastError().text();
                return -1;
            }
            query.addBindValue(id);
            query.addBindValue(plan.destinationId);
            if (!query.exec()) {
                m_lastError = query.lastError().text();
                return -1;
            }
            SqlUtil::Query verify(m_db);
            if (!verify.prepare(QStringLiteral(
                    "SELECT COUNT(*) FROM listen_deliveries WHERE listen_id = ? AND destination_id = ? AND sent = 0"))) {
                m_lastError = verify.lastError().text();
                return -1;
            }
            verify.addBindValue(id);
            verify.addBindValue(plan.destinationId);
            if (!verify.exec() || !verify.next()) {
                m_lastError = verify.lastError().text();
                return -1;
            }
            if (verify.value(0).toInt() != 1) {
                m_lastError = QStringLiteral("Could not mark listen owed for delivery");
                SqlUtil::ErrorCapture::record(m_lastError);
                return -1;
            }
            mainRowsInserted += query.numRowsAffected();
        }
    }

    // Phase 1: commit adopted ledger updates and durable mark_owed intents for
    // the complete selected set in one atomic adopted-DB transaction.
    QSqlQuery adopted(m_adoptedDb);
    for (const DestPlan &plan : plans) {
        if (!plan.bridgedToRestore.isEmpty()) {
            if (!adopted.prepare(QStringLiteral(
                    "UPDATE scrobble_delivery SET ready = 1 "
                    "WHERE generation_id='legacy-installation' AND listen_id = ? "
                    "AND destination_id = ? AND sent = 0 AND ready = 0"))) {
                m_lastError = adopted.lastError().text();
                SqlUtil::ErrorCapture::record(m_lastError);
                return -1;
            }
            QSqlQuery verifyAdopted(m_adoptedDb);
            if (!verifyAdopted.prepare(QStringLiteral(
                    "SELECT COUNT(*) FROM scrobble_delivery "
                    "WHERE generation_id='legacy-installation' AND listen_id = ? "
                    "AND destination_id = ? AND sent = 0 AND ready = 1"))) {
                m_lastError = verifyAdopted.lastError().text();
                SqlUtil::ErrorCapture::record(m_lastError);
                return -1;
            }
            for (qint64 id : plan.bridgedToRestore) {
                const QString legacyId = QStringLiteral("legacy:") + QString::number(id);
                adopted.bindValue(0, legacyId);
                adopted.bindValue(1, plan.destinationId);
                if (!adopted.exec()) {
                    m_lastError = adopted.lastError().text();
                    SqlUtil::ErrorCapture::record(m_lastError);
                    return -1;
                }
                verifyAdopted.bindValue(0, legacyId);
                verifyAdopted.bindValue(1, plan.destinationId);
                if (!verifyAdopted.exec() || !verifyAdopted.next()) {
                    m_lastError = verifyAdopted.lastError().text();
                    SqlUtil::ErrorCapture::record(m_lastError);
                    return -1;
                }
                const int readyRows = verifyAdopted.value(0).toInt();
                verifyAdopted.finish();
                if (readyRows != 1) {
                    m_lastError = QStringLiteral("Could not restore bridged listen delivery");
                    SqlUtil::ErrorCapture::record(m_lastError);
                    return -1;
                }
                const int restored = adopted.numRowsAffected();
                bridgedRestored += restored;
                destCounts[plan.destinationId] += restored;
            }
        }
        if (!plan.allMainIds.isEmpty()) {
            const QString checksum = computePendingListenChecksum(plan.allMainIds);
            if (!insertAndVerifyPendingOp(m_adoptedDb, plan.opId, QStringLiteral("mark_owed"),
                                          plan.destinationId, plan.maxMainListenId,
                                          static_cast<qint64>(plan.allMainIds.size()),
                                          checksum, &m_lastError)
                || !insertAndVerifyPendingListens(m_adoptedDb, plan.opId, plan.destinationId,
                                                  plan.allMainIds, checksum, &m_lastError)) {
                SqlUtil::ErrorCapture::record(m_lastError);
                return -1;
            }
            createdOps.push_back(plan.opId);
        }
    }
    if (!adopted.exec(QStringLiteral("COMMIT"))) {
        m_lastError = adopted.lastError().text();
        SqlUtil::ErrorCapture::record(m_lastError);
        return -1;
    }
    rollbackAdopted.dismiss();

    // Phase 2: commit main under FULL sync (or merge into the active batch),
    // then retire the pending mark_owed intents after main is durable.
    if (!m_inBatch) {
        if (!createdOps.isEmpty() && mainRowsInserted == 0 && !SqlUtil::writeWalFrame(m_db, &m_lastError)) {
            return -1;
        }
        if (!mainChanges.commit() || !mainTx->commit()) {
            return -1;
        }
        mainTx.reset();
        if (!createdOps.isEmpty()) {
            clearPendingBridgedOps(createdOps, /*recordError=*/false);
        }
    } else {
        if (!mainChanges.commit()) {
            return -1;
        }
        if (!createdOps.isEmpty()) {
            m_batchHasWrites = true;
            if (mainRowsInserted > 0) m_batchDirtiedMain = true;
            m_pendingBatchCleanupOps.append(createdOps);
        }
    }
    if (perDestinationCounts) {
        for (auto it = destCounts.cbegin(); it != destCounts.cend(); ++it) {
            perDestinationCounts->insert(it.key(), it.value());
        }
    }
    return nativeAdded + bridgedRestored;
}

int ListenHistoryStore::forgetDestination(const QString &destinationId)
{
    MUZAITEN_ASSERT_NOT_GUI("ListenHistoryStore::forgetDestination");
    if (!m_db.isOpen() || m_readOnly || destinationId.isEmpty()) {
        return -1;
    }
    if (m_bridgedDeliveriesPath.isEmpty()) {
        SqlUtil::Savepoint transaction(m_db, &m_lastError);
        if (!transaction.active()) {
            return -1;
        }
        SqlUtil::Query query(m_db);
        if (!query.prepare(QStringLiteral("DELETE FROM listen_deliveries WHERE destination_id = ?"))) {
            m_lastError = query.lastError().text();
            return -1;
        }
        query.addBindValue(destinationId);
        if (!query.exec()) {
            m_lastError = query.lastError().text();
            return -1;
        }
        const int removed = query.numRowsAffected();
        SqlUtil::Query verify(m_db);
        if (!verify.prepare(QStringLiteral("SELECT COUNT(*) FROM listen_deliveries WHERE destination_id = ?"))) {
            m_lastError = verify.lastError().text();
            return -1;
        }
        verify.addBindValue(destinationId);
        if (!verify.exec() || !verify.next()) {
            m_lastError = verify.lastError().text();
            return -1;
        }
        if (verify.value(0).toInt() != 0) {
            m_lastError = QStringLiteral("Could not forget listen deliveries");
            SqlUtil::ErrorCapture::record(m_lastError);
            return -1;
        }
        SqlUtil::Query delAck(m_db);
        if (!delAck.prepare(QStringLiteral("DELETE FROM meta WHERE key = ?"))) {
            m_lastError = delAck.lastError().text();
            return -1;
        }
        delAck.addBindValue(mainPendingAckKey(destinationId));
        if (!delAck.exec()) {
            m_lastError = delAck.lastError().text();
            return -1;
        }
        const auto currentEpoch = readMainQueueEpochInTx(m_db, destinationId);
        if (!currentEpoch) {
            m_lastError = currentEpoch.error();
            SqlUtil::ErrorCapture::record(m_lastError);
            return -1;
        }
        if (!writeMainQueueEpochInTx(m_db, destinationId, *currentEpoch + 1, &m_lastError)) {
            SqlUtil::ErrorCapture::record(m_lastError);
            return -1;
        }
        if (!transaction.commit()) {
            return -1;
        }
        if (m_inBatch) {
            m_batchHasWrites = true;
            m_batchDirtiedMain = true;
        }
        return removed;
    }

    if (m_inBatch && !m_pendingBatchCleanupOps.isEmpty()) {
        m_lastError = QStringLiteral("Pending bridged delivery recovery must finish before further batch writes");
        SqlUtil::ErrorCapture::record(m_lastError);
        return -1;
    }
    std::unique_ptr<SqlUtil::Savepoint> mainTx;
    if (!reconcileAndLockBridged(mainTx, /*keepCleanLocks=*/true, {destinationId})) {
        return -1;
    }

    qint64 cutoffListenId = 0;
    const QString opId = QUuid::createUuid().toString(QUuid::WithoutBraces);
    int bridgedRemoved = 0;
    int nativeRemoved = 0;

    auto rollbackAdopted = qScopeGuard([this] { QSqlQuery(m_adoptedDb).exec(QStringLiteral("ROLLBACK")); });

    {
        SqlUtil::Query maxQuery(m_db);
        if (!maxQuery.prepare(QStringLiteral(
                "SELECT COALESCE(MAX(listen_id), 0) FROM listen_deliveries WHERE destination_id = ?"))) {
            m_lastError = maxQuery.lastError().text();
            return -1;
        }
        maxQuery.addBindValue(destinationId);
        if (!maxQuery.exec() || !maxQuery.next()) {
            m_lastError = maxQuery.lastError().text();
            return -1;
        }
        cutoffListenId = maxQuery.value(0).toLongLong();
    }

    const auto mainEpoch = readMainQueueEpochInTx(m_db, destinationId);
    if (!mainEpoch) {
        m_lastError = mainEpoch.error();
        SqlUtil::ErrorCapture::record(m_lastError);
        return -1;
    }
    const auto adoptedEpoch = readAdoptedQueueEpochInTx(m_adoptedDb, destinationId);
    if (!adoptedEpoch) {
        m_lastError = adoptedEpoch.error();
        SqlUtil::ErrorCapture::record(m_lastError);
        return -1;
    }
    const qint64 nextEpoch = std::max(*mainEpoch, *adoptedEpoch) + 1;

    SqlUtil::Savepoint mainChanges(m_db, &m_lastError, SqlUtil::Savepoint::Lock::Deferred);
    if (!mainChanges.active()) {
        return -1;
    }
    if (cutoffListenId > 0) {
        SqlUtil::Query del(m_db);
        if (!del.prepare(QStringLiteral(
                "DELETE FROM listen_deliveries WHERE destination_id = ? AND listen_id <= ?"))) {
            m_lastError = del.lastError().text();
            return -1;
        }
        del.addBindValue(destinationId);
        del.addBindValue(cutoffListenId);
        if (!del.exec()) {
            m_lastError = del.lastError().text();
            return -1;
        }
        nativeRemoved = del.numRowsAffected();
        SqlUtil::Query verify(m_db);
        if (!verify.prepare(QStringLiteral(
                "SELECT COUNT(*) FROM listen_deliveries WHERE destination_id = ? AND listen_id <= ?"))) {
            m_lastError = verify.lastError().text();
            return -1;
        }
        verify.addBindValue(destinationId);
        verify.addBindValue(cutoffListenId);
        if (!verify.exec() || !verify.next()) {
            m_lastError = verify.lastError().text();
            return -1;
        }
        if (verify.value(0).toInt() != 0) {
            m_lastError = QStringLiteral("Could not forget listen deliveries");
            SqlUtil::ErrorCapture::record(m_lastError);
            return -1;
        }
    }
    {
        SqlUtil::Query delAck(m_db);
        if (!delAck.prepare(QStringLiteral("DELETE FROM meta WHERE key = ?"))) {
            m_lastError = delAck.lastError().text();
            return -1;
        }
        delAck.addBindValue(mainPendingAckKey(destinationId));
        if (!delAck.exec()) {
            m_lastError = delAck.lastError().text();
            return -1;
        }
        if (!writeMainQueueEpochInTx(m_db, destinationId, nextEpoch, &m_lastError)) {
            SqlUtil::ErrorCapture::record(m_lastError);
            return -1;
        }
    }

    QSqlQuery adopted(m_adoptedDb);
    if (!adopted.prepare(QStringLiteral("DELETE FROM scrobble_delivery WHERE destination_id = ?"))) {
        m_lastError = adopted.lastError().text();
        SqlUtil::ErrorCapture::record(m_lastError);
        return -1;
    }
    adopted.addBindValue(destinationId);
    if (!adopted.exec()) {
        m_lastError = adopted.lastError().text();
        SqlUtil::ErrorCapture::record(m_lastError);
        return -1;
    }
    bridgedRemoved = adopted.numRowsAffected();
    if (!adopted.prepare(QStringLiteral("SELECT COUNT(*) FROM scrobble_delivery WHERE destination_id = ?"))) {
        m_lastError = adopted.lastError().text();
        SqlUtil::ErrorCapture::record(m_lastError);
        return -1;
    }
    adopted.addBindValue(destinationId);
    if (!adopted.exec() || !adopted.next()) {
        m_lastError = adopted.lastError().text();
        SqlUtil::ErrorCapture::record(m_lastError);
        return -1;
    }
    if (adopted.value(0).toInt() != 0) {
        m_lastError = QStringLiteral("Could not forget bridged listen deliveries");
        SqlUtil::ErrorCapture::record(m_lastError);
        return -1;
    }
    adopted.finish();
    if (!adopted.prepare(QStringLiteral("DELETE FROM scrobble_meta WHERE key = ?"))) {
        m_lastError = adopted.lastError().text();
        SqlUtil::ErrorCapture::record(m_lastError);
        return -1;
    }
    adopted.addBindValue(mainPendingAckKey(destinationId));
    if (!adopted.exec()) {
        m_lastError = adopted.lastError().text();
        SqlUtil::ErrorCapture::record(m_lastError);
        return -1;
    }
    adopted.finish();
    if (!writeAdoptedQueueEpochInTx(m_adoptedDb, destinationId, nextEpoch, &m_lastError)) {
        SqlUtil::ErrorCapture::record(m_lastError);
        return -1;
    }
    if (cutoffListenId > 0) {
        if (!insertAndVerifyPendingOp(m_adoptedDb, opId, QStringLiteral("forget_destination"),
                                      destinationId, cutoffListenId,
                                      std::nullopt, std::nullopt, &m_lastError)) {
            SqlUtil::ErrorCapture::record(m_lastError);
            return -1;
        }
    }
    if (!adopted.exec(QStringLiteral("COMMIT"))) {
        m_lastError = adopted.lastError().text();
        SqlUtil::ErrorCapture::record(m_lastError);
        return -1;
    }
    rollbackAdopted.dismiss();

    if (!m_inBatch) {
        if (cutoffListenId > 0 && nativeRemoved == 0 && !SqlUtil::writeWalFrame(m_db, &m_lastError)) {
            return -1;
        }
        if (!mainChanges.commit() || !mainTx->commit()) {
            return -1;
        }
        mainTx.reset();
        if (cutoffListenId > 0) {
            clearPendingBridgedOps({opId}, /*recordError=*/false);
        }
    } else {
        if (!mainChanges.commit()) {
            return -1;
        }
        if (cutoffListenId > 0) {
            m_batchHasWrites = true;
            if (nativeRemoved > 0) m_batchDirtiedMain = true;
            m_pendingBatchCleanupOps.push_back(opId);
        }
    }
    return bridgedRemoved + nativeRemoved;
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

    // Deliveries for the page just read, chunked below SQLite's parameter limit
    // even when the bridged UNION binds each chunk twice.
    const bool includePendingMarkOwed = m_bridgedDeliveries && m_hasBridgedPendingOpsTable
        && m_hasBridgedPendingListensTable && m_hasBridgedPendingOpVerifiedCols;
    constexpr qsizetype kHistoryDeliveryChunkSize = 200;
    for (qsizetype chunkStart = 0; chunkStart < rows.size(); chunkStart += kHistoryDeliveryChunkSize) {
        const qsizetype count = std::min(kHistoryDeliveryChunkSize, rows.size() - chunkStart);
        SqlUtil::Query deliveries(m_db);
        const QString marks = placeholders(count);
        QString projection;
        if (includePendingMarkOwed) {
            projection = QStringLiteral(
                "SELECT d.listen_id,d.destination_id,COALESCE(a.sent,d.sent) FROM listen_deliveries d "
                "LEFT JOIN adopted.scrobble_delivery a ON a.generation_id='legacy-installation'"
                " AND a.listen_id='legacy:'||d.listen_id AND a.destination_id=d.destination_id"
                " WHERE COALESCE(a.ready,1)=1%1 AND d.listen_id IN (%2)"
                " UNION "
                "SELECT pl.listen_id,pl.destination_id,COALESCE(a.sent,0) "
                "FROM adopted.scrobble_bridge_pending_op p "
                "JOIN adopted.scrobble_bridge_pending_listen pl ON pl.op_id=p.op_id "
                "LEFT JOIN adopted.scrobble_delivery a ON a.generation_id='legacy-installation'"
                " AND a.listen_id='legacy:'||pl.listen_id AND a.destination_id=pl.destination_id"
                " WHERE p.kind='mark_owed' AND p.adopted_applied=1 AND COALESCE(a.ready,1)=1 AND pl.listen_id IN (%2)"
                " AND NOT EXISTS(SELECT 1 FROM listen_deliveries d2"
                "  WHERE d2.listen_id=pl.listen_id AND d2.destination_id=pl.destination_id)"
                " ORDER BY 2")
                .arg(bridgedPendingOpFilter(QStringLiteral("d"), true, QStringLiteral("a")), marks);
        } else if (m_bridgedDeliveries) {
            projection = QStringLiteral(
                "SELECT d.listen_id,d.destination_id,COALESCE(a.sent,d.sent) FROM listen_deliveries d "
                "LEFT JOIN adopted.scrobble_delivery a ON a.generation_id='legacy-installation'"
                " AND a.listen_id='legacy:'||d.listen_id AND a.destination_id=d.destination_id"
                " WHERE COALESCE(a.ready,1)=1%1 AND d.listen_id IN (%2) ORDER BY d.destination_id")
                .arg(bridgedPendingOpFilter(QStringLiteral("d"), true, QStringLiteral("a")), marks);
        } else {
            projection = QStringLiteral("SELECT listen_id,destination_id,sent FROM listen_deliveries WHERE listen_id IN (%1)"
                " ORDER BY destination_id").arg(marks);
        }
        if (!deliveries.prepare(projection)) {
            continue;
        }
        for (qsizetype i = 0; i < count; ++i) {
            deliveries.addBindValue(rows.at(chunkStart + i).id);
        }
        if (includePendingMarkOwed) {
            for (qsizetype i = 0; i < count; ++i) {
                deliveries.addBindValue(rows.at(chunkStart + i).id);
            }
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
    const auto display = event.track.persistedDisplayFields(Track::Destination::Private);
    const bool droppedDuration = event.track.durationMs > 0 && display.durationMs <= 0;
    const qint64 persistedDurationMs = droppedDuration ? 0 : event.durationMs;
    const double persistedCompletion = droppedDuration ? -1.0 : event.completion;
    query.addBindValue(event.playedMs);
    query.addBindValue(persistedDurationMs > 0 ? QVariant(persistedDurationMs) : QVariant(QMetaType(QMetaType::LongLong)));
    // completion < 0 encodes "duration unknown" and is stored as SQL NULL.
    query.addBindValue(persistedCompletion >= 0.0 ? QVariant(persistedCompletion) : QVariant(QMetaType(QMetaType::Double)));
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
    if (m_inBatch) {
        m_batchHasWrites = true;
        m_batchDirtiedMain = true;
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
    const bool ok = query.exec() && query.numRowsAffected() > 0;
    if (ok && m_inBatch) {
        m_batchHasWrites = true;
        m_batchDirtiedMain = true;
    }
    return ok;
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
    const bool ok = query.exec() && query.numRowsAffected() > 0;
    if (ok && m_inBatch) {
        m_batchHasWrites = true;
        m_batchDirtiedMain = true;
    }
    return ok;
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
    const bool ok = query.exec() && query.numRowsAffected() > 0;
    if (ok && m_inBatch) {
        m_batchHasWrites = true;
        m_batchDirtiedMain = true;
    }
    return ok;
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
    const int removedPlays = deleteByPaths(m_db, QStringLiteral("play_events"), QStringLiteral("track_path"),
                                           uniquePaths, &m_lastError);
    if (removedPlays < 0) return 0;
    int removed = removedPlays;
    if (includeImportedListens) {
        const int removedImported = deleteByPaths(m_db, QStringLiteral("imported_listens"),
                                                  QStringLiteral("matched_track_path"), uniquePaths, &m_lastError);
        if (removedImported < 0) return 0;
        removed += removedImported;
    }
    if (!transaction.commit()) return 0;
    if (m_inBatch) {
        m_batchHasWrites = true;
        if (removed > 0) m_batchDirtiedMain = true;
    }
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
    if (m_inBatch) {
        m_batchHasWrites = true;
        if (inserted > 0) m_batchDirtiedMain = true;
    }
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
    const bool ok = query.exec();
    if (ok && m_inBatch) {
        m_batchHasWrites = true;
        m_batchDirtiedMain = true;
    }
    return ok;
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
            "SELECT path, COUNT(*), MAX(listened_at) FROM ("
            " SELECT path, listened_at, artist, title FROM listens WHERE path IS NOT NULL AND path <> ''"
            " UNION SELECT matched_track_path, listened_at, artist, title FROM imported_listens"
            " WHERE matched_track_path IS NOT NULL AND matched_track_path <> ''"
            ") GROUP BY path"))) {
        while (listens.next()) {
            TrackAffinityRow &row = affinities[listens.value(0).toString()];
            row.listenCount += listens.value(1).toInt();
            const qint64 listenedAt = listens.value(2).toLongLong();
            if (listenedAt > row.lastPlayedAtSecs) {
                row.lastPlayedAtSecs = listenedAt;
            }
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
    const auto found = tryMetaValue(key);
    return (found && *found) ? **found : QString{};
}

std::expected<std::optional<QString>, QString> ListenHistoryStore::tryMetaValue(const QString &key) const
{
    MUZAITEN_ASSERT_NOT_GUI("ListenHistoryStore::tryMetaValue");
    if (!m_db.isOpen()) {
        return std::unexpected(QStringLiteral("Listen history store is not open"));
    }
    SqlUtil::Query query(m_db);
    if (!query.prepare(QStringLiteral("SELECT value FROM meta WHERE key = ?"))) {
        return std::unexpected(query.lastError().text());
    }
    query.addBindValue(key);
    if (!query.exec()) {
        return std::unexpected(query.lastError().text());
    }
    if (!query.next()) {
        if (query.lastError().isValid()) return std::unexpected(query.lastError().text());
        return std::nullopt;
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
    if (query.exec()) {
        if (m_inBatch) {
            m_batchHasWrites = true;
            m_batchDirtiedMain = true;
        }
        return true;
    }
    m_lastError = query.lastError().text();
    return false;
}

bool ListenHistoryStore::removeMetaValue(const QString &key)
{
    MUZAITEN_ASSERT_NOT_GUI("ListenHistoryStore::removeMetaValue");
    if (!m_db.isOpen() || m_readOnly) {
        return false;
    }
    SqlUtil::Query query(m_db);
    if (!query.prepare(QStringLiteral("DELETE FROM meta WHERE key = ?"))) {
        m_lastError = query.lastError().text();
        return false;
    }
    query.addBindValue(key);
    if (query.exec()) {
        if (m_inBatch) {
            m_batchHasWrites = true;
            if (query.numRowsAffected() > 0) m_batchDirtiedMain = true;
        }
        return true;
    }
    m_lastError = query.lastError().text();
    return false;
}

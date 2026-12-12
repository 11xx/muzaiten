#include "scrobble/ScrobbleDeliveryStore.h"

#include "db/SqlUtil.h"
#include "musicdata/TypeId.h"

#include <QFile>
#include <QFileInfo>
#include <QHash>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QScopeGuard>
#include <QSet>
#include <QSqlError>
#include <QSqlQuery>
#include <QUuid>

#include <algorithm>
#include <cerrno>
#include <fcntl.h>
#include <unistd.h>

namespace {

const QString sessionListenPrefix = QStringLiteral("session-listen/");
const QString pendingAckPrefix = QStringLiteral("pending-ack/");
const QString queueEpochPrefix = QStringLiteral("queue-epoch/");

QString pendingAckKey(const QString &destination)
{
    return pendingAckPrefix + destination;
}

QString queueEpochKey(const QString &destination)
{
    return queueEpochPrefix + destination;
}

QString serializePendingAckImpl(const ScrobblePendingAck &ack)
{
    QJsonArray accepted;
    for (const QString &id : ack.acceptedIds) accepted.append(id);
    QJsonArray skipped;
    for (const QString &id : ack.skippedIds) skipped.append(id);
    QJsonObject object;
    object.insert(QStringLiteral("v"), 2);
    object.insert(QStringLiteral("route"), ack.routeDigest);
    object.insert(QStringLiteral("deliveryEpoch"), ack.queueEpoch.deliveryEpoch);
    object.insert(QStringLiteral("legacyEpoch"), ack.queueEpoch.legacyEpoch);
    object.insert(QStringLiteral("accepted"), accepted);
    object.insert(QStringLiteral("skipped"), skipped);
    object.insert(QStringLiteral("settledAccepted"), ack.settledAcceptedCount);
    object.insert(QStringLiteral("settledSkipped"), ack.settledSkippedCount);
    return QString::fromUtf8(QJsonDocument(object).toJson(QJsonDocument::Compact));
}

std::expected<ScrobblePendingAck, QString> parsePendingAckImpl(const QString &raw)
{
    QJsonParseError parseError;
    const QJsonDocument doc = QJsonDocument::fromJson(raw.toUtf8(), &parseError);
    if (parseError.error != QJsonParseError::NoError || !doc.isObject()) {
        return std::unexpected(QStringLiteral("Invalid persisted scrobble acknowledgement"));
    }
    const QJsonObject obj = doc.object();
    const int version = obj.value(QStringLiteral("v")).toInt();
    if (version != 2) {
        return std::unexpected(QStringLiteral("Unsupported persisted scrobble acknowledgement version"));
    }
    const QString route = obj.value(QStringLiteral("route")).toString();
    const QJsonValue deliveryEpochVal = obj.value(QStringLiteral("deliveryEpoch"));
    const QJsonValue legacyEpochVal = obj.value(QStringLiteral("legacyEpoch"));
    const QJsonValue acceptedVal = obj.value(QStringLiteral("accepted"));
    const QJsonValue skippedVal = obj.value(QStringLiteral("skipped"));
    const QJsonValue settledAcceptedVal = obj.value(QStringLiteral("settledAccepted"));
    const QJsonValue settledSkippedVal = obj.value(QStringLiteral("settledSkipped"));
    if (route.isEmpty() || !deliveryEpochVal.isDouble() || !legacyEpochVal.isDouble()
        || !acceptedVal.isArray() || !skippedVal.isArray()
        || !settledAcceptedVal.isDouble() || !settledSkippedVal.isDouble()) {
        return std::unexpected(QStringLiteral("Malformed persisted scrobble acknowledgement"));
    }
    const qint64 deliveryEpoch = deliveryEpochVal.toInteger(-1);
    const qint64 legacyEpoch = legacyEpochVal.toInteger(-1);
    const int settledAccepted = settledAcceptedVal.toInt(-1);
    const int settledSkipped = settledSkippedVal.toInt(-1);
    if (deliveryEpoch < 0 || legacyEpoch < 0 || settledAccepted < 0 || settledSkipped < 0) {
        return std::unexpected(QStringLiteral("Malformed persisted scrobble acknowledgement counts"));
    }
    auto parseIds = [](const QJsonArray &array, QStringList &out) -> bool {
        out.reserve(array.size());
        for (const QJsonValue &entry : array) {
            if (!entry.isString()) return false;
            const QString id = entry.toString();
            if (id.isEmpty()) return false;
            out.push_back(id);
        }
        return true;
    };
    ScrobblePendingAck ack;
    ack.routeDigest = route;
    ack.queueEpoch = {deliveryEpoch, legacyEpoch};
    ack.settledAcceptedCount = settledAccepted;
    ack.settledSkippedCount = settledSkipped;
    if (!parseIds(acceptedVal.toArray(), ack.acceptedIds)
        || !parseIds(skippedVal.toArray(), ack.skippedIds)) {
        return std::unexpected(QStringLiteral("Malformed persisted scrobble acknowledgement ids"));
    }
    return ack;
}

QByteArray submissionSnapshot(const Track &track)
{
    const auto display = track.persistedDisplayFields(Track::Destination::Private);
    Track clean;
    clean.title = display.title;
    clean.artistName = display.artistName;
    clean.albumTitle = display.albumTitle;
    clean.albumArtistName = display.albumArtistName;
    clean.durationMs = display.durationMs;
    clean.trackNumber = track.trackNumber;
    clean.musicBrainz = track.musicBrainz;
    return QJsonDocument(ListenHistoryStore::trackSnapshot(clean)).toJson(QJsonDocument::Compact);
}

struct SharedDeliveryConnection {
    QString connectionName;
    QSqlDatabase db;
    int refCount = 0;
};

QHash<QString, SharedDeliveryConnection> &threadDeliveryPool()
{
    thread_local QHash<QString, SharedDeliveryConnection> pool;
    return pool;
}

QString canonicalDeliveryKey(const QString &path)
{
    const QFileInfo info(path);
    const QString canonical = info.canonicalFilePath();
    return canonical.isEmpty() ? info.absoluteFilePath() : canonical;
}

}

ScrobbleDeliveryStore::ScrobbleDeliveryStore(const ScrobbleDeliveryPath &path)
    : m_connection(QStringLiteral("scrobble-delivery-%1").arg(reinterpret_cast<quintptr>(this))),
      m_generation(path.generation), m_sessionListenRun(QUuid::createUuid().toString(QUuid::WithoutBraces)),
      m_legacyBridge(path.legacyBridge)
{
    if (path.isEmpty() || m_generation.isEmpty()) return;
    // Set the file mode before SQLite opens it and derives its sidecar modes.
    const auto native = QFile::encodeName(path.file.path());
    const int created = ::open(native.constData(), O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (created >= 0) ::close(created);
    else if (errno != EEXIST) {
        m_error = QStringLiteral("Cannot create private scrobble delivery store");
        return;
    }
    const QString key = canonicalDeliveryKey(path.file.path());
    auto &pool = threadDeliveryPool();
    if (const auto existing = pool.find(key); existing != pool.end() && existing->db.isOpen()) {
        m_poolKey = key;
        m_connection = existing->connectionName;
        m_db = existing->db;
        ++existing->refCount;
        m_ready = true;
        return;
    }
    m_db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), m_connection);
    m_db.setDatabaseName(path.file.path());
    m_db.setConnectOptions(QStringLiteral("QSQLITE_BUSY_TIMEOUT=5000"));
    if (!m_db.open()) {
        m_error = m_db.lastError().text();
        return;
    }
    QSqlQuery query(m_db);
    (void)query.exec(QStringLiteral("PRAGMA cache_size=-1024"));
    (void)query.exec(QStringLiteral("PRAGMA mmap_size=0"));
    const bool walReady = execute(query, QStringLiteral("PRAGMA journal_mode=WAL")) && query.next()
        && query.value(0).toString() == QStringLiteral("wal")
        && execute(query, QStringLiteral("PRAGMA synchronous=FULL"));
    if (walReady && execute(query, QStringLiteral("BEGIN IMMEDIATE"))) {
        auto rollback = qScopeGuard([&] { QSqlQuery(m_db).exec(QStringLiteral("ROLLBACK")); });
        const bool schemaReady = execute(query, QStringLiteral(R"(CREATE TABLE IF NOT EXISTS scrobble_delivery(
                generation_id TEXT NOT NULL, listen_id TEXT NOT NULL, destination_id TEXT NOT NULL,
                listened_at INTEGER NOT NULL, track BLOB NOT NULL,
                ready INTEGER NOT NULL CHECK(ready IN(0,1)), sent INTEGER NOT NULL DEFAULT 0 CHECK(sent IN(0,1)),
                PRIMARY KEY(generation_id,listen_id,destination_id)) WITHOUT ROWID)"))
            && execute(query, QStringLiteral(R"(CREATE INDEX IF NOT EXISTS scrobble_pending
                ON scrobble_delivery(generation_id,destination_id,ready,sent,listened_at,listen_id))"))
            && execute(query, QStringLiteral(R"(CREATE TABLE IF NOT EXISTS scrobble_meta(
                generation_id TEXT NOT NULL, key TEXT NOT NULL, value TEXT NOT NULL,
                PRIMARY KEY(generation_id,key)) WITHOUT ROWID)"))
            && execute(query, QStringLiteral("COMMIT"));
        if (schemaReady) {
            rollback.dismiss();
            m_ready = ListenHistoryStore::ensureBridgedPendingOpSchema(m_db, &m_error);
        }
    }
    if (!m_ready && m_error.isEmpty()) m_error = QStringLiteral("Cannot enable scrobble delivery WAL mode");
    if (m_ready) {
        m_poolKey = key;
        pool.insert(key, SharedDeliveryConnection{m_connection, m_db, 1});
    }
}

ScrobbleDeliveryStore::~ScrobbleDeliveryStore()
{
    if (!m_db.isValid()) return;
    if (!m_poolKey.isEmpty()) {
        auto &pool = threadDeliveryPool();
        const auto it = pool.find(m_poolKey);
        m_db = {};
        if (it != pool.end()) {
            if (--it->refCount > 0) return;
            const QString conn = it->connectionName;
            it->db.close();
            it->db = {};
            pool.erase(it);
            QSqlDatabase::removeDatabase(conn);
            return;
        }
    }
    m_db.close();
    m_db = {};
    QSqlDatabase::removeDatabase(m_connection);
}

void ScrobbleDeliveryStore::releaseCacheMemory()
{
    if (m_ready && m_db.isOpen()) {
        QSqlQuery(m_db).exec(QStringLiteral("PRAGMA shrink_memory"));
    }
}

bool ScrobbleDeliveryStore::execute(QSqlQuery &query, const QString &sql, const QVariantList &values) const
{
    if (query.prepare(sql)) {
        for (const auto &value : values) query.addBindValue(value);
        if (query.exec()) return true;
    }
    m_error = query.lastError().text();
    SqlUtil::ErrorCapture::record(m_error);
    return false;
}

bool ScrobbleDeliveryStore::beginBatch()
{
    QSqlQuery query(m_db);
    return execute(query, QStringLiteral("BEGIN IMMEDIATE"));
}

bool ScrobbleDeliveryStore::commitBatch()
{
    QSqlQuery query(m_db);
    return execute(query, QStringLiteral("COMMIT"));
}

void ScrobbleDeliveryStore::rollbackBatch()
{
    QSqlQuery(m_db).exec(QStringLiteral("ROLLBACK"));
}

int ScrobbleDeliveryStore::oweSelected(const QList<Listen> &listens, const QStringList &destinations,
                                        QHash<QString, int> &added)
{
    added.clear();
    SqlUtil::Savepoint transaction(m_db, &m_error, SqlUtil::Savepoint::Lock::Immediate);
    if (!transaction.active()) return -1;
    QHash<QString, int> counts;
    int total = 0;
    for (const auto &listen : listens) {
        // Include staged rows. Only genuinely absent pairs may contribute to the committed count.
        QSqlQuery query(m_db);
        if (!execute(query, QStringLiteral("SELECT destination_id FROM scrobble_delivery "
                "WHERE generation_id=? AND listen_id=?"), {m_generation, listen.id})) return -1;
        QSet<QString> existing;
        while (query.next()) existing.insert(query.value(0).toString());
        if (query.lastError().isValid()) {
            m_error = query.lastError().text();
            return -1;
        }
        QStringList missing;
        for (const auto &destination : destinations)
            if (!existing.contains(destination)) missing.append(destination);
        const int inserted = owe(listen, missing);
        if (inserted < 0) return -1;
        if (inserted != missing.size()) {
            m_error = QStringLiteral("Could not queue the selected listen");
            return -1;
        }
        for (const auto &destination : missing) ++counts[destination];
        total += inserted;
    }
    if (!transaction.commit()) return -1;
    added = std::move(counts);
    return total;
}

int ScrobbleDeliveryStore::owe(const Listen &listen, const QStringList &destinations, bool ready)
{
    if (destinations.isEmpty()) return 0;
    try {
        if (muzaiten::musicdata::TypeId::parse(listen.id.toStdString()).prefix != "listen") return -1;
    } catch (const std::exception &) {
        return -1;
    }
    SqlUtil::Savepoint transaction(m_db, &m_error, SqlUtil::Savepoint::Lock::Deferred);
    if (!transaction.active()) return -1;
    QSqlQuery query(m_db);
    const auto snapshot = submissionSnapshot(listen.track);
    int inserted = 0;
    for (const auto &destination : destinations) {
        if (!execute(query, QStringLiteral(R"(INSERT INTO scrobble_delivery
            (generation_id,listen_id,destination_id,listened_at,track,ready) VALUES(?,?,?,?,?,?)
            ON CONFLICT(generation_id,listen_id,destination_id) DO NOTHING)"),
            {m_generation, listen.id, destination, listen.listenedAtSecs, snapshot, ready})) return -1;
        inserted += query.numRowsAffected();
    }
    return transaction.commit() ? inserted : -1;
}

bool ScrobbleDeliveryStore::seedLegacy(qint64 id, qint64 listenedAt, const Track &track,
    const QString &destination, bool sent)
{
    if (!m_ready || m_generation != legacyGeneration || id <= 0 || destination.isEmpty()) return false;
    QSqlQuery query(m_db);
    return execute(query, QStringLiteral(R"(INSERT INTO scrobble_delivery
        (generation_id,listen_id,destination_id,listened_at,track,ready,sent) VALUES(?,?,?,?,?,1,?)
        ON CONFLICT(generation_id,listen_id,destination_id) DO NOTHING)"),
        {m_generation, QStringLiteral("legacy:") + QString::number(id), destination,
            listenedAt, submissionSnapshot(track), sent});
}

bool ScrobbleDeliveryStore::accept(const QString &listenId)
{
    QSqlQuery query(m_db);
    return execute(query, QStringLiteral("UPDATE scrobble_delivery SET ready=1 WHERE generation_id=? AND listen_id=?"),
        {m_generation, listenId});
}

bool ScrobbleDeliveryStore::discard(const QString &listenId)
{
    return erase(QStringLiteral("listen_id=? AND ready=0"), listenId) >= 0;
}

QStringList ScrobbleDeliveryStore::staged(int limit) const
{
    QSqlQuery query(m_db);
    QStringList ids;
    if (execute(query, QStringLiteral(R"(SELECT DISTINCT listen_id FROM scrobble_delivery
        WHERE generation_id=? AND ready=0 ORDER BY listen_id LIMIT ?)"), {m_generation, limit}))
        while (query.next()) ids.append(query.value(0).toString());
    return ids;
}

bool ScrobbleDeliveryStore::stageSessionListen(const SessionListen &row)
{
    const QJsonObject value{{QStringLiteral("extension"), row.extension}, {QStringLiteral("session"), row.session},
        {QStringLiteral("recording"), row.recording}, {QStringLiteral("occurrence"), row.occurrence},
        {QStringLiteral("connection"), row.connection}, {QStringLiteral("run"), m_sessionListenRun}};
    return setMetaValue(sessionListenPrefix + row.listen, QString::fromUtf8(QJsonDocument(value).toJson(QJsonDocument::Compact)));
}

std::expected<std::optional<ScrobbleDeliveryStore::SessionListen>, QString> ScrobbleDeliveryStore::nextSessionListen() const
{
    QSqlQuery query(m_db);
    query.setForwardOnly(true);
    if (!execute(query, QStringLiteral(R"(SELECT key,value FROM scrobble_meta
        WHERE generation_id=? AND key>=? AND key<? ORDER BY key)"),
        {m_generation, sessionListenPrefix, QStringLiteral("session-listen0")})) return std::unexpected(m_error);
    while (query.next()) {
        const auto body = QJsonDocument::fromJson(query.value(1).toByteArray()).object();
        if (body.value(QStringLiteral("run")).toString() == m_sessionListenRun) continue;
        SessionListen row{query.value(0).toString().sliced(sessionListenPrefix.size()),
            body.value(QStringLiteral("extension")).toString(), body.value(QStringLiteral("session")).toString(),
            body.value(QStringLiteral("recording")).toString(), body.value(QStringLiteral("occurrence")).toString(),
            body.value(QStringLiteral("connection")).toString()};
        if (row.listen.isEmpty() || row.extension.isEmpty() || row.session.isEmpty())
            return std::unexpected(QStringLiteral("Invalid staged session and listen association"));
        return row;
    }
    if (query.lastError().isValid()) return std::unexpected(query.lastError().text());
    return std::nullopt;
}

bool ScrobbleDeliveryStore::retireSessionListen(const QString &listen)
{
    QSqlQuery query(m_db);
    return execute(query, QStringLiteral("DELETE FROM scrobble_meta WHERE generation_id=? AND key=?"),
        {m_generation, sessionListenPrefix + listen});
}

std::expected<ScrobbleDeliveryStore::UnsentBatch, QString> ScrobbleDeliveryStore::readUnsentBatch(
    const QString &destination, int limit) const
{
    if (!m_ready || destination.isEmpty()) {
        return std::unexpected(QStringLiteral("Scrobble delivery store is not open"));
    }
    UnsentBatch batch;
    QSqlQuery begin(m_db);
    if (!execute(begin, QStringLiteral("BEGIN DEFERRED"))) {
        return std::unexpected(m_error);
    }
    auto endTx = qScopeGuard([this] { QSqlQuery(m_db).exec(QStringLiteral("ROLLBACK")); });

    const auto epoch = readQueueEpochInTx(epochGeneration(), destination);
    if (!epoch) {
        return std::unexpected(epoch.error());
    }
    batch.deliveryEpoch = *epoch;
    if (limit <= 0) {
        return batch;
    }

    QSqlQuery query(m_db);
    // Legacy bridged rows belonging to a destination with an unverified
    // pending bridge operation remain withheld until destination reconciliation.
    const QString sql = m_generation == legacyGeneration
        ? QStringLiteral(R"(SELECT listen_id,listened_at,track FROM scrobble_delivery
            WHERE generation_id=? AND destination_id=? AND ready=1 AND sent=0
              AND NOT EXISTS(SELECT 1 FROM scrobble_bridge_pending_op p
                             WHERE p.destination_id=scrobble_delivery.destination_id
                               AND COALESCE(p.adopted_applied,0)!=1)
            ORDER BY listened_at,listen_id LIMIT ?)")
        : QStringLiteral(R"(SELECT listen_id,listened_at,track FROM scrobble_delivery
            WHERE generation_id=? AND destination_id=? AND ready=1 AND sent=0
            ORDER BY listened_at,listen_id LIMIT ?)");
    if (!execute(query, sql, {m_generation, destination, limit})) {
        return std::unexpected(m_error);
    }
    while (query.next()) {
        batch.rows.append({query.value(0).toString(), query.value(1).toLongLong(),
            ListenHistoryStore::trackFromSnapshot(QJsonDocument::fromJson(query.value(2).toByteArray()).object())});
    }
    if (query.lastError().isValid()) {
        return std::unexpected(query.lastError().text());
    }
    return batch;
}

QList<ScrobbleDeliveryStore::Listen> ScrobbleDeliveryStore::unsent(const QString &destination, int limit) const
{
    if (!m_ready || destination.isEmpty() || limit <= 0) return {};
    const auto batch = readUnsentBatch(destination, limit);
    return batch ? batch->rows : QList<Listen>{};
}

QString ScrobbleDeliveryStore::serializePendingAck(const ScrobblePendingAck &ack)
{
    return serializePendingAckImpl(ack);
}

std::expected<ScrobblePendingAck, QString> ScrobbleDeliveryStore::parsePendingAck(const QString &raw)
{
    return parsePendingAckImpl(raw);
}

std::expected<qint64, QString> ScrobbleDeliveryStore::readQueueEpochInTx(const QString &generation,
                                                                         const QString &destination) const
{
    if (!m_ready || generation.isEmpty() || destination.isEmpty()) {
        return std::unexpected(QStringLiteral("Scrobble delivery store is not open"));
    }
    QSqlQuery query(m_db);
    if (!execute(query, QStringLiteral("SELECT value FROM scrobble_meta WHERE generation_id=? AND key=?"),
            {generation, queueEpochKey(destination)})) {
        return std::unexpected(m_error);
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

std::expected<qint64, QString> ScrobbleDeliveryStore::queueEpoch(const QString &destination) const
{
    return readQueueEpochInTx(epochGeneration(), destination);
}

std::expected<std::optional<ScrobblePendingAck>, QString> ScrobbleDeliveryStore::loadPendingAck(
    const QString &destination) const
{
    if (!m_ready || destination.isEmpty()) {
        return std::unexpected(QStringLiteral("Scrobble delivery store is not open"));
    }
    QSqlQuery query(m_db);
    if (!execute(query, QStringLiteral("SELECT value FROM scrobble_meta WHERE generation_id=? AND key=?"),
            {epochGeneration(), pendingAckKey(destination)})) {
        return std::unexpected(m_error);
    }
    if (!query.next()) {
        if (query.lastError().isValid()) return std::unexpected(query.lastError().text());
        return std::nullopt;
    }
    const QString raw = query.value(0).toString();
    if (raw.isEmpty()) return std::nullopt;
    const auto parsed = parsePendingAck(raw);
    if (!parsed) return std::unexpected(parsed.error());
    return *parsed;
}

PendingAckWriteResult ScrobbleDeliveryStore::savePendingAck(const QString &destination, const ScrobblePendingAck &ack)
{
    if (!m_ready || destination.isEmpty() || ack.routeDigest.isEmpty() || !ack.queueEpoch.isValid() || ack.isEmpty()) {
        m_error = QStringLiteral("Invalid scrobble pending acknowledgement");
        return PendingAckWriteResult::Failed;
    }
    QSqlQuery query(m_db);
    if (!execute(query, QStringLiteral("BEGIN IMMEDIATE"))) return PendingAckWriteResult::Failed;
    auto rollback = qScopeGuard([&] { QSqlQuery(m_db).exec(QStringLiteral("ROLLBACK")); });

    const QString gen = epochGeneration();
    const auto currentEpoch = readQueueEpochInTx(gen, destination);
    if (!currentEpoch) {
        m_error = currentEpoch.error();
        SqlUtil::ErrorCapture::record(m_error);
        return PendingAckWriteResult::Failed;
    }
    if (*currentEpoch != ack.queueEpoch.deliveryEpoch) {
        return PendingAckWriteResult::StaleEpoch;
    }
    const QString key = pendingAckKey(destination);
    const QString serialized = serializePendingAck(ack);
    if (!execute(query, QStringLiteral(R"(INSERT INTO scrobble_meta VALUES(?,?,?)
            ON CONFLICT(generation_id,key) DO UPDATE SET value=excluded.value)"),
            {gen, key, serialized})) {
        return PendingAckWriteResult::Failed;
    }
    QSqlQuery verify(m_db);
    if (!execute(verify, QStringLiteral("SELECT value FROM scrobble_meta WHERE generation_id=? AND key=?"),
            {gen, key})
        || !verify.next()
        || verify.value(0).toString() != serialized) {
        if (m_error.isEmpty()) m_error = QStringLiteral("Could not persist scrobble acknowledgement receipt");
        SqlUtil::ErrorCapture::record(m_error);
        return PendingAckWriteResult::Failed;
    }
    verify.finish();
    if (!execute(query, QStringLiteral("COMMIT"))) return PendingAckWriteResult::Failed;
    rollback.dismiss();
    return PendingAckWriteResult::Saved;
}

bool ScrobbleDeliveryStore::clearPendingAck(const QString &destination)
{
    if (!m_ready) return false;
    if (destination.isEmpty()) return true;
    QSqlQuery query(m_db);
    if (!execute(query, QStringLiteral("BEGIN IMMEDIATE"))) return false;
    auto rollback = qScopeGuard([&] { QSqlQuery(m_db).exec(QStringLiteral("ROLLBACK")); });
    const QString key = pendingAckKey(destination);
    const QStringList gens = (m_legacyBridge && m_generation != legacyGeneration)
        ? QStringList{m_generation, legacyGeneration}
        : QStringList{epochGeneration()};
    for (const QString &gen : gens) {
        if (!execute(query, QStringLiteral("DELETE FROM scrobble_meta WHERE generation_id=? AND key=?"),
                {gen, key})) {
            return false;
        }
        QSqlQuery verify(m_db);
        if (!execute(verify, QStringLiteral("SELECT COUNT(*) FROM scrobble_meta WHERE generation_id=? AND key=?"),
                {gen, key})
            || !verify.next()
            || verify.value(0).toInt() != 0) {
            return false;
        }
    }
    if (!execute(query, QStringLiteral("COMMIT"))) return false;
    rollback.dismiss();
    return true;
}

DeliverySettlement ScrobbleDeliveryStore::settleDeliveredImpl(const QString &destination, const QStringList &ids,
                                                              bool requireAllPresent, int *settledCount,
                                                              std::optional<qint64> expectedQueueEpoch)
{
    if (settledCount) *settledCount = 0;
    if (!m_ready || destination.isEmpty()) {
        m_error = QStringLiteral("Scrobble delivery store is unavailable");
        SqlUtil::ErrorCapture::record(m_error);
        return DeliverySettlement::Failed;
    }
    if (ids.isEmpty()) return DeliverySettlement::Settled;

    QStringList uniqueIds;
    QSet<QString> seen;
    uniqueIds.reserve(ids.size());
    for (const auto &id : ids) {
        if (id.isEmpty()) {
            m_error = QStringLiteral("Invalid listen id for delivery acknowledgement");
            SqlUtil::ErrorCapture::record(m_error);
            return DeliverySettlement::Failed;
        }
        if (!seen.contains(id)) {
            seen.insert(id);
            uniqueIds.append(id);
        }
    }

    QSqlQuery query(m_db);
    if (!execute(query, QStringLiteral("BEGIN IMMEDIATE"))) return DeliverySettlement::Failed;
    auto rollback = qScopeGuard([&] { QSqlQuery(m_db).exec(QStringLiteral("ROLLBACK")); });

    if (expectedQueueEpoch.has_value()) {
        const auto currentEpoch = readQueueEpochInTx(epochGeneration(), destination);
        if (!currentEpoch) {
            m_error = currentEpoch.error();
            SqlUtil::ErrorCapture::record(m_error);
            return DeliverySettlement::Failed;
        }
        if (*currentEpoch != *expectedQueueEpoch) {
            return DeliverySettlement::StaleEpoch;
        }
    }

    int updated = 0;
    int presentReady = 0;
    int remainingUnsent = 0;
    constexpr qsizetype kChunkSize = 400;
    for (qsizetype offset = 0; offset < uniqueIds.size(); offset += kChunkSize) {
        const qsizetype count = std::min(kChunkSize, uniqueIds.size() - offset);
        const QString marks = SqlUtil::sqlPlaceholders(count);

        QVariantList updateValues;
        updateValues.reserve(2 + count);
        updateValues << m_generation << destination;
        for (qsizetype i = 0; i < count; ++i) updateValues << uniqueIds.at(offset + i);
        if (!execute(query, QStringLiteral(
                "UPDATE scrobble_delivery SET sent=1 "
                "WHERE generation_id=? AND destination_id=? AND ready=1 AND sent=0 AND listen_id IN (%1)").arg(marks),
            updateValues)) {
            return DeliverySettlement::Failed;
        }
        updated += query.numRowsAffected();

        QSqlQuery verify(m_db);
        if (!execute(verify, QStringLiteral(
                "SELECT COUNT(*), COALESCE(SUM(CASE WHEN sent=0 THEN 1 ELSE 0 END), 0) "
                "FROM scrobble_delivery "
                "WHERE generation_id=? AND destination_id=? AND ready=1 AND listen_id IN (%1)").arg(marks),
            updateValues)
            || !verify.next()) {
            return DeliverySettlement::Failed;
        }
        presentReady += verify.value(0).toInt();
        remainingUnsent += verify.value(1).toInt();
    }

    if (remainingUnsent > 0 || (requireAllPresent && presentReady != uniqueIds.size())) {
        m_error = QStringLiteral("Could not persist scrobble delivery acknowledgement");
        SqlUtil::ErrorCapture::record(m_error);
        return DeliverySettlement::Failed;
    }

    if (!execute(query, QStringLiteral("COMMIT"))) return DeliverySettlement::Failed;
    rollback.dismiss();
    if (settledCount) *settledCount = updated;
    return (presentReady == uniqueIds.size() && updated == uniqueIds.size())
        ? DeliverySettlement::Settled
        : DeliverySettlement::ClearedOrAlreadySent;
}

DeliverySettlement ScrobbleDeliveryStore::settleDelivered(const QString &destination, const QStringList &ids,
                                                          int *settledCount,
                                                          std::optional<qint64> expectedQueueEpoch)
{
    return settleDeliveredImpl(destination, ids, /*requireAllPresent=*/false, settledCount, expectedQueueEpoch);
}

bool ScrobbleDeliveryStore::markSent(const QString &destination, const QStringList &ids)
{
    return settleDeliveredImpl(destination, ids, /*requireAllPresent=*/true, nullptr) != DeliverySettlement::Failed;
}

int ScrobbleDeliveryStore::count(const QString &destination, bool sent) const
{
    QSqlQuery query(m_db);
    if (!execute(query, QStringLiteral(R"(SELECT count(*) FROM scrobble_delivery
        WHERE generation_id=? AND destination_id=? AND ready=1 AND sent=?)"), {m_generation, destination, sent})
        || !query.next()) return -1;
    return query.value(0).toInt();
}

int ScrobbleDeliveryStore::erase(const QString &condition, const QString &id)
{
    QSqlQuery query(m_db);
    if (!execute(query, QStringLiteral("DELETE FROM scrobble_delivery WHERE generation_id=? AND ") + condition,
        {m_generation, id})) return -1;
    return query.numRowsAffected();
}

int ScrobbleDeliveryStore::clearPending(const QStringList &destinations)
{
    SqlUtil::Savepoint batch(m_db, &m_error, SqlUtil::Savepoint::Lock::Deferred);
    if (!batch.active()) return -1;
    QSet<QString> seen;
    int total = 0;
    for (const QString &destination : destinations) {
        if (destination.isEmpty() || seen.contains(destination)) continue;
        seen.insert(destination);
        const int cleared = clearPending(destination);
        if (cleared < 0) return -1;
        total += cleared;
    }
    return batch.commit() ? total : -1;
}

int ScrobbleDeliveryStore::clearPending(const QString &destination)
{
    SqlUtil::Savepoint tx(m_db, &m_error, SqlUtil::Savepoint::Lock::Deferred);
    if (!tx.active()) return -1;
    const int cleared = erase(QStringLiteral("destination_id=? AND sent=0"), destination);
    if (cleared < 0) return -1;
    QSqlQuery query(m_db);
    if (!execute(query, QStringLiteral(
            "SELECT COUNT(*) FROM scrobble_delivery WHERE generation_id=? AND destination_id=? AND sent=0"),
            {m_generation, destination})
        || !query.next()) {
        return -1;
    }
    if (query.value(0).toInt() != 0) {
        m_error = QStringLiteral("Could not clear pending scrobble deliveries");
        SqlUtil::ErrorCapture::record(m_error);
        return -1;
    }
    if (!execute(query, QStringLiteral("DELETE FROM scrobble_meta WHERE generation_id=? AND key=?"),
            {m_generation, pendingAckKey(destination)})) {
        return -1;
    }
    qint64 maxEpoch = 0;
    {
        const auto cur = readQueueEpochInTx(m_generation, destination);
        if (!cur) { m_error = cur.error(); return -1; }
        maxEpoch = std::max(maxEpoch, *cur);
    }
    int bridgedCleared = 0;
    if (m_legacyBridge) {
        if (!execute(query, QStringLiteral("UPDATE scrobble_delivery SET ready=0 WHERE generation_id=?"
                " AND destination_id=? AND ready=1 AND sent=0"), {legacyGeneration, destination}))
            return -1;
        bridgedCleared = query.numRowsAffected();
        if (!execute(query, QStringLiteral(
                "SELECT COUNT(*) FROM scrobble_delivery WHERE generation_id=? AND destination_id=? AND ready=1 AND sent=0"),
                {legacyGeneration, destination})
            || !query.next()) {
            return -1;
        }
        if (query.value(0).toInt() != 0) {
            m_error = QStringLiteral("Could not clear bridged pending scrobble deliveries");
            SqlUtil::ErrorCapture::record(m_error);
            return -1;
        }
        if (!execute(query, QStringLiteral("DELETE FROM scrobble_meta WHERE generation_id=? AND key=?"),
                {legacyGeneration, pendingAckKey(destination)})) {
            return -1;
        }
        const auto bridgedCur = readQueueEpochInTx(legacyGeneration, destination);
        if (!bridgedCur) { m_error = bridgedCur.error(); return -1; }
        maxEpoch = std::max(maxEpoch, *bridgedCur);
    }
    const QString nextEpoch = QString::number(maxEpoch + 1);
    const QString epochKey = queueEpochKey(destination);
    const QStringList epochGens = (m_legacyBridge && m_generation != legacyGeneration)
        ? QStringList{m_generation, legacyGeneration}
        : QStringList{m_generation};
    for (const QString &gen : epochGens) {
        if (!execute(query, QStringLiteral(R"(INSERT INTO scrobble_meta VALUES(?,?,?)
                ON CONFLICT(generation_id,key) DO UPDATE SET value=excluded.value)"),
                {gen, epochKey, nextEpoch})) {
            return -1;
        }
    }
    return tx.commit() ? (cleared + bridgedCleared) : -1;
}

int ScrobbleDeliveryStore::forgetDestination(const QString &destination)
{
    SqlUtil::Savepoint tx(m_db, &m_error, SqlUtil::Savepoint::Lock::Deferred);
    if (!tx.active()) return -1;
    QSqlQuery query(m_db);
    if (!execute(query, QStringLiteral("DELETE FROM scrobble_delivery WHERE destination_id=?"), {destination}))
        return -1;
    const int removed = query.numRowsAffected();
    if (!execute(query, QStringLiteral("SELECT COUNT(*) FROM scrobble_delivery WHERE destination_id=?"),
            {destination})
        || !query.next()) {
        return -1;
    }
    if (query.value(0).toInt() != 0) {
        m_error = QStringLiteral("Could not forget scrobble deliveries");
        SqlUtil::ErrorCapture::record(m_error);
        return -1;
    }
    if (!execute(query, QStringLiteral("DELETE FROM scrobble_meta WHERE key=?"),
            {pendingAckKey(destination)})) {
        return -1;
    }
    const QStringList epochGens = (m_generation != legacyGeneration)
        ? QStringList{m_generation, legacyGeneration}
        : QStringList{m_generation};
    qint64 maxEpoch = 0;
    for (const QString &gen : epochGens) {
        const auto cur = readQueueEpochInTx(gen, destination);
        if (!cur) { m_error = cur.error(); return -1; }
        maxEpoch = std::max(maxEpoch, *cur);
    }
    const QString nextEpoch = QString::number(maxEpoch + 1);
    const QString epochKey = queueEpochKey(destination);
    for (const QString &gen : epochGens) {
        if (!execute(query, QStringLiteral(R"(INSERT INTO scrobble_meta VALUES(?,?,?)
                ON CONFLICT(generation_id,key) DO UPDATE SET value=excluded.value)"),
                {gen, epochKey, nextEpoch})) {
            return -1;
        }
    }
    return tx.commit() ? removed : -1;
}

QList<ListenHistoryStore::Delivery> ScrobbleDeliveryStore::deliveries(const QString &id) const
{
    QSqlQuery query(m_db);
    QList<ListenHistoryStore::Delivery> found;
    if (execute(query, QStringLiteral(R"(SELECT destination_id,sent FROM scrobble_delivery
        WHERE generation_id=? AND listen_id=? AND ready=1 ORDER BY destination_id)"), {m_generation, id}))
        while (query.next()) found.append({query.value(0).toString(), query.value(1).toBool()});
    if (m_legacyBridge && execute(query, QStringLiteral(R"(SELECT d.destination_id,d.sent FROM scrobble_meta m
        JOIN scrobble_delivery d ON d.generation_id=m.generation_id AND d.listen_id=m.value
        WHERE m.generation_id=? AND m.key=? AND d.ready=1 ORDER BY d.destination_id)"),
        {legacyGeneration, QStringLiteral("listen/") + id})) {
        while (query.next()) {
            const auto target = query.value(0).toString();
            const auto existing = std::ranges::find(found, target, &ListenHistoryStore::Delivery::destinationId);
            if (existing == found.end()) found.append({target, query.value(1).toBool()});
            else existing->sent = existing->sent || query.value(1).toBool();
        }
    }
    return found;
}

int ScrobbleDeliveryStore::countWithLegacy(const QString &destination, bool sent) const
{
    const int native = count(destination, sent);
    if (!m_legacyBridge) return native;
    QSqlQuery query(m_db);
    if (execute(query, QStringLiteral("SELECT count(*) FROM scrobble_delivery WHERE generation_id=?"
            " AND destination_id=? AND ready=1 AND sent=?"), {legacyGeneration, destination, sent}) && query.next())
        return native + query.value(0).toInt();
    return native;
}

QString ScrobbleDeliveryStore::metaValue(const QString &key) const
{
    const auto found = tryMetaValue(key);
    return (found && *found) ? **found : QString{};
}

std::expected<std::optional<QString>, QString> ScrobbleDeliveryStore::tryMetaValue(const QString &key) const
{
    if (!m_ready) return std::unexpected(QStringLiteral("Scrobble delivery store is not open"));
    QSqlQuery query(m_db);
    if (!execute(query, QStringLiteral("SELECT value FROM scrobble_meta WHERE generation_id=? AND key=?"),
            {m_generation, key})) {
        return std::unexpected(m_error);
    }
    if (!query.next()) {
        if (query.lastError().isValid()) return std::unexpected(query.lastError().text());
        return std::nullopt;
    }
    return query.value(0).toString();
}

bool ScrobbleDeliveryStore::setMetaValue(const QString &key, const QString &value)
{
    QSqlQuery query(m_db);
    return execute(query, QStringLiteral(R"(INSERT INTO scrobble_meta VALUES(?,?,?)
        ON CONFLICT(generation_id,key) DO UPDATE SET value=excluded.value)"), {m_generation, key, value.isNull() ? QStringLiteral("") : value});
}

bool ScrobbleDeliveryStore::removeMetaValue(const QString &key)
{
    if (!m_ready) return false;
    QSqlQuery query(m_db);
    return execute(query, QStringLiteral("DELETE FROM scrobble_meta WHERE generation_id=? AND key=?"),
        {m_generation, key});
}

void ScrobbleQueue::select(const StoreFile &legacy, const ScrobbleDeliveryPath &delivery, const QString &destination)
{
    if (isOpen() && m_legacyFile.path() == legacy.path() && m_deliveryPath == delivery
        && m_destination == destination) return;
    m_bridge.reset();
    m_delivery.reset();
    m_legacy.reset();
    m_isolatedDestinations.clear();
    m_legacyFile = legacy;
    m_deliveryPath = delivery;
    m_destination = destination;
    m_legacy = legacy.isEmpty() ? nullptr : std::make_unique<ListenHistoryStore>(legacy.path());
    m_delivery = delivery.isEmpty() || delivery.generation.isEmpty()
        ? nullptr : std::make_unique<ScrobbleDeliveryStore>(delivery);
    m_bridge = delivery.legacyBridge
        ? std::make_unique<ScrobbleDeliveryStore>(ScrobbleDeliveryPath{delivery.file, ScrobbleDeliveryStore::legacyGeneration})
        : nullptr;
    if (!m_bridge) {
        m_bridgeReady = true;
    } else if (!m_bridge->isOpen()) {
        m_bridgeReady = false;
    } else if (!m_legacy) {
        m_bridgeReady = true;
    } else if (!m_destination.isEmpty()) {
        m_bridgeReady = m_legacy->bindBridgedDeliveries(delivery.file.path(), m_destination);
    } else {
        m_bridgeReady = m_legacy->bindBridgedDeliveries(delivery.file.path(), {}, &m_isolatedDestinations);
    }
}

bool ScrobbleQueue::ensureOpen()
{
    if (isOpen()) return true;
    if (m_legacyFile.isEmpty() && m_deliveryPath.isEmpty()) return false;
    select(m_legacyFile, m_deliveryPath, m_destination);
    return isOpen();
}

bool ScrobbleQueue::isOpen() const
{
    return m_bridgeReady && (m_delivery ? m_delivery->isOpen() : m_legacy && m_legacy->isOpen());
}

bool ScrobbleQueue::isDestinationIsolated(const QString &destination) const
{
    return !destination.isEmpty() && m_isolatedDestinations.contains(destination);
}

QList<ScrobbleDeliveryStore::Listen> ScrobbleQueue::unsent(const QString &destination, int limit) const
{
    if (!isOpen() || isDestinationIsolated(destination)) return {};
    auto found = m_bridge ? m_bridge->unsent(destination, limit) : QList<ScrobbleDeliveryStore::Listen>{};
    const auto remaining = limit - found.size();
    if (remaining <= 0) return found;
    if (m_delivery) {
        found.append(m_delivery->unsent(destination, static_cast<int>(remaining)));
        return found;
    }
    for (const auto &row : m_legacy->unsent(destination, static_cast<int>(remaining)))
        found.append({QString::number(row.id), row.listenedAtSecs, row.track});
    return found;
}

std::expected<ScrobbleQueue::UnsentBatch, QString> ScrobbleQueue::readUnsentBatch(
    const QString &destination, int limit) const
{
    if (!isOpen() || isDestinationIsolated(destination)) {
        return std::unexpected(QStringLiteral("Scrobble store is not open"));
    }
    if (destination.isEmpty()) return UnsentBatch{};

    constexpr int kMaxCoherentAttempts = 6;
    for (int attempt = 0; attempt < kMaxCoherentAttempts; ++attempt) {
        if (m_bridge && m_bridge->isOpen()) {
            const auto bridgedBatch = m_bridge->readUnsentBatch(destination, limit);
            if (!bridgedBatch) return std::unexpected(bridgedBatch.error());
            UnsentBatch result;
            result.rows = bridgedBatch->rows;
            result.epoch.deliveryEpoch = bridgedBatch->deliveryEpoch;
            const int remaining = std::max(0, limit - static_cast<int>(result.rows.size()));
            if (m_delivery && m_delivery->isOpen()) {
                if (remaining > 0) {
                    const auto localBatch = m_delivery->readUnsentBatch(destination, remaining);
                    if (!localBatch) return std::unexpected(localBatch.error());
                    if (localBatch->deliveryEpoch != result.epoch.deliveryEpoch) {
                        continue;
                    }
                    result.rows.append(localBatch->rows);
                }
                const auto verifyEpoch = m_bridge->queueEpoch(destination);
                if (!verifyEpoch) return std::unexpected(verifyEpoch.error());
                if (*verifyEpoch != result.epoch.deliveryEpoch) {
                    continue;
                }
                return result;
            }
            if (m_legacy && m_legacy->isOpen()) {
                const auto legacyBatch = m_legacy->readUnsentBatch(destination, remaining);
                if (!legacyBatch) return std::unexpected(legacyBatch.error());
                result.epoch.legacyEpoch = legacyBatch->legacyEpoch;
                for (const auto &row : legacyBatch->rows) {
                    result.rows.append({QString::number(row.id), row.listenedAtSecs, row.track});
                }
                const auto verifyDelivery = m_bridge->queueEpoch(destination);
                if (!verifyDelivery) return std::unexpected(verifyDelivery.error());
                const auto verifyLegacy = m_legacy->queueEpoch(destination);
                if (!verifyLegacy) return std::unexpected(verifyLegacy.error());
                if (*verifyDelivery != result.epoch.deliveryEpoch
                    || *verifyLegacy != result.epoch.legacyEpoch) {
                    continue;
                }
                return result;
            }
            return result;
        }
        if (m_delivery && m_delivery->isOpen()) {
            const auto localBatch = m_delivery->readUnsentBatch(destination, limit);
            if (!localBatch) return std::unexpected(localBatch.error());
            return UnsentBatch{localBatch->rows, {localBatch->deliveryEpoch, 0}};
        }
        if (m_legacy && m_legacy->isOpen()) {
            const auto legacyBatch = m_legacy->readUnsentBatch(destination, limit);
            if (!legacyBatch) return std::unexpected(legacyBatch.error());
            UnsentBatch result;
            result.epoch.legacyEpoch = legacyBatch->legacyEpoch;
            result.rows.reserve(legacyBatch->rows.size());
            for (const auto &row : legacyBatch->rows) {
                result.rows.append({QString::number(row.id), row.listenedAtSecs, row.track});
            }
            return result;
        }
        return std::unexpected(QStringLiteral("Scrobble store is not open"));
    }
    return std::unexpected(QStringLiteral("Scrobble backlog changed during read"));
}

std::expected<ScrobbleQueueEpoch, QString> ScrobbleQueue::queueEpoch(const QString &destination) const
{
    if (destination.isEmpty()) return ScrobbleQueueEpoch{};
    if (m_bridge && m_bridge->isOpen()) {
        const auto deliveryEpoch = m_bridge->queueEpoch(destination);
        if (!deliveryEpoch) return std::unexpected(deliveryEpoch.error());
        qint64 legacyEpoch = 0;
        if (!m_delivery && m_legacy && m_legacy->isOpen()) {
            const auto leg = m_legacy->queueEpoch(destination);
            if (!leg) return std::unexpected(leg.error());
            legacyEpoch = *leg;
        }
        return ScrobbleQueueEpoch{*deliveryEpoch, legacyEpoch};
    }
    if (m_delivery && m_delivery->isOpen()) {
        const auto deliveryEpoch = m_delivery->queueEpoch(destination);
        if (!deliveryEpoch) return std::unexpected(deliveryEpoch.error());
        return ScrobbleQueueEpoch{*deliveryEpoch, 0};
    }
    if (m_legacy && m_legacy->isOpen()) {
        const auto legacyEpoch = m_legacy->queueEpoch(destination);
        if (!legacyEpoch) return std::unexpected(legacyEpoch.error());
        return ScrobbleQueueEpoch{0, *legacyEpoch};
    }
    return std::unexpected(QStringLiteral("Scrobble store is not open"));
}

DeliverySettlement ScrobbleQueue::settleDelivered(const QString &destination, const QStringList &ids,
                                                  int *settledCount, QStringList *remainingIds,
                                                  std::optional<ScrobbleQueueEpoch> expectedQueueEpoch)
{
    if (settledCount) *settledCount = 0;
    if (remainingIds) *remainingIds = ids;
    if (ids.isEmpty()) {
        if (remainingIds) remainingIds->clear();
        return DeliverySettlement::Settled;
    }
    if (!isOpen() || isDestinationIsolated(destination)) return DeliverySettlement::Failed;
    QStringList local, bridged;
    for (const auto &id : ids) {
        if (id.startsWith(QLatin1String("legacy:"))) bridged.append(id);
        else local.append(id);
    }
    if (!bridged.isEmpty() && !m_bridge) return DeliverySettlement::Failed;
    QList<qint64> legacyIds;
    if (!local.isEmpty() && !m_delivery) {
        if (!m_legacy) return DeliverySettlement::Failed;
        legacyIds.reserve(local.size());
        for (const auto &id : local) {
            bool ok = false;
            const qint64 parsed = id.toLongLong(&ok);
            if (!ok || parsed <= 0) return DeliverySettlement::Failed;
            legacyIds.append(parsed);
        }
    }

    int totalSettled = 0;
    DeliverySettlement outcome = DeliverySettlement::Settled;
    if (!bridged.isEmpty()) {
        if (expectedQueueEpoch.has_value() && !m_delivery && m_legacy && m_legacy->isOpen()) {
            const auto legEpoch = m_legacy->queueEpoch(destination);
            if (!legEpoch) return DeliverySettlement::Failed;
            if (*legEpoch != expectedQueueEpoch->legacyEpoch) {
                if (remainingIds) remainingIds->clear();
                return DeliverySettlement::StaleEpoch;
            }
        }
        int count = 0;
        const std::optional<qint64> deliveryEpoch = expectedQueueEpoch
            ? std::optional<qint64>(expectedQueueEpoch->deliveryEpoch)
            : std::nullopt;
        const auto part = m_bridge->settleDelivered(destination, bridged, &count, deliveryEpoch);
        if (part == DeliverySettlement::StaleEpoch) {
            if (settledCount) *settledCount = totalSettled;
            if (remainingIds) remainingIds->clear();
            return DeliverySettlement::StaleEpoch;
        }
        if (part == DeliverySettlement::Failed) {
            if (settledCount) *settledCount = totalSettled;
            if (remainingIds) {
                QStringList unsettled = bridged;
                unsettled.append(local);
                *remainingIds = std::move(unsettled);
            }
            return DeliverySettlement::Failed;
        }
        totalSettled += count;
        if (part != DeliverySettlement::Settled) outcome = DeliverySettlement::ClearedOrAlreadySent;
    }
    if (!local.isEmpty()) {
        int count = 0;
        const std::optional<qint64> deliveryEpoch = expectedQueueEpoch
            ? std::optional<qint64>(expectedQueueEpoch->deliveryEpoch)
            : std::nullopt;
        const auto part = m_delivery
            ? m_delivery->settleDelivered(destination, local, &count, deliveryEpoch)
            : m_legacy->settleDelivered(destination, legacyIds, &count, expectedQueueEpoch);
        if (part == DeliverySettlement::StaleEpoch) {
            if (settledCount) *settledCount = totalSettled;
            if (remainingIds) remainingIds->clear();
            return DeliverySettlement::StaleEpoch;
        }
        if (part == DeliverySettlement::Failed) {
            if (settledCount) *settledCount = totalSettled;
            if (remainingIds) *remainingIds = local;
            return DeliverySettlement::Failed;
        }
        totalSettled += count;
        if (part != DeliverySettlement::Settled) outcome = DeliverySettlement::ClearedOrAlreadySent;
    }
    if (settledCount) *settledCount = totalSettled;
    if (remainingIds) remainingIds->clear();
    return outcome;
}

bool ScrobbleQueue::markSent(const QString &destination, const QStringList &ids)
{
    if (ids.isEmpty()) return true;
    if (!isOpen() || isDestinationIsolated(destination)) return false;
    QStringList local, bridged;
    for (const auto &id : ids) {
        if (id.startsWith(QLatin1String("legacy:"))) bridged.append(id);
        else local.append(id);
    }
    if (!bridged.isEmpty() && !m_bridge) return false;
    QList<qint64> legacyIds;
    if (!local.isEmpty() && !m_delivery) {
        if (!m_legacy) return false;
        legacyIds.reserve(local.size());
        for (const auto &id : local) {
            bool ok = false;
            const qint64 parsed = id.toLongLong(&ok);
            if (!ok || parsed <= 0) return false;
            legacyIds.append(parsed);
        }
    }
    if (!bridged.isEmpty() && !m_bridge->markSent(destination, bridged)) return false;
    if (local.isEmpty()) return true;
    if (m_delivery) return m_delivery->markSent(destination, local);
    return m_legacy->markSent(destination, legacyIds);
}

int ScrobbleQueue::pendingCount(const QString &destination) const
{
    if (!isOpen() || isDestinationIsolated(destination)) return 0;
    return m_delivery ? m_delivery->countWithLegacy(destination, false) : m_legacy->pendingCount(destination);
}

std::expected<std::optional<ScrobblePendingAck>, QString> ScrobbleQueue::loadPendingAck(const QString &destination) const
{
    if (destination.isEmpty()) return std::nullopt;
    if (m_bridge && m_bridge->isOpen()) return m_bridge->loadPendingAck(destination);
    if (m_delivery && m_delivery->isOpen()) return m_delivery->loadPendingAck(destination);
    if (m_legacy && m_legacy->isOpen()) return m_legacy->loadPendingAck(destination);
    return std::unexpected(QStringLiteral("Scrobble store is not open"));
}

PendingAckWriteResult ScrobbleQueue::savePendingAck(const QString &destination, const ScrobblePendingAck &ack)
{
    if (destination.isEmpty() || ack.routeDigest.isEmpty() || !ack.queueEpoch.isValid() || ack.isEmpty()) {
        return PendingAckWriteResult::Failed;
    }
    if (!(m_bridge && m_bridge->isOpen()) && !(m_delivery && m_delivery->isOpen())
        && !(m_legacy && m_legacy->isOpen())) {
        ensureOpen();
    }
    if (m_bridge && m_bridge->isOpen()) {
        const bool trackLegacy = !m_delivery && m_legacy && m_legacy->isOpen();
        if (trackLegacy) {
            const auto legBefore = m_legacy->queueEpoch(destination);
            if (!legBefore) return PendingAckWriteResult::Failed;
            if (*legBefore != ack.queueEpoch.legacyEpoch) return PendingAckWriteResult::StaleEpoch;
        }
        const PendingAckWriteResult saved = m_bridge->savePendingAck(destination, ack);
        if (saved != PendingAckWriteResult::Saved) return saved;
        if (trackLegacy) {
            const auto legAfter = m_legacy->queueEpoch(destination);
            if (!legAfter) {
                (void)m_bridge->clearPendingAck(destination);
                return PendingAckWriteResult::Failed;
            }
            if (*legAfter != ack.queueEpoch.legacyEpoch) {
                (void)m_bridge->clearPendingAck(destination);
                return PendingAckWriteResult::StaleEpoch;
            }
        }
        return PendingAckWriteResult::Saved;
    }
    if (m_delivery && m_delivery->isOpen()) return m_delivery->savePendingAck(destination, ack);
    if (m_legacy && m_legacy->isOpen()) return m_legacy->savePendingAck(destination, ack);
    return PendingAckWriteResult::Failed;
}

bool ScrobbleQueue::clearPendingAck(const QString &destination)
{
    if (destination.isEmpty()) return true;
    if (!(m_bridge && m_bridge->isOpen()) && !(m_delivery && m_delivery->isOpen())
        && !(m_legacy && m_legacy->isOpen())) {
        if (m_legacyFile.isEmpty() && m_deliveryPath.isEmpty()) return true;
        ensureOpen();
    }
    if (m_bridge && m_bridge->isOpen()) {
        const bool clearedBridge = m_bridge->clearPendingAck(destination);
        const bool clearedDelivery = !(m_delivery && m_delivery->isOpen()) || m_delivery->clearPendingAck(destination);
        return clearedBridge && clearedDelivery;
    }
    if (m_delivery && m_delivery->isOpen()) return m_delivery->clearPendingAck(destination);
    if (m_legacy && m_legacy->isOpen()) return m_legacy->clearPendingAck(destination);
    return false;
}

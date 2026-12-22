#include "scrobble/ScrobbleDeliveryStore.h"

#include "core/JsonQt.h"
#include "musicdata/TypeId.h"
#include "native/Crypto.h"
#include "native/Json.h"

#include <QHash>
#include <QSet>

#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <fcntl.h>
#include <filesystem>
#include <span>
#include <string>
#include <string_view>
#include <unistd.h>

namespace {

using muzaiten::native::SqliteDb;
using muzaiten::native::SqliteErrorCapture;
using muzaiten::native::SqliteOpenOptions;
using muzaiten::native::SqliteSavepoint;
using muzaiten::native::SqliteStmt;
using muzaiten::native::SqliteTransaction;

const QString sessionListenPrefix = QStringLiteral("session-listen/");
const QString pendingAckPrefix = QStringLiteral("pending-ack/");
const QString queueEpochPrefix = QStringLiteral("queue-epoch/");

std::filesystem::path toFsPath(const QString &path)
{
    const QByteArray encoded = path.toUtf8();
    return std::filesystem::path(std::string(encoded.constData(), static_cast<size_t>(encoded.size())));
}

QString fromUtf8(std::string_view view)
{
    return QString::fromUtf8(view.data(), static_cast<qsizetype>(view.size()));
}

QByteArray fromBlob(std::span<const uint8_t> bytes)
{
    return QByteArray(reinterpret_cast<const char *>(bytes.data()), static_cast<qsizetype>(bytes.size()));
}

std::span<const uint8_t> toSpan(const QByteArray &bytes)
{
    return {reinterpret_cast<const uint8_t *>(bytes.constData()), static_cast<size_t>(bytes.size())};
}

bool bindText(SqliteStmt &stmt, int index, const QString &value)
{
    const QByteArray utf8 = value.toUtf8();
    return stmt.bind(index, std::string_view(utf8.constData(), static_cast<size_t>(utf8.size())));
}

std::string sqlPlaceholders(qsizetype count)
{
    std::string out;
    if (count <= 0) return out;
    out.reserve(static_cast<size_t>(count) * 3);
    for (qsizetype i = 0; i < count; ++i) {
        if (i > 0) out.append(", ");
        out.push_back('?');
    }
    return out;
}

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
    using muzaiten::native::Json;
    Json accepted = Json::array();
    for (const QString &id : ack.acceptedIds) accepted.push_back(id.toStdString());
    Json skipped = Json::array();
    for (const QString &id : ack.skippedIds) skipped.push_back(id.toStdString());
    Json object = Json::object();
    object["v"] = 2;
    object["route"] = ack.routeDigest.toStdString();
    object["deliveryEpoch"] = ack.queueEpoch.deliveryEpoch;
    object["legacyEpoch"] = ack.queueEpoch.legacyEpoch;
    object["accepted"] = std::move(accepted);
    object["skipped"] = std::move(skipped);
    object["settledAccepted"] = ack.settledAcceptedCount;
    object["settledSkipped"] = ack.settledSkippedCount;
    return QString::fromStdString(muzaiten::native::dumpJson(object));
}

std::expected<ScrobblePendingAck, QString> parsePendingAckImpl(const QString &raw)
{
    using muzaiten::native::Json;
    const std::string utf8 = raw.toStdString();
    const auto parsed = muzaiten::native::parseJson(utf8);
    if (!parsed || !parsed->is_object()) {
        return std::unexpected(QStringLiteral("Invalid persisted scrobble acknowledgement"));
    }
    const Json &obj = *parsed;
    const int version = static_cast<int>(muzaiten::native::getInt64(obj, "v", 0));
    if (version != 2) {
        return std::unexpected(QStringLiteral("Unsupported persisted scrobble acknowledgement version"));
    }
    const QString route = QString::fromStdString(muzaiten::native::getString(obj, "route"));
    const Json *deliveryEpochVal = muzaiten::native::findField(obj, "deliveryEpoch");
    const Json *legacyEpochVal = muzaiten::native::findField(obj, "legacyEpoch");
    const Json *acceptedVal = muzaiten::native::getArray(obj, "accepted");
    const Json *skippedVal = muzaiten::native::getArray(obj, "skipped");
    const Json *settledAcceptedVal = muzaiten::native::findField(obj, "settledAccepted");
    const Json *settledSkippedVal = muzaiten::native::findField(obj, "settledSkipped");
    if (route.isEmpty()
        || deliveryEpochVal == nullptr || !deliveryEpochVal->is_number()
        || legacyEpochVal == nullptr || !legacyEpochVal->is_number()
        || acceptedVal == nullptr || skippedVal == nullptr
        || settledAcceptedVal == nullptr || !settledAcceptedVal->is_number()
        || settledSkippedVal == nullptr || !settledSkippedVal->is_number()) {
        return std::unexpected(QStringLiteral("Malformed persisted scrobble acknowledgement"));
    }
    const auto deliveryEpochOpt = muzaiten::native::getInt64(*deliveryEpochVal);
    const auto legacyEpochOpt = muzaiten::native::getInt64(*legacyEpochVal);
    const auto settledAcceptedOpt = muzaiten::native::getInt64(*settledAcceptedVal);
    const auto settledSkippedOpt = muzaiten::native::getInt64(*settledSkippedVal);
    if (!deliveryEpochOpt || *deliveryEpochOpt < 0
        || !legacyEpochOpt || *legacyEpochOpt < 0
        || !settledAcceptedOpt || *settledAcceptedOpt < 0
        || !settledSkippedOpt || *settledSkippedOpt < 0) {
        return std::unexpected(QStringLiteral("Malformed persisted scrobble acknowledgement counts"));
    }
    auto parseIds = [](const Json &array, QStringList &out) -> bool {
        out.reserve(static_cast<qsizetype>(array.size()));
        for (const Json &entry : array) {
            if (!entry.is_string()) return false;
            const QString id = QString::fromStdString(entry.get<std::string>());
            if (id.isEmpty()) return false;
            out.push_back(id);
        }
        return true;
    };
    ScrobblePendingAck ack;
    ack.routeDigest = route;
    ack.queueEpoch = {*deliveryEpochOpt, *legacyEpochOpt};
    ack.settledAcceptedCount = static_cast<int>(*settledAcceptedOpt);
    ack.settledSkippedCount = static_cast<int>(*settledSkippedOpt);
    if (!parseIds(*acceptedVal, ack.acceptedIds)
        || !parseIds(*skippedVal, ack.skippedIds)) {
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
    return muzaiten::jsonqt::toJsonBytes(ListenHistoryStore::trackSnapshot(clean));
}

class ScopedSavepoint final {
public:
    enum class Lock { Deferred, Immediate };

    ScopedSavepoint(SqliteDb &db, QString *error, Lock lock = Lock::Deferred)
        : m_error(error)
    {
        if (lock == Lock::Immediate && !db.isInTransaction()) {
            auto tx = SqliteTransaction::begin(db, SqliteTransaction::Mode::Immediate);
            if (!tx) {
                recordFailure(tx.error());
                return;
            }
            m_tx = std::move(*tx);
        }
        auto sp = SqliteSavepoint::begin(db);
        if (!sp) {
            recordFailure(sp.error());
            m_tx.reset();
            return;
        }
        m_sp = std::move(*sp);
    }

    ~ScopedSavepoint() = default;
    ScopedSavepoint(const ScopedSavepoint &) = delete;
    ScopedSavepoint &operator=(const ScopedSavepoint &) = delete;

    bool active() const { return m_sp.has_value() && m_sp->active(); }

    bool commit()
    {
        if (!active()) return false;
        if (auto res = m_sp->release(); !res) {
            recordFailure(res.error());
            return false;
        }
        if (m_tx) {
            if (auto res = m_tx->commit(); !res) {
                recordFailure(res.error());
                return false;
            }
        }
        return true;
    }

private:
    void recordFailure(const std::string &err)
    {
        if (m_error != nullptr) *m_error = fromUtf8(err);
        SqliteErrorCapture::record(err);
    }

    std::optional<SqliteTransaction> m_tx;
    std::optional<SqliteSavepoint> m_sp;
    QString *m_error = nullptr;
};

} // namespace

ScrobbleDeliveryStore::ScrobbleDeliveryStore(const ScrobbleDeliveryPath &path)
    : m_generation(path.generation),
      m_sessionListenRun(QString::fromStdString(muzaiten::native::randomUuidV4())),
      m_legacyBridge(path.legacyBridge)
{
    if (path.isEmpty() || m_generation.isEmpty()) return;
    // Set the file mode before SQLite opens it and derives its sidecar modes.
    const QByteArray native = path.file.path().toUtf8();
    const int created = ::open(native.constData(), O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (created >= 0) ::close(created);
    else if (errno != EEXIST) {
        m_error = QStringLiteral("Cannot create private scrobble delivery store");
        return;
    }

    SqliteOpenOptions opts;
    opts.readOnly = false;
    opts.createIfMissing = true;
    opts.walMode = false;
    opts.foreignKeys = false;
    opts.synchronousNormal = false;
    opts.busyTimeoutMs = 5000;
    auto opened = SqliteDb::open(toFsPath(path.file.path()), opts);
    if (!opened) {
        m_error = fromUtf8(opened.error());
        return;
    }
    m_db = std::move(*opened);

    (void)m_db.exec("PRAGMA cache_size=-1024");
    (void)m_db.exec("PRAGMA mmap_size=0");
    bool walReady = false;
    if (auto stmt = prepareChecked("PRAGMA journal_mode=WAL")) {
        auto row = stmt->step();
        if (!row) {
            recordError(row.error());
        } else if (*row && stmt->columnTextView(0) == "wal") {
            walReady = execChecked("PRAGMA synchronous=FULL");
        }
    }
    if (walReady) {
        auto tx = SqliteTransaction::begin(m_db, SqliteTransaction::Mode::Immediate);
        if (!tx) {
            recordError(tx.error());
        } else {
            const bool schemaReady = execChecked(R"(CREATE TABLE IF NOT EXISTS scrobble_delivery(
                    generation_id TEXT NOT NULL, listen_id TEXT NOT NULL, destination_id TEXT NOT NULL,
                    listened_at INTEGER NOT NULL, track BLOB NOT NULL,
                    ready INTEGER NOT NULL CHECK(ready IN(0,1)), sent INTEGER NOT NULL DEFAULT 0 CHECK(sent IN(0,1)),
                    PRIMARY KEY(generation_id,listen_id,destination_id)) WITHOUT ROWID)")
                && execChecked(R"(CREATE INDEX IF NOT EXISTS scrobble_pending
                    ON scrobble_delivery(generation_id,destination_id,ready,sent,listened_at,listen_id))")
                && execChecked(R"(CREATE TABLE IF NOT EXISTS scrobble_meta(
                    generation_id TEXT NOT NULL, key TEXT NOT NULL, value TEXT NOT NULL,
                    PRIMARY KEY(generation_id,key)) WITHOUT ROWID)");
            if (schemaReady) {
                if (auto committed = tx->commit(); committed) {
                    m_ready = ListenHistoryStore::ensureBridgedPendingOpSchema(m_db, &m_error);
                } else {
                    recordError(committed.error());
                }
            }
        }
    }
    if (!m_ready && m_error.isEmpty()) m_error = QStringLiteral("Cannot enable scrobble delivery WAL mode");
}

ScrobbleDeliveryStore::~ScrobbleDeliveryStore()
{
    m_db.close();
}

void ScrobbleDeliveryStore::releaseCacheMemory()
{
    if (m_ready && m_db.isOpen()) {
        (void)m_db.exec("PRAGMA shrink_memory");
    }
}

bool ScrobbleDeliveryStore::recordError(std::string_view err) const
{
    m_error = fromUtf8(err);
    SqliteErrorCapture::record(err);
    return false;
}

bool ScrobbleDeliveryStore::execChecked(std::string_view sql) const
{
    if (auto res = m_db.exec(sql); !res) {
        return recordError(res.error());
    }
    return true;
}

std::optional<SqliteStmt> ScrobbleDeliveryStore::prepareChecked(std::string_view sql) const
{
    auto stmt = m_db.prepare(sql);
    if (!stmt) {
        recordError(stmt.error());
        return std::nullopt;
    }
    return std::move(*stmt);
}

bool ScrobbleDeliveryStore::beginBatch()
{
    return execChecked("BEGIN IMMEDIATE");
}

bool ScrobbleDeliveryStore::commitBatch()
{
    return execChecked("COMMIT");
}

void ScrobbleDeliveryStore::rollbackBatch()
{
    (void)m_db.exec("ROLLBACK");
}

int ScrobbleDeliveryStore::oweSelected(const QList<Listen> &listens, const QStringList &destinations,
                                        QHash<QString, int> &added)
{
    added.clear();
    ScopedSavepoint transaction(m_db, &m_error, ScopedSavepoint::Lock::Immediate);
    if (!transaction.active()) return -1;
    QHash<QString, int> counts;
    int total = 0;
    for (const auto &listen : listens) {
        // Include staged rows. Only genuinely absent pairs may contribute to the committed count.
        auto stmt = prepareChecked("SELECT destination_id FROM scrobble_delivery "
                                   "WHERE generation_id=? AND listen_id=?");
        if (!stmt) return -1;
        bindText(*stmt, 1, m_generation);
        bindText(*stmt, 2, listen.id);
        QSet<QString> existing;
        while (true) {
            auto row = stmt->step();
            if (!row) {
                recordError(row.error());
                return -1;
            }
            if (!*row) break;
            existing.insert(fromUtf8(stmt->columnTextView(0)));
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
    ScopedSavepoint transaction(m_db, &m_error, ScopedSavepoint::Lock::Deferred);
    if (!transaction.active()) return -1;
    auto stmt = prepareChecked(R"(INSERT INTO scrobble_delivery
        (generation_id,listen_id,destination_id,listened_at,track,ready) VALUES(?,?,?,?,?,?)
        ON CONFLICT(generation_id,listen_id,destination_id) DO NOTHING)");
    if (!stmt) return -1;
    const auto snapshot = submissionSnapshot(listen.track);
    int inserted = 0;
    for (const auto &destination : destinations) {
        stmt->resetAndClear();
        bindText(*stmt, 1, m_generation);
        bindText(*stmt, 2, listen.id);
        bindText(*stmt, 3, destination);
        stmt->bind(4, listen.listenedAtSecs);
        stmt->bindBlob(5, toSpan(snapshot));
        stmt->bind(6, ready ? 1 : 0);
        if (auto res = stmt->exec(); !res) {
            recordError(res.error());
            return -1;
        }
        inserted += m_db.changes();
    }
    return transaction.commit() ? inserted : -1;
}

bool ScrobbleDeliveryStore::seedLegacy(qint64 id, qint64 listenedAt, const Track &track,
    const QString &destination, bool sent)
{
    if (!m_ready || m_generation != legacyGeneration || id <= 0 || destination.isEmpty()) return false;
    auto stmt = prepareChecked(R"(INSERT INTO scrobble_delivery
        (generation_id,listen_id,destination_id,listened_at,track,ready,sent) VALUES(?,?,?,?,?,1,?)
        ON CONFLICT(generation_id,listen_id,destination_id) DO NOTHING)");
    if (!stmt) return false;
    const auto snapshot = submissionSnapshot(track);
    bindText(*stmt, 1, m_generation);
    bindText(*stmt, 2, QStringLiteral("legacy:") + QString::number(id));
    bindText(*stmt, 3, destination);
    stmt->bind(4, listenedAt);
    stmt->bindBlob(5, toSpan(snapshot));
    stmt->bind(6, sent ? 1 : 0);
    if (auto res = stmt->exec(); !res) return recordError(res.error());
    return true;
}

bool ScrobbleDeliveryStore::accept(const QString &listenId)
{
    auto stmt = prepareChecked("UPDATE scrobble_delivery SET ready=1 WHERE generation_id=? AND listen_id=?");
    if (!stmt) return false;
    bindText(*stmt, 1, m_generation);
    bindText(*stmt, 2, listenId);
    if (auto res = stmt->exec(); !res) return recordError(res.error());
    return true;
}

bool ScrobbleDeliveryStore::discard(const QString &listenId)
{
    return erase("listen_id=? AND ready=0", listenId) >= 0;
}

QStringList ScrobbleDeliveryStore::staged(int limit) const
{
    QStringList ids;
    auto stmt = prepareChecked(R"(SELECT DISTINCT listen_id FROM scrobble_delivery
        WHERE generation_id=? AND ready=0 ORDER BY listen_id LIMIT ?)");
    if (!stmt) return ids;
    bindText(*stmt, 1, m_generation);
    stmt->bind(2, limit);
    while (true) {
        auto row = stmt->step();
        if (!row) {
            recordError(row.error());
            break;
        }
        if (!*row) break;
        ids.append(fromUtf8(stmt->columnTextView(0)));
    }
    return ids;
}

bool ScrobbleDeliveryStore::stageSessionListen(const SessionListen &row)
{
    muzaiten::native::Json value = muzaiten::native::Json::object();
    value["extension"] = row.extension.toStdString();
    value["session"] = row.session.toStdString();
    value["recording"] = row.recording.toStdString();
    value["occurrence"] = row.occurrence.toStdString();
    value["connection"] = row.connection.toStdString();
    value["run"] = m_sessionListenRun.toStdString();
    return setMetaValue(sessionListenPrefix + row.listen, QString::fromStdString(muzaiten::native::dumpJson(value)));
}

std::expected<std::optional<ScrobbleDeliveryStore::SessionListen>, QString> ScrobbleDeliveryStore::nextSessionListen() const
{
    auto stmt = prepareChecked(R"(SELECT key,value FROM scrobble_meta
        WHERE generation_id=? AND key>=? AND key<? ORDER BY key)");
    if (!stmt) return std::unexpected(m_error);
    bindText(*stmt, 1, m_generation);
    bindText(*stmt, 2, sessionListenPrefix);
    stmt->bind(3, std::string_view("session-listen0"));
    while (true) {
        auto row = stmt->step();
        if (!row) {
            recordError(row.error());
            return std::unexpected(m_error);
        }
        if (!*row) break;
        const std::string_view valueView = stmt->columnTextView(1);
        const auto parsed = muzaiten::native::parseJson(valueView);
        const muzaiten::native::Json emptyObj = muzaiten::native::Json::object();
        const muzaiten::native::Json &body = (parsed && parsed->is_object()) ? *parsed : emptyObj;
        if (QString::fromStdString(muzaiten::native::getString(body, "run")) == m_sessionListenRun) continue;
        SessionListen result{fromUtf8(stmt->columnTextView(0)).sliced(sessionListenPrefix.size()),
            QString::fromStdString(muzaiten::native::getString(body, "extension")),
            QString::fromStdString(muzaiten::native::getString(body, "session")),
            QString::fromStdString(muzaiten::native::getString(body, "recording")),
            QString::fromStdString(muzaiten::native::getString(body, "occurrence")),
            QString::fromStdString(muzaiten::native::getString(body, "connection"))};
        if (result.listen.isEmpty() || result.extension.isEmpty() || result.session.isEmpty())
            return std::unexpected(QStringLiteral("Invalid staged session and listen association"));
        return result;
    }
    return std::nullopt;
}

bool ScrobbleDeliveryStore::retireSessionListen(const QString &listen)
{
    auto stmt = prepareChecked("DELETE FROM scrobble_meta WHERE generation_id=? AND key=?");
    if (!stmt) return false;
    bindText(*stmt, 1, m_generation);
    bindText(*stmt, 2, sessionListenPrefix + listen);
    if (auto res = stmt->exec(); !res) return recordError(res.error());
    return true;
}

std::expected<ScrobbleDeliveryStore::UnsentBatch, QString> ScrobbleDeliveryStore::readUnsentBatch(
    const QString &destination, int limit) const
{
    if (!m_ready || destination.isEmpty()) {
        return std::unexpected(QStringLiteral("Scrobble delivery store is not open"));
    }
    UnsentBatch batch;
    auto tx = SqliteTransaction::begin(m_db, SqliteTransaction::Mode::Deferred);
    if (!tx) {
        recordError(tx.error());
        return std::unexpected(m_error);
    }

    const auto epoch = readQueueEpochInTx(epochGeneration(), destination);
    if (!epoch) {
        return std::unexpected(epoch.error());
    }
    batch.deliveryEpoch = *epoch;
    if (limit <= 0) {
        return batch;
    }

    // Legacy bridged rows belonging to a destination with an unverified
    // pending bridge operation remain withheld until destination reconciliation.
    const std::string_view sql = m_generation == legacyGeneration
        ? std::string_view(R"(SELECT listen_id,listened_at,track FROM scrobble_delivery
            WHERE generation_id=? AND destination_id=? AND ready=1 AND sent=0
              AND NOT EXISTS(SELECT 1 FROM scrobble_bridge_pending_op p
                             WHERE p.destination_id=scrobble_delivery.destination_id
                               AND COALESCE(p.adopted_applied,0)!=1)
            ORDER BY listened_at,listen_id LIMIT ?)")
        : std::string_view(R"(SELECT listen_id,listened_at,track FROM scrobble_delivery
            WHERE generation_id=? AND destination_id=? AND ready=1 AND sent=0
            ORDER BY listened_at,listen_id LIMIT ?)");
    auto stmt = prepareChecked(sql);
    if (!stmt) {
        return std::unexpected(m_error);
    }
    bindText(*stmt, 1, m_generation);
    bindText(*stmt, 2, destination);
    stmt->bind(3, limit);
    while (true) {
        auto row = stmt->step();
        if (!row) {
            recordError(row.error());
            return std::unexpected(m_error);
        }
        if (!*row) break;
        const auto parsedSnap = muzaiten::jsonqt::parseJsonObject(fromBlob(stmt->columnBlobView(2)));
        batch.rows.append({fromUtf8(stmt->columnTextView(0)), stmt->columnInt64(1),
            ListenHistoryStore::trackFromSnapshot(parsedSnap ? *parsedSnap : muzaiten::native::Json::object())});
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
    auto stmt = prepareChecked("SELECT value FROM scrobble_meta WHERE generation_id=? AND key=?");
    if (!stmt) return std::unexpected(m_error);
    bindText(*stmt, 1, generation);
    bindText(*stmt, 2, queueEpochKey(destination));
    auto row = stmt->step();
    if (!row) {
        recordError(row.error());
        return std::unexpected(m_error);
    }
    if (!*row) {
        return qint64(0);
    }
    bool ok = false;
    const qint64 epoch = fromUtf8(stmt->columnTextView(0)).toLongLong(&ok);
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
    auto stmt = prepareChecked("SELECT value FROM scrobble_meta WHERE generation_id=? AND key=?");
    if (!stmt) return std::unexpected(m_error);
    bindText(*stmt, 1, epochGeneration());
    bindText(*stmt, 2, pendingAckKey(destination));
    auto row = stmt->step();
    if (!row) {
        recordError(row.error());
        return std::unexpected(m_error);
    }
    if (!*row) {
        return std::nullopt;
    }
    const QString raw = fromUtf8(stmt->columnTextView(0));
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
    auto tx = SqliteTransaction::begin(m_db, SqliteTransaction::Mode::Immediate);
    if (!tx) {
        recordError(tx.error());
        return PendingAckWriteResult::Failed;
    }

    const QString gen = epochGeneration();
    const auto currentEpoch = readQueueEpochInTx(gen, destination);
    if (!currentEpoch) {
        recordError(currentEpoch.error().toStdString());
        return PendingAckWriteResult::Failed;
    }
    if (*currentEpoch != ack.queueEpoch.deliveryEpoch) {
        return PendingAckWriteResult::StaleEpoch;
    }
    const QString key = pendingAckKey(destination);
    const QString serialized = serializePendingAck(ack);
    {
        auto stmt = prepareChecked(R"(INSERT INTO scrobble_meta VALUES(?,?,?)
            ON CONFLICT(generation_id,key) DO UPDATE SET value=excluded.value)");
        if (!stmt) return PendingAckWriteResult::Failed;
        bindText(*stmt, 1, gen);
        bindText(*stmt, 2, key);
        bindText(*stmt, 3, serialized);
        if (auto res = stmt->exec(); !res) {
            recordError(res.error());
            return PendingAckWriteResult::Failed;
        }
    }
    {
        auto verify = prepareChecked("SELECT value FROM scrobble_meta WHERE generation_id=? AND key=?");
        if (!verify) return PendingAckWriteResult::Failed;
        bindText(*verify, 1, gen);
        bindText(*verify, 2, key);
        auto row = verify->step();
        if (!row) {
            recordError(row.error());
            return PendingAckWriteResult::Failed;
        }
        if (!*row || fromUtf8(verify->columnTextView(0)) != serialized) {
            recordError("Could not persist scrobble acknowledgement receipt");
            return PendingAckWriteResult::Failed;
        }
    }
    if (auto res = tx->commit(); !res) {
        recordError(res.error());
        return PendingAckWriteResult::Failed;
    }
    return PendingAckWriteResult::Saved;
}

bool ScrobbleDeliveryStore::clearPendingAck(const QString &destination)
{
    if (!m_ready) return false;
    if (destination.isEmpty()) return true;
    auto tx = SqliteTransaction::begin(m_db, SqliteTransaction::Mode::Immediate);
    if (!tx) return recordError(tx.error());
    const QString key = pendingAckKey(destination);
    const QStringList gens = (m_legacyBridge && m_generation != legacyGeneration)
        ? QStringList{m_generation, legacyGeneration}
        : QStringList{epochGeneration()};
    for (const QString &gen : gens) {
        {
            auto del = prepareChecked("DELETE FROM scrobble_meta WHERE generation_id=? AND key=?");
            if (!del) return false;
            bindText(*del, 1, gen);
            bindText(*del, 2, key);
            if (auto res = del->exec(); !res) return recordError(res.error());
        }
        {
            auto verify = prepareChecked("SELECT COUNT(*) FROM scrobble_meta WHERE generation_id=? AND key=?");
            if (!verify) return false;
            bindText(*verify, 1, gen);
            bindText(*verify, 2, key);
            auto row = verify->step();
            if (!row) return recordError(row.error());
            if (!*row || verify->columnInt(0) != 0) return false;
        }
    }
    if (auto res = tx->commit(); !res) return recordError(res.error());
    return true;
}

DeliverySettlement ScrobbleDeliveryStore::settleDeliveredImpl(const QString &destination, const QStringList &ids,
                                                              bool requireAllPresent, int *settledCount,
                                                              std::optional<qint64> expectedQueueEpoch)
{
    if (settledCount) *settledCount = 0;
    if (!m_ready || destination.isEmpty()) {
        recordError("Scrobble delivery store is unavailable");
        return DeliverySettlement::Failed;
    }
    if (ids.isEmpty()) return DeliverySettlement::Settled;

    QStringList uniqueIds;
    QSet<QString> seen;
    uniqueIds.reserve(ids.size());
    for (const auto &id : ids) {
        if (id.isEmpty()) {
            recordError("Invalid listen id for delivery acknowledgement");
            return DeliverySettlement::Failed;
        }
        if (!seen.contains(id)) {
            seen.insert(id);
            uniqueIds.append(id);
        }
    }

    auto tx = SqliteTransaction::begin(m_db, SqliteTransaction::Mode::Immediate);
    if (!tx) {
        recordError(tx.error());
        return DeliverySettlement::Failed;
    }

    if (expectedQueueEpoch.has_value()) {
        const auto currentEpoch = readQueueEpochInTx(epochGeneration(), destination);
        if (!currentEpoch) {
            recordError(currentEpoch.error().toStdString());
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
        const std::string marks = sqlPlaceholders(count);

        {
            auto stmt = prepareChecked(
                "UPDATE scrobble_delivery SET sent=1 "
                "WHERE generation_id=? AND destination_id=? AND ready=1 AND sent=0 AND listen_id IN (" + marks + ")");
            if (!stmt) return DeliverySettlement::Failed;
            bindText(*stmt, 1, m_generation);
            bindText(*stmt, 2, destination);
            for (qsizetype i = 0; i < count; ++i) {
                bindText(*stmt, static_cast<int>(3 + i), uniqueIds.at(offset + i));
            }
            if (auto res = stmt->exec(); !res) {
                recordError(res.error());
                return DeliverySettlement::Failed;
            }
            updated += m_db.changes();
        }
        {
            auto verify = prepareChecked(
                "SELECT COUNT(*), COALESCE(SUM(CASE WHEN sent=0 THEN 1 ELSE 0 END), 0) "
                "FROM scrobble_delivery "
                "WHERE generation_id=? AND destination_id=? AND ready=1 AND listen_id IN (" + marks + ")");
            if (!verify) return DeliverySettlement::Failed;
            bindText(*verify, 1, m_generation);
            bindText(*verify, 2, destination);
            for (qsizetype i = 0; i < count; ++i) {
                bindText(*verify, static_cast<int>(3 + i), uniqueIds.at(offset + i));
            }
            auto row = verify->step();
            if (!row) {
                recordError(row.error());
                return DeliverySettlement::Failed;
            }
            if (!*row) return DeliverySettlement::Failed;
            presentReady += verify->columnInt(0);
            remainingUnsent += verify->columnInt(1);
        }
    }

    if (remainingUnsent > 0 || (requireAllPresent && presentReady != uniqueIds.size())) {
        recordError("Could not persist scrobble delivery acknowledgement");
        return DeliverySettlement::Failed;
    }

    if (auto res = tx->commit(); !res) {
        recordError(res.error());
        return DeliverySettlement::Failed;
    }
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
    auto stmt = prepareChecked(R"(SELECT count(*) FROM scrobble_delivery
        WHERE generation_id=? AND destination_id=? AND ready=1 AND sent=?)");
    if (!stmt) return -1;
    bindText(*stmt, 1, m_generation);
    bindText(*stmt, 2, destination);
    stmt->bind(3, sent ? 1 : 0);
    auto row = stmt->step();
    if (!row) {
        recordError(row.error());
        return -1;
    }
    return *row ? stmt->columnInt(0) : -1;
}

int ScrobbleDeliveryStore::erase(std::string_view condition, const QString &id)
{
    std::string sql = "DELETE FROM scrobble_delivery WHERE generation_id=? AND ";
    sql.append(condition);
    auto stmt = prepareChecked(sql);
    if (!stmt) return -1;
    bindText(*stmt, 1, m_generation);
    bindText(*stmt, 2, id);
    if (auto res = stmt->exec(); !res) {
        recordError(res.error());
        return -1;
    }
    return m_db.changes();
}

int ScrobbleDeliveryStore::clearPending(const QStringList &destinations)
{
    ScopedSavepoint batch(m_db, &m_error, ScopedSavepoint::Lock::Deferred);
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
    ScopedSavepoint tx(m_db, &m_error, ScopedSavepoint::Lock::Deferred);
    if (!tx.active()) return -1;
    const int cleared = erase("destination_id=? AND sent=0", destination);
    if (cleared < 0) return -1;
    {
        auto verify = prepareChecked(
            "SELECT COUNT(*) FROM scrobble_delivery WHERE generation_id=? AND destination_id=? AND sent=0");
        if (!verify) return -1;
        bindText(*verify, 1, m_generation);
        bindText(*verify, 2, destination);
        auto row = verify->step();
        if (!row) { recordError(row.error()); return -1; }
        if (!*row || verify->columnInt(0) != 0) {
            recordError("Could not clear pending scrobble deliveries");
            return -1;
        }
    }
    {
        auto delAck = prepareChecked("DELETE FROM scrobble_meta WHERE generation_id=? AND key=?");
        if (!delAck) return -1;
        bindText(*delAck, 1, m_generation);
        bindText(*delAck, 2, pendingAckKey(destination));
        if (auto res = delAck->exec(); !res) { recordError(res.error()); return -1; }
    }
    qint64 maxEpoch = 0;
    {
        const auto cur = readQueueEpochInTx(m_generation, destination);
        if (!cur) { m_error = cur.error(); return -1; }
        maxEpoch = std::max(maxEpoch, *cur);
    }
    int bridgedCleared = 0;
    if (m_legacyBridge) {
        {
            auto upd = prepareChecked(
                "UPDATE scrobble_delivery SET ready=0 WHERE generation_id=?"
                " AND destination_id=? AND ready=1 AND sent=0");
            if (!upd) return -1;
            bindText(*upd, 1, legacyGeneration);
            bindText(*upd, 2, destination);
            if (auto res = upd->exec(); !res) { recordError(res.error()); return -1; }
            bridgedCleared = m_db.changes();
        }
        {
            auto verify = prepareChecked(
                "SELECT COUNT(*) FROM scrobble_delivery WHERE generation_id=? AND destination_id=? AND ready=1 AND sent=0");
            if (!verify) return -1;
            bindText(*verify, 1, legacyGeneration);
            bindText(*verify, 2, destination);
            auto row = verify->step();
            if (!row) { recordError(row.error()); return -1; }
            if (!*row || verify->columnInt(0) != 0) {
                recordError("Could not clear bridged pending scrobble deliveries");
                return -1;
            }
        }
        {
            auto delAck = prepareChecked("DELETE FROM scrobble_meta WHERE generation_id=? AND key=?");
            if (!delAck) return -1;
            bindText(*delAck, 1, legacyGeneration);
            bindText(*delAck, 2, pendingAckKey(destination));
            if (auto res = delAck->exec(); !res) { recordError(res.error()); return -1; }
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
    auto upsert = prepareChecked(R"(INSERT INTO scrobble_meta VALUES(?,?,?)
        ON CONFLICT(generation_id,key) DO UPDATE SET value=excluded.value)");
    if (!upsert) return -1;
    for (const QString &gen : epochGens) {
        upsert->resetAndClear();
        bindText(*upsert, 1, gen);
        bindText(*upsert, 2, epochKey);
        bindText(*upsert, 3, nextEpoch);
        if (auto res = upsert->exec(); !res) { recordError(res.error()); return -1; }
    }
    return tx.commit() ? (cleared + bridgedCleared) : -1;
}

int ScrobbleDeliveryStore::forgetDestination(const QString &destination)
{
    ScopedSavepoint tx(m_db, &m_error, ScopedSavepoint::Lock::Deferred);
    if (!tx.active()) return -1;
    int removed = 0;
    {
        auto del = prepareChecked("DELETE FROM scrobble_delivery WHERE destination_id=?");
        if (!del) return -1;
        bindText(*del, 1, destination);
        if (auto res = del->exec(); !res) { recordError(res.error()); return -1; }
        removed = m_db.changes();
    }
    {
        auto verify = prepareChecked("SELECT COUNT(*) FROM scrobble_delivery WHERE destination_id=?");
        if (!verify) return -1;
        bindText(*verify, 1, destination);
        auto row = verify->step();
        if (!row) { recordError(row.error()); return -1; }
        if (!*row || verify->columnInt(0) != 0) {
            recordError("Could not forget scrobble deliveries");
            return -1;
        }
    }
    {
        auto delAck = prepareChecked("DELETE FROM scrobble_meta WHERE key=?");
        if (!delAck) return -1;
        bindText(*delAck, 1, pendingAckKey(destination));
        if (auto res = delAck->exec(); !res) { recordError(res.error()); return -1; }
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
    auto upsert = prepareChecked(R"(INSERT INTO scrobble_meta VALUES(?,?,?)
        ON CONFLICT(generation_id,key) DO UPDATE SET value=excluded.value)");
    if (!upsert) return -1;
    for (const QString &gen : epochGens) {
        upsert->resetAndClear();
        bindText(*upsert, 1, gen);
        bindText(*upsert, 2, epochKey);
        bindText(*upsert, 3, nextEpoch);
        if (auto res = upsert->exec(); !res) { recordError(res.error()); return -1; }
    }
    return tx.commit() ? removed : -1;
}

QList<ListenHistoryStore::Delivery> ScrobbleDeliveryStore::deliveries(const QString &id) const
{
    QList<ListenHistoryStore::Delivery> found;
    if (auto stmt = prepareChecked(R"(SELECT destination_id,sent FROM scrobble_delivery
        WHERE generation_id=? AND listen_id=? AND ready=1 ORDER BY destination_id)")) {
        bindText(*stmt, 1, m_generation);
        bindText(*stmt, 2, id);
        while (true) {
            auto row = stmt->step();
            if (!row) { recordError(row.error()); break; }
            if (!*row) break;
            found.append({fromUtf8(stmt->columnTextView(0)), stmt->columnInt(1) != 0});
        }
    }
    if (m_legacyBridge) {
        if (auto stmt = prepareChecked(R"(SELECT d.destination_id,d.sent FROM scrobble_meta m
            JOIN scrobble_delivery d ON d.generation_id=m.generation_id AND d.listen_id=m.value
            WHERE m.generation_id=? AND m.key=? AND d.ready=1 ORDER BY d.destination_id)")) {
            bindText(*stmt, 1, legacyGeneration);
            bindText(*stmt, 2, QStringLiteral("listen/") + id);
            while (true) {
                auto row = stmt->step();
                if (!row) { recordError(row.error()); break; }
                if (!*row) break;
                const auto target = fromUtf8(stmt->columnTextView(0));
                const bool sent = stmt->columnInt(1) != 0;
                const auto existing = std::ranges::find(found, target, &ListenHistoryStore::Delivery::destinationId);
                if (existing == found.end()) found.append({target, sent});
                else existing->sent = existing->sent || sent;
            }
        }
    }
    return found;
}

int ScrobbleDeliveryStore::countWithLegacy(const QString &destination, bool sent) const
{
    const int native = count(destination, sent);
    if (!m_legacyBridge) return native;
    if (auto stmt = prepareChecked("SELECT count(*) FROM scrobble_delivery WHERE generation_id=?"
            " AND destination_id=? AND ready=1 AND sent=?")) {
        bindText(*stmt, 1, legacyGeneration);
        bindText(*stmt, 2, destination);
        stmt->bind(3, sent ? 1 : 0);
        auto row = stmt->step();
        if (!row) {
            recordError(row.error());
        } else if (*row) {
            return native + stmt->columnInt(0);
        }
    }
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
    auto stmt = prepareChecked("SELECT value FROM scrobble_meta WHERE generation_id=? AND key=?");
    if (!stmt) return std::unexpected(m_error);
    bindText(*stmt, 1, m_generation);
    bindText(*stmt, 2, key);
    auto row = stmt->step();
    if (!row) {
        recordError(row.error());
        return std::unexpected(m_error);
    }
    if (!*row) return std::nullopt;
    return fromUtf8(stmt->columnTextView(0));
}

bool ScrobbleDeliveryStore::setMetaValue(const QString &key, const QString &value)
{
    auto stmt = prepareChecked(R"(INSERT INTO scrobble_meta VALUES(?,?,?)
        ON CONFLICT(generation_id,key) DO UPDATE SET value=excluded.value)");
    if (!stmt) return false;
    bindText(*stmt, 1, m_generation);
    bindText(*stmt, 2, key);
    bindText(*stmt, 3, value);
    if (auto res = stmt->exec(); !res) return recordError(res.error());
    return true;
}

bool ScrobbleDeliveryStore::removeMetaValue(const QString &key)
{
    if (!m_ready) return false;
    auto stmt = prepareChecked("DELETE FROM scrobble_meta WHERE generation_id=? AND key=?");
    if (!stmt) return false;
    bindText(*stmt, 1, m_generation);
    bindText(*stmt, 2, key);
    if (auto res = stmt->exec(); !res) return recordError(res.error());
    return true;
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

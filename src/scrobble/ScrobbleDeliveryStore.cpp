#include "scrobble/ScrobbleDeliveryStore.h"

#include "musicdata/TypeId.h"
#include "native/Crypto.h"
#include "native/Json.h"

#include <algorithm>
#include <cerrno>
#include <charconv>
#include <cstdint>
#include <fcntl.h>
#include <filesystem>
#include <span>
#include <string>
#include <string_view>
#include <unistd.h>
#include <unordered_map>
#include <unordered_set>

namespace {

using muzaiten::native::SqliteDb;
using muzaiten::native::SqliteErrorCapture;
using muzaiten::native::SqliteOpenOptions;
using muzaiten::native::SqliteSavepoint;
using muzaiten::native::SqliteStmt;
using muzaiten::native::SqliteTransaction;

const std::string sessionListenPrefix = "session-listen/";
const std::string pendingAckPrefix = "pending-ack/";
const std::string queueEpochPrefix = "queue-epoch/";

std::span<const uint8_t> toSpan(std::string_view bytes)
{
    return {reinterpret_cast<const uint8_t *>(bytes.data()), bytes.size()};
}

std::string_view blobView(std::span<const uint8_t> bytes)
{
    return {reinterpret_cast<const char *>(bytes.data()), bytes.size()};
}

bool parseNonNegativeInt64(std::string_view text, std::int64_t &out) noexcept
{
    if (text.empty()) return false;
    std::int64_t value = 0;
    const auto [ptr, ec] = std::from_chars(text.data(), text.data() + text.size(), value);
    if (ec != std::errc{} || ptr != text.data() + text.size() || value < 0) return false;
    out = value;
    return true;
}

bool parsePositiveInt64(std::string_view text, std::int64_t &out) noexcept
{
    if (!parseNonNegativeInt64(text, out)) return false;
    return out > 0;
}

std::string sqlPlaceholders(std::size_t count)
{
    std::string out;
    if (count == 0) return out;
    out.reserve(count * 3);
    for (std::size_t i = 0; i < count; ++i) {
        if (i > 0) out.append(", ");
        out.push_back('?');
    }
    return out;
}

std::string pendingAckKey(const std::string &destination)
{
    return pendingAckPrefix + destination;
}

std::string queueEpochKey(const std::string &destination)
{
    return queueEpochPrefix + destination;
}

std::string serializePendingAckImpl(const ScrobblePendingAck &ack)
{
    using muzaiten::native::Json;
    Json accepted = Json::array();
    for (const std::string &id : ack.acceptedIds) accepted.push_back(id);
    Json skipped = Json::array();
    for (const std::string &id : ack.skippedIds) skipped.push_back(id);
    Json object = Json::object();
    object["v"] = 2;
    object["route"] = ack.routeDigest;
    object["deliveryEpoch"] = ack.queueEpoch.deliveryEpoch;
    object["legacyEpoch"] = ack.queueEpoch.legacyEpoch;
    object["accepted"] = std::move(accepted);
    object["skipped"] = std::move(skipped);
    object["settledAccepted"] = ack.settledAcceptedCount;
    object["settledSkipped"] = ack.settledSkippedCount;
    return muzaiten::native::dumpJson(object);
}

std::expected<ScrobblePendingAck, std::string> parsePendingAckImpl(std::string_view raw)
{
    using muzaiten::native::Json;
    const auto parsed = muzaiten::native::parseJson(raw);
    if (!parsed || !parsed->is_object()) {
        return std::unexpected(std::string("Invalid persisted scrobble acknowledgement"));
    }
    const Json &obj = *parsed;
    const int version = static_cast<int>(muzaiten::native::getInt64(obj, "v", 0));
    if (version != 2) {
        return std::unexpected(std::string("Unsupported persisted scrobble acknowledgement version"));
    }
    const std::string route = muzaiten::native::getString(obj, "route");
    const Json *deliveryEpochVal = muzaiten::native::findField(obj, "deliveryEpoch");
    const Json *legacyEpochVal = muzaiten::native::findField(obj, "legacyEpoch");
    const Json *acceptedVal = muzaiten::native::getArray(obj, "accepted");
    const Json *skippedVal = muzaiten::native::getArray(obj, "skipped");
    const Json *settledAcceptedVal = muzaiten::native::findField(obj, "settledAccepted");
    const Json *settledSkippedVal = muzaiten::native::findField(obj, "settledSkipped");
    if (route.empty()
        || deliveryEpochVal == nullptr || !deliveryEpochVal->is_number()
        || legacyEpochVal == nullptr || !legacyEpochVal->is_number()
        || acceptedVal == nullptr || skippedVal == nullptr
        || settledAcceptedVal == nullptr || !settledAcceptedVal->is_number()
        || settledSkippedVal == nullptr || !settledSkippedVal->is_number()) {
        return std::unexpected(std::string("Malformed persisted scrobble acknowledgement"));
    }
    const auto deliveryEpochOpt = muzaiten::native::getInt64(*deliveryEpochVal);
    const auto legacyEpochOpt = muzaiten::native::getInt64(*legacyEpochVal);
    const auto settledAcceptedOpt = muzaiten::native::getInt64(*settledAcceptedVal);
    const auto settledSkippedOpt = muzaiten::native::getInt64(*settledSkippedVal);
    if (!deliveryEpochOpt || *deliveryEpochOpt < 0
        || !legacyEpochOpt || *legacyEpochOpt < 0
        || !settledAcceptedOpt || *settledAcceptedOpt < 0
        || !settledSkippedOpt || *settledSkippedOpt < 0) {
        return std::unexpected(std::string("Malformed persisted scrobble acknowledgement counts"));
    }
    auto parseIds = [](const Json &array, std::vector<std::string> &out) -> bool {
        out.reserve(array.size());
        for (const Json &entry : array) {
            if (!entry.is_string()) return false;
            std::string id = entry.get<std::string>();
            if (id.empty()) return false;
            out.push_back(std::move(id));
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
        return std::unexpected(std::string("Malformed persisted scrobble acknowledgement ids"));
    }
    return ack;
}

std::string submissionSnapshot(const Track &track)
{
    const auto display = track.persistedDisplayFields(Track::Destination::Private);
    Track clean;
    clean.title = display.title;
    // ListenBrainz gets the file name for a song without a title.
    clean.filename = track.filename;
    clean.artistName = display.artistName;
    clean.albumTitle = display.albumTitle;
    clean.albumArtistName = display.albumArtistName;
    clean.durationMs = display.durationMs;
    clean.trackNumber = track.trackNumber;
    clean.musicBrainz = track.musicBrainz;
    return muzaiten::native::dumpJson(ListenHistoryStore::trackSnapshot(clean));
}

class ScopedSavepoint final {
public:
    enum class Lock { Deferred, Immediate };

    ScopedSavepoint(SqliteDb &db, std::string *error, Lock lock = Lock::Deferred)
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
        if (m_error != nullptr) *m_error = err;
        SqliteErrorCapture::record(err);
    }

    std::optional<SqliteTransaction> m_tx;
    std::optional<SqliteSavepoint> m_sp;
    std::string *m_error = nullptr;
};

} // namespace

ScrobbleDeliveryStore::ScrobbleDeliveryStore(const ScrobbleDeliveryPath &path)
    : m_generation(path.generation),
      m_sessionListenRun(muzaiten::native::randomUuidV4()),
      m_legacyBridge(path.legacyBridge)
{
    if (path.isEmpty() || m_generation.empty()) return;
    // Set the file mode before SQLite opens it and derives its sidecar modes.
    const std::string &native = path.file.path();
    const int created = ::open(native.c_str(), O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (created >= 0) ::close(created);
    else if (errno != EEXIST) {
        m_error = "Cannot create private scrobble delivery store";
        return;
    }

    SqliteOpenOptions opts;
    opts.readOnly = false;
    opts.createIfMissing = true;
    opts.walMode = false;
    opts.foreignKeys = false;
    opts.synchronousNormal = false;
    opts.busyTimeoutMs = 5000;
    auto opened = SqliteDb::open(std::filesystem::path(path.file.path()), opts);
    if (!opened) {
        m_error = opened.error();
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
    if (!m_ready && m_error.empty()) m_error = "Cannot enable scrobble delivery WAL mode";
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
    m_error = std::string(err);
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

int ScrobbleDeliveryStore::oweSelected(const std::vector<Listen> &listens,
                                       const std::vector<std::string> &destinations,
                                       std::unordered_map<std::string, int> &added)
{
    added.clear();
    ScopedSavepoint transaction(m_db, &m_error, ScopedSavepoint::Lock::Immediate);
    if (!transaction.active()) return -1;
    std::unordered_map<std::string, int> counts;
    int total = 0;
    for (const auto &listen : listens) {
        // Include staged rows. Only genuinely absent pairs may contribute to the committed count.
        auto stmt = prepareChecked("SELECT destination_id FROM scrobble_delivery "
                                   "WHERE generation_id=? AND listen_id=?");
        if (!stmt) return -1;
        stmt->bind(1, m_generation);
        stmt->bind(2, listen.id);
        std::unordered_set<std::string> existing;
        while (true) {
            auto row = stmt->step();
            if (!row) {
                recordError(row.error());
                return -1;
            }
            if (!*row) break;
            existing.emplace(stmt->columnTextView(0));
        }
        std::vector<std::string> missing;
        for (const auto &destination : destinations)
            if (!existing.contains(destination)) missing.push_back(destination);
        const int inserted = owe(listen, missing);
        if (inserted < 0) return -1;
        if (static_cast<std::size_t>(inserted) != missing.size()) {
            m_error = "Could not queue the selected listen";
            return -1;
        }
        for (const auto &destination : missing) ++counts[destination];
        total += inserted;
    }
    if (!transaction.commit()) return -1;
    added = std::move(counts);
    return total;
}

int ScrobbleDeliveryStore::owe(const Listen &listen, const std::vector<std::string> &destinations, bool ready)
{
    if (destinations.empty()) return 0;
    try {
        if (muzaiten::musicdata::TypeId::parse(listen.id).prefix != "listen") return -1;
    } catch (const std::exception &) {
        return -1;
    }
    ScopedSavepoint transaction(m_db, &m_error, ScopedSavepoint::Lock::Deferred);
    if (!transaction.active()) return -1;
    auto stmt = prepareChecked(R"(INSERT INTO scrobble_delivery
        (generation_id,listen_id,destination_id,listened_at,track,ready) VALUES(?,?,?,?,?,?)
        ON CONFLICT(generation_id,listen_id,destination_id) DO NOTHING)");
    if (!stmt) return -1;
    const std::string snapshot = submissionSnapshot(listen.track);
    int inserted = 0;
    for (const auto &destination : destinations) {
        stmt->resetAndClear();
        stmt->bind(1, m_generation);
        stmt->bind(2, listen.id);
        stmt->bind(3, destination);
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

bool ScrobbleDeliveryStore::seedLegacy(std::int64_t id, std::int64_t listenedAt, const Track &track,
                                       const std::string &destination, bool sent)
{
    if (!m_ready || m_generation != legacyGeneration || id <= 0 || destination.empty()) return false;
    auto stmt = prepareChecked(R"(INSERT INTO scrobble_delivery
        (generation_id,listen_id,destination_id,listened_at,track,ready,sent) VALUES(?,?,?,?,?,1,?)
        ON CONFLICT(generation_id,listen_id,destination_id) DO NOTHING)");
    if (!stmt) return false;
    const std::string snapshot = submissionSnapshot(track);
    stmt->bind(1, m_generation);
    stmt->bind(2, "legacy:" + std::to_string(id));
    stmt->bind(3, destination);
    stmt->bind(4, listenedAt);
    stmt->bindBlob(5, toSpan(snapshot));
    stmt->bind(6, sent ? 1 : 0);
    if (auto res = stmt->exec(); !res) return recordError(res.error());
    return true;
}

bool ScrobbleDeliveryStore::accept(const std::string &listenId)
{
    auto stmt = prepareChecked("UPDATE scrobble_delivery SET ready=1 WHERE generation_id=? AND listen_id=?");
    if (!stmt) return false;
    stmt->bind(1, m_generation);
    stmt->bind(2, listenId);
    if (auto res = stmt->exec(); !res) return recordError(res.error());
    return true;
}

bool ScrobbleDeliveryStore::discard(const std::string &listenId)
{
    return erase("listen_id=? AND ready=0", listenId) >= 0;
}

std::vector<std::string> ScrobbleDeliveryStore::staged(int limit) const
{
    std::vector<std::string> ids;
    auto stmt = prepareChecked(R"(SELECT DISTINCT listen_id FROM scrobble_delivery
        WHERE generation_id=? AND ready=0 ORDER BY listen_id LIMIT ?)");
    if (!stmt) return ids;
    stmt->bind(1, m_generation);
    stmt->bind(2, limit);
    while (true) {
        auto row = stmt->step();
        if (!row) {
            recordError(row.error());
            break;
        }
        if (!*row) break;
        ids.emplace_back(stmt->columnTextView(0));
    }
    return ids;
}

bool ScrobbleDeliveryStore::stageSessionListen(const SessionListen &row)
{
    muzaiten::native::Json value = muzaiten::native::Json::object();
    value["extension"] = row.extension;
    value["session"] = row.session;
    value["recording"] = row.recording;
    value["occurrence"] = row.occurrence;
    value["connection"] = row.connection;
    value["run"] = m_sessionListenRun;
    return setMetaValue(sessionListenPrefix + row.listen, muzaiten::native::dumpJson(value));
}

std::expected<std::optional<ScrobbleDeliveryStore::SessionListen>, std::string> ScrobbleDeliveryStore::nextSessionListen() const
{
    auto stmt = prepareChecked(R"(SELECT key,value FROM scrobble_meta
        WHERE generation_id=? AND key>=? AND key<? ORDER BY key)");
    if (!stmt) return std::unexpected(m_error);
    stmt->bind(1, m_generation);
    stmt->bind(2, sessionListenPrefix);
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
        if (muzaiten::native::getString(body, "run") == m_sessionListenRun) continue;
        const std::string_view keyView = stmt->columnTextView(0);
        SessionListen result{
            std::string(keyView.substr(sessionListenPrefix.size())),
            muzaiten::native::getString(body, "extension"),
            muzaiten::native::getString(body, "session"),
            muzaiten::native::getString(body, "recording"),
            muzaiten::native::getString(body, "occurrence"),
            muzaiten::native::getString(body, "connection")};
        if (result.listen.empty() || result.extension.empty() || result.session.empty())
            return std::unexpected(std::string("Invalid staged session and listen association"));
        return result;
    }
    return std::nullopt;
}

bool ScrobbleDeliveryStore::retireSessionListen(const std::string &listen)
{
    auto stmt = prepareChecked("DELETE FROM scrobble_meta WHERE generation_id=? AND key=?");
    if (!stmt) return false;
    stmt->bind(1, m_generation);
    stmt->bind(2, sessionListenPrefix + listen);
    if (auto res = stmt->exec(); !res) return recordError(res.error());
    return true;
}

std::expected<ScrobbleDeliveryStore::UnsentBatch, std::string> ScrobbleDeliveryStore::readUnsentBatch(
    const std::string &destination, int limit) const
{
    if (!m_ready || destination.empty()) {
        return std::unexpected(std::string("Scrobble delivery store is not open"));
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
    stmt->bind(1, m_generation);
    stmt->bind(2, destination);
    stmt->bind(3, limit);
    while (true) {
        auto row = stmt->step();
        if (!row) {
            recordError(row.error());
            return std::unexpected(m_error);
        }
        if (!*row) break;
        const auto parsedSnap = muzaiten::native::parseJson(blobView(stmt->columnBlobView(2)));
        const muzaiten::native::Json emptyObj = muzaiten::native::Json::object();
        batch.rows.push_back({
            std::string(stmt->columnTextView(0)),
            stmt->columnInt64(1),
            ListenHistoryStore::trackFromSnapshot((parsedSnap && parsedSnap->is_object()) ? *parsedSnap : emptyObj)});
    }
    return batch;
}

std::vector<ScrobbleDeliveryStore::Listen> ScrobbleDeliveryStore::unsent(const std::string &destination, int limit) const
{
    if (!m_ready || destination.empty() || limit <= 0) return {};
    const auto batch = readUnsentBatch(destination, limit);
    return batch ? batch->rows : std::vector<Listen>{};
}

std::string ScrobbleDeliveryStore::serializePendingAck(const ScrobblePendingAck &ack)
{
    return serializePendingAckImpl(ack);
}

std::expected<ScrobblePendingAck, std::string> ScrobbleDeliveryStore::parsePendingAck(std::string_view raw)
{
    return parsePendingAckImpl(raw);
}

std::expected<std::int64_t, std::string> ScrobbleDeliveryStore::readQueueEpochInTx(
    const std::string &generation, const std::string &destination) const
{
    if (!m_ready || generation.empty() || destination.empty()) {
        return std::unexpected(std::string("Scrobble delivery store is not open"));
    }
    auto stmt = prepareChecked("SELECT value FROM scrobble_meta WHERE generation_id=? AND key=?");
    if (!stmt) return std::unexpected(m_error);
    stmt->bind(1, generation);
    stmt->bind(2, queueEpochKey(destination));
    auto row = stmt->step();
    if (!row) {
        recordError(row.error());
        return std::unexpected(m_error);
    }
    if (!*row) {
        return std::int64_t(0);
    }
    std::int64_t epoch = 0;
    if (!parseNonNegativeInt64(stmt->columnTextView(0), epoch)) {
        return std::unexpected(std::string("Invalid scrobble queue epoch"));
    }
    return epoch;
}

std::expected<std::int64_t, std::string> ScrobbleDeliveryStore::queueEpoch(const std::string &destination) const
{
    return readQueueEpochInTx(epochGeneration(), destination);
}

std::expected<std::optional<ScrobblePendingAck>, std::string> ScrobbleDeliveryStore::loadPendingAck(
    const std::string &destination) const
{
    if (!m_ready || destination.empty()) {
        return std::unexpected(std::string("Scrobble delivery store is not open"));
    }
    auto stmt = prepareChecked("SELECT value FROM scrobble_meta WHERE generation_id=? AND key=?");
    if (!stmt) return std::unexpected(m_error);
    stmt->bind(1, epochGeneration());
    stmt->bind(2, pendingAckKey(destination));
    auto row = stmt->step();
    if (!row) {
        recordError(row.error());
        return std::unexpected(m_error);
    }
    if (!*row) {
        return std::nullopt;
    }
    const std::string_view raw = stmt->columnTextView(0);
    if (raw.empty()) return std::nullopt;
    const auto parsed = parsePendingAck(raw);
    if (!parsed) return std::unexpected(parsed.error());
    return *parsed;
}

PendingAckWriteResult ScrobbleDeliveryStore::savePendingAck(const std::string &destination,
                                                            const ScrobblePendingAck &ack)
{
    if (!m_ready || destination.empty() || ack.routeDigest.empty() || !ack.queueEpoch.isValid() || ack.isEmpty()) {
        m_error = "Invalid scrobble pending acknowledgement";
        return PendingAckWriteResult::Failed;
    }
    auto tx = SqliteTransaction::begin(m_db, SqliteTransaction::Mode::Immediate);
    if (!tx) {
        recordError(tx.error());
        return PendingAckWriteResult::Failed;
    }

    const std::string gen = epochGeneration();
    const auto currentEpoch = readQueueEpochInTx(gen, destination);
    if (!currentEpoch) {
        recordError(currentEpoch.error());
        return PendingAckWriteResult::Failed;
    }
    if (*currentEpoch != ack.queueEpoch.deliveryEpoch) {
        return PendingAckWriteResult::StaleEpoch;
    }
    const std::string key = pendingAckKey(destination);
    const std::string serialized = serializePendingAck(ack);
    {
        auto stmt = prepareChecked(R"(INSERT INTO scrobble_meta VALUES(?,?,?)
            ON CONFLICT(generation_id,key) DO UPDATE SET value=excluded.value)");
        if (!stmt) return PendingAckWriteResult::Failed;
        stmt->bind(1, gen);
        stmt->bind(2, key);
        stmt->bind(3, serialized);
        if (auto res = stmt->exec(); !res) {
            recordError(res.error());
            return PendingAckWriteResult::Failed;
        }
    }
    {
        auto verify = prepareChecked("SELECT value FROM scrobble_meta WHERE generation_id=? AND key=?");
        if (!verify) return PendingAckWriteResult::Failed;
        verify->bind(1, gen);
        verify->bind(2, key);
        auto row = verify->step();
        if (!row) {
            recordError(row.error());
            return PendingAckWriteResult::Failed;
        }
        if (!*row || verify->columnTextView(0) != serialized) {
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

bool ScrobbleDeliveryStore::clearPendingAck(const std::string &destination)
{
    if (!m_ready) return false;
    if (destination.empty()) return true;
    auto tx = SqliteTransaction::begin(m_db, SqliteTransaction::Mode::Immediate);
    if (!tx) return recordError(tx.error());
    const std::string key = pendingAckKey(destination);
    const std::vector<std::string> gens = (m_legacyBridge && m_generation != legacyGeneration)
        ? std::vector<std::string>{m_generation, legacyGeneration}
        : std::vector<std::string>{epochGeneration()};
    for (const std::string &gen : gens) {
        {
            auto del = prepareChecked("DELETE FROM scrobble_meta WHERE generation_id=? AND key=?");
            if (!del) return false;
            del->bind(1, gen);
            del->bind(2, key);
            if (auto res = del->exec(); !res) return recordError(res.error());
        }
        {
            auto verify = prepareChecked("SELECT COUNT(*) FROM scrobble_meta WHERE generation_id=? AND key=?");
            if (!verify) return false;
            verify->bind(1, gen);
            verify->bind(2, key);
            auto row = verify->step();
            if (!row) return recordError(row.error());
            if (!*row || verify->columnInt(0) != 0) return false;
        }
    }
    if (auto res = tx->commit(); !res) return recordError(res.error());
    return true;
}

DeliverySettlement ScrobbleDeliveryStore::settleDeliveredImpl(const std::string &destination,
                                                              const std::vector<std::string> &ids,
                                                              bool requireAllPresent, int *settledCount,
                                                              std::optional<std::int64_t> expectedQueueEpoch)
{
    if (settledCount) *settledCount = 0;
    if (!m_ready || destination.empty()) {
        recordError("Scrobble delivery store is unavailable");
        return DeliverySettlement::Failed;
    }
    if (ids.empty()) return DeliverySettlement::Settled;

    std::vector<std::string> uniqueIds;
    std::unordered_set<std::string> seen;
    uniqueIds.reserve(ids.size());
    for (const auto &id : ids) {
        if (id.empty()) {
            recordError("Invalid listen id for delivery acknowledgement");
            return DeliverySettlement::Failed;
        }
        if (seen.insert(id).second) {
            uniqueIds.push_back(id);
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
            recordError(currentEpoch.error());
            return DeliverySettlement::Failed;
        }
        if (*currentEpoch != *expectedQueueEpoch) {
            return DeliverySettlement::StaleEpoch;
        }
    }

    int updated = 0;
    int presentReady = 0;
    int remainingUnsent = 0;
    constexpr std::size_t kChunkSize = 400;
    for (std::size_t offset = 0; offset < uniqueIds.size(); offset += kChunkSize) {
        const std::size_t count = std::min(kChunkSize, uniqueIds.size() - offset);
        const std::string marks = sqlPlaceholders(count);

        {
            auto stmt = prepareChecked(
                "UPDATE scrobble_delivery SET sent=1 "
                "WHERE generation_id=? AND destination_id=? AND ready=1 AND sent=0 AND listen_id IN (" + marks + ")");
            if (!stmt) return DeliverySettlement::Failed;
            stmt->bind(1, m_generation);
            stmt->bind(2, destination);
            for (std::size_t i = 0; i < count; ++i) {
                stmt->bind(static_cast<int>(3 + i), uniqueIds[offset + i]);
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
            verify->bind(1, m_generation);
            verify->bind(2, destination);
            for (std::size_t i = 0; i < count; ++i) {
                verify->bind(static_cast<int>(3 + i), uniqueIds[offset + i]);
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

    if (remainingUnsent > 0 || (requireAllPresent && static_cast<std::size_t>(presentReady) != uniqueIds.size())) {
        recordError("Could not persist scrobble delivery acknowledgement");
        return DeliverySettlement::Failed;
    }

    if (auto res = tx->commit(); !res) {
        recordError(res.error());
        return DeliverySettlement::Failed;
    }
    if (settledCount) *settledCount = updated;
    return (static_cast<std::size_t>(presentReady) == uniqueIds.size()
            && static_cast<std::size_t>(updated) == uniqueIds.size())
        ? DeliverySettlement::Settled
        : DeliverySettlement::ClearedOrAlreadySent;
}

DeliverySettlement ScrobbleDeliveryStore::settleDelivered(const std::string &destination,
                                                          const std::vector<std::string> &ids,
                                                          int *settledCount,
                                                          std::optional<std::int64_t> expectedQueueEpoch)
{
    return settleDeliveredImpl(destination, ids, /*requireAllPresent=*/false, settledCount, expectedQueueEpoch);
}

bool ScrobbleDeliveryStore::markSent(const std::string &destination, const std::vector<std::string> &ids)
{
    return settleDeliveredImpl(destination, ids, /*requireAllPresent=*/true, nullptr) != DeliverySettlement::Failed;
}

int ScrobbleDeliveryStore::count(const std::string &destination, bool sent) const
{
    auto stmt = prepareChecked(R"(SELECT count(*) FROM scrobble_delivery
        WHERE generation_id=? AND destination_id=? AND ready=1 AND sent=?)");
    if (!stmt) return -1;
    stmt->bind(1, m_generation);
    stmt->bind(2, destination);
    stmt->bind(3, sent ? 1 : 0);
    auto row = stmt->step();
    if (!row) {
        recordError(row.error());
        return -1;
    }
    return *row ? stmt->columnInt(0) : -1;
}

int ScrobbleDeliveryStore::erase(std::string_view condition, const std::string &id)
{
    std::string sql = "DELETE FROM scrobble_delivery WHERE generation_id=? AND ";
    sql.append(condition);
    auto stmt = prepareChecked(sql);
    if (!stmt) return -1;
    stmt->bind(1, m_generation);
    stmt->bind(2, id);
    if (auto res = stmt->exec(); !res) {
        recordError(res.error());
        return -1;
    }
    return m_db.changes();
}

int ScrobbleDeliveryStore::clearPending(const std::vector<std::string> &destinations)
{
    ScopedSavepoint batch(m_db, &m_error, ScopedSavepoint::Lock::Deferred);
    if (!batch.active()) return -1;
    std::unordered_set<std::string> seen;
    int total = 0;
    for (const std::string &destination : destinations) {
        if (destination.empty() || !seen.insert(destination).second) continue;
        const int cleared = clearPending(destination);
        if (cleared < 0) return -1;
        total += cleared;
    }
    return batch.commit() ? total : -1;
}

int ScrobbleDeliveryStore::clearPending(const std::string &destination)
{
    ScopedSavepoint tx(m_db, &m_error, ScopedSavepoint::Lock::Deferred);
    if (!tx.active()) return -1;
    const int cleared = erase("destination_id=? AND sent=0", destination);
    if (cleared < 0) return -1;
    {
        auto verify = prepareChecked(
            "SELECT COUNT(*) FROM scrobble_delivery WHERE generation_id=? AND destination_id=? AND sent=0");
        if (!verify) return -1;
        verify->bind(1, m_generation);
        verify->bind(2, destination);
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
        delAck->bind(1, m_generation);
        delAck->bind(2, pendingAckKey(destination));
        if (auto res = delAck->exec(); !res) { recordError(res.error()); return -1; }
    }
    std::int64_t maxEpoch = 0;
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
            upd->bind(1, legacyGeneration);
            upd->bind(2, destination);
            if (auto res = upd->exec(); !res) { recordError(res.error()); return -1; }
            bridgedCleared = m_db.changes();
        }
        {
            auto verify = prepareChecked(
                "SELECT COUNT(*) FROM scrobble_delivery WHERE generation_id=? AND destination_id=? AND ready=1 AND sent=0");
            if (!verify) return -1;
            verify->bind(1, legacyGeneration);
            verify->bind(2, destination);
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
            delAck->bind(1, legacyGeneration);
            delAck->bind(2, pendingAckKey(destination));
            if (auto res = delAck->exec(); !res) { recordError(res.error()); return -1; }
        }
        const auto bridgedCur = readQueueEpochInTx(legacyGeneration, destination);
        if (!bridgedCur) { m_error = bridgedCur.error(); return -1; }
        maxEpoch = std::max(maxEpoch, *bridgedCur);
    }
    const std::string nextEpoch = std::to_string(maxEpoch + 1);
    const std::string epochKey = queueEpochKey(destination);
    const std::vector<std::string> epochGens = (m_legacyBridge && m_generation != legacyGeneration)
        ? std::vector<std::string>{m_generation, legacyGeneration}
        : std::vector<std::string>{m_generation};
    auto upsert = prepareChecked(R"(INSERT INTO scrobble_meta VALUES(?,?,?)
        ON CONFLICT(generation_id,key) DO UPDATE SET value=excluded.value)");
    if (!upsert) return -1;
    for (const std::string &gen : epochGens) {
        upsert->resetAndClear();
        upsert->bind(1, gen);
        upsert->bind(2, epochKey);
        upsert->bind(3, nextEpoch);
        if (auto res = upsert->exec(); !res) { recordError(res.error()); return -1; }
    }
    return tx.commit() ? (cleared + bridgedCleared) : -1;
}

int ScrobbleDeliveryStore::forgetDestination(const std::string &destination)
{
    ScopedSavepoint tx(m_db, &m_error, ScopedSavepoint::Lock::Deferred);
    if (!tx.active()) return -1;
    int removed = 0;
    {
        auto del = prepareChecked("DELETE FROM scrobble_delivery WHERE destination_id=?");
        if (!del) return -1;
        del->bind(1, destination);
        if (auto res = del->exec(); !res) { recordError(res.error()); return -1; }
        removed = m_db.changes();
    }
    {
        auto verify = prepareChecked("SELECT COUNT(*) FROM scrobble_delivery WHERE destination_id=?");
        if (!verify) return -1;
        verify->bind(1, destination);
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
        delAck->bind(1, pendingAckKey(destination));
        if (auto res = delAck->exec(); !res) { recordError(res.error()); return -1; }
    }
    const std::vector<std::string> epochGens = (m_generation != legacyGeneration)
        ? std::vector<std::string>{m_generation, legacyGeneration}
        : std::vector<std::string>{m_generation};
    std::int64_t maxEpoch = 0;
    for (const std::string &gen : epochGens) {
        const auto cur = readQueueEpochInTx(gen, destination);
        if (!cur) { m_error = cur.error(); return -1; }
        maxEpoch = std::max(maxEpoch, *cur);
    }
    const std::string nextEpoch = std::to_string(maxEpoch + 1);
    const std::string epochKey = queueEpochKey(destination);
    auto upsert = prepareChecked(R"(INSERT INTO scrobble_meta VALUES(?,?,?)
        ON CONFLICT(generation_id,key) DO UPDATE SET value=excluded.value)");
    if (!upsert) return -1;
    for (const std::string &gen : epochGens) {
        upsert->resetAndClear();
        upsert->bind(1, gen);
        upsert->bind(2, epochKey);
        upsert->bind(3, nextEpoch);
        if (auto res = upsert->exec(); !res) { recordError(res.error()); return -1; }
    }
    return tx.commit() ? removed : -1;
}

std::vector<ListenHistoryStore::Delivery> ScrobbleDeliveryStore::deliveries(const std::string &id) const
{
    std::vector<ListenHistoryStore::Delivery> found;
    if (auto stmt = prepareChecked(R"(SELECT destination_id,sent FROM scrobble_delivery
        WHERE generation_id=? AND listen_id=? AND ready=1 ORDER BY destination_id)")) {
        stmt->bind(1, m_generation);
        stmt->bind(2, id);
        while (true) {
            auto row = stmt->step();
            if (!row) { recordError(row.error()); break; }
            if (!*row) break;
            found.push_back({std::string(stmt->columnTextView(0)), stmt->columnInt(1) != 0});
        }
    }
    if (m_legacyBridge) {
        if (auto stmt = prepareChecked(R"(SELECT d.destination_id,d.sent FROM scrobble_meta m
            JOIN scrobble_delivery d ON d.generation_id=m.generation_id AND d.listen_id=m.value
            WHERE m.generation_id=? AND m.key=? AND d.ready=1 ORDER BY d.destination_id)")) {
            stmt->bind(1, legacyGeneration);
            stmt->bind(2, "listen/" + id);
            while (true) {
                auto row = stmt->step();
                if (!row) { recordError(row.error()); break; }
                if (!*row) break;
                std::string target(stmt->columnTextView(0));
                const bool sent = stmt->columnInt(1) != 0;
                const auto existing = std::ranges::find(found, target, &ListenHistoryStore::Delivery::destinationId);
                if (existing == found.end()) found.push_back({std::move(target), sent});
                else existing->sent = existing->sent || sent;
            }
        }
    }
    return found;
}

int ScrobbleDeliveryStore::countWithLegacy(const std::string &destination, bool sent) const
{
    const int native = count(destination, sent);
    if (!m_legacyBridge) return native;
    if (auto stmt = prepareChecked("SELECT count(*) FROM scrobble_delivery WHERE generation_id=?"
            " AND destination_id=? AND ready=1 AND sent=?")) {
        stmt->bind(1, legacyGeneration);
        stmt->bind(2, destination);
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

std::string ScrobbleDeliveryStore::metaValue(const std::string &key) const
{
    const auto found = tryMetaValue(key);
    return (found && *found) ? **found : std::string{};
}

std::expected<std::optional<std::string>, std::string> ScrobbleDeliveryStore::tryMetaValue(const std::string &key) const
{
    if (!m_ready) return std::unexpected(std::string("Scrobble delivery store is not open"));
    auto stmt = prepareChecked("SELECT value FROM scrobble_meta WHERE generation_id=? AND key=?");
    if (!stmt) return std::unexpected(m_error);
    stmt->bind(1, m_generation);
    stmt->bind(2, key);
    auto row = stmt->step();
    if (!row) {
        recordError(row.error());
        return std::unexpected(m_error);
    }
    if (!*row) return std::nullopt;
    return std::string(stmt->columnTextView(0));
}

bool ScrobbleDeliveryStore::setMetaValue(const std::string &key, const std::string &value)
{
    auto stmt = prepareChecked(R"(INSERT INTO scrobble_meta VALUES(?,?,?)
        ON CONFLICT(generation_id,key) DO UPDATE SET value=excluded.value)");
    if (!stmt) return false;
    stmt->bind(1, m_generation);
    stmt->bind(2, key);
    stmt->bind(3, value);
    if (auto res = stmt->exec(); !res) return recordError(res.error());
    return true;
}

bool ScrobbleDeliveryStore::removeMetaValue(const std::string &key)
{
    if (!m_ready) return false;
    auto stmt = prepareChecked("DELETE FROM scrobble_meta WHERE generation_id=? AND key=?");
    if (!stmt) return false;
    stmt->bind(1, m_generation);
    stmt->bind(2, key);
    if (auto res = stmt->exec(); !res) return recordError(res.error());
    return true;
}

void ScrobbleQueue::select(const StoreFile &legacy, const ScrobbleDeliveryPath &delivery,
                           const std::string &destination)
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
    m_delivery = delivery.isEmpty() || delivery.generation.empty()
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
    } else if (!m_destination.empty()) {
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

bool ScrobbleQueue::isDestinationIsolated(const std::string &destination) const
{
    return !destination.empty() && m_isolatedDestinations.contains(destination);
}

std::vector<ScrobbleDeliveryStore::Listen> ScrobbleQueue::unsent(const std::string &destination, int limit) const
{
    if (!isOpen() || isDestinationIsolated(destination)) return {};
    auto found = m_bridge ? m_bridge->unsent(destination, limit) : std::vector<ScrobbleDeliveryStore::Listen>{};
    const int remaining = limit - static_cast<int>(found.size());
    if (remaining <= 0) return found;
    if (m_delivery) {
        auto extra = m_delivery->unsent(destination, remaining);
        found.insert(found.end(), std::make_move_iterator(extra.begin()), std::make_move_iterator(extra.end()));
        return found;
    }
    for (const auto &row : m_legacy->unsent(destination, remaining))
        found.push_back({std::to_string(row.id), row.listenedAtSecs, row.track});
    return found;
}

std::expected<ScrobbleQueue::UnsentBatch, std::string> ScrobbleQueue::readUnsentBatch(
    const std::string &destination, int limit) const
{
    if (!isOpen() || isDestinationIsolated(destination)) {
        return std::unexpected(std::string("Scrobble store is not open"));
    }
    if (destination.empty()) return UnsentBatch{};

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
                    result.rows.insert(result.rows.end(), localBatch->rows.begin(), localBatch->rows.end());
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
                    result.rows.push_back({std::to_string(row.id), row.listenedAtSecs, row.track});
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
                result.rows.push_back({std::to_string(row.id), row.listenedAtSecs, row.track});
            }
            return result;
        }
        return std::unexpected(std::string("Scrobble store is not open"));
    }
    return std::unexpected(std::string("Scrobble backlog changed during read"));
}

std::expected<ScrobbleQueueEpoch, std::string> ScrobbleQueue::queueEpoch(const std::string &destination) const
{
    if (destination.empty()) return ScrobbleQueueEpoch{};
    if (m_bridge && m_bridge->isOpen()) {
        const auto deliveryEpoch = m_bridge->queueEpoch(destination);
        if (!deliveryEpoch) return std::unexpected(deliveryEpoch.error());
        std::int64_t legacyEpoch = 0;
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
    return std::unexpected(std::string("Scrobble store is not open"));
}

DeliverySettlement ScrobbleQueue::settleDelivered(const std::string &destination,
                                                  const std::vector<std::string> &ids,
                                                  int *settledCount,
                                                  std::vector<std::string> *remainingIds,
                                                  std::optional<ScrobbleQueueEpoch> expectedQueueEpoch)
{
    if (settledCount) *settledCount = 0;
    if (remainingIds) *remainingIds = ids;
    if (ids.empty()) {
        if (remainingIds) remainingIds->clear();
        return DeliverySettlement::Settled;
    }
    if (!isOpen() || isDestinationIsolated(destination)) return DeliverySettlement::Failed;
    std::vector<std::string> local, bridged;
    for (const auto &id : ids) {
        if (id.starts_with("legacy:")) bridged.push_back(id);
        else local.push_back(id);
    }
    if (!bridged.empty() && !m_bridge) return DeliverySettlement::Failed;
    std::vector<std::int64_t> legacyIds;
    if (!local.empty() && !m_delivery) {
        if (!m_legacy) return DeliverySettlement::Failed;
        legacyIds.reserve(local.size());
        for (const auto &id : local) {
            std::int64_t parsed = 0;
            if (!parsePositiveInt64(id, parsed)) return DeliverySettlement::Failed;
            legacyIds.push_back(parsed);
        }
    }

    int totalSettled = 0;
    DeliverySettlement outcome = DeliverySettlement::Settled;
    if (!bridged.empty()) {
        if (expectedQueueEpoch.has_value() && !m_delivery && m_legacy && m_legacy->isOpen()) {
            const auto legEpoch = m_legacy->queueEpoch(destination);
            if (!legEpoch) return DeliverySettlement::Failed;
            if (*legEpoch != expectedQueueEpoch->legacyEpoch) {
                if (remainingIds) remainingIds->clear();
                return DeliverySettlement::StaleEpoch;
            }
        }
        int count = 0;
        const std::optional<std::int64_t> deliveryEpoch = expectedQueueEpoch
            ? std::optional<std::int64_t>(expectedQueueEpoch->deliveryEpoch)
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
                std::vector<std::string> unsettled = bridged;
                unsettled.insert(unsettled.end(), local.begin(), local.end());
                *remainingIds = std::move(unsettled);
            }
            return DeliverySettlement::Failed;
        }
        totalSettled += count;
        if (part != DeliverySettlement::Settled) outcome = DeliverySettlement::ClearedOrAlreadySent;
    }
    if (!local.empty()) {
        int count = 0;
        const std::optional<std::int64_t> deliveryEpoch = expectedQueueEpoch
            ? std::optional<std::int64_t>(expectedQueueEpoch->deliveryEpoch)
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

bool ScrobbleQueue::markSent(const std::string &destination, const std::vector<std::string> &ids)
{
    if (ids.empty()) return true;
    if (!isOpen() || isDestinationIsolated(destination)) return false;
    std::vector<std::string> local, bridged;
    for (const auto &id : ids) {
        if (id.starts_with("legacy:")) bridged.push_back(id);
        else local.push_back(id);
    }
    if (!bridged.empty() && !m_bridge) return false;
    std::vector<std::int64_t> legacyIds;
    if (!local.empty() && !m_delivery) {
        if (!m_legacy) return false;
        legacyIds.reserve(local.size());
        for (const auto &id : local) {
            std::int64_t parsed = 0;
            if (!parsePositiveInt64(id, parsed)) return false;
            legacyIds.push_back(parsed);
        }
    }
    if (!bridged.empty() && !m_bridge->markSent(destination, bridged)) return false;
    if (local.empty()) return true;
    if (m_delivery) return m_delivery->markSent(destination, local);
    return m_legacy->markSent(destination, legacyIds);
}

int ScrobbleQueue::pendingCount(const std::string &destination) const
{
    if (!isOpen() || isDestinationIsolated(destination)) return 0;
    return m_delivery ? m_delivery->countWithLegacy(destination, false) : m_legacy->pendingCount(destination);
}

std::expected<std::optional<ScrobblePendingAck>, std::string> ScrobbleQueue::loadPendingAck(
    const std::string &destination) const
{
    if (destination.empty()) return std::nullopt;
    if (m_bridge && m_bridge->isOpen()) return m_bridge->loadPendingAck(destination);
    if (m_delivery && m_delivery->isOpen()) return m_delivery->loadPendingAck(destination);
    if (m_legacy && m_legacy->isOpen()) return m_legacy->loadPendingAck(destination);
    return std::unexpected(std::string("Scrobble store is not open"));
}

PendingAckWriteResult ScrobbleQueue::savePendingAck(const std::string &destination, const ScrobblePendingAck &ack)
{
    if (destination.empty() || ack.routeDigest.empty() || !ack.queueEpoch.isValid() || ack.isEmpty()) {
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

bool ScrobbleQueue::clearPendingAck(const std::string &destination)
{
    if (destination.empty()) return true;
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

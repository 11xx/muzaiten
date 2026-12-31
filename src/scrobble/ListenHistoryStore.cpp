#include "scrobble/ListenHistoryStore.h"
#include "scrobble/ScrobbleDeliveryStore.h"
#include "core/ThreadGuard.h"
#include "db/WalCheckpointer.h"
#include "native/Crypto.h"
#include "native/Fs.h"
#include "native/Json.h"
#include "native/ScopeGuard.h"
#include "native/Utf8.h"

#include <algorithm>
#include <charconv>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unistd.h>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace {

using muzaiten::native::SqliteDb;
using muzaiten::native::SqliteErrorCapture;
using muzaiten::native::SqliteOpenOptions;
using muzaiten::native::SqliteSavepoint;
using muzaiten::native::SqliteStmt;
using muzaiten::native::SqliteTransaction;

// Marks the one-time move from the fixed owed_*/sent_* columns to row-based
// delivery state. Its own key rather than the schema version, because the
// version is rewritten unconditionally on every open and so cannot say whether
// a particular one-time conversion has already run.
constexpr std::string_view kDeliveryMigrationKey = "deliveriesMigratedFromLegacyFlags";

std::span<const uint8_t> toSpan(std::string_view bytes)
{
    return {reinterpret_cast<const uint8_t *>(bytes.data()), bytes.size()};
}

bool bindOptionalText(SqliteStmt &stmt, int index, std::string_view value)
{
    if (value.empty()) {
        return stmt.bindNull(index);
    }
    return stmt.bind(index, value);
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

void recordErrorMessage(std::string_view message)
{
    SqliteErrorCapture::record(message);
}

bool execChecked(SqliteDb &db, std::string_view sql, std::string *errorOut = nullptr)
{
    if (auto res = db.exec(sql); !res) {
        if (errorOut != nullptr) *errorOut = res.error();
        SqliteErrorCapture::record(res.error());
        return false;
    }
    return true;
}

std::optional<SqliteStmt> prepareChecked(SqliteDb &db, std::string_view sql, std::string *errorOut = nullptr)
{
    auto stmt = db.prepare(sql);
    if (!stmt) {
        if (errorOut != nullptr) *errorOut = stmt.error();
        SqliteErrorCapture::record(stmt.error());
        return std::nullopt;
    }
    return std::move(*stmt);
}

std::expected<bool, std::string> stepChecked(SqliteStmt &stmt, std::string *errorOut = nullptr)
{
    auto res = stmt.step();
    if (!res) {
        if (errorOut != nullptr) *errorOut = res.error();
        SqliteErrorCapture::record(res.error());
    }
    return res;
}

bool execStmtChecked(SqliteStmt &stmt, std::string *errorOut = nullptr)
{
    if (auto res = stmt.exec(); !res) {
        if (errorOut != nullptr) *errorOut = res.error();
        SqliteErrorCapture::record(res.error());
        return false;
    }
    return true;
}

class ScopedSavepoint final {
public:
    enum class Lock { Deferred, Immediate };

    ScopedSavepoint(SqliteDb &db, std::string *error, Lock lock = Lock::Deferred)
        : m_error(error)
    {
        if (lock == Lock::Immediate) {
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

    bool rollback()
    {
        if (!active()) return true;
        auto rb = m_sp->rollback();
        if (!rb) {
            recordFailure(rb.error());
            return false;
        }
        if (m_tx) {
            if (auto res = m_tx->rollback(); !res) {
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

std::string mainPendingAckKey(const std::string &destinationId)
{
    return "pending-ack/" + destinationId;
}

std::string mainQueueEpochKey(const std::string &destinationId)
{
    return "queue-epoch/" + destinationId;
}

std::expected<std::int64_t, std::string> readMainQueueEpochInTx(SqliteDb &db, const std::string &destinationId)
{
    std::string err;
    auto stmt = prepareChecked(db, "SELECT value FROM meta WHERE key = ?", &err);
    if (!stmt) return std::unexpected(err);
    stmt->bind(1, mainQueueEpochKey(destinationId));
    auto row = stepChecked(*stmt, &err);
    if (!row) return std::unexpected(err);
    if (!*row) return std::int64_t(0);
    std::int64_t epoch = 0;
    if (!parseNonNegativeInt64(stmt->columnTextView(0), epoch)) {
        return std::unexpected(std::string("Invalid scrobble queue epoch"));
    }
    return epoch;
}

bool writeMainQueueEpochInTx(SqliteDb &db, const std::string &destinationId, std::int64_t epoch, std::string *error)
{
    const std::string key = mainQueueEpochKey(destinationId);
    const std::string value = std::to_string(epoch);
    {
        auto stmt = prepareChecked(db,
            "INSERT INTO meta(key, value) VALUES(?, ?) "
            "ON CONFLICT(key) DO UPDATE SET value = excluded.value", error);
        if (!stmt) return false;
        stmt->bind(1, key);
        stmt->bind(2, value);
        if (!execStmtChecked(*stmt, error)) return false;
    }
    {
        auto verify = prepareChecked(db, "SELECT value FROM meta WHERE key = ?", error);
        if (!verify) return false;
        verify->bind(1, key);
        auto row = stepChecked(*verify, error);
        if (!row) return false;
        if (!*row || verify->columnTextView(0) != value) {
            if (error) *error = "Could not update scrobble queue epoch";
            return false;
        }
    }
    return true;
}

std::expected<std::int64_t, std::string> readAdoptedQueueEpochInTx(SqliteDb &adoptedDb, const std::string &destinationId)
{
    auto stmt = adoptedDb.prepare(
        "SELECT value FROM scrobble_meta WHERE generation_id='legacy-installation' AND key = ?");
    if (!stmt) return std::unexpected(stmt.error());
    stmt->bind(1, mainQueueEpochKey(destinationId));
    auto row = stmt->step();
    if (!row) return std::unexpected(row.error());
    if (!*row) return std::int64_t(0);
    std::int64_t epoch = 0;
    if (!parseNonNegativeInt64(stmt->columnTextView(0), epoch)) {
        return std::unexpected(std::string("Invalid bridged scrobble queue epoch"));
    }
    return epoch;
}

bool writeAdoptedQueueEpochInTx(SqliteDb &adoptedDb, const std::string &destinationId, std::int64_t epoch,
                                std::string *error)
{
    const std::string key = mainQueueEpochKey(destinationId);
    const std::string value = std::to_string(epoch);
    {
        auto stmt = adoptedDb.prepare(
            "INSERT INTO scrobble_meta(generation_id, key, value) VALUES('legacy-installation', ?, ?) "
            "ON CONFLICT(generation_id, key) DO UPDATE SET value = excluded.value");
        if (!stmt) {
            if (error) *error = stmt.error();
            return false;
        }
        stmt->bind(1, key);
        stmt->bind(2, value);
        if (auto res = stmt->exec(); !res) {
            if (error) *error = res.error();
            return false;
        }
    }
    {
        auto verify = adoptedDb.prepare(
            "SELECT value FROM scrobble_meta WHERE generation_id='legacy-installation' AND key = ?");
        if (!verify) {
            if (error) *error = verify.error();
            return false;
        }
        verify->bind(1, key);
        auto row = verify->step();
        if (!row) {
            if (error) *error = row.error();
            return false;
        }
        if (!*row || verify->columnTextView(0) != value) {
            if (error) *error = "Could not update bridged scrobble queue epoch";
            return false;
        }
    }
    return true;
}

void insertIfPresent(muzaiten::native::Json &object, std::string_view key, const std::string &value)
{
    if (!value.empty()) {
        object[std::string(key)] = value;
    }
}

void insertIfPositive(muzaiten::native::Json &object, std::string_view key, std::int64_t value)
{
    if (value > 0) {
        object[std::string(key)] = value;
    }
}

// Full track snapshot, so the history stays meaningful even if the file later
// leaves the library (the row columns only carry the scrobble-relevant core).
muzaiten::native::Json trackToJson(const Track &track)
{
    const auto display = track.persistedDisplayFields(Track::Destination::Private);
    muzaiten::native::Json json = muzaiten::native::Json::object();
    insertIfPresent(json, "path", track.path);
    insertIfPresent(json, "filename", track.filename);
    insertIfPresent(json, "title", display.title);
    insertIfPresent(json, "artist", display.artistName);
    insertIfPresent(json, "albumArtist", display.albumArtistName);
    insertIfPresent(json, "album", display.albumTitle);
    insertIfPresent(json, "date", track.date);
    insertIfPresent(json, "originalDate", track.originalDate);
    insertIfPositive(json, "trackNumber", track.trackNumber);
    insertIfPositive(json, "trackTotal", track.trackTotal);
    insertIfPositive(json, "discNumber", track.discNumber);
    insertIfPositive(json, "discTotal", track.discTotal);
    insertIfPositive(json, "durationMs", display.durationMs);
    insertIfPresent(json, "mbArtistId", track.musicBrainz.artistId);
    insertIfPresent(json, "mbAlbumArtistId", track.musicBrainz.albumArtistId);
    insertIfPresent(json, "mbReleaseId", track.musicBrainz.releaseId);
    insertIfPresent(json, "mbReleaseGroupId", track.musicBrainz.releaseGroupId);
    insertIfPresent(json, "mbRecordingId", track.musicBrainz.recordingId);
    insertIfPresent(json, "mbTrackId", track.musicBrainz.trackId);
    insertIfPresent(json, "mbWorkId", track.musicBrainz.workId);
    insertIfPresent(json, "codec", track.codec);
    insertIfPositive(json, "sampleRateHz", track.sampleRateHz);
    insertIfPositive(json, "bitrateKbps", track.bitrateKbps);
    insertIfPositive(json, "channels", track.channels);
    insertIfPositive(json, "bitDepth", track.bitDepth);
    return json;
}

Track trackFromJson(const muzaiten::native::Json &json)
{
    Track track;
    track.path = muzaiten::native::getString(json, "path");
    track.filename = muzaiten::native::getString(json, "filename");
    track.title = muzaiten::native::getString(json, "title");
    track.artistName = muzaiten::native::getString(json, "artist");
    track.albumArtistName = muzaiten::native::getString(json, "albumArtist");
    track.albumTitle = muzaiten::native::getString(json, "album");
    track.date = muzaiten::native::getString(json, "date");
    track.originalDate = muzaiten::native::getString(json, "originalDate");
    track.trackNumber = static_cast<int>(muzaiten::native::getInt64(json, "trackNumber", 0));
    track.trackTotal = static_cast<int>(muzaiten::native::getInt64(json, "trackTotal", 0));
    track.discNumber = static_cast<int>(muzaiten::native::getInt64(json, "discNumber", 0));
    track.discTotal = static_cast<int>(muzaiten::native::getInt64(json, "discTotal", 0));
    track.durationMs = static_cast<std::int64_t>(muzaiten::native::getDouble(json, "durationMs", 0.0));
    track.musicBrainz.artistId = muzaiten::native::getString(json, "mbArtistId");
    track.musicBrainz.albumArtistId = muzaiten::native::getString(json, "mbAlbumArtistId");
    track.musicBrainz.releaseId = muzaiten::native::getString(json, "mbReleaseId");
    track.musicBrainz.releaseGroupId = muzaiten::native::getString(json, "mbReleaseGroupId");
    track.musicBrainz.recordingId = muzaiten::native::getString(json, "mbRecordingId");
    track.musicBrainz.trackId = muzaiten::native::getString(json, "mbTrackId");
    track.musicBrainz.workId = muzaiten::native::getString(json, "mbWorkId");
    track.codec = muzaiten::native::getString(json, "codec");
    track.sampleRateHz = static_cast<int>(muzaiten::native::getInt64(json, "sampleRateHz", 0));
    track.bitrateKbps = static_cast<int>(muzaiten::native::getInt64(json, "bitrateKbps", 0));
    track.channels = static_cast<int>(muzaiten::native::getInt64(json, "channels", 0));
    track.bitDepth = static_cast<int>(muzaiten::native::getInt64(json, "bitDepth", 0));
    return track;
}

Track trackFromJsonView(std::string_view jsonView)
{
    const auto parsed = muzaiten::native::parseJson(jsonView);
    return (parsed && parsed->is_object()) ? trackFromJson(*parsed) : Track{};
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

std::string computePendingListenChecksum(const std::vector<std::int64_t> &sortedIds)
{
    std::string canonical;
    canonical.reserve(sortedIds.size() * 8);
    for (std::size_t i = 0; i < sortedIds.size(); ++i) {
        if (i > 0) canonical.push_back(',');
        canonical.append(std::to_string(sortedIds[i]));
    }
    return muzaiten::native::sha256Hex(canonical);
}

bool insertAndVerifyPendingOp(SqliteDb &adoptedDb, const std::string &opId, const std::string &kind,
                              const std::string &destinationId, std::int64_t cutoffListenId,
                              std::optional<std::int64_t> memberCount,
                              const std::optional<std::string> &memberChecksum,
                              std::string *error)
{
    {
        auto ins = adoptedDb.prepare(
            "INSERT INTO scrobble_bridge_pending_op("
            "op_id, kind, destination_id, cutoff_listen_id, "
            "adopted_applied, member_count, member_checksum) "
            "VALUES(?, ?, ?, ?, 1, ?, ?)");
        if (!ins) {
            if (error) *error = ins.error();
            return false;
        }
        ins->bind(1, opId);
        ins->bind(2, kind);
        ins->bind(3, destinationId);
        ins->bind(4, cutoffListenId);
        if (memberCount) ins->bind(5, *memberCount); else ins->bindNull(5);
        if (memberChecksum) ins->bind(6, *memberChecksum); else ins->bindNull(6);
        if (auto res = ins->exec(); !res) {
            if (error) *error = res.error();
            return false;
        }
    }
    {
        auto verify = adoptedDb.prepare(
            "SELECT kind, destination_id, cutoff_listen_id, adopted_applied, member_count, member_checksum "
            "FROM scrobble_bridge_pending_op WHERE op_id = ?");
        if (!verify) {
            if (error) *error = verify.error();
            return false;
        }
        verify->bind(1, opId);
        auto row = verify->step();
        if (!row) {
            if (error) *error = row.error();
            return false;
        }
        if (!*row) {
            if (error) *error = "Could not record pending bridged delivery operation";
            return false;
        }
        const bool matches = verify->columnTextView(0) == kind
            && verify->columnTextView(1) == destinationId
            && !verify->columnIsNull(2) && verify->columnInt64(2) == cutoffListenId
            && !verify->columnIsNull(3) && verify->columnInt(3) == 1
            && (memberCount ? (!verify->columnIsNull(4) && verify->columnInt64(4) == *memberCount)
                            : verify->columnIsNull(4))
            && (memberChecksum ? (!verify->columnIsNull(5) && verify->columnTextView(5) == *memberChecksum)
                               : verify->columnIsNull(5));
        if (!matches) {
            if (error) *error = "Could not record pending bridged delivery operation";
            return false;
        }
    }
    return true;
}

bool insertAndVerifyPendingListens(SqliteDb &adoptedDb, const std::string &opId,
                                   const std::string &destinationId, const std::vector<std::int64_t> &sortedListenIds,
                                   const std::string &expectedChecksum, std::string *error)
{
    auto ins = adoptedDb.prepare(
        "INSERT INTO scrobble_bridge_pending_listen(op_id, destination_id, listen_id) "
        "VALUES(?, ?, ?)");
    if (!ins) {
        if (error) *error = ins.error();
        return false;
    }
    auto verifyOne = adoptedDb.prepare(
        "SELECT COUNT(*) FROM scrobble_bridge_pending_listen "
        "WHERE op_id = ? AND destination_id = ? AND listen_id = ?");
    if (!verifyOne) {
        if (error) *error = verifyOne.error();
        return false;
    }
    for (std::int64_t id : sortedListenIds) {
        ins->resetAndClear();
        ins->bind(1, opId);
        ins->bind(2, destinationId);
        ins->bind(3, id);
        if (auto res = ins->exec(); !res) {
            if (error) *error = res.error();
            return false;
        }
        verifyOne->resetAndClear();
        verifyOne->bind(1, opId);
        verifyOne->bind(2, destinationId);
        verifyOne->bind(3, id);
        auto row = verifyOne->step();
        if (!row) {
            if (error) *error = row.error();
            return false;
        }
        if (!*row || verifyOne->columnInt(0) != 1) {
            if (error) *error = "Could not record pending bridged listen member";
            return false;
        }
    }
    auto verifyAll = adoptedDb.prepare(
        "SELECT destination_id, listen_id FROM scrobble_bridge_pending_listen "
        "WHERE op_id = ? ORDER BY destination_id, listen_id");
    if (!verifyAll) {
        if (error) *error = verifyAll.error();
        return false;
    }
    verifyAll->bind(1, opId);
    std::vector<std::int64_t> persistedIds;
    persistedIds.reserve(sortedListenIds.size());
    while (true) {
        auto row = verifyAll->step();
        if (!row) {
            if (error) *error = row.error();
            return false;
        }
        if (!*row) break;
        if (verifyAll->columnTextView(0) != destinationId) {
            if (error) *error = "Could not verify pending bridged listen members";
            return false;
        }
        persistedIds.push_back(verifyAll->columnInt64(1));
    }
    if (persistedIds != sortedListenIds
        || computePendingListenChecksum(persistedIds) != expectedChecksum) {
        if (error) *error = "Could not verify pending bridged listen members";
        return false;
    }
    return true;
}

bool deletePendingOpsInTx(SqliteDb &adoptedDb, const std::vector<std::string> &opIds, std::string *error)
{
    if (opIds.empty()) return true;
    auto delListens = adoptedDb.prepare("DELETE FROM scrobble_bridge_pending_listen WHERE op_id = ?");
    if (!delListens) { if (error) *error = delListens.error(); return false; }
    auto verifyListens = adoptedDb.prepare("SELECT COUNT(*) FROM scrobble_bridge_pending_listen WHERE op_id = ?");
    if (!verifyListens) { if (error) *error = verifyListens.error(); return false; }
    auto delOp = adoptedDb.prepare("DELETE FROM scrobble_bridge_pending_op WHERE op_id = ?");
    if (!delOp) { if (error) *error = delOp.error(); return false; }
    auto verifyOp = adoptedDb.prepare("SELECT COUNT(*) FROM scrobble_bridge_pending_op WHERE op_id = ?");
    if (!verifyOp) { if (error) *error = verifyOp.error(); return false; }

    for (const std::string &opId : opIds) {
        delListens->resetAndClear();
        delListens->bind(1, opId);
        if (auto res = delListens->exec(); !res) {
            if (error) *error = res.error();
            return false;
        }
        verifyListens->resetAndClear();
        verifyListens->bind(1, opId);
        auto rowL = verifyListens->step();
        if (!rowL) { if (error) *error = rowL.error(); return false; }
        if (!*rowL || verifyListens->columnInt(0) != 0) {
            if (error) *error = "Could not retire pending bridged listen members";
            return false;
        }
        delOp->resetAndClear();
        delOp->bind(1, opId);
        if (auto res = delOp->exec(); !res) {
            if (error) *error = res.error();
            return false;
        }
        verifyOp->resetAndClear();
        verifyOp->bind(1, opId);
        auto rowO = verifyOp->step();
        if (!rowO) { if (error) *error = rowO.error(); return false; }
        if (!*rowO || verifyOp->columnInt(0) != 0) {
            if (error) *error = "Could not retire pending bridged operation";
            return false;
        }
    }
    return true;
}

std::string componentsToJson(const std::vector<ListenHistoryStore::RadioPickComponent> &components)
{
    using muzaiten::native::Json;
    Json array = Json::array();
    for (const ListenHistoryStore::RadioPickComponent &component : components) {
        Json object = Json::object();
        object["name"] = component.name;
        object["value"] = component.value;
        array.push_back(std::move(object));
    }
    return muzaiten::native::dumpJson(array);
}

std::vector<ListenHistoryStore::RadioPickComponent> componentsFromJson(std::string_view json)
{
    std::vector<ListenHistoryStore::RadioPickComponent> components;
    const auto parsed = muzaiten::native::parseJson(json);
    if (!parsed || !parsed->is_array()) {
        return components;
    }
    components.reserve(parsed->size());
    for (const auto &value : *parsed) {
        if (!value.is_object()) {
            continue;
        }
        std::string name = muzaiten::native::getString(value, "name");
        const auto *valField = muzaiten::native::findField(value, "value");
        if (name.empty() || valField == nullptr || !valField->is_number()) {
            continue;
        }
        components.push_back({std::move(name), valField->get<double>()});
    }
    return components;
}

int deleteByPaths(SqliteDb &database, std::string_view table, std::string_view column,
                  const std::vector<std::string> &paths, std::string *errorOut = nullptr)
{
    if (paths.empty()) {
        return 0;
    }

    constexpr std::size_t kChunkSize = 400;
    int removed = 0;
    for (std::size_t offset = 0; offset < paths.size(); offset += kChunkSize) {
        const std::size_t count = std::min(kChunkSize, paths.size() - offset);
        std::string sql = "DELETE FROM ";
        sql.append(table);
        sql.append(" WHERE ");
        sql.append(column);
        sql.append(" IN (");
        sql.append(sqlPlaceholders(count));
        sql.push_back(')');
        auto stmt = prepareChecked(database, sql, errorOut);
        if (!stmt) return -1;
        for (std::size_t i = 0; i < count; ++i) {
            stmt->bind(static_cast<int>(1 + i), paths[offset + i]);
        }
        if (!execStmtChecked(*stmt, errorOut)) return -1;
        removed += database.changes();
    }
    return removed;
}

} // namespace

const std::string ListenHistoryStore::LastFm = "lastfm";
const std::string ListenHistoryStore::ListenBrainz = "listenbrainz";

muzaiten::native::Json ListenHistoryStore::trackSnapshot(const Track &track) { return trackToJson(track); }
Track ListenHistoryStore::trackFromSnapshot(const muzaiten::native::Json &snapshot) { return trackFromJson(snapshot); }

ListenHistoryStore::ListenHistoryStore(const std::string &path, Access access)
    : m_readOnly(access == Access::ReadOnly)
{
    MUZAITEN_ASSERT_NOT_GUI("ListenHistoryStore::ListenHistoryStore");
    if (path.empty()) {
        m_lastError = "Legacy history store is unavailable";
        return;
    }
    const std::filesystem::path fsPath(path);
    if (access == Access::ReadOnly) {
        std::error_code ec;
        if (!std::filesystem::is_regular_file(fsPath, ec) || ec) {
            m_lastError = "Listening history not found";
            return;
        }
        SqliteOpenOptions opts;
        opts.readOnly = true;
        opts.createIfMissing = false;
        opts.walMode = false;
        opts.foreignKeys = false;
        opts.synchronousNormal = false;
        opts.busyTimeoutMs = 5000;
        auto opened = SqliteDb::open(fsPath, opts);
        if (!opened) {
            m_lastError = opened.error();
            return;
        }
        m_db = std::move(*opened);
        (void)m_db.exec("PRAGMA query_only=ON");
        auto query = prepareChecked(m_db, "SELECT value FROM meta WHERE key = 'schemaVersion'");
        if (!query) {
            m_lastError = "Unsupported listening history schema";
            return;
        }
        auto row = stepChecked(*query);
        if (!row || !*row
            || (query->columnInt(0) != 8 && query->columnInt(0) != currentSchemaVersion)) {
            m_lastError = "Unsupported listening history schema";
            return;
        }
        m_ready = true;
        return;
    }

    if (const auto parent = fsPath.parent_path(); !parent.empty()) {
        (void)muzaiten::native::ensureDir(parent);
    }

    SqliteOpenOptions opts;
    opts.readOnly = false;
    opts.createIfMissing = true;
    opts.walMode = false;
    opts.foreignKeys = false;
    opts.synchronousNormal = false;
    opts.busyTimeoutMs = 5000;
    auto opened = SqliteDb::open(fsPath, opts);
    if (!opened) {
        m_lastError = opened.error();
        return;
    }
    m_db = std::move(*opened);
    if (!execChecked(m_db,
            "PRAGMA synchronous = NORMAL;"
            "PRAGMA journal_mode = WAL;", &m_lastError)) {
        return;
    }

    // Reserve the writer before inspecting schema: concurrent opens must wait,
    // not attempt to upgrade an obsolete WAL read snapshot.
    auto tx = SqliteTransaction::begin(m_db, SqliteTransaction::Mode::Immediate);
    if (!tx) {
        m_lastError = tx.error();
        return;
    }

    bool hasMetaTable = false;
    if (auto metaStmt = m_db.prepare(
            "SELECT key, value FROM meta WHERE key IN ('schemaVersion', 'deliveriesMigratedFromLegacyFlags');")) {
        hasMetaTable = true;
        bool hasVersion = false;
        std::int64_t version = 0;
        bool deliveriesMigrated = false;
        for (;;) {
            auto row = stepChecked(*metaStmt, &m_lastError);
            if (!row) return;
            if (!*row) break;
            const std::string_view key = metaStmt->columnTextView(0);
            if (key == "schemaVersion" && !metaStmt->columnIsNull(1)) {
                std::string_view val = metaStmt->columnTextView(1);
                while (!val.empty() && (val.front() == ' ' || val.front() == '\t' || val.front() == '\r' || val.front() == '\n')) {
                    val.remove_prefix(1);
                }
                while (!val.empty() && (val.back() == ' ' || val.back() == '\t' || val.back() == '\r' || val.back() == '\n')) {
                    val.remove_suffix(1);
                }
                if (!parseNonNegativeInt64(val, version)) {
                    m_lastError = "Invalid schema version metadata";
                    return;
                }
                if (version > currentSchemaVersion) {
                    m_lastError = "Unsupported schema version " + std::to_string(version)
                        + " (maximum supported: " + std::to_string(currentSchemaVersion) + ")";
                    return;
                }
                hasVersion = true;
            } else if (key == kDeliveryMigrationKey && !metaStmt->columnIsNull(1)) {
                deliveriesMigrated = (metaStmt->columnTextView(1) == "1");
            }
        }
        metaStmt->reset();
        if (hasVersion && version == currentSchemaVersion && deliveriesMigrated
            && m_db.exec("SELECT id FROM listens LIMIT 0;")) {
            // Opening a current store writes nothing, and the WAL is removed
            // when the last connection closes: without a frame here, the
            // session's first write would pay the fresh WAL's syncs.
            if (auto frame = m_db.writeWalFrame(); !frame) {
                m_lastError = frame.error();
                return;
            }
            if (auto committed = tx->commit(); committed) {
                m_ready = true;
            } else {
                m_lastError = committed.error();
            }
            return;
        }
    } else {
        if (auto valid = m_db.validateSchemaVersion("meta", "schemaVersion", currentSchemaVersion); !valid) {
            m_lastError = valid.error();
            return;
        }
    }

    if (!hasMetaTable) {
        int existingTables = -1;
        if (auto cnt = prepareChecked(
                m_db,
                "SELECT COUNT(*) FROM sqlite_master WHERE type = 'table' AND name NOT LIKE 'sqlite_%';",
                &m_lastError)) {
            auto row = stepChecked(*cnt, &m_lastError);
            if (!row) return;
            if (*row) existingTables = cnt->columnInt(0);
        } else {
            return;
        }
        if (existingTables == 0) {
            static_assert(currentSchemaVersion == 9);
            static constexpr const char kFreshHistorySql[] =
                "CREATE TABLE listens ("
                " id INTEGER PRIMARY KEY,"
                " listened_at INTEGER NOT NULL,"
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
                " UNIQUE(listened_at, artist, title));"
                "CREATE TABLE listen_deliveries ("
                " listen_id INTEGER NOT NULL,"
                " destination_id TEXT NOT NULL,"
                " sent INTEGER NOT NULL DEFAULT 0,"
                " PRIMARY KEY(listen_id, destination_id)) WITHOUT ROWID;"
                "CREATE INDEX idx_listen_deliveries_pending"
                " ON listen_deliveries(destination_id, listen_id) WHERE sent = 0;"
                "CREATE INDEX idx_listen_deliveries_listen ON listen_deliveries(listen_id);"
                "CREATE TABLE play_events ("
                " id INTEGER PRIMARY KEY,"
                " started_at INTEGER NOT NULL,"
                " ended_at INTEGER,"
                " played_ms INTEGER NOT NULL,"
                " duration_ms INTEGER,"
                " completion REAL,"
                " outcome TEXT NOT NULL,"
                " user_initiated INTEGER NOT NULL DEFAULT 0,"
                " source TEXT NOT NULL,"
                " shuffle_mode TEXT,"
                " track_path TEXT NOT NULL,"
                " mb_recording_id TEXT,"
                " previous_track_path TEXT,"
                " session_id TEXT NOT NULL,"
                " track_json TEXT NOT NULL);"
                "CREATE INDEX idx_play_events_track ON play_events(track_path, started_at);"
                "CREATE INDEX idx_play_events_session ON play_events(session_id);"
                "CREATE TABLE rating_events ("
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
                " track_json TEXT);"
                "CREATE TABLE queue_removals ("
                " id INTEGER PRIMARY KEY AUTOINCREMENT,"
                " occurred_at INTEGER NOT NULL,"
                " track_path TEXT NOT NULL,"
                " mb_recording_id TEXT,"
                " was_radio_pick INTEGER NOT NULL,"
                " was_unheard INTEGER NOT NULL,"
                " radio_active INTEGER NOT NULL);"
                "CREATE TABLE radio_picks ("
                " id INTEGER PRIMARY KEY AUTOINCREMENT,"
                " occurred_at INTEGER NOT NULL,"
                " track_path TEXT NOT NULL,"
                " mb_recording_id TEXT,"
                " session_kind TEXT NOT NULL,"
                " exploration INTEGER NOT NULL,"
                " weights_json TEXT NOT NULL,"
                " components_json TEXT NOT NULL,"
                " score REAL NOT NULL);"
                "CREATE TABLE meta (key TEXT PRIMARY KEY, value TEXT NOT NULL);"
                "CREATE TABLE imported_listens ("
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
                " UNIQUE(source, provider_account, provider_row));"
                "CREATE INDEX idx_imported_listens_track ON imported_listens(matched_track_path, listened_at);"
                "CREATE UNIQUE INDEX idx_imported_listens_unkeyed"
                " ON imported_listens(source, listened_at, artist, title) WHERE provider_row IS NULL;"
                "CREATE TABLE playcount_baselines ("
                " source TEXT NOT NULL,"
                " artist TEXT NOT NULL,"
                " title TEXT NOT NULL,"
                " mb_recording_id TEXT,"
                " matched_track_path TEXT,"
                " count INTEGER NOT NULL,"
                " synced_at INTEGER NOT NULL,"
                " PRIMARY KEY(source, artist, title));"
                "INSERT INTO meta(key, value) VALUES"
                "('schemaVersion', '9'),"
                "('deliveriesMigratedFromLegacyFlags', '1');";
            if (!execChecked(m_db, kFreshHistorySql, &m_lastError)) {
                return;
            }
            // Committing the fresh schema writes WAL frames directly.
            if (auto committed = tx->commit(); committed) {
                m_ready = true;
            } else {
                m_lastError = committed.error();
            }
            return;
        }
    }
    if (!execChecked(m_db,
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
        " UNIQUE(listened_at, artist, title))", &m_lastError)) {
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
    if (!execChecked(m_db,
        "CREATE TABLE IF NOT EXISTS listen_deliveries ("
        " listen_id INTEGER NOT NULL,"
        " destination_id TEXT NOT NULL,"
        " sent INTEGER NOT NULL DEFAULT 0,"
        " PRIMARY KEY(listen_id, destination_id)) WITHOUT ROWID", &m_lastError)) {
        return;
    }
    // Draining a backlog is always "oldest pending listen for this destination".
    if (!execChecked(m_db,
        "CREATE INDEX IF NOT EXISTS idx_listen_deliveries_pending "
        "ON listen_deliveries(destination_id, listen_id) WHERE sent = 0", &m_lastError)) {
        return;
    }
    if (!execChecked(m_db,
        "CREATE INDEX IF NOT EXISTS idx_listen_deliveries_listen ON listen_deliveries(listen_id)", &m_lastError)) {
        return;
    }
    if (!execChecked(m_db,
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
        " track_json TEXT NOT NULL)", &m_lastError)) {
        return;
    }
    if (!execChecked(m_db,
        "CREATE INDEX IF NOT EXISTS idx_play_events_track ON play_events(track_path, started_at)", &m_lastError)) {
        return;
    }
    if (!execChecked(m_db,
        "CREATE INDEX IF NOT EXISTS idx_play_events_session ON play_events(session_id)", &m_lastError)) {
        return;
    }
    if (!execChecked(m_db,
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
        " track_json TEXT)", &m_lastError)) {
        return;
    }
    if (!execChecked(m_db,
        "CREATE TABLE IF NOT EXISTS queue_removals ("
        " id INTEGER PRIMARY KEY AUTOINCREMENT,"
        " occurred_at INTEGER NOT NULL,"
        " track_path TEXT NOT NULL,"
        " mb_recording_id TEXT,"
        " was_radio_pick INTEGER NOT NULL,"
        " was_unheard INTEGER NOT NULL,"
        " radio_active INTEGER NOT NULL)", &m_lastError)) {
        return;
    }
    if (!execChecked(m_db,
        "CREATE TABLE IF NOT EXISTS radio_picks ("
        " id INTEGER PRIMARY KEY AUTOINCREMENT,"
        " occurred_at INTEGER NOT NULL,"
        " track_path TEXT NOT NULL,"
        " mb_recording_id TEXT,"
        " session_kind TEXT NOT NULL,"
        " exploration INTEGER NOT NULL,"
        " weights_json TEXT NOT NULL,"
        " components_json TEXT NOT NULL,"
        " score REAL NOT NULL)", &m_lastError)) {
        return;
    }
    if (!execChecked(m_db, "CREATE TABLE IF NOT EXISTS meta (key TEXT PRIMARY KEY, value TEXT NOT NULL)", &m_lastError)) {
        return;
    }

    const bool migrateImports = m_db.tableHasColumn("imported_listens", "id")
        && !m_db.tableHasColumn("imported_listens", "provider_row");
    if (migrateImports && !execChecked(m_db, "ALTER TABLE imported_listens RENAME TO old_imported_listens", &m_lastError)) {
        return;
    }
    // Provider observations live apart from local listens and delivery obligations.
    if (!execChecked(m_db,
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
        " UNIQUE(source, provider_account, provider_row))", &m_lastError)) {
        return;
    }
    if (migrateImports && (!execChecked(m_db,
        "INSERT INTO imported_listens(id, source, listened_at, title, artist, album, mb_recording_id, matched_track_path) "
        "SELECT id, source, listened_at, title, artist, album, mb_recording_id, matched_track_path FROM old_imported_listens", &m_lastError)
        || !execChecked(m_db, "DROP TABLE old_imported_listens", &m_lastError))) {
        return;
    }
    if (!execChecked(m_db,
        "CREATE INDEX IF NOT EXISTS idx_imported_listens_track ON imported_listens(matched_track_path, listened_at)", &m_lastError)
        || !execChecked(m_db,
        "CREATE UNIQUE INDEX IF NOT EXISTS idx_imported_listens_unkeyed "
        "ON imported_listens(source, listened_at, artist, title) WHERE provider_row IS NULL", &m_lastError)) {
        return;
    }
    // Per-service, per-track playcount snapshots (MusicBee-style count sync).
    // artist/title are the service-side identity, kept verbatim for re-matching.
    if (!execChecked(m_db,
        "CREATE TABLE IF NOT EXISTS playcount_baselines ("
        " source TEXT NOT NULL,"
        " artist TEXT NOT NULL,"              // service-side identity, verbatim
        " title TEXT NOT NULL,"
        " mb_recording_id TEXT,"
        " matched_track_path TEXT,"
        " count INTEGER NOT NULL,"
        " synced_at INTEGER NOT NULL,"
        " PRIMARY KEY(source, artist, title))", &m_lastError)) {
        return;
    }

    {
        auto version = prepareChecked(m_db,
            "INSERT INTO meta(key, value) VALUES('schemaVersion', ?) "
            "ON CONFLICT(key) DO UPDATE SET value = excluded.value", &m_lastError);
        if (!version) return;
        version->bind(1, std::to_string(currentSchemaVersion));
        if (!execStmtChecked(*version, &m_lastError)) return;
    }
    if (!migrateLegacyDeliveries()) return;
    // On a current store the schema statements rewrite nothing, and the WAL is
    // removed when the last connection closes: without a frame here, the
    // session's first write would pay the fresh WAL's syncs.
    if (auto frame = m_db.writeWalFrame(); !frame) {
        m_lastError = frame.error();
        return;
    }
    if (auto committed = tx->commit(); committed) {
        m_ready = true;
    } else {
        m_lastError = committed.error();
    }
}

bool ListenHistoryStore::migrateLegacyDeliveries()
{
    MUZAITEN_ASSERT_NOT_GUI("ListenHistoryStore::migrateLegacyDeliveries");
    if (!m_db.isOpen() || metaValue(std::string(kDeliveryMigrationKey)) == "1") {
        return m_db.isOpen();
    }

    // One transaction covering both services and the marker, so an interrupted
    // run leaves the store either fully converted or wholly untouched. Rerunning
    // is a no-op regardless: the marker short-circuits, and the inserts below
    // ignore rows that already exist.
    ScopedSavepoint migration(m_db, &m_lastError);
    if (!migration.active()) return false;

    const auto convert = [this](std::string_view owedColumn, std::string_view sentColumn,
                                const std::string &destinationId) {
        std::string sql = "INSERT OR IGNORE INTO listen_deliveries(listen_id, destination_id, sent) SELECT id, ?, ";
        sql.append(sentColumn);
        sql.append(" FROM listens WHERE ");
        sql.append(owedColumn);
        sql.append(" = 1");
        auto stmt = prepareChecked(m_db, sql, &m_lastError);
        if (!stmt) return false;
        stmt->bind(1, destinationId);
        return execStmtChecked(*stmt, &m_lastError);
    };

    const bool converted =
        convert("owed_lastfm", "sent_lastfm", LastFm)
        && convert("owed_listenbrainz", "sent_listenbrainz", ListenBrainz);
    if (!converted) {
        return false;
    }

    {
        auto marker = prepareChecked(m_db,
            "INSERT INTO meta(key, value) VALUES(?, '1') "
            "ON CONFLICT(key) DO UPDATE SET value = excluded.value", &m_lastError);
        if (!marker) return false;
        marker->bind(1, kDeliveryMigrationKey);
        if (!execStmtChecked(*marker, &m_lastError)) return false;
    }
    return migration.commit();
}

ListenHistoryStore::~ListenHistoryStore()
{
    m_adoptedDb.close();
    m_db.close();
}

bool ListenHistoryStore::isOpen() const
{
    MUZAITEN_ASSERT_NOT_GUI("ListenHistoryStore::isOpen");
    return m_ready && m_db.isOpen();
}

int ListenHistoryStore::mainSynchronousLevel() const
{
    MUZAITEN_ASSERT_NOT_GUI("ListenHistoryStore::mainSynchronousLevel");
    if (!m_db.isOpen()) return -1;
    auto stmt = m_db.prepare("PRAGMA main.synchronous");
    if (!stmt) return -1;
    auto row = stmt->step();
    if (!row || !*row) return -1;
    return stmt->columnInt(0);
}

bool ListenHistoryStore::beginBatch()
{
    MUZAITEN_ASSERT_NOT_GUI("ListenHistoryStore::beginBatch");
    if (!m_bridgedDeliveriesPath.empty() && !m_readOnly && !ensureMainFullSync()) {
        return false;
    }
    if (!execChecked(m_db, "SAVEPOINT muzaiten_history_batch", &m_lastError)) {
        return false;
    }
    if (!m_readOnly && !m_bridgedDeliveriesPath.empty() && !acquireMainWriteLock()) {
        (void)m_db.exec("ROLLBACK TO SAVEPOINT muzaiten_history_batch");
        (void)m_db.exec("RELEASE SAVEPOINT muzaiten_history_batch");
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
    if (execChecked(m_db, "RELEASE SAVEPOINT muzaiten_history_batch", &m_lastError)) {
        m_inBatch = false;
        const bool dirtiedMain = std::exchange(m_batchDirtiedMain, false);
        m_batchHasWrites = false;
        if (!m_pendingBatchCleanupOps.empty()) {
            const std::vector<std::string> ops = std::exchange(m_pendingBatchCleanupOps, {});
            if ((!m_mainSyncFull || !dirtiedMain) && (!ensureMainFullSync() || !flushMainWalSync())) {
                return false;
            }
            clearPendingBridgedOps(ops, /*recordError=*/false);
        }
        return true;
    }
    return false;
}

void ListenHistoryStore::rollbackBatch()
{
    MUZAITEN_ASSERT_NOT_GUI("ListenHistoryStore::rollbackBatch");
    (void)m_db.exec("ROLLBACK TO SAVEPOINT muzaiten_history_batch");
    (void)m_db.exec("RELEASE SAVEPOINT muzaiten_history_batch");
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
    (void)m_db.exec("PRAGMA shrink_memory");
}

bool ListenHistoryStore::disableAutoCheckpoint()
{
    MUZAITEN_ASSERT_NOT_GUI("ListenHistoryStore::disableAutoCheckpoint");
    if (!isOpen()) return false;
    if (!execChecked(m_db, "PRAGMA wal_autocheckpoint=0", &m_lastError)) return false;
    return m_db.setWalHook([](std::string_view file, int nFrame) {
        if (nFrame < WalCheckpointer::kForcedCheckpointFrames) return;
        WalCheckpointer::notifyWalCommit(file, nFrame);
    });
}

std::int64_t ListenHistoryStore::recordListen(const Track &track, std::int64_t listenedAtSecs,
                                              const std::vector<std::string> &destinationIds)
{
    MUZAITEN_ASSERT_NOT_GUI("ListenHistoryStore::recordListen");
    const auto display = track.persistedDisplayFields(Track::Destination::Private);
    const std::string trimmedTitle = muzaiten::native::trimUnicode(display.title);
    const std::string title = trimmedTitle.empty() ? track.filename : trimmedTitle;
    const std::string trimmedArtist = muzaiten::native::trimUnicode(display.artistName);
    const std::string artist = trimmedArtist.empty()
        ? muzaiten::native::trimUnicode(display.albumArtistName) : trimmedArtist;
    if (!m_db.isOpen() || listenedAtSecs <= 0 || title.empty()) {
        return -1;
    }

    ScopedSavepoint transaction(m_db, &m_lastError);
    if (!transaction.active())
        return -1;

    {
        auto stmt = prepareChecked(m_db,
            "INSERT OR IGNORE INTO listens(listened_at, title, artist, album, path, duration_ms, track_json) "
            "VALUES(?, ?, ?, ?, ?, ?, ?)");
        if (!stmt) return -1;
        stmt->bind(1, listenedAtSecs);
        stmt->bind(2, title);
        stmt->bind(3, artist);
        stmt->bind(4, muzaiten::native::trimUnicode(display.albumTitle));
        stmt->bind(5, track.path);
        stmt->bind(6, display.durationMs);
        const std::string json = muzaiten::native::dumpJson(trackToJson(track));
        stmt->bind(7, std::string_view(json));
        if (!execStmtChecked(*stmt) || m_db.changes() <= 0) {
            return -1;
        }
    }

    const std::int64_t listenId = m_db.lastInsertRowId();
    if (listenId <= 0) {
        return -1;
    }
    std::unordered_set<std::string> uniqueDestinations;
    for (const std::string &destinationId : destinationIds) {
        std::string normalizedId = muzaiten::native::trimUnicode(destinationId);
        if (!normalizedId.empty()) {
            uniqueDestinations.insert(std::move(normalizedId));
        }
    }
    if (!uniqueDestinations.empty()) {
        auto delivery = prepareChecked(m_db,
            "INSERT OR IGNORE INTO listen_deliveries(listen_id, destination_id, sent) VALUES(?, ?, 0)");
        if (!delivery) return -1;
        for (const std::string &destinationId : uniqueDestinations) {
            delivery->resetAndClear();
            delivery->bind(1, listenId);
            delivery->bind(2, destinationId);
            if (!execStmtChecked(*delivery)) {
                return -1;
            }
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

std::string ListenHistoryStore::bridgedPendingOpFilter(std::string_view deliveryAlias, bool clearOnlyNonBridged,
                                                       std::string_view adoptedAlias) const
{
    if (!m_bridgedDeliveries || !m_hasBridgedPendingOpsTable) {
        return {};
    }
    std::string clearGuard;
    if (clearOnlyNonBridged) {
        clearGuard = " AND " + std::string(deliveryAlias) + ".sent=0 AND "
            + std::string(adoptedAlias) + ".listen_id IS NULL";
    } else {
        clearGuard = " AND " + std::string(deliveryAlias) + ".sent=0";
    }
    return " AND NOT EXISTS(SELECT 1 FROM adopted.scrobble_bridge_pending_op p"
           " WHERE p.destination_id=" + std::string(deliveryAlias) + ".destination_id AND "
           + std::string(deliveryAlias) + ".listen_id<=p.cutoff_listen_id"
           " AND (p.kind='forget_destination' OR (p.kind='clear_pending'" + clearGuard + ")))";
}

std::expected<ListenHistoryStore::UnsentBatch, std::string> ListenHistoryStore::readUnsentBatch(
    const std::string &destinationId, int limit) const
{
    MUZAITEN_ASSERT_NOT_GUI("ListenHistoryStore::readUnsentBatch");
    if (!m_db.isOpen() || destinationId.empty()) {
        return std::unexpected(std::string("Listen history store is not open"));
    }
    UnsentBatch result;
    std::optional<SqliteTransaction> tx;
    if (!m_inBatch) {
        auto started = SqliteTransaction::begin(m_db, SqliteTransaction::Mode::Deferred);
        if (!started) {
            SqliteErrorCapture::record(started.error());
            return std::unexpected(started.error());
        }
        tx = std::move(*started);
    }

    const auto epoch = readMainQueueEpochInTx(m_db, destinationId);
    if (!epoch) {
        return std::unexpected(epoch.error());
    }
    result.legacyEpoch = *epoch;
    if (limit <= 0) {
        return result;
    }

    const std::string bridge = m_bridgedDeliveries
        ? std::string(" AND NOT EXISTS(SELECT 1 FROM adopted.scrobble_delivery a WHERE a.generation_id='legacy-installation'"
                      " AND a.listen_id='legacy:'||d.listen_id AND a.destination_id=d.destination_id)")
        : std::string();
    const bool includePendingMarkOwed = m_bridgedDeliveries && m_hasBridgedPendingOpsTable
        && m_hasBridgedPendingListensTable && m_hasBridgedPendingOpVerifiedCols;
    std::string sql =
        "SELECT l.id, l.listened_at, l.track_json FROM listens l "
        "JOIN listen_deliveries d ON d.listen_id = l.id "
        "WHERE d.destination_id = ? AND d.sent = 0"
        + bridge + bridgedPendingOpFilter("d");
    if (includePendingMarkOwed) {
        sql +=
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
            " ORDER BY 2, 1 LIMIT ?";
    } else {
        sql += " ORDER BY l.listened_at,l.id LIMIT ?";
    }
    std::string err;
    auto stmt = prepareChecked(m_db, sql, &err);
    if (!stmt) return std::unexpected(err);
    int idx = 1;
    stmt->bind(idx++, destinationId);
    if (includePendingMarkOwed) {
        stmt->bind(idx++, destinationId);
    }
    stmt->bind(idx++, limit);
    while (true) {
        auto row = stepChecked(*stmt, &err);
        if (!row) return std::unexpected(err);
        if (!*row) break;
        Listen listen;
        listen.id = stmt->columnInt64(0);
        listen.listenedAtSecs = stmt->columnInt64(1);
        listen.track = trackFromJsonView(stmt->columnTextView(2));
        result.rows.push_back(std::move(listen));
    }
    return result;
}

std::vector<ListenHistoryStore::Listen> ListenHistoryStore::unsent(const std::string &destinationId, int limit) const
{
    MUZAITEN_ASSERT_NOT_GUI("ListenHistoryStore::unsent");
    if (!m_db.isOpen() || destinationId.empty() || limit <= 0) {
        return {};
    }
    const auto batch = readUnsentBatch(destinationId, limit);
    return batch ? batch->rows : std::vector<Listen>{};
}

bool ListenHistoryStore::ensureBridgedPendingOpSchema(SqliteDb &database, std::string *error)
{
    auto recordFailure = [error](const std::string &message) {
        if (error) *error = message;
        recordErrorMessage(message);
        return false;
    };
    std::string ddl;
    bool tableExists = false;
    {
        auto query = database.prepare(
            "SELECT sql FROM sqlite_master WHERE type='table' AND name='scrobble_bridge_pending_op'");
        if (!query) return recordFailure(query.error());
        auto row = query->step();
        if (!row) return recordFailure(row.error());
        if (*row) {
            tableExists = true;
            ddl = std::string(query->columnTextView(0));
        }
    }
    if (!tableExists) {
        if (auto res = database.exec(R"(CREATE TABLE IF NOT EXISTS scrobble_bridge_pending_op(
            op_id TEXT PRIMARY KEY,
            kind TEXT NOT NULL CHECK(kind IN('clear_pending','forget_destination','mark_owed')),
            destination_id TEXT NOT NULL,
            cutoff_listen_id INTEGER NOT NULL,
            adopted_applied INTEGER,
            member_count INTEGER,
            member_checksum TEXT) WITHOUT ROWID)"); !res) {
            return recordFailure(res.error());
        }
    } else if (ddl.find("mark_owed") == std::string::npos) {
        auto tx = SqliteTransaction::begin(database, SqliteTransaction::Mode::Immediate);
        if (!tx) return recordFailure(tx.error());
        if (auto r1 = database.exec("ALTER TABLE scrobble_bridge_pending_op RENAME TO scrobble_bridge_pending_op_old"); !r1)
            return recordFailure(r1.error());
        if (auto r2 = database.exec(R"(CREATE TABLE scrobble_bridge_pending_op(
                op_id TEXT PRIMARY KEY,
                kind TEXT NOT NULL CHECK(kind IN('clear_pending','forget_destination','mark_owed')),
                destination_id TEXT NOT NULL,
                cutoff_listen_id INTEGER NOT NULL,
                adopted_applied INTEGER,
                member_count INTEGER,
                member_checksum TEXT) WITHOUT ROWID)"); !r2)
            return recordFailure(r2.error());
        if (auto r3 = database.exec(
                "INSERT INTO scrobble_bridge_pending_op(op_id, kind, destination_id, cutoff_listen_id) "
                "SELECT op_id, kind, destination_id, cutoff_listen_id FROM scrobble_bridge_pending_op_old"); !r3)
            return recordFailure(r3.error());
        if (auto r4 = database.exec("DROP TABLE scrobble_bridge_pending_op_old"); !r4)
            return recordFailure(r4.error());
        if (auto r5 = tx->commit(); !r5)
            return recordFailure(r5.error());
    } else if (!database.tableHasColumn("scrobble_bridge_pending_op", "adopted_applied")
               || !database.tableHasColumn("scrobble_bridge_pending_op", "member_count")
               || !database.tableHasColumn("scrobble_bridge_pending_op", "member_checksum")) {
        auto tx = SqliteTransaction::begin(database, SqliteTransaction::Mode::Immediate);
        if (!tx) return recordFailure(tx.error());
        if (auto r1 = database.ensureColumn("scrobble_bridge_pending_op", "adopted_applied", "adopted_applied INTEGER"); !r1)
            return recordFailure(r1.error());
        if (auto r2 = database.ensureColumn("scrobble_bridge_pending_op", "member_count", "member_count INTEGER"); !r2)
            return recordFailure(r2.error());
        if (auto r3 = database.ensureColumn("scrobble_bridge_pending_op", "member_checksum", "member_checksum TEXT"); !r3)
            return recordFailure(r3.error());
        if (auto r4 = tx->commit(); !r4)
            return recordFailure(r4.error());
    }
    if (auto res = database.exec(R"(CREATE TABLE IF NOT EXISTS scrobble_bridge_pending_listen(
        op_id TEXT NOT NULL,
        destination_id TEXT NOT NULL,
        listen_id INTEGER NOT NULL,
        PRIMARY KEY(op_id, destination_id, listen_id)) WITHOUT ROWID)"); !res) {
        return recordFailure(res.error());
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
        m_lastError = "Cannot change history synchronous mode inside an active batch";
        recordErrorMessage(m_lastError);
        return false;
    }
    if (!execChecked(m_db, "PRAGMA main.synchronous=FULL", &m_lastError)) {
        return false;
    }
    auto pragma = prepareChecked(m_db, "PRAGMA main.synchronous", &m_lastError);
    if (!pragma) return false;
    auto row = stepChecked(*pragma, &m_lastError);
    if (!row) return false;
    if (!*row || pragma->columnInt(0) != 2) {
        m_lastError = "Could not enable full durability for history WAL";
        recordErrorMessage(m_lastError);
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
    return execChecked(m_db, "UPDATE main.meta SET value = value WHERE 0", &m_lastError);
}

bool ListenHistoryStore::flushMainWalSync()
{
    if (m_readOnly || !m_db.isOpen() || m_inBatch || !ensureMainFullSync()) {
        return false;
    }
    const auto mainLock = m_bridgedDeliveries
        ? ScopedSavepoint::Lock::Deferred : ScopedSavepoint::Lock::Immediate;
    ScopedSavepoint tx(m_db, &m_lastError, mainLock);
    if (!tx.active()) {
        return false;
    }
    if (m_bridgedDeliveries && !acquireMainWriteLock()) {
        return false;
    }
    if (auto frame = m_db.writeWalFrame(); !frame) {
        m_lastError = frame.error();
        SqliteErrorCapture::record(frame.error());
        return false;
    }
    return tx.commit();
}

void ListenHistoryStore::setBridgedDeliveriesPath(const std::string &file)
{
    m_bridgedDeliveriesPath = file;
    if (!m_readOnly && !file.empty() && !m_inBatch && m_db.isOpen()) {
        ensureMainFullSync();
    }
}

bool ListenHistoryStore::ensureAdoptedWriteDb()
{
    if (m_readOnly || m_bridgedDeliveriesPath.empty()) {
        m_lastError = "Legacy delivery ledger path is unavailable";
        recordErrorMessage(m_lastError);
        return false;
    }
    if (m_adoptedDb.isOpen()) {
        return true;
    }
    const std::filesystem::path bridgedPath(m_bridgedDeliveriesPath);
    std::error_code ec;
    if (!std::filesystem::is_regular_file(bridgedPath, ec) || ec
        || ::access(bridgedPath.c_str(), R_OK | W_OK) != 0) {
        m_lastError = "Could not open the legacy delivery ledger";
        recordErrorMessage(m_lastError);
        return false;
    }
    auto fail = [this](const std::string &error) {
        m_lastError = error.empty() ? std::string("Could not open the legacy delivery ledger") : error;
        recordErrorMessage(m_lastError);
        m_adoptedDb.close();
        return false;
    };

    SqliteOpenOptions opts;
    opts.readOnly = false;
    opts.createIfMissing = false;
    opts.walMode = false;
    opts.foreignKeys = false;
    opts.synchronousNormal = false;
    opts.busyTimeoutMs = 5000;
    auto opened = SqliteDb::open(bridgedPath, opts);
    if (!opened) {
        return fail(opened.error());
    }
    m_adoptedDb = std::move(*opened);

    std::string setupError;
    if (auto r = m_adoptedDb.exec("PRAGMA busy_timeout=5000"); !r) {
        setupError = r.error();
    } else if (auto r2 = m_adoptedDb.exec("PRAGMA synchronous=FULL"); !r2) {
        setupError = r2.error();
    } else {
        bool walOk = false;
        bool needSetWal = false;
        {
            auto jm = m_adoptedDb.prepare("PRAGMA journal_mode");
            if (!jm) {
                setupError = jm.error();
            } else {
                auto row = jm->step();
                if (!row) {
                    setupError = row.error();
                } else if (*row && jm->columnTextView(0) == "wal") {
                    walOk = true;
                } else {
                    needSetWal = true;
                }
            }
        }
        if (needSetWal) {
            auto setWal = m_adoptedDb.prepare("PRAGMA journal_mode=WAL");
            if (!setWal) {
                setupError = setWal.error();
            } else {
                auto wrow = setWal->step();
                if (!wrow) setupError = wrow.error();
                else if (*wrow && setWal->columnTextView(0) == "wal") walOk = true;
                else setupError = "Could not enable WAL mode on legacy delivery ledger";
            }
        }
        if (walOk && setupError.empty()) {
            bool hasTable = false;
            {
                auto chk = m_adoptedDb.prepare(
                    "SELECT 1 FROM sqlite_master WHERE type='table' AND name='scrobble_delivery'");
                if (!chk) {
                    setupError = chk.error();
                } else {
                    auto row = chk->step();
                    if (!row) setupError = row.error();
                    else if (*row) hasTable = true;
                    else setupError = "Invalid legacy delivery ledger schema";
                }
            }
            if (hasTable && !ensureBridgedPendingOpSchema(m_adoptedDb, &setupError)) {
                if (setupError.empty()) setupError = "Could not initialize pending bridge op schema";
            }
        }
    }
    if (!setupError.empty()) {
        return fail(setupError);
    }
    m_hasBridgedPendingOpsTable = true;
    m_hasBridgedPendingListensTable = true;
    m_hasBridgedPendingOpVerifiedCols = true;
    return true;
}

bool ListenHistoryStore::deleteLegacyDeliveriesByIds(const std::string &destinationId,
                                                     const std::vector<std::int64_t> &ids,
                                                     int *deletedCount)
{
    if (deletedCount) *deletedCount = 0;
    if (ids.empty()) return true;
    constexpr std::size_t kChunkSize = 400;
    for (std::size_t offset = 0; offset < ids.size(); offset += kChunkSize) {
        const std::size_t count = std::min(kChunkSize, ids.size() - offset);
        const std::string marks = sqlPlaceholders(count);
        {
            auto del = prepareChecked(m_db,
                "DELETE FROM listen_deliveries WHERE destination_id = ? AND sent = 0 AND listen_id IN (" + marks + ")",
                &m_lastError);
            if (!del) return false;
            del->bind(1, destinationId);
            for (std::size_t i = 0; i < count; ++i) {
                del->bind(static_cast<int>(2 + i), ids[offset + i]);
            }
            if (!execStmtChecked(*del, &m_lastError)) return false;
            if (deletedCount) *deletedCount += m_db.changes();
        }
        {
            auto verify = prepareChecked(m_db,
                "SELECT COUNT(*) FROM listen_deliveries WHERE destination_id = ? AND sent = 0 AND listen_id IN (" + marks + ")",
                &m_lastError);
            if (!verify) return false;
            verify->bind(1, destinationId);
            for (std::size_t i = 0; i < count; ++i) {
                verify->bind(static_cast<int>(2 + i), ids[offset + i]);
            }
            auto row = stepChecked(*verify, &m_lastError);
            if (!row || !*row) return false;
            if (verify->columnInt(0) != 0) {
                m_lastError = "Could not clear pending listen deliveries";
                recordErrorMessage(m_lastError);
                return false;
            }
        }
    }
    return true;
}

bool ListenHistoryStore::clearPendingBridgedOps(const std::vector<std::string> &opIds, bool recordError)
{
    if (opIds.empty()) {
        return true;
    }
    if (!m_adoptedDb.isOpen()) {
        if (recordError) {
            m_lastError = "Legacy delivery ledger is not open";
            recordErrorMessage(m_lastError);
        }
        return false;
    }
    auto fail = [&](const std::string &error) {
        if (recordError) {
            m_lastError = error.empty() ? std::string("Could not retire pending bridged operation") : error;
            recordErrorMessage(m_lastError);
        }
        return false;
    };
    auto tx = SqliteTransaction::begin(m_adoptedDb, SqliteTransaction::Mode::Immediate);
    if (!tx) return fail(tx.error());
    std::string retireError;
    if (!deletePendingOpsInTx(m_adoptedDb, opIds, &retireError)) {
        return fail(retireError);
    }
    if (auto res = tx->commit(); !res) {
        return fail(res.error());
    }
    return true;
}

bool ListenHistoryStore::reconcilePendingBridgedOps(const std::vector<std::string> &targetDestinations,
                                                    std::unordered_set<std::string> *isolatedDestinations)
{
    std::unique_ptr<SqliteSavepoint> mainTx;
    return reconcileAndLockBridged(mainTx, /*keepCleanLocks=*/false, targetDestinations, isolatedDestinations);
}

bool ListenHistoryStore::reconcileAndLockBridged(std::unique_ptr<SqliteSavepoint> &mainTx, bool keepCleanLocks,
                                                 const std::vector<std::string> &targetDestinations,
                                                 std::unordered_set<std::string> *isolatedDestinations)
{
    mainTx.reset();
    if (isolatedDestinations) isolatedDestinations->clear();
    if (m_readOnly || m_bridgedDeliveriesPath.empty()) {
        return !keepCleanLocks;
    }
    if (!ensureAdoptedWriteDb()) {
        return false;
    }
    if (!m_inBatch && !ensureMainFullSync()) {
        return false;
    }

    std::vector<std::string> scopedDestinations;
    if (!targetDestinations.empty()) {
        std::unordered_set<std::string> seen;
        scopedDestinations.reserve(targetDestinations.size());
        for (const std::string &dest : targetDestinations) {
            if (!dest.empty() && seen.insert(dest).second) {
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
            auto sp = SqliteSavepoint::begin(m_db);
            if (!sp) {
                m_lastError = sp.error();
                SqliteErrorCapture::record(sp.error());
                return false;
            }
            mainTx = std::make_unique<SqliteSavepoint>(std::move(*sp));
            if (!acquireMainWriteLock()) {
                mainTx.reset();
                return false;
            }
        } else if (!acquireMainWriteLock()) {
            return false;
        }
        auto releaseMain = muzaiten::native::makeScopeGuard([&mainTx] { mainTx.reset(); });

        if (auto res = m_adoptedDb.exec("BEGIN IMMEDIATE"); !res) {
            m_lastError = res.error();
            SqliteErrorCapture::record(res.error());
            return false;
        }
        auto rollbackAdopted = muzaiten::native::makeScopeGuard([this] { (void)m_adoptedDb.exec("ROLLBACK"); });

        struct PendingOp {
            std::string opId;
            std::string kind;
            std::string destinationId;
            std::int64_t cutoffListenId = 0;
            bool hasAdoptedApplied = false;
            int adoptedApplied = 0;
            bool hasMemberCount = false;
            std::int64_t memberCount = 0;
            bool hasMemberChecksum = false;
            std::string memberChecksum;
        };
        std::vector<PendingOp> ops;
        {
            std::string sql =
                "SELECT op_id, kind, destination_id, cutoff_listen_id, "
                "adopted_applied, member_count, member_checksum "
                "FROM scrobble_bridge_pending_op";
            if (!scopedDestinations.empty()) {
                sql += " WHERE destination_id IN (" + sqlPlaceholders(scopedDestinations.size()) + ")";
            }
            sql += " ORDER BY cutoff_listen_id, op_id";
            auto pending = m_adoptedDb.prepare(sql);
            if (!pending) {
                m_lastError = pending.error();
                SqliteErrorCapture::record(pending.error());
                return false;
            }
            for (std::size_t i = 0; i < scopedDestinations.size(); ++i) {
                pending->bind(static_cast<int>(1 + i), scopedDestinations[i]);
            }
            while (true) {
                auto row = pending->step();
                if (!row) {
                    m_lastError = row.error();
                    SqliteErrorCapture::record(row.error());
                    return false;
                }
                if (!*row) break;
                PendingOp op;
                op.opId = std::string(pending->columnTextView(0));
                op.kind = std::string(pending->columnTextView(1));
                op.destinationId = std::string(pending->columnTextView(2));
                op.cutoffListenId = pending->columnInt64(3);
                op.hasAdoptedApplied = !pending->columnIsNull(4);
                op.adoptedApplied = op.hasAdoptedApplied ? pending->columnInt(4) : 0;
                op.hasMemberCount = !pending->columnIsNull(5);
                op.memberCount = op.hasMemberCount ? pending->columnInt64(5) : 0;
                op.hasMemberChecksum = !pending->columnIsNull(6);
                op.memberChecksum = op.hasMemberChecksum ? std::string(pending->columnTextView(6)) : std::string();
                ops.push_back(std::move(op));
            }
        }
        if (ops.empty()) {
            if (keepCleanLocks) {
                rollbackAdopted.dismiss();
                releaseMain.dismiss();
            }
            return true;
        }

        if (m_inBatch) {
            if (m_batchHasWrites) {
                m_lastError = "Pending bridged delivery recovery must finish before further batch writes";
                recordErrorMessage(m_lastError);
                return false;
            }
            if (!m_mainSyncFull) {
                m_lastError = "Cannot flush history WAL under full sync inside an active batch";
                recordErrorMessage(m_lastError);
                return false;
            }
        }

        enum class OpOutcome {
            Applied,
            DestinationRejected,
            StorageError,
        };
        const auto applyOp = [&](const PendingOp &op, bool &wroteMain, std::string &opError) -> OpOutcome {
            if (op.destinationId.empty()) {
                opError = "Invalid pending bridged delivery operation";
                return OpOutcome::StorageError;
            }
            if (op.hasAdoptedApplied && op.adoptedApplied != 1) {
                opError = "Invalid pending bridged delivery operation";
                return OpOutcome::DestinationRejected;
            }
            const bool verifiedAdoptedApplied = op.hasAdoptedApplied && op.adoptedApplied == 1;
            if (op.kind == "forget_destination") {
                if (op.cutoffListenId < 0 || op.hasMemberCount || op.hasMemberChecksum) {
                    opError = "Invalid pending forget_destination recovery record";
                    return OpOutcome::DestinationRejected;
                }
                if (!verifiedAdoptedApplied) {
                    // Legacy records without adopted_applied cannot distinguish
                    // an unapplied Phase 1 delete from newer adopted deliveries.
                    // Accept replay only when adopted.scrobble_delivery is already empty.
                    auto verifyAdopted = m_adoptedDb.prepare(
                        "SELECT COUNT(*) FROM scrobble_delivery WHERE destination_id = ?");
                    if (!verifyAdopted) {
                        opError = verifyAdopted.error();
                        return OpOutcome::StorageError;
                    }
                    verifyAdopted->bind(1, op.destinationId);
                    auto row = verifyAdopted->step();
                    if (!row) {
                        opError = row.error();
                        return OpOutcome::StorageError;
                    }
                    if (!*row || verifyAdopted->columnInt(0) != 0) {
                        opError = "Ambiguous legacy forget_destination recovery record";
                        return OpOutcome::DestinationRejected;
                    }
                }
                // Verified intents already deleted and checked adopted.scrobble_delivery
                // atomically during Phase 1; replay finishes only main.listen_deliveries
                // so newer adopted-generation deliveries are never erased.
                if (op.cutoffListenId > 0) {
                    {
                        auto del = prepareChecked(m_db,
                            "DELETE FROM listen_deliveries WHERE destination_id = ? AND listen_id <= ?", &opError);
                        if (!del) return OpOutcome::StorageError;
                        del->bind(1, op.destinationId);
                        del->bind(2, op.cutoffListenId);
                        if (!execStmtChecked(*del, &opError)) return OpOutcome::StorageError;
                        if (m_db.changes() > 0) wroteMain = true;
                    }
                    {
                        auto verify = prepareChecked(m_db,
                            "SELECT COUNT(*) FROM listen_deliveries WHERE destination_id = ? AND listen_id <= ?", &opError);
                        if (!verify) return OpOutcome::StorageError;
                        verify->bind(1, op.destinationId);
                        verify->bind(2, op.cutoffListenId);
                        auto row = stepChecked(*verify, &opError);
                        if (!row || !*row) return OpOutcome::StorageError;
                        if (verify->columnInt(0) != 0) {
                            opError = "Could not forget listen deliveries during recovery";
                            return OpOutcome::StorageError;
                        }
                    }
                }
                {
                    auto delAck = prepareChecked(m_db, "DELETE FROM meta WHERE key = ?", &opError);
                    if (!delAck) return OpOutcome::StorageError;
                    delAck->bind(1, mainPendingAckKey(op.destinationId));
                    if (!execStmtChecked(*delAck, &opError)) return OpOutcome::StorageError;
                    if (m_db.changes() > 0) wroteMain = true;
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
            if (op.kind == "clear_pending") {
                if (op.cutoffListenId < 0 || op.hasMemberCount || op.hasMemberChecksum) {
                    opError = "Invalid pending clear_pending recovery record";
                    return OpOutcome::DestinationRejected;
                }
                if (!verifiedAdoptedApplied) {
                    // Legacy records without adopted_applied accept replay only when
                    // adopted.scrobble_delivery already has no unsent ready rows.
                    auto verifyAdopted = m_adoptedDb.prepare(
                        "SELECT COUNT(*) FROM scrobble_delivery "
                        "WHERE generation_id='legacy-installation' AND destination_id = ? "
                        "AND sent = 0 AND ready = 1");
                    if (!verifyAdopted) {
                        opError = verifyAdopted.error();
                        return OpOutcome::StorageError;
                    }
                    verifyAdopted->bind(1, op.destinationId);
                    auto row = verifyAdopted->step();
                    if (!row) {
                        opError = row.error();
                        return OpOutcome::StorageError;
                    }
                    if (!*row || verifyAdopted->columnInt(0) != 0) {
                        opError = "Ambiguous legacy clear_pending recovery record";
                        return OpOutcome::DestinationRejected;
                    }
                }
                // Verified intents already cleared and checked adopted.scrobble_delivery
                // atomically during Phase 1; replay finishes only main.listen_deliveries.
                if (op.cutoffListenId > 0) {
                    std::unordered_set<std::int64_t> bridgedIds;
                    {
                        auto bridged = m_adoptedDb.prepare(
                            "SELECT listen_id FROM scrobble_delivery "
                            "WHERE generation_id='legacy-installation' AND destination_id = ?");
                        if (!bridged) {
                            opError = bridged.error();
                            return OpOutcome::StorageError;
                        }
                        bridged->bind(1, op.destinationId);
                        while (true) {
                            auto row = bridged->step();
                            if (!row) {
                                opError = row.error();
                                return OpOutcome::StorageError;
                            }
                            if (!*row) break;
                            const std::string_view raw = bridged->columnTextView(0);
                            if (raw.starts_with("legacy:")) {
                                std::int64_t id = 0;
                                if (parsePositiveInt64(raw.substr(7), id)) bridgedIds.insert(id);
                            }
                        }
                    }
                    std::vector<std::int64_t> nativeToDelete;
                    {
                        auto legacy = prepareChecked(m_db,
                            "SELECT listen_id FROM listen_deliveries "
                            "WHERE destination_id = ? AND sent = 0 AND listen_id <= ?", &opError);
                        if (!legacy) return OpOutcome::StorageError;
                        legacy->bind(1, op.destinationId);
                        legacy->bind(2, op.cutoffListenId);
                        while (true) {
                            auto row = stepChecked(*legacy, &opError);
                            if (!row) return OpOutcome::StorageError;
                            if (!*row) break;
                            const std::int64_t id = legacy->columnInt64(0);
                            if (!bridgedIds.contains(id)) nativeToDelete.push_back(id);
                        }
                    }
                    if (!nativeToDelete.empty()) {
                        int deleted = 0;
                        if (!deleteLegacyDeliveriesByIds(op.destinationId, nativeToDelete, &deleted)) {
                            opError = m_lastError;
                            return OpOutcome::StorageError;
                        }
                        if (deleted > 0) wroteMain = true;
                    }
                }
                {
                    auto delAck = prepareChecked(m_db, "DELETE FROM meta WHERE key = ?", &opError);
                    if (!delAck) return OpOutcome::StorageError;
                    delAck->bind(1, mainPendingAckKey(op.destinationId));
                    if (!execStmtChecked(*delAck, &opError)) return OpOutcome::StorageError;
                    if (m_db.changes() > 0) wroteMain = true;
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
            if (op.kind == "mark_owed") {
                std::vector<std::int64_t> listenIds;
                {
                    auto listensQuery = m_adoptedDb.prepare(
                        "SELECT destination_id, listen_id FROM scrobble_bridge_pending_listen "
                        "WHERE op_id = ? ORDER BY destination_id, listen_id");
                    if (!listensQuery) {
                        opError = listensQuery.error();
                        return OpOutcome::StorageError;
                    }
                    listensQuery->bind(1, op.opId);
                    while (true) {
                        auto row = listensQuery->step();
                        if (!row) {
                            opError = row.error();
                            return OpOutcome::StorageError;
                        }
                        if (!*row) break;
                        const std::string_view destId = listensQuery->columnTextView(0);
                        const std::int64_t listenId = listensQuery->columnInt64(1);
                        if (destId != op.destinationId || listenId <= 0) {
                            opError = "Invalid pending mark_owed recovery member";
                            return OpOutcome::DestinationRejected;
                        }
                        listenIds.push_back(listenId);
                    }
                }
                if (listenIds.empty() || op.cutoffListenId <= 0 || listenIds.back() != op.cutoffListenId) {
                    opError = "Incomplete pending mark_owed recovery record";
                    return OpOutcome::DestinationRejected;
                }
                if (verifiedAdoptedApplied) {
                    if (!op.hasMemberCount || op.memberCount != static_cast<std::int64_t>(listenIds.size())
                        || !op.hasMemberChecksum || op.memberChecksum.empty()
                        || computePendingListenChecksum(listenIds) != op.memberChecksum) {
                        opError = "Unverifiable pending mark_owed recovery record";
                        return OpOutcome::DestinationRejected;
                    }
                } else {
                    if (op.hasMemberCount || op.hasMemberChecksum) {
                        opError = "Malformed legacy mark_owed recovery record";
                        return OpOutcome::DestinationRejected;
                    }
                    // Legacy mark_owed records carry no member digest. Accept replay
                    // only when adopted.scrobble_delivery already reflects Phase 1 and
                    // every unsent listen up to cutoff is accounted for in members.
                    const std::unordered_set<std::int64_t> memberSet(listenIds.begin(), listenIds.end());
                    std::unordered_map<std::int64_t, int> adoptedSentById;
                    {
                        auto adoptedRows = m_adoptedDb.prepare(
                            "SELECT listen_id, ready, sent FROM scrobble_delivery "
                            "WHERE generation_id='legacy-installation' AND destination_id = ?");
                        if (!adoptedRows) {
                            opError = adoptedRows.error();
                            return OpOutcome::StorageError;
                        }
                        adoptedRows->bind(1, op.destinationId);
                        while (true) {
                            auto row = adoptedRows->step();
                            if (!row) {
                                opError = row.error();
                                return OpOutcome::StorageError;
                            }
                            if (!*row) break;
                            const std::string_view raw = adoptedRows->columnTextView(0);
                            if (!raw.starts_with("legacy:")) continue;
                            std::int64_t id = 0;
                            if (!parsePositiveInt64(raw.substr(7), id)) continue;
                            const int ready = adoptedRows->columnInt(1);
                            const int sent = adoptedRows->columnInt(2);
                            adoptedSentById.insert_or_assign(id, sent);
                            if (memberSet.contains(id) && sent == 0 && ready == 0) {
                                opError = "Ambiguous legacy mark_owed recovery record";
                                return OpOutcome::DestinationRejected;
                            }
                            if (id <= op.cutoffListenId && sent == 0 && !memberSet.contains(id)) {
                                opError = "Incomplete legacy mark_owed recovery record";
                                return OpOutcome::DestinationRejected;
                            }
                        }
                    }
                    {
                        auto mainListens = prepareChecked(m_db,
                            "SELECT l.id, COALESCE(d.sent, 0) FROM listens l "
                            "LEFT JOIN listen_deliveries d "
                            "  ON d.listen_id = l.id AND d.destination_id = ? "
                            "WHERE l.id <= ?", &opError);
                        if (!mainListens) return OpOutcome::StorageError;
                        mainListens->bind(1, op.destinationId);
                        mainListens->bind(2, op.cutoffListenId);
                        while (true) {
                            auto row = stepChecked(*mainListens, &opError);
                            if (!row) return OpOutcome::StorageError;
                            if (!*row) break;
                            const std::int64_t id = mainListens->columnInt64(0);
                            const int mainSent = mainListens->columnInt(1);
                            const auto adoptedIt = adoptedSentById.find(id);
                            const bool alreadySent = (adoptedIt != adoptedSentById.end())
                                ? (adoptedIt->second != 0)
                                : (mainSent != 0);
                            if (!alreadySent && !memberSet.contains(id)) {
                                opError = "Incomplete legacy mark_owed recovery record";
                                return OpOutcome::DestinationRejected;
                            }
                        }
                    }
                }
                // Replay never mutates adopted.scrobble_delivery so subsequent
                // adopted-generation clears or settlements remain intact.
                auto existing = prepareChecked(m_db,
                    "SELECT 1 FROM listen_deliveries WHERE listen_id = ? AND destination_id = ?", &opError);
                if (!existing) return OpOutcome::StorageError;
                auto ins = prepareChecked(m_db,
                    "INSERT OR IGNORE INTO listen_deliveries(listen_id, destination_id, sent) "
                    "SELECT id, ?, 0 FROM listens WHERE id = ?", &opError);
                if (!ins) return OpOutcome::StorageError;
                auto verify = prepareChecked(m_db,
                    "SELECT COUNT(*) FROM listens l "
                    "WHERE l.id = ? AND NOT EXISTS("
                    "  SELECT 1 FROM listen_deliveries d "
                    "  WHERE d.listen_id = l.id AND d.destination_id = ? AND d.sent = 0)", &opError);
                if (!verify) return OpOutcome::StorageError;

                for (std::int64_t listenId : listenIds) {
                    existing->resetAndClear();
                    existing->bind(1, listenId);
                    existing->bind(2, op.destinationId);
                    auto existsRow = stepChecked(*existing, &opError);
                    if (!existsRow) return OpOutcome::StorageError;
                    if (*existsRow) continue;

                    ins->resetAndClear();
                    ins->bind(1, op.destinationId);
                    ins->bind(2, listenId);
                    if (!execStmtChecked(*ins, &opError)) return OpOutcome::StorageError;
                    if (m_db.changes() > 0) wroteMain = true;

                    verify->resetAndClear();
                    verify->bind(1, listenId);
                    verify->bind(2, op.destinationId);
                    auto verifyRow = stepChecked(*verify, &opError);
                    if (!verifyRow || !*verifyRow) return OpOutcome::StorageError;
                    if (verify->columnInt(0) != 0) {
                        opError = "Could not materialize pending owed listen delivery";
                        return OpOutcome::StorageError;
                    }
                }
                return OpOutcome::Applied;
            }
            opError = "Unsupported pending bridged delivery operation";
            return OpOutcome::DestinationRejected;
        };

        bool mainCommittedWrite = false;
        std::vector<std::string> completed;
        completed.reserve(ops.size());
        {
            ScopedSavepoint applyTx(m_db, &m_lastError, ScopedSavepoint::Lock::Deferred);
            if (!applyTx.active()) {
                return false;
            }
            if (!isolatedDestinations) {
                for (const PendingOp &op : ops) {
                    std::string opError;
                    const OpOutcome outcome = applyOp(op, mainCommittedWrite, opError);
                    if (outcome != OpOutcome::Applied) {
                        m_lastError = opError;
                        recordErrorMessage(m_lastError);
                        return false;
                    }
                    completed.push_back(op.opId);
                }
            } else {
                // Group pending operations by destination so an ambiguous or
                // unreconcilable intent blocks only its own destination while
                // unrelated bridged destinations still reconcile and open cleanly.
                std::vector<std::string> destOrder;
                std::unordered_map<std::string, std::vector<const PendingOp *>> opsByDest;
                for (const PendingOp &op : ops) {
                    if (op.destinationId.empty()) {
                        m_lastError = "Invalid pending bridged delivery operation";
                        recordErrorMessage(m_lastError);
                        return false;
                    }
                    if (!opsByDest.contains(op.destinationId)) {
                        destOrder.push_back(op.destinationId);
                    }
                    opsByDest[op.destinationId].push_back(&op);
                }
                for (const std::string &destId : destOrder) {
                    ScopedSavepoint destTx(m_db, &m_lastError, ScopedSavepoint::Lock::Deferred);
                    if (!destTx.active()) {
                        return false;
                    }
                    bool destWroteMain = false;
                    bool destRejected = false;
                    std::vector<std::string> destCompleted;
                    const auto &destOps = opsByDest[destId];
                    destCompleted.reserve(destOps.size());
                    for (const PendingOp *op : destOps) {
                        std::string opError;
                        const OpOutcome outcome = applyOp(*op, destWroteMain, opError);
                        if (outcome == OpOutcome::StorageError) {
                            m_lastError = opError;
                            recordErrorMessage(m_lastError);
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
                    completed.insert(completed.end(), destCompleted.begin(), destCompleted.end());
                }
            }

            if (completed.empty()) {
                return applyTx.rollback();
            }

            // Ensure history.sqlite-wal writes and FULL-syncs a frame before
            // retiring any pending intent, even when main rows were already in
            // their target state.
            if (!mainCommittedWrite) {
                if (auto frame = m_db.writeWalFrame(); !frame) {
                    m_lastError = frame.error();
                    SqliteErrorCapture::record(frame.error());
                    return false;
                }
            }
            if (!applyTx.commit()) {
                return false;
            }
        }

        // Commit and release main while keeping adopted locked so no concurrent
        // writer can observe a retired intent without the FULL-synced main WAL.
        bool suspendedBatch = false;
        if (!m_inBatch) {
            if (auto rel = mainTx->release(); !rel) {
                m_lastError = rel.error();
                SqliteErrorCapture::record(rel.error());
                return false;
            }
            mainTx.reset();
            releaseMain.dismiss();
        } else {
            if (!execChecked(m_db, "RELEASE SAVEPOINT muzaiten_history_batch", &m_lastError)) {
                return false;
            }
            m_inBatch = false;
            suspendedBatch = true;
        }

        std::string retireError;
        bool retired = deletePendingOpsInTx(m_adoptedDb, completed, &retireError);
        if (retired) {
            if (auto commitRes = m_adoptedDb.exec("COMMIT"); !commitRes) {
                retired = false;
                retireError = commitRes.error();
            }
        }
        if (retired) {
            rollbackAdopted.dismiss();
        } else {
            (void)m_adoptedDb.exec("ROLLBACK");
            rollbackAdopted.dismiss();
            m_lastError = !retireError.empty()
                ? retireError
                : std::string("Could not retire pending bridged operation");
            recordErrorMessage(m_lastError);
        }

        // Release adopted before ever re-acquiring main so lock order stays
        // strictly main -> adopted even on failure.
        if (suspendedBatch) {
            std::string reopenError;
            if (execChecked(m_db, "SAVEPOINT muzaiten_history_batch", &reopenError) && acquireMainWriteLock()) {
                m_inBatch = true;
                m_batchHasWrites = false;
                m_batchDirtiedMain = false;
            } else {
                (void)m_db.exec("ROLLBACK TO SAVEPOINT muzaiten_history_batch");
                (void)m_db.exec("RELEASE SAVEPOINT muzaiten_history_batch");
                if (m_lastError.empty()) m_lastError = reopenError;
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

    m_lastError = "Pending bridged delivery operations did not settle";
    recordErrorMessage(m_lastError);
    return false;
}

bool ListenHistoryStore::bindBridgedDeliveries(const std::string &file, const std::string &destinationId,
                                               std::unordered_set<std::string> *isolatedDestinations)
{
    if (isolatedDestinations) isolatedDestinations->clear();
    if (!isOpen() || file.empty()) {
        m_lastError = "Legacy delivery ledger path is unavailable";
        return false;
    }
    m_bridgedDeliveriesPath = file;
    if (!m_readOnly && !m_inBatch && !ensureMainFullSync()) {
        return false;
    }
    if (!m_bridgedDeliveries) {
        std::error_code ec;
        if (!std::filesystem::is_regular_file(std::filesystem::path(file), ec) || ec) {
            m_lastError = "Legacy delivery ledger not found";
            return false;
        }
        {
            auto stmt = prepareChecked(m_db, "ATTACH DATABASE ? AS adopted", &m_lastError);
            if (!stmt) return false;
            stmt->bind(1, file);
            if (!execStmtChecked(*stmt, &m_lastError)) return false;
        }
        if (m_readOnly) {
            if (auto chk = m_db.prepare(
                    "SELECT 1 FROM adopted.sqlite_master WHERE type='table' AND name='scrobble_bridge_pending_op'")) {
                auto row = chk->step();
                m_hasBridgedPendingOpsTable = row && *row;
            }
            if (auto chk = m_db.prepare(
                    "SELECT 1 FROM adopted.sqlite_master WHERE type='table' AND name='scrobble_bridge_pending_listen'")) {
                auto row = chk->step();
                m_hasBridgedPendingListensTable = row && *row;
            }
            m_hasBridgedPendingOpVerifiedCols = false;
            if (m_hasBridgedPendingOpsTable) {
                if (auto chk = m_db.prepare("PRAGMA adopted.table_info(scrobble_bridge_pending_op)")) {
                    while (true) {
                        auto row = chk->step();
                        if (!row || !*row) break;
                        if (chk->columnTextView(1) == "adopted_applied") {
                            m_hasBridgedPendingOpVerifiedCols = true;
                            break;
                        }
                    }
                }
            }
        } else if (!ensureAdoptedWriteDb()) {
            (void)m_db.exec("DETACH DATABASE adopted");
            return false;
        }
        m_bridgedDeliveries = true;
    }
    const std::vector<std::string> scope = destinationId.empty()
        ? std::vector<std::string>{} : std::vector<std::string>{destinationId};
    if (!m_readOnly && !reconcilePendingBridgedOps(scope, isolatedDestinations)) {
        return false;
    }
    return true;
}

int ListenHistoryStore::pendingCount(const std::string &destinationId) const
{
    MUZAITEN_ASSERT_NOT_GUI("ListenHistoryStore::pendingCount");
    return deliveryCount(destinationId, false);
}

int ListenHistoryStore::sentCount(const std::string &destinationId) const
{
    MUZAITEN_ASSERT_NOT_GUI("ListenHistoryStore::sentCount");
    return deliveryCount(destinationId, true);
}

int ListenHistoryStore::deliveryCount(const std::string &destinationId, bool sent) const
{
    MUZAITEN_ASSERT_NOT_GUI("ListenHistoryStore::deliveryCount");
    if (!m_db.isOpen() || destinationId.empty()) {
        return 0;
    }
    const std::string bridge = m_bridgedDeliveries
        ? std::string(" AND NOT EXISTS(SELECT 1 FROM adopted.scrobble_delivery a WHERE a.generation_id='legacy-installation'"
                      " AND a.listen_id='legacy:'||d.listen_id AND a.destination_id=d.destination_id)")
        : std::string();
    const std::string sql =
        "SELECT COUNT(*) FROM listen_deliveries d WHERE destination_id = ? AND sent = ?"
        + bridge + bridgedPendingOpFilter("d");
    int native = 0;
    {
        auto stmt = prepareChecked(m_db, sql);
        if (!stmt) return 0;
        stmt->bind(1, destinationId);
        stmt->bind(2, sent ? 1 : 0);
        auto row = stepChecked(*stmt);
        if (!row || !*row) return 0;
        native = stmt->columnInt(0);
    }
    if (!m_bridgedDeliveries) return native;
    if (!sent && m_hasBridgedPendingOpsTable && m_hasBridgedPendingListensTable
        && m_hasBridgedPendingOpVerifiedCols) {
        if (auto pendingOwed = prepareChecked(m_db,
                "SELECT COUNT(DISTINCT pl.listen_id) FROM adopted.scrobble_bridge_pending_op p "
                "JOIN adopted.scrobble_bridge_pending_listen pl ON pl.op_id = p.op_id "
                "JOIN listens l ON l.id = pl.listen_id "
                "WHERE p.kind = 'mark_owed' AND p.adopted_applied = 1 AND p.destination_id = ?"
                " AND pl.destination_id = p.destination_id"
                " AND NOT EXISTS(SELECT 1 FROM adopted.scrobble_delivery a WHERE a.generation_id='legacy-installation'"
                "  AND a.listen_id='legacy:'||pl.listen_id AND a.destination_id=pl.destination_id)"
                " AND NOT EXISTS(SELECT 1 FROM listen_deliveries d2 WHERE d2.listen_id=pl.listen_id"
                "  AND d2.destination_id=pl.destination_id)")) {
            pendingOwed->bind(1, destinationId);
            auto row = stepChecked(*pendingOwed);
            if (row && *row) native += pendingOwed->columnInt(0);
        }
    }
    if (auto adoptedStmt = prepareChecked(m_db,
            "SELECT COUNT(*) FROM adopted.scrobble_delivery"
            " WHERE generation_id='legacy-installation' AND destination_id=? AND ready=1 AND sent=?")) {
        adoptedStmt->bind(1, destinationId);
        adoptedStmt->bind(2, sent ? 1 : 0);
        auto row = stepChecked(*adoptedStmt);
        if (row && *row) return native + adoptedStmt->columnInt(0);
    }
    return native;
}

int ListenHistoryStore::totalCount() const
{
    MUZAITEN_ASSERT_NOT_GUI("ListenHistoryStore::totalCount");
    if (!m_db.isOpen()) {
        return 0;
    }
    auto stmt = prepareChecked(m_db, "SELECT COUNT(*) FROM listens");
    if (!stmt) return 0;
    auto row = stepChecked(*stmt);
    return (row && *row) ? stmt->columnInt(0) : 0;
}

DeliverySettlement ListenHistoryStore::settleDeliveredImpl(const std::string &destinationId,
                                                           const std::vector<std::int64_t> &ids,
                                                           bool requireAllPresent, int *settledCount,
                                                           std::optional<ScrobbleQueueEpoch> expectedQueueEpoch)
{
    MUZAITEN_ASSERT_NOT_GUI("ListenHistoryStore::settleDelivered");
    if (settledCount) *settledCount = 0;
    if (!m_db.isOpen() || m_readOnly || destinationId.empty()) {
        return DeliverySettlement::Failed;
    }
    if (ids.empty()) {
        return DeliverySettlement::Settled;
    }
    std::vector<std::int64_t> uniqueIds;
    std::unordered_set<std::int64_t> seen;
    uniqueIds.reserve(ids.size());
    for (std::int64_t id : ids) {
        if (id <= 0) {
            m_lastError = "Invalid listen id for delivery acknowledgement";
            recordErrorMessage(m_lastError);
            return DeliverySettlement::Failed;
        }
        if (seen.insert(id).second) {
            uniqueIds.push_back(id);
        }
    }

    std::unique_ptr<SqliteSavepoint> mainTx;
    bool holdingAdoptedLock = false;
    if (!m_bridgedDeliveriesPath.empty()) {
        if (m_inBatch && !m_pendingBatchCleanupOps.empty()) {
            m_lastError = "Pending bridged delivery recovery must finish before further batch writes";
            recordErrorMessage(m_lastError);
            return DeliverySettlement::Failed;
        }
        if (!reconcileAndLockBridged(mainTx, /*keepCleanLocks=*/true, {destinationId})) {
            return DeliverySettlement::Failed;
        }
        holdingAdoptedLock = true;
    }
    auto releaseAdopted = muzaiten::native::makeScopeGuard([this, &holdingAdoptedLock] {
        if (holdingAdoptedLock) {
            (void)m_adoptedDb.exec("ROLLBACK");
        }
    });

    const auto txLock = (m_inBatch || holdingAdoptedLock || m_bridgedDeliveries)
        ? ScopedSavepoint::Lock::Deferred : ScopedSavepoint::Lock::Immediate;
    ScopedSavepoint tx(m_db, &m_lastError, txLock);
    if (!tx.active()) {
        return DeliverySettlement::Failed;
    }
    if (expectedQueueEpoch.has_value()) {
        const auto currentEpoch = readMainQueueEpochInTx(m_db, destinationId);
        if (!currentEpoch) {
            m_lastError = currentEpoch.error();
            recordErrorMessage(m_lastError);
            return DeliverySettlement::Failed;
        }
        if (*currentEpoch != expectedQueueEpoch->legacyEpoch) {
            return DeliverySettlement::StaleEpoch;
        }
        if (holdingAdoptedLock) {
            const auto currentAdoptedEpoch = readAdoptedQueueEpochInTx(m_adoptedDb, destinationId);
            if (!currentAdoptedEpoch) {
                m_lastError = currentAdoptedEpoch.error();
                recordErrorMessage(m_lastError);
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
    constexpr std::size_t kChunkSize = 400;
    for (std::size_t offset = 0; offset < uniqueIds.size(); offset += kChunkSize) {
        const std::size_t count = std::min(kChunkSize, uniqueIds.size() - offset);
        const std::string marks = sqlPlaceholders(count);
        {
            auto stmt = prepareChecked(m_db,
                "UPDATE listen_deliveries SET sent = 1 "
                "WHERE destination_id = ? AND sent = 0 AND listen_id IN (" + marks + ")", &m_lastError);
            if (!stmt) return DeliverySettlement::Failed;
            stmt->bind(1, destinationId);
            for (std::size_t i = 0; i < count; ++i) {
                stmt->bind(static_cast<int>(2 + i), uniqueIds[offset + i]);
            }
            if (!execStmtChecked(*stmt, &m_lastError)) return DeliverySettlement::Failed;
            updated += m_db.changes();
        }
        {
            auto verify = prepareChecked(m_db,
                "SELECT COUNT(*), COALESCE(SUM(CASE WHEN sent = 0 THEN 1 ELSE 0 END), 0) "
                "FROM listen_deliveries "
                "WHERE destination_id = ? AND listen_id IN (" + marks + ")", &m_lastError);
            if (!verify) return DeliverySettlement::Failed;
            verify->bind(1, destinationId);
            for (std::size_t i = 0; i < count; ++i) {
                verify->bind(static_cast<int>(2 + i), uniqueIds[offset + i]);
            }
            auto row = stepChecked(*verify, &m_lastError);
            if (!row || !*row) return DeliverySettlement::Failed;
            present += verify->columnInt(0);
            remainingUnsent += verify->columnInt(1);
        }
    }
    if (remainingUnsent > 0 || (requireAllPresent && static_cast<std::size_t>(present) != uniqueIds.size())) {
        m_lastError = "Could not persist scrobble delivery acknowledgement";
        recordErrorMessage(m_lastError);
        return DeliverySettlement::Failed;
    }
    if (!tx.commit()) {
        return DeliverySettlement::Failed;
    }
    if (mainTx) {
        if (auto rel = mainTx->release(); !rel) {
            m_lastError = rel.error();
            SqliteErrorCapture::record(rel.error());
            return DeliverySettlement::Failed;
        }
        mainTx.reset();
    }
    if (m_inBatch) {
        m_batchHasWrites = true;
        if (updated > 0) m_batchDirtiedMain = true;
    }
    if (settledCount) *settledCount = updated;
    return (static_cast<std::size_t>(present) == uniqueIds.size()
            && static_cast<std::size_t>(updated) == uniqueIds.size())
        ? DeliverySettlement::Settled
        : DeliverySettlement::ClearedOrAlreadySent;
}

DeliverySettlement ListenHistoryStore::settleDelivered(const std::string &destinationId,
                                                       const std::vector<std::int64_t> &ids,
                                                       int *settledCount,
                                                       std::optional<ScrobbleQueueEpoch> expectedQueueEpoch)
{
    return settleDeliveredImpl(destinationId, ids, /*requireAllPresent=*/false, settledCount, expectedQueueEpoch);
}

bool ListenHistoryStore::markSent(const std::string &destinationId, const std::vector<std::int64_t> &ids)
{
    return settleDeliveredImpl(destinationId, ids, /*requireAllPresent=*/true, nullptr) != DeliverySettlement::Failed;
}

std::expected<std::int64_t, std::string> ListenHistoryStore::queueEpoch(const std::string &destinationId) const
{
    MUZAITEN_ASSERT_NOT_GUI("ListenHistoryStore::queueEpoch");
    if (!m_db.isOpen() || destinationId.empty()) {
        return std::unexpected(std::string("Listen history store is not open"));
    }
    return readMainQueueEpochInTx(m_db, destinationId);
}

std::expected<std::optional<ScrobblePendingAck>, std::string> ListenHistoryStore::loadPendingAck(
    const std::string &destinationId) const
{
    MUZAITEN_ASSERT_NOT_GUI("ListenHistoryStore::loadPendingAck");
    if (destinationId.empty()) return std::nullopt;
    const auto raw = tryMetaValue(mainPendingAckKey(destinationId));
    if (!raw) return std::unexpected(raw.error());
    if (!*raw || (*raw)->empty()) return std::nullopt;
    const auto parsed = ScrobbleDeliveryStore::parsePendingAck(**raw);
    if (!parsed) return std::unexpected(parsed.error());
    return *parsed;
}

PendingAckWriteResult ListenHistoryStore::savePendingAck(const std::string &destinationId,
                                                         const ScrobblePendingAck &ack)
{
    MUZAITEN_ASSERT_NOT_GUI("ListenHistoryStore::savePendingAck");
    if (!m_db.isOpen() || m_readOnly || destinationId.empty() || ack.routeDigest.empty()
        || !ack.queueEpoch.isValid() || ack.isEmpty()) {
        m_lastError = "Invalid scrobble pending acknowledgement";
        return PendingAckWriteResult::Failed;
    }
    if (!ensureMainFullSync()) {
        return PendingAckWriteResult::Failed;
    }
    const auto lock = (m_inBatch || m_bridgedDeliveries)
        ? ScopedSavepoint::Lock::Deferred : ScopedSavepoint::Lock::Immediate;
    ScopedSavepoint tx(m_db, &m_lastError, lock);
    if (!tx.active()) {
        return PendingAckWriteResult::Failed;
    }
    if (m_bridgedDeliveries && !acquireMainWriteLock()) {
        return PendingAckWriteResult::Failed;
    }
    const auto currentEpoch = readMainQueueEpochInTx(m_db, destinationId);
    if (!currentEpoch) {
        m_lastError = currentEpoch.error();
        recordErrorMessage(m_lastError);
        return PendingAckWriteResult::Failed;
    }
    if (*currentEpoch != ack.queueEpoch.legacyEpoch) {
        return PendingAckWriteResult::StaleEpoch;
    }
    const std::string key = mainPendingAckKey(destinationId);
    const std::string serialized = ScrobbleDeliveryStore::serializePendingAck(ack);
    {
        auto stmt = prepareChecked(m_db,
            "INSERT INTO meta(key, value) VALUES(?, ?) "
            "ON CONFLICT(key) DO UPDATE SET value = excluded.value", &m_lastError);
        if (!stmt) return PendingAckWriteResult::Failed;
        stmt->bind(1, key);
        stmt->bind(2, serialized);
        if (!execStmtChecked(*stmt, &m_lastError)) return PendingAckWriteResult::Failed;
    }
    {
        auto verify = prepareChecked(m_db, "SELECT value FROM meta WHERE key = ?", &m_lastError);
        if (!verify) return PendingAckWriteResult::Failed;
        verify->bind(1, key);
        auto row = stepChecked(*verify, &m_lastError);
        if (!row) return PendingAckWriteResult::Failed;
        if (!*row || verify->columnTextView(0) != serialized) {
            m_lastError = "Could not persist scrobble acknowledgement receipt";
            recordErrorMessage(m_lastError);
            return PendingAckWriteResult::Failed;
        }
    }
    if (!tx.commit()) {
        return PendingAckWriteResult::Failed;
    }
    if (m_inBatch) {
        m_batchHasWrites = true;
        m_batchDirtiedMain = true;
    }
    return PendingAckWriteResult::Saved;
}

bool ListenHistoryStore::clearPendingAck(const std::string &destinationId)
{
    MUZAITEN_ASSERT_NOT_GUI("ListenHistoryStore::clearPendingAck");
    if (destinationId.empty()) return true;
    if (!m_db.isOpen() || m_readOnly) return false;
    if (!ensureMainFullSync()) return false;
    const auto lock = (m_inBatch || m_bridgedDeliveries)
        ? ScopedSavepoint::Lock::Deferred : ScopedSavepoint::Lock::Immediate;
    ScopedSavepoint tx(m_db, &m_lastError, lock);
    if (!tx.active()) return false;
    if (m_bridgedDeliveries && !acquireMainWriteLock()) return false;
    const std::string key = mainPendingAckKey(destinationId);
    bool deletedRow = false;
    {
        auto del = prepareChecked(m_db, "DELETE FROM meta WHERE key = ?", &m_lastError);
        if (!del) return false;
        del->bind(1, key);
        if (!execStmtChecked(*del, &m_lastError)) return false;
        deletedRow = m_db.changes() > 0;
    }
    {
        auto verify = prepareChecked(m_db, "SELECT COUNT(*) FROM meta WHERE key = ?", &m_lastError);
        if (!verify) return false;
        verify->bind(1, key);
        auto row = stepChecked(*verify, &m_lastError);
        if (!row) return false;
        if (!*row || verify->columnInt(0) != 0) {
            m_lastError = "Could not clear scrobble acknowledgement receipt";
            return false;
        }
    }
    if (!tx.commit()) return false;
    if (m_inBatch) {
        m_batchHasWrites = true;
        if (deletedRow) m_batchDirtiedMain = true;
    }
    return true;
}

int ListenHistoryStore::clearPending(const std::string &destinationId)
{
    if (!m_db.isOpen()) {
        return -1;
    }
    if (destinationId.empty()) {
        return 0;
    }
    return clearPending(std::vector<std::string>{destinationId});
}

int ListenHistoryStore::clearPending(const std::vector<std::string> &destinationIds)
{
    MUZAITEN_ASSERT_NOT_GUI("ListenHistoryStore::clearPending");
    if (!m_db.isOpen() || m_readOnly) {
        return -1;
    }
    std::vector<std::string> uniqueDestinations;
    std::unordered_set<std::string> seen;
    uniqueDestinations.reserve(destinationIds.size());
    for (const std::string &destinationId : destinationIds) {
        if (!destinationId.empty() && seen.insert(destinationId).second) {
            uniqueDestinations.push_back(destinationId);
        }
    }
    if (uniqueDestinations.empty()) {
        return 0;
    }
    // Dropping the obligation, not the listen: local history is permanent and
    // deliveries already completed stay recorded as completed.
    if (m_bridgedDeliveriesPath.empty()) {
        ScopedSavepoint transaction(m_db, &m_lastError);
        if (!transaction.active()) {
            return -1;
        }
        int native = 0;
        for (const std::string &destinationId : uniqueDestinations) {
            {
                auto del = prepareChecked(m_db,
                    "DELETE FROM listen_deliveries WHERE destination_id = ? AND sent = 0", &m_lastError);
                if (!del) return -1;
                del->bind(1, destinationId);
                if (!execStmtChecked(*del, &m_lastError)) return -1;
                native += m_db.changes();
            }
            {
                auto verify = prepareChecked(m_db,
                    "SELECT COUNT(*) FROM listen_deliveries WHERE destination_id = ? AND sent = 0", &m_lastError);
                if (!verify) return -1;
                verify->bind(1, destinationId);
                auto row = stepChecked(*verify, &m_lastError);
                if (!row || !*row) return -1;
                if (verify->columnInt(0) != 0) {
                    m_lastError = "Could not clear pending listen deliveries";
                    recordErrorMessage(m_lastError);
                    return -1;
                }
            }
            {
                auto delAck = prepareChecked(m_db, "DELETE FROM meta WHERE key = ?", &m_lastError);
                if (!delAck) return -1;
                delAck->bind(1, mainPendingAckKey(destinationId));
                if (!execStmtChecked(*delAck, &m_lastError)) return -1;
            }
            const auto currentEpoch = readMainQueueEpochInTx(m_db, destinationId);
            if (!currentEpoch) {
                m_lastError = currentEpoch.error();
                recordErrorMessage(m_lastError);
                return -1;
            }
            if (!writeMainQueueEpochInTx(m_db, destinationId, *currentEpoch + 1, &m_lastError)) {
                recordErrorMessage(m_lastError);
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
    if (m_inBatch && !m_pendingBatchCleanupOps.empty()) {
        m_lastError = "Pending bridged delivery recovery must finish before further batch writes";
        recordErrorMessage(m_lastError);
        return -1;
    }
    std::unique_ptr<SqliteSavepoint> mainTx;
    if (!reconcileAndLockBridged(mainTx, /*keepCleanLocks=*/true, uniqueDestinations)) {
        return -1;
    }

    struct DestPlan {
        std::string destinationId;
        std::vector<std::int64_t> nativePendingIds;
        std::int64_t cutoffListenId = 0;
        std::int64_t nextEpoch = 1;
        std::string opId;
    };
    std::vector<DestPlan> plans;
    plans.reserve(uniqueDestinations.size());
    bool anyNativeDeletes = false;
    std::vector<std::string> createdOps;
    int bridgedCleared = 0;
    int nativeCleared = 0;

    auto rollbackAdopted = muzaiten::native::makeScopeGuard([this] { (void)m_adoptedDb.exec("ROLLBACK"); });

    for (const std::string &destinationId : uniqueDestinations) {
        DestPlan plan;
        plan.destinationId = destinationId;

        const auto mainEpoch = readMainQueueEpochInTx(m_db, destinationId);
        if (!mainEpoch) {
            m_lastError = mainEpoch.error();
            recordErrorMessage(m_lastError);
            return -1;
        }
        const auto adoptedEpoch = readAdoptedQueueEpochInTx(m_adoptedDb, destinationId);
        if (!adoptedEpoch) {
            m_lastError = adoptedEpoch.error();
            recordErrorMessage(m_lastError);
            return -1;
        }
        plan.nextEpoch = std::max(*mainEpoch, *adoptedEpoch) + 1;

        std::vector<std::int64_t> allLegacyPendingIds;
        {
            auto legacy = prepareChecked(m_db,
                "SELECT listen_id FROM listen_deliveries WHERE destination_id = ? AND sent = 0", &m_lastError);
            if (!legacy) return -1;
            legacy->bind(1, destinationId);
            while (true) {
                auto row = stepChecked(*legacy, &m_lastError);
                if (!row) return -1;
                if (!*row) break;
                allLegacyPendingIds.push_back(legacy->columnInt64(0));
            }
        }

        std::unordered_set<std::int64_t> bridgedIds;
        {
            auto bridged = m_adoptedDb.prepare(
                "SELECT listen_id FROM scrobble_delivery "
                "WHERE generation_id='legacy-installation' AND destination_id = ?");
            if (!bridged) {
                m_lastError = bridged.error();
                SqliteErrorCapture::record(bridged.error());
                return -1;
            }
            bridged->bind(1, destinationId);
            while (true) {
                auto row = bridged->step();
                if (!row) {
                    m_lastError = row.error();
                    SqliteErrorCapture::record(row.error());
                    return -1;
                }
                if (!*row) break;
                const std::string_view raw = bridged->columnTextView(0);
                if (raw.starts_with("legacy:")) {
                    std::int64_t id = 0;
                    if (parsePositiveInt64(raw.substr(7), id)) bridgedIds.insert(id);
                }
            }
        }

        for (std::int64_t id : allLegacyPendingIds) {
            if (!bridgedIds.contains(id)) {
                plan.nativePendingIds.push_back(id);
                if (id > plan.cutoffListenId) plan.cutoffListenId = id;
            }
        }
        if (plan.cutoffListenId > 0) {
            plan.opId = muzaiten::native::randomUuidV4();
            anyNativeDeletes = true;
        }
        plans.push_back(std::move(plan));
    }

    // Stage main deletes inside a nested savepoint before committing adopted so
    // any main or adopted error leaves both databases untouched.
    ScopedSavepoint mainChanges(m_db, &m_lastError, ScopedSavepoint::Lock::Deferred);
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
        {
            auto delAck = prepareChecked(m_db, "DELETE FROM meta WHERE key = ?", &m_lastError);
            if (!delAck) return -1;
            delAck->bind(1, mainPendingAckKey(plan.destinationId));
            if (!execStmtChecked(*delAck, &m_lastError)) return -1;
        }
        if (!writeMainQueueEpochInTx(m_db, plan.destinationId, plan.nextEpoch, &m_lastError)) {
            recordErrorMessage(m_lastError);
            return -1;
        }
    }

    for (const DestPlan &plan : plans) {
        {
            auto upd = m_adoptedDb.prepare(
                "UPDATE scrobble_delivery SET ready=0 WHERE generation_id='legacy-installation'"
                " AND destination_id=? AND sent=0 AND ready=1");
            if (!upd) {
                m_lastError = upd.error();
                SqliteErrorCapture::record(upd.error());
                return -1;
            }
            upd->bind(1, plan.destinationId);
            if (auto res = upd->exec(); !res) {
                m_lastError = res.error();
                SqliteErrorCapture::record(res.error());
                return -1;
            }
            bridgedCleared += m_adoptedDb.changes();
        }
        {
            auto verify = m_adoptedDb.prepare(
                "SELECT COUNT(*) FROM scrobble_delivery WHERE generation_id='legacy-installation'"
                " AND destination_id=? AND sent=0 AND ready=1");
            if (!verify) {
                m_lastError = verify.error();
                SqliteErrorCapture::record(verify.error());
                return -1;
            }
            verify->bind(1, plan.destinationId);
            auto row = verify->step();
            if (!row) {
                m_lastError = row.error();
                SqliteErrorCapture::record(row.error());
                return -1;
            }
            if (!*row || verify->columnInt(0) != 0) {
                m_lastError = "Could not clear bridged pending listen deliveries";
                recordErrorMessage(m_lastError);
                return -1;
            }
        }
        {
            auto delAck = m_adoptedDb.prepare("DELETE FROM scrobble_meta WHERE key=?");
            if (!delAck) {
                m_lastError = delAck.error();
                SqliteErrorCapture::record(delAck.error());
                return -1;
            }
            delAck->bind(1, mainPendingAckKey(plan.destinationId));
            if (auto res = delAck->exec(); !res) {
                m_lastError = res.error();
                SqliteErrorCapture::record(res.error());
                return -1;
            }
        }
        if (!writeAdoptedQueueEpochInTx(m_adoptedDb, plan.destinationId, plan.nextEpoch, &m_lastError)) {
            recordErrorMessage(m_lastError);
            return -1;
        }
        if (plan.cutoffListenId > 0) {
            if (!insertAndVerifyPendingOp(m_adoptedDb, plan.opId, "clear_pending",
                                          plan.destinationId, plan.cutoffListenId,
                                          std::nullopt, std::nullopt, &m_lastError)) {
                recordErrorMessage(m_lastError);
                return -1;
            }
            createdOps.push_back(plan.opId);
        }
    }
    if (auto res = m_adoptedDb.exec("COMMIT"); !res) {
        m_lastError = res.error();
        SqliteErrorCapture::record(res.error());
        return -1;
    }
    rollbackAdopted.dismiss();

    if (!m_inBatch) {
        if (!createdOps.empty() && nativeCleared == 0) {
            if (auto frame = m_db.writeWalFrame(); !frame) {
                m_lastError = frame.error();
                SqliteErrorCapture::record(frame.error());
                return -1;
            }
        }
        if (!mainChanges.commit()) return -1;
        if (auto rel = mainTx->release(); !rel) {
            m_lastError = rel.error();
            SqliteErrorCapture::record(rel.error());
            return -1;
        }
        mainTx.reset();
        if (!createdOps.empty()) {
            clearPendingBridgedOps(createdOps, /*recordError=*/false);
        }
    } else {
        if (!mainChanges.commit()) {
            return -1;
        }
        if (!createdOps.empty()) {
            m_batchHasWrites = true;
            if (nativeCleared > 0) m_batchDirtiedMain = true;
            m_pendingBatchCleanupOps.insert(m_pendingBatchCleanupOps.end(), createdOps.begin(), createdOps.end());
        }
    }
    return nativeCleared + bridgedCleared;
}

int ListenHistoryStore::markOwed(const std::string &destinationId, const std::vector<std::int64_t> &ids)
{
    if (!m_db.isOpen() || m_readOnly) {
        return -1;
    }
    if (destinationId.empty() || ids.empty()) {
        return 0;
    }
    return markOwed(std::unordered_map<std::string, std::vector<std::int64_t>>{{destinationId, ids}}, nullptr);
}

int ListenHistoryStore::markOwed(const std::unordered_map<std::string, std::vector<std::int64_t>> &idsByDestination,
                                 std::unordered_map<std::string, int> *perDestinationCounts, bool requireAll)
{
    MUZAITEN_ASSERT_NOT_GUI("ListenHistoryStore::markOwed");
    if (perDestinationCounts) perDestinationCounts->clear();
    if (!m_db.isOpen() || m_readOnly) {
        return -1;
    }
    std::vector<std::string> destinations;
    destinations.reserve(idsByDestination.size());
    for (const auto &[destId, _] : idsByDestination) {
        destinations.push_back(destId);
    }
    std::sort(destinations.begin(), destinations.end());

    struct RequestEntry {
        std::string destinationId;
        std::vector<std::int64_t> uniqueIds;
    };
    std::vector<RequestEntry> requests;
    for (const std::string &destinationId : destinations) {
        if (destinationId.empty()) continue;
        if (perDestinationCounts) perDestinationCounts->insert_or_assign(destinationId, 0);
        const auto &rawIds = idsByDestination.at(destinationId);
        std::vector<std::int64_t> uniqueIds;
        std::unordered_set<std::int64_t> seen;
        uniqueIds.reserve(rawIds.size());
        for (std::int64_t id : rawIds) {
            if (id > 0 && seen.insert(id).second) {
                uniqueIds.push_back(id);
            }
        }
        if (!uniqueIds.empty()) {
            requests.push_back({destinationId, std::move(uniqueIds)});
        }
    }
    if (requests.empty()) {
        return 0;
    }

    if (m_bridgedDeliveriesPath.empty()) {
        int enqueued = 0;
        ScopedSavepoint transaction(m_db, &m_lastError);
        if (!transaction.active()) return -1;
        auto existing = prepareChecked(m_db,
            "SELECT 1 FROM listen_deliveries WHERE listen_id = ? AND destination_id = ?", &m_lastError);
        if (!existing) return -1;
        auto ins = prepareChecked(m_db,
            "INSERT OR IGNORE INTO listen_deliveries(listen_id, destination_id, sent) "
            "SELECT id, ?, 0 FROM listens WHERE id = ?", &m_lastError);
        if (!ins) return -1;
        auto verify = prepareChecked(m_db,
            "SELECT EXISTS(SELECT 1 FROM listen_deliveries d "
            "WHERE d.listen_id = l.id AND d.destination_id = ? AND d.sent = 0) "
            "FROM listens l WHERE l.id = ?", &m_lastError);
        if (!verify) return -1;

        for (const RequestEntry &req : requests) {
            int destAdded = 0;
            for (std::int64_t id : req.uniqueIds) {
                existing->resetAndClear();
                existing->bind(1, id);
                existing->bind(2, req.destinationId);
                auto existsRow = stepChecked(*existing, &m_lastError);
                if (!existsRow) return -1;
                if (*existsRow) continue;

                ins->resetAndClear();
                ins->bind(1, req.destinationId);
                ins->bind(2, id);
                if (!execStmtChecked(*ins, &m_lastError)) return -1;
                const int added = m_db.changes();

                verify->resetAndClear();
                verify->bind(1, req.destinationId);
                verify->bind(2, id);
                auto verifyRow = stepChecked(*verify, &m_lastError);
                if (!verifyRow) return -1;
                const bool found = *verifyRow;
                if (found ? (verify->columnInt(0) == 0) : requireAll) {
                    m_lastError = "Could not mark listen owed for delivery";
                    recordErrorMessage(m_lastError);
                    return -1;
                }
                destAdded += added;
            }
            enqueued += destAdded;
            if (perDestinationCounts) perDestinationCounts->insert_or_assign(req.destinationId, destAdded);
        }
        if (!transaction.commit()) return -1;
        if (m_inBatch) {
            m_batchHasWrites = true;
            if (enqueued > 0) m_batchDirtiedMain = true;
        }
        return enqueued;
    }

    if (m_inBatch && !m_pendingBatchCleanupOps.empty()) {
        m_lastError = "Pending bridged delivery recovery must finish before further batch writes";
        recordErrorMessage(m_lastError);
        return -1;
    }
    std::vector<std::string> requestDestinations;
    requestDestinations.reserve(requests.size());
    for (const RequestEntry &req : requests) {
        requestDestinations.push_back(req.destinationId);
    }
    std::unique_ptr<SqliteSavepoint> mainTx;
    if (!reconcileAndLockBridged(mainTx, /*keepCleanLocks=*/true, requestDestinations)) {
        return -1;
    }

    struct DestPlan {
        std::string destinationId;
        std::vector<std::int64_t> nativeToInsert;
        std::vector<std::int64_t> bridgedToRestore;
        std::vector<std::int64_t> allMainIds;
        std::int64_t maxMainListenId = 0;
        std::string opId;
    };
    std::vector<DestPlan> plans;
    bool anyBridged = false;
    bool anyNative = false;
    std::unordered_map<std::string, int> destCounts;
    std::vector<std::string> createdOps;
    int bridgedRestored = 0;
    int nativeAdded = 0;
    int mainRowsInserted = 0;

    auto rollbackAdopted = muzaiten::native::makeScopeGuard([this] { (void)m_adoptedDb.exec("ROLLBACK"); });

    for (const RequestEntry &req : requests) {
        DestPlan plan;
        plan.destinationId = req.destinationId;
        for (std::int64_t id : req.uniqueIds) {
            {
                auto exists = prepareChecked(m_db, "SELECT 1 FROM listens WHERE id = ?", &m_lastError);
                if (!exists) return -1;
                exists->bind(1, id);
                auto row = stepChecked(*exists, &m_lastError);
                if (!row) return -1;
                if (!*row) {
                    if (requireAll) {
                        m_lastError = "Selected listen is unavailable";
                        return -1;
                    }
                    continue;
                }
            }

            auto bridged = m_adoptedDb.prepare(
                "SELECT ready, sent FROM scrobble_delivery "
                "WHERE generation_id='legacy-installation' AND listen_id = ? AND destination_id = ?");
            if (!bridged) {
                m_lastError = bridged.error();
                SqliteErrorCapture::record(bridged.error());
                return -1;
            }
            bridged->bind(1, "legacy:" + std::to_string(id));
            bridged->bind(2, req.destinationId);
            auto brow = bridged->step();
            if (!brow) {
                m_lastError = brow.error();
                SqliteErrorCapture::record(brow.error());
                return -1;
            }
            if (*brow) {
                const int ready = bridged->columnInt(0);
                const int sent = bridged->columnInt(1);
                if (sent == 0 && ready == 0) {
                    plan.bridgedToRestore.push_back(id);
                    plan.allMainIds.push_back(id);
                    if (id > plan.maxMainListenId) plan.maxMainListenId = id;
                    anyBridged = true;
                }
            } else {
                auto alreadyOwed = prepareChecked(m_db,
                    "SELECT 1 FROM listen_deliveries WHERE listen_id = ? AND destination_id = ?", &m_lastError);
                if (!alreadyOwed) return -1;
                alreadyOwed->bind(1, id);
                alreadyOwed->bind(2, req.destinationId);
                auto orow = stepChecked(*alreadyOwed, &m_lastError);
                if (!orow) return -1;
                if (!*orow) {
                    plan.nativeToInsert.push_back(id);
                    plan.allMainIds.push_back(id);
                    if (id > plan.maxMainListenId) plan.maxMainListenId = id;
                    anyNative = true;
                }
            }
        }
        if (!plan.bridgedToRestore.empty() || !plan.nativeToInsert.empty()) {
            if (!plan.allMainIds.empty()) {
                std::sort(plan.allMainIds.begin(), plan.allMainIds.end());
                plan.maxMainListenId = plan.allMainIds.back();
                plan.opId = muzaiten::native::randomUuidV4();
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
        ScopedSavepoint mainChanges(m_db, &m_lastError, ScopedSavepoint::Lock::Deferred);
        if (!mainChanges.active()) return -1;
        auto ins = prepareChecked(m_db,
            "INSERT OR IGNORE INTO listen_deliveries(listen_id, destination_id, sent) VALUES(?, ?, 0)", &m_lastError);
        if (!ins) return -1;
        auto verify = prepareChecked(m_db,
            "SELECT COUNT(*) FROM listen_deliveries WHERE listen_id = ? AND destination_id = ? AND sent = 0", &m_lastError);
        if (!verify) return -1;
        for (const DestPlan &plan : plans) {
            int destAdded = 0;
            for (std::int64_t id : plan.nativeToInsert) {
                ins->resetAndClear();
                ins->bind(1, id);
                ins->bind(2, plan.destinationId);
                if (!execStmtChecked(*ins, &m_lastError)) return -1;
                const int added = m_db.changes();

                verify->resetAndClear();
                verify->bind(1, id);
                verify->bind(2, plan.destinationId);
                auto vrow = stepChecked(*verify, &m_lastError);
                if (!vrow || !*vrow) return -1;
                if (verify->columnInt(0) != 1) {
                    m_lastError = "Could not mark listen owed for delivery";
                    recordErrorMessage(m_lastError);
                    return -1;
                }
                destAdded += added;
            }
            nativeAdded += destAdded;
            if (perDestinationCounts) perDestinationCounts->insert_or_assign(plan.destinationId, destAdded);
        }
        if (!mainChanges.commit()) return -1;
        if (mainTx) {
            if (auto rel = mainTx->release(); !rel) {
                m_lastError = rel.error();
                SqliteErrorCapture::record(rel.error());
                return -1;
            }
            mainTx.reset();
        }
        if (m_inBatch) {
            m_batchHasWrites = true;
            if (nativeAdded > 0) m_batchDirtiedMain = true;
        }
        return nativeAdded;
    }

    // Stage main listen_deliveries inserts inside a nested savepoint before
    // committing the adopted ledger so any error leaves both databases clean.
    ScopedSavepoint mainChanges(m_db, &m_lastError, ScopedSavepoint::Lock::Deferred);
    if (!mainChanges.active()) return -1;
    {
        auto ins = prepareChecked(m_db,
            "INSERT OR IGNORE INTO listen_deliveries(listen_id, destination_id, sent) VALUES(?, ?, 0)", &m_lastError);
        if (!ins) return -1;
        auto verify = prepareChecked(m_db,
            "SELECT COUNT(*) FROM listen_deliveries WHERE listen_id = ? AND destination_id = ? AND sent = 0", &m_lastError);
        if (!verify) return -1;
        for (const DestPlan &plan : plans) {
            for (std::int64_t id : plan.nativeToInsert) {
                ins->resetAndClear();
                ins->bind(1, id);
                ins->bind(2, plan.destinationId);
                if (!execStmtChecked(*ins, &m_lastError)) return -1;
                const int added = m_db.changes();

                verify->resetAndClear();
                verify->bind(1, id);
                verify->bind(2, plan.destinationId);
                auto vrow = stepChecked(*verify, &m_lastError);
                if (!vrow || !*vrow) return -1;
                if (verify->columnInt(0) != 1) {
                    m_lastError = "Could not mark listen owed for delivery";
                    recordErrorMessage(m_lastError);
                    return -1;
                }
                nativeAdded += added;
                mainRowsInserted += added;
                destCounts[plan.destinationId] += added;
            }
            for (std::int64_t id : plan.bridgedToRestore) {
                ins->resetAndClear();
                ins->bind(1, id);
                ins->bind(2, plan.destinationId);
                if (!execStmtChecked(*ins, &m_lastError)) return -1;
                const int added = m_db.changes();

                verify->resetAndClear();
                verify->bind(1, id);
                verify->bind(2, plan.destinationId);
                auto vrow = stepChecked(*verify, &m_lastError);
                if (!vrow || !*vrow) return -1;
                if (verify->columnInt(0) != 1) {
                    m_lastError = "Could not mark listen owed for delivery";
                    recordErrorMessage(m_lastError);
                    return -1;
                }
                mainRowsInserted += added;
            }
        }
    }

    // Phase 1: commit adopted ledger updates and durable mark_owed intents for
    // the complete selected set in one atomic adopted-DB transaction.
    for (const DestPlan &plan : plans) {
        if (!plan.bridgedToRestore.empty()) {
            auto upd = m_adoptedDb.prepare(
                "UPDATE scrobble_delivery SET ready = 1 "
                "WHERE generation_id='legacy-installation' AND listen_id = ? "
                "AND destination_id = ? AND sent = 0 AND ready = 0");
            if (!upd) {
                m_lastError = upd.error();
                SqliteErrorCapture::record(upd.error());
                return -1;
            }
            auto verifyAdopted = m_adoptedDb.prepare(
                "SELECT COUNT(*) FROM scrobble_delivery "
                "WHERE generation_id='legacy-installation' AND listen_id = ? "
                "AND destination_id = ? AND sent = 0 AND ready = 1");
            if (!verifyAdopted) {
                m_lastError = verifyAdopted.error();
                SqliteErrorCapture::record(verifyAdopted.error());
                return -1;
            }
            for (std::int64_t id : plan.bridgedToRestore) {
                const std::string legacyId = "legacy:" + std::to_string(id);
                upd->resetAndClear();
                upd->bind(1, legacyId);
                upd->bind(2, plan.destinationId);
                if (auto res = upd->exec(); !res) {
                    m_lastError = res.error();
                    SqliteErrorCapture::record(res.error());
                    return -1;
                }
                const int restored = m_adoptedDb.changes();

                verifyAdopted->resetAndClear();
                verifyAdopted->bind(1, legacyId);
                verifyAdopted->bind(2, plan.destinationId);
                auto vrow = verifyAdopted->step();
                if (!vrow) {
                    m_lastError = vrow.error();
                    SqliteErrorCapture::record(vrow.error());
                    return -1;
                }
                if (!*vrow || verifyAdopted->columnInt(0) != 1) {
                    m_lastError = "Could not restore bridged listen delivery";
                    recordErrorMessage(m_lastError);
                    return -1;
                }
                bridgedRestored += restored;
                destCounts[plan.destinationId] += restored;
            }
        }
        if (!plan.allMainIds.empty()) {
            const std::string checksum = computePendingListenChecksum(plan.allMainIds);
            if (!insertAndVerifyPendingOp(m_adoptedDb, plan.opId, "mark_owed",
                                          plan.destinationId, plan.maxMainListenId,
                                          static_cast<std::int64_t>(plan.allMainIds.size()),
                                          checksum, &m_lastError)
                || !insertAndVerifyPendingListens(m_adoptedDb, plan.opId, plan.destinationId,
                                                  plan.allMainIds, checksum, &m_lastError)) {
                recordErrorMessage(m_lastError);
                return -1;
            }
            createdOps.push_back(plan.opId);
        }
    }
    if (auto res = m_adoptedDb.exec("COMMIT"); !res) {
        m_lastError = res.error();
        SqliteErrorCapture::record(res.error());
        return -1;
    }
    rollbackAdopted.dismiss();

    // Phase 2: commit main under FULL sync (or merge into the active batch),
    // then retire the pending mark_owed intents after main is durable.
    if (!m_inBatch) {
        if (!createdOps.empty() && mainRowsInserted == 0) {
            if (auto frame = m_db.writeWalFrame(); !frame) {
                m_lastError = frame.error();
                SqliteErrorCapture::record(frame.error());
                return -1;
            }
        }
        if (!mainChanges.commit()) return -1;
        if (auto rel = mainTx->release(); !rel) {
            m_lastError = rel.error();
            SqliteErrorCapture::record(rel.error());
            return -1;
        }
        mainTx.reset();
        if (!createdOps.empty()) {
            clearPendingBridgedOps(createdOps, /*recordError=*/false);
        }
    } else {
        if (!mainChanges.commit()) {
            return -1;
        }
        if (!createdOps.empty()) {
            m_batchHasWrites = true;
            if (mainRowsInserted > 0) m_batchDirtiedMain = true;
            m_pendingBatchCleanupOps.insert(m_pendingBatchCleanupOps.end(), createdOps.begin(), createdOps.end());
        }
    }
    if (perDestinationCounts) {
        for (const auto &[destId, count] : destCounts) {
            perDestinationCounts->insert_or_assign(destId, count);
        }
    }
    return nativeAdded + bridgedRestored;
}

int ListenHistoryStore::forgetDestination(const std::string &destinationId)
{
    MUZAITEN_ASSERT_NOT_GUI("ListenHistoryStore::forgetDestination");
    if (!m_db.isOpen() || m_readOnly || destinationId.empty()) {
        return -1;
    }
    if (m_bridgedDeliveriesPath.empty()) {
        ScopedSavepoint transaction(m_db, &m_lastError);
        if (!transaction.active()) {
            return -1;
        }
        int removed = 0;
        {
            auto del = prepareChecked(m_db, "DELETE FROM listen_deliveries WHERE destination_id = ?", &m_lastError);
            if (!del) return -1;
            del->bind(1, destinationId);
            if (!execStmtChecked(*del, &m_lastError)) return -1;
            removed = m_db.changes();
        }
        {
            auto verify = prepareChecked(m_db, "SELECT COUNT(*) FROM listen_deliveries WHERE destination_id = ?", &m_lastError);
            if (!verify) return -1;
            verify->bind(1, destinationId);
            auto row = stepChecked(*verify, &m_lastError);
            if (!row || !*row) return -1;
            if (verify->columnInt(0) != 0) {
                m_lastError = "Could not forget listen deliveries";
                recordErrorMessage(m_lastError);
                return -1;
            }
        }
        {
            auto delAck = prepareChecked(m_db, "DELETE FROM meta WHERE key = ?", &m_lastError);
            if (!delAck) return -1;
            delAck->bind(1, mainPendingAckKey(destinationId));
            if (!execStmtChecked(*delAck, &m_lastError)) return -1;
        }
        const auto currentEpoch = readMainQueueEpochInTx(m_db, destinationId);
        if (!currentEpoch) {
            m_lastError = currentEpoch.error();
            recordErrorMessage(m_lastError);
            return -1;
        }
        if (!writeMainQueueEpochInTx(m_db, destinationId, *currentEpoch + 1, &m_lastError)) {
            recordErrorMessage(m_lastError);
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

    if (m_inBatch && !m_pendingBatchCleanupOps.empty()) {
        m_lastError = "Pending bridged delivery recovery must finish before further batch writes";
        recordErrorMessage(m_lastError);
        return -1;
    }
    std::unique_ptr<SqliteSavepoint> mainTx;
    if (!reconcileAndLockBridged(mainTx, /*keepCleanLocks=*/true, {destinationId})) {
        return -1;
    }

    std::int64_t cutoffListenId = 0;
    const std::string opId = muzaiten::native::randomUuidV4();
    int bridgedRemoved = 0;
    int nativeRemoved = 0;

    auto rollbackAdopted = muzaiten::native::makeScopeGuard([this] { (void)m_adoptedDb.exec("ROLLBACK"); });

    {
        auto maxQuery = prepareChecked(m_db,
            "SELECT COALESCE(MAX(listen_id), 0) FROM listen_deliveries WHERE destination_id = ?", &m_lastError);
        if (!maxQuery) return -1;
        maxQuery->bind(1, destinationId);
        auto row = stepChecked(*maxQuery, &m_lastError);
        if (!row || !*row) return -1;
        cutoffListenId = maxQuery->columnInt64(0);
    }

    const auto mainEpoch = readMainQueueEpochInTx(m_db, destinationId);
    if (!mainEpoch) {
        m_lastError = mainEpoch.error();
        recordErrorMessage(m_lastError);
        return -1;
    }
    const auto adoptedEpoch = readAdoptedQueueEpochInTx(m_adoptedDb, destinationId);
    if (!adoptedEpoch) {
        m_lastError = adoptedEpoch.error();
        recordErrorMessage(m_lastError);
        return -1;
    }
    const std::int64_t nextEpoch = std::max(*mainEpoch, *adoptedEpoch) + 1;

    ScopedSavepoint mainChanges(m_db, &m_lastError, ScopedSavepoint::Lock::Deferred);
    if (!mainChanges.active()) {
        return -1;
    }
    if (cutoffListenId > 0) {
        {
            auto del = prepareChecked(m_db,
                "DELETE FROM listen_deliveries WHERE destination_id = ? AND listen_id <= ?", &m_lastError);
            if (!del) return -1;
            del->bind(1, destinationId);
            del->bind(2, cutoffListenId);
            if (!execStmtChecked(*del, &m_lastError)) return -1;
            nativeRemoved = m_db.changes();
        }
        {
            auto verify = prepareChecked(m_db,
                "SELECT COUNT(*) FROM listen_deliveries WHERE destination_id = ? AND listen_id <= ?", &m_lastError);
            if (!verify) return -1;
            verify->bind(1, destinationId);
            verify->bind(2, cutoffListenId);
            auto row = stepChecked(*verify, &m_lastError);
            if (!row || !*row) return -1;
            if (verify->columnInt(0) != 0) {
                m_lastError = "Could not forget listen deliveries";
                recordErrorMessage(m_lastError);
                return -1;
            }
        }
    }
    {
        auto delAck = prepareChecked(m_db, "DELETE FROM meta WHERE key = ?", &m_lastError);
        if (!delAck) return -1;
        delAck->bind(1, mainPendingAckKey(destinationId));
        if (!execStmtChecked(*delAck, &m_lastError)) return -1;
        if (!writeMainQueueEpochInTx(m_db, destinationId, nextEpoch, &m_lastError)) {
            recordErrorMessage(m_lastError);
            return -1;
        }
    }

    {
        auto del = m_adoptedDb.prepare("DELETE FROM scrobble_delivery WHERE destination_id = ?");
        if (!del) {
            m_lastError = del.error();
            SqliteErrorCapture::record(del.error());
            return -1;
        }
        del->bind(1, destinationId);
        if (auto res = del->exec(); !res) {
            m_lastError = res.error();
            SqliteErrorCapture::record(res.error());
            return -1;
        }
        bridgedRemoved = m_adoptedDb.changes();
    }
    {
        auto verify = m_adoptedDb.prepare("SELECT COUNT(*) FROM scrobble_delivery WHERE destination_id = ?");
        if (!verify) {
            m_lastError = verify.error();
            SqliteErrorCapture::record(verify.error());
            return -1;
        }
        verify->bind(1, destinationId);
        auto row = verify->step();
        if (!row) {
            m_lastError = row.error();
            SqliteErrorCapture::record(row.error());
            return -1;
        }
        if (!*row || verify->columnInt(0) != 0) {
            m_lastError = "Could not forget bridged listen deliveries";
            recordErrorMessage(m_lastError);
            return -1;
        }
    }
    {
        auto delAck = m_adoptedDb.prepare("DELETE FROM scrobble_meta WHERE key = ?");
        if (!delAck) {
            m_lastError = delAck.error();
            SqliteErrorCapture::record(delAck.error());
            return -1;
        }
        delAck->bind(1, mainPendingAckKey(destinationId));
        if (auto res = delAck->exec(); !res) {
            m_lastError = res.error();
            SqliteErrorCapture::record(res.error());
            return -1;
        }
    }
    if (!writeAdoptedQueueEpochInTx(m_adoptedDb, destinationId, nextEpoch, &m_lastError)) {
        recordErrorMessage(m_lastError);
        return -1;
    }
    if (cutoffListenId > 0) {
        if (!insertAndVerifyPendingOp(m_adoptedDb, opId, "forget_destination",
                                      destinationId, cutoffListenId,
                                      std::nullopt, std::nullopt, &m_lastError)) {
            recordErrorMessage(m_lastError);
            return -1;
        }
    }
    if (auto res = m_adoptedDb.exec("COMMIT"); !res) {
        m_lastError = res.error();
        SqliteErrorCapture::record(res.error());
        return -1;
    }
    rollbackAdopted.dismiss();

    if (!m_inBatch) {
        if (cutoffListenId > 0 && nativeRemoved == 0) {
            if (auto frame = m_db.writeWalFrame(); !frame) {
                m_lastError = frame.error();
                SqliteErrorCapture::record(frame.error());
                return -1;
            }
        }
        if (!mainChanges.commit()) return -1;
        if (auto rel = mainTx->release(); !rel) {
            m_lastError = rel.error();
            SqliteErrorCapture::record(rel.error());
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

bool ListenHistoryStore::HistoryRow::owedTo(std::string_view destinationId) const
{
    for (const Delivery &delivery : deliveries) {
        if (delivery.destinationId == destinationId) {
            return true;
        }
    }
    return false;
}

bool ListenHistoryStore::HistoryRow::sentTo(std::string_view destinationId) const
{
    for (const Delivery &delivery : deliveries) {
        if (delivery.destinationId == destinationId) {
            return delivery.sent;
        }
    }
    return false;
}

std::vector<ListenHistoryStore::HistoryRow> ListenHistoryStore::historyRows(int limit, int offset) const
{
    MUZAITEN_ASSERT_NOT_GUI("ListenHistoryStore::historyRows");
    std::vector<HistoryRow> rows;
    if (!m_db.isOpen() || limit <= 0 || offset < 0) {
        return rows;
    }

    {
        auto stmt = prepareChecked(m_db,
            "SELECT id, listened_at, track_json "
            "FROM listens ORDER BY listened_at DESC, id DESC LIMIT ? OFFSET ?");
        if (!stmt) return rows;
        stmt->bind(1, limit);
        stmt->bind(2, offset);
        while (true) {
            auto row = stepChecked(*stmt);
            if (!row || !*row) break;
            HistoryRow entry;
            entry.id = stmt->columnInt64(0);
            entry.listenedAtSecs = stmt->columnInt64(1);
            entry.track = trackFromJsonView(stmt->columnTextView(2));
            rows.push_back(std::move(entry));
        }
    }
    readHistoryDeliveries(rows);
    return rows;
}

std::vector<ListenHistoryStore::HistoryRow> ListenHistoryStore::historyRowsAt(const std::vector<std::int64_t> &ids) const
{
    MUZAITEN_ASSERT_NOT_GUI("ListenHistoryStore::historyRowsAt");
    std::vector<HistoryRow> rows;
    if (!m_db.isOpen() || ids.empty()) {
        return rows;
    }
    auto stmt = prepareChecked(m_db, "SELECT id, listened_at, track_json FROM listens WHERE id = ?");
    if (!stmt) return rows;
    rows.reserve(ids.size());
    for (const std::int64_t id : ids) {
        stmt->bind(1, id);
        auto row = stepChecked(*stmt);
        if (!row) break;
        if (*row) {
            HistoryRow entry;
            entry.id = stmt->columnInt64(0);
            entry.listenedAtSecs = stmt->columnInt64(1);
            entry.track = trackFromJsonView(stmt->columnTextView(2));
            rows.push_back(std::move(entry));
        }
        stmt->reset();
    }
    readHistoryDeliveries(rows);
    return rows;
}

std::optional<ListenHistoryStore::ListenExtent> ListenHistoryStore::listenExtent() const
{
    MUZAITEN_ASSERT_NOT_GUI("ListenHistoryStore::listenExtent");
    if (!m_db.isOpen()) return std::nullopt;
    auto stmt = prepareChecked(m_db, "SELECT COUNT(*), COALESCE(MAX(id), 0) FROM listens");
    if (!stmt) return std::nullopt;
    auto row = stepChecked(*stmt);
    if (!row || !*row) return std::nullopt;
    return ListenExtent{stmt->columnInt64(0), stmt->columnInt64(1)};
}

bool ListenHistoryStore::visitListenText(const std::function<bool(std::int64_t, const std::string &,
    const std::string &, const std::string &)> &visit) const
{
    MUZAITEN_ASSERT_NOT_GUI("ListenHistoryStore::visitListenText");
    if (!m_db.isOpen()) return false;
    auto stmt = prepareChecked(m_db, "SELECT id, track_json FROM listens ORDER BY listened_at DESC, id DESC");
    if (!stmt) return false;
    while (true) {
        auto row = stepChecked(*stmt);
        if (!row) return false;
        if (!*row) return true;
        const Track track = trackFromJsonView(stmt->columnTextView(1));
        if (!visit(stmt->columnInt64(0), track.title, track.artistName, track.albumTitle)) return true;
    }
}

bool ListenHistoryStore::visitListens(const std::function<bool(const HistoryRow &)> &visit) const
{
    MUZAITEN_ASSERT_NOT_GUI("ListenHistoryStore::visitListens");
    if (!m_db.isOpen()) return false;
    auto stmt = prepareChecked(m_db,
        "SELECT listened_at, id, track_json, NULL, NULL, NULL, NULL FROM listens"
        " UNION ALL "
        "SELECT i.listened_at, i.id, NULL, i.title, i.artist, i.album, i.mb_recording_id FROM imported_listens i"
        " WHERE NOT EXISTS (SELECT 1 FROM listens l"
        "  WHERE l.listened_at = i.listened_at AND l.artist = i.artist AND l.title = i.title)"
        " ORDER BY 1 DESC, 2 DESC");
    if (!stmt) return false;
    while (true) {
        auto step = stepChecked(*stmt);
        if (!step) return false;
        if (!*step) return true;
        HistoryRow row;
        row.listenedAtSecs = stmt->columnInt64(0);
        row.id = stmt->columnInt64(1);
        row.locallyRecorded = !stmt->columnTextView(2).empty();
        if (row.locallyRecorded) {
            row.track = trackFromJsonView(stmt->columnTextView(2));
        } else {
            row.track.title = stmt->columnTextView(3);
            row.track.artistName = stmt->columnTextView(4);
            row.track.albumTitle = stmt->columnTextView(5);
            row.track.musicBrainz.recordingId = stmt->columnTextView(6);
        }
        if (!visit(row)) return true;
    }
}

void ListenHistoryStore::readHistoryDeliveries(std::vector<HistoryRow> &rows) const
{
    std::unordered_map<std::int64_t, std::size_t> rowByListenId;
    rowByListenId.reserve(rows.size());
    for (std::size_t i = 0; i < rows.size(); ++i) rowByListenId.emplace(rows[i].id, i);

    // Deliveries for the page just read, chunked below SQLite's parameter limit
    // even when the bridged UNION binds each chunk twice.
    const bool includePendingMarkOwed = m_bridgedDeliveries && m_hasBridgedPendingOpsTable
        && m_hasBridgedPendingListensTable && m_hasBridgedPendingOpVerifiedCols;
    constexpr std::size_t kHistoryDeliveryChunkSize = 200;
    for (std::size_t chunkStart = 0; chunkStart < rows.size(); chunkStart += kHistoryDeliveryChunkSize) {
        const std::size_t count = std::min(kHistoryDeliveryChunkSize, rows.size() - chunkStart);
        const std::string marks = sqlPlaceholders(count);
        std::string projection;
        if (includePendingMarkOwed) {
            const std::string filter = bridgedPendingOpFilter("d", true, "a");
            projection =
                "SELECT d.listen_id,d.destination_id,COALESCE(a.sent,d.sent) FROM listen_deliveries d "
                "LEFT JOIN adopted.scrobble_delivery a ON a.generation_id='legacy-installation'"
                " AND a.listen_id='legacy:'||d.listen_id AND a.destination_id=d.destination_id"
                " WHERE COALESCE(a.ready,1)=1" + filter + " AND d.listen_id IN (" + marks + ")"
                " UNION "
                "SELECT pl.listen_id,pl.destination_id,COALESCE(a.sent,0) "
                "FROM adopted.scrobble_bridge_pending_op p "
                "JOIN adopted.scrobble_bridge_pending_listen pl ON pl.op_id=p.op_id "
                "LEFT JOIN adopted.scrobble_delivery a ON a.generation_id='legacy-installation'"
                " AND a.listen_id='legacy:'||pl.listen_id AND a.destination_id=pl.destination_id"
                " WHERE p.kind='mark_owed' AND p.adopted_applied=1 AND COALESCE(a.ready,1)=1 AND pl.listen_id IN (" + marks + ")"
                " AND NOT EXISTS(SELECT 1 FROM listen_deliveries d2"
                "  WHERE d2.listen_id=pl.listen_id AND d2.destination_id=pl.destination_id)"
                " ORDER BY 2";
        } else if (m_bridgedDeliveries) {
            const std::string filter = bridgedPendingOpFilter("d", true, "a");
            projection =
                "SELECT d.listen_id,d.destination_id,COALESCE(a.sent,d.sent) FROM listen_deliveries d "
                "LEFT JOIN adopted.scrobble_delivery a ON a.generation_id='legacy-installation'"
                " AND a.listen_id='legacy:'||d.listen_id AND a.destination_id=d.destination_id"
                " WHERE COALESCE(a.ready,1)=1" + filter + " AND d.listen_id IN (" + marks + ") ORDER BY d.destination_id";
        } else {
            projection =
                "SELECT listen_id,destination_id,sent FROM listen_deliveries WHERE listen_id IN (" + marks + ")"
                " ORDER BY destination_id";
        }
        auto deliveries = prepareChecked(m_db, projection);
        if (!deliveries) continue;
        int idx = 1;
        for (std::size_t i = 0; i < count; ++i) {
            deliveries->bind(idx++, rows[chunkStart + i].id);
        }
        if (includePendingMarkOwed) {
            for (std::size_t i = 0; i < count; ++i) {
                deliveries->bind(idx++, rows[chunkStart + i].id);
            }
        }
        while (true) {
            auto row = stepChecked(*deliveries);
            if (!row || !*row) break;
            const auto position = rowByListenId.find(deliveries->columnInt64(0));
            if (position == rowByListenId.end()) continue;
            Delivery delivery;
            delivery.destinationId = std::string(deliveries->columnTextView(1));
            delivery.sent = deliveries->columnInt(2) != 0;
            rows[position->second].deliveries.push_back(std::move(delivery));
        }
    }
}

std::int64_t ListenHistoryStore::recordPlayEvent(const PlayEvent &event)
{
    MUZAITEN_ASSERT_NOT_GUI("ListenHistoryStore::recordPlayEvent");
    if (!m_db.isOpen() || event.outcome.empty() || event.sessionId.empty() || event.track.path.empty()) {
        return -1;
    }

    auto stmt = prepareChecked(m_db,
        "INSERT INTO play_events(started_at, ended_at, played_ms, duration_ms, completion, outcome, "
        "user_initiated, source, shuffle_mode, track_path, mb_recording_id, previous_track_path, "
        "session_id, track_json) "
        "VALUES(?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?)");
    if (!stmt) return -1;
    stmt->bind(1, event.startedAtSecs);
    // ended_at is nullable; a non-positive value means the event was never
    // finalized against the clock, so leave it NULL rather than storing 0.
    if (event.endedAtSecs > 0) stmt->bind(2, event.endedAtSecs); else stmt->bindNull(2);
    const auto display = event.track.persistedDisplayFields(Track::Destination::Private);
    const bool droppedDuration = event.track.durationMs > 0 && display.durationMs <= 0;
    const std::int64_t persistedDurationMs = droppedDuration ? 0 : event.durationMs;
    const double persistedCompletion = droppedDuration ? -1.0 : event.completion;
    stmt->bind(3, event.playedMs);
    if (persistedDurationMs > 0) stmt->bind(4, persistedDurationMs); else stmt->bindNull(4);
    // completion < 0 encodes "duration unknown" and is stored as SQL NULL.
    if (persistedCompletion >= 0.0) stmt->bind(5, persistedCompletion); else stmt->bindNull(5);
    stmt->bind(6, event.outcome);
    stmt->bind(7, event.userInitiated ? 1 : 0);
    stmt->bind(8, event.source);
    bindOptionalText(*stmt, 9, event.shuffleMode);
    stmt->bind(10, event.track.path);
    stmt->bind(11, event.track.musicBrainz.recordingId);
    stmt->bind(12, event.previousTrackPath);
    stmt->bind(13, event.sessionId);
    const std::string json = muzaiten::native::dumpJson(trackToJson(event.track));
    stmt->bind(14, std::string_view(json));
    if (!execStmtChecked(*stmt) || m_db.changes() <= 0) {
        return -1;
    }
    if (m_inBatch) {
        m_batchHasWrites = true;
        m_batchDirtiedMain = true;
    }
    return m_db.lastInsertRowId();
}

std::vector<ListenHistoryStore::PlayEvent> ListenHistoryStore::recentPlayEvents(int limit, int offset) const
{
    MUZAITEN_ASSERT_NOT_GUI("ListenHistoryStore::recentPlayEvents");
    std::vector<PlayEvent> events;
    if (!m_db.isOpen() || limit <= 0 || offset < 0) {
        return events;
    }

    auto stmt = prepareChecked(m_db,
        "SELECT id, started_at, ended_at, played_ms, duration_ms, completion, outcome, user_initiated, "
        "source, shuffle_mode, previous_track_path, session_id, track_json "
        "FROM play_events ORDER BY started_at DESC, id DESC LIMIT ? OFFSET ?");
    if (!stmt) return events;
    stmt->bind(1, limit);
    stmt->bind(2, offset);
    while (true) {
        auto row = stepChecked(*stmt);
        if (!row || !*row) break;
        PlayEvent event;
        event.id = stmt->columnInt64(0);
        event.startedAtSecs = stmt->columnInt64(1);
        event.endedAtSecs = stmt->columnInt64(2);
        event.playedMs = stmt->columnInt64(3);
        event.durationMs = stmt->columnInt64(4);
        // A NULL completion column round-trips back to the <0 "unknown" sentinel.
        event.completion = stmt->columnIsNull(5) ? -1.0 : stmt->columnDouble(5);
        event.outcome = std::string(stmt->columnTextView(6));
        event.userInitiated = stmt->columnInt(7) != 0;
        event.source = std::string(stmt->columnTextView(8));
        event.shuffleMode = std::string(stmt->columnTextView(9));
        event.previousTrackPath = std::string(stmt->columnTextView(10));
        event.sessionId = std::string(stmt->columnTextView(11));
        event.track = trackFromJsonView(stmt->columnTextView(12));
        events.push_back(std::move(event));
    }
    return events;
}

int ListenHistoryStore::playEventCount() const
{
    MUZAITEN_ASSERT_NOT_GUI("ListenHistoryStore::playEventCount");
    if (!m_db.isOpen()) {
        return 0;
    }
    auto stmt = prepareChecked(m_db, "SELECT COUNT(*) FROM play_events");
    if (!stmt) return 0;
    auto row = stepChecked(*stmt);
    return (row && *row) ? stmt->columnInt(0) : 0;
}

bool ListenHistoryStore::recordRatingEvent(const RatingEvent &event)
{
    MUZAITEN_ASSERT_NOT_GUI("ListenHistoryStore::recordRatingEvent");
    if (!m_db.isOpen() || event.occurredAtSecs <= 0 || event.track.path.empty() || event.sourceSurface.empty()) {
        return false;
    }

    auto stmt = prepareChecked(m_db,
        "INSERT INTO rating_events(occurred_at, track_path, mb_recording_id, old_user_rating, "
        "old_effective_rating, new_rating, source_surface, playing_track_path, playing_source, "
        "radio_active, track_json) "
        "VALUES(?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?)");
    if (!stmt) return false;
    stmt->bind(1, event.occurredAtSecs);
    stmt->bind(2, event.track.path);
    stmt->bind(3, event.track.musicBrainz.recordingId);
    if (event.hasOldUserRating) stmt->bind(4, event.oldUserRating0To100); else stmt->bindNull(4);
    if (event.oldEffectiveRating0To100 >= 0) stmt->bind(5, event.oldEffectiveRating0To100); else stmt->bindNull(5);
    if (event.newRating0To100 >= 0) stmt->bind(6, event.newRating0To100); else stmt->bindNull(6);
    stmt->bind(7, event.sourceSurface);
    bindOptionalText(*stmt, 8, event.playingTrackPath);
    bindOptionalText(*stmt, 9, event.playingSource);
    stmt->bind(10, event.radioActive ? 1 : 0);
    const std::string json = muzaiten::native::dumpJson(trackToJson(event.track));
    stmt->bind(11, std::string_view(json));
    const bool ok = execStmtChecked(*stmt) && m_db.changes() > 0;
    if (ok && m_inBatch) {
        m_batchHasWrites = true;
        m_batchDirtiedMain = true;
    }
    return ok;
}

std::vector<ListenHistoryStore::RatingEvent> ListenHistoryStore::ratingEvents(int limit) const
{
    MUZAITEN_ASSERT_NOT_GUI("ListenHistoryStore::ratingEvents");
    std::vector<RatingEvent> events;
    if (!m_db.isOpen() || limit == 0) {
        return events;
    }

    std::string sql =
        "SELECT id, occurred_at, track_path, mb_recording_id, old_user_rating, old_effective_rating, new_rating, "
        "source_surface, playing_track_path, playing_source, radio_active, track_json "
        "FROM rating_events ORDER BY occurred_at ASC, id ASC";
    if (limit > 0) sql += " LIMIT ?";
    auto stmt = prepareChecked(m_db, sql);
    if (!stmt) return events;
    if (limit > 0) stmt->bind(1, limit);
    while (true) {
        auto row = stepChecked(*stmt);
        if (!row || !*row) break;
        RatingEvent event;
        event.id = stmt->columnInt64(0);
        event.occurredAtSecs = stmt->columnInt64(1);
        event.hasOldUserRating = !stmt->columnIsNull(4);
        event.oldUserRating0To100 = event.hasOldUserRating ? stmt->columnInt(4) : -1;
        event.oldEffectiveRating0To100 = stmt->columnIsNull(5) ? -1 : stmt->columnInt(5);
        event.newRating0To100 = stmt->columnIsNull(6) ? -1 : stmt->columnInt(6);
        event.sourceSurface = std::string(stmt->columnTextView(7));
        event.playingTrackPath = std::string(stmt->columnTextView(8));
        event.playingSource = std::string(stmt->columnTextView(9));
        event.radioActive = stmt->columnInt(10) != 0;
        event.track = trackFromJsonView(stmt->columnTextView(11));
        if (event.track.path.empty()) {
            event.track.path = std::string(stmt->columnTextView(2));
        }
        if (event.track.musicBrainz.recordingId.empty()) {
            event.track.musicBrainz.recordingId = std::string(stmt->columnTextView(3));
        }
        events.push_back(std::move(event));
    }
    return events;
}

bool ListenHistoryStore::recordQueueRemoval(const QueueRemovalEvent &event)
{
    MUZAITEN_ASSERT_NOT_GUI("ListenHistoryStore::recordQueueRemoval");
    if (!m_db.isOpen() || event.occurredAtSecs <= 0 || event.track.path.empty()) {
        return false;
    }

    auto stmt = prepareChecked(m_db,
        "INSERT INTO queue_removals(occurred_at, track_path, mb_recording_id, "
        "was_radio_pick, was_unheard, radio_active) "
        "VALUES(?, ?, ?, ?, ?, ?)");
    if (!stmt) return false;
    stmt->bind(1, event.occurredAtSecs);
    stmt->bind(2, event.track.path);
    bindOptionalText(*stmt, 3, event.track.musicBrainz.recordingId);
    stmt->bind(4, event.wasRadioPick ? 1 : 0);
    stmt->bind(5, event.wasUnheard ? 1 : 0);
    stmt->bind(6, event.radioActive ? 1 : 0);
    const bool ok = execStmtChecked(*stmt) && m_db.changes() > 0;
    if (ok && m_inBatch) {
        m_batchHasWrites = true;
        m_batchDirtiedMain = true;
    }
    return ok;
}

std::vector<ListenHistoryStore::QueueRemovalEvent> ListenHistoryStore::queueRemovalEvents(int limit) const
{
    MUZAITEN_ASSERT_NOT_GUI("ListenHistoryStore::queueRemovalEvents");
    std::vector<QueueRemovalEvent> events;
    if (!m_db.isOpen() || limit == 0) {
        return events;
    }

    std::string sql =
        "SELECT id, occurred_at, track_path, mb_recording_id, was_radio_pick, was_unheard, radio_active "
        "FROM queue_removals ORDER BY occurred_at ASC, id ASC";
    if (limit > 0) sql += " LIMIT ?";
    auto stmt = prepareChecked(m_db, sql);
    if (!stmt) return events;
    if (limit > 0) stmt->bind(1, limit);
    while (true) {
        auto row = stepChecked(*stmt);
        if (!row || !*row) break;
        QueueRemovalEvent event;
        event.id = stmt->columnInt64(0);
        event.occurredAtSecs = stmt->columnInt64(1);
        event.track.path = std::string(stmt->columnTextView(2));
        event.track.musicBrainz.recordingId = std::string(stmt->columnTextView(3));
        event.wasRadioPick = stmt->columnInt(4) != 0;
        event.wasUnheard = stmt->columnInt(5) != 0;
        event.radioActive = stmt->columnInt(6) != 0;
        events.push_back(std::move(event));
    }
    return events;
}

bool ListenHistoryStore::recordRadioPick(const RadioPickEvent &event)
{
    MUZAITEN_ASSERT_NOT_GUI("ListenHistoryStore::recordRadioPick");
    if (!m_db.isOpen() || event.occurredAtSecs <= 0 || event.track.path.empty()
        || event.sessionKind.empty() || muzaiten::native::trimUnicode(event.weightsJson).empty()) {
        return false;
    }

    auto stmt = prepareChecked(m_db,
        "INSERT INTO radio_picks(occurred_at, track_path, mb_recording_id, session_kind, "
        "exploration, weights_json, components_json, score) "
        "VALUES(?, ?, ?, ?, ?, ?, ?, ?)");
    if (!stmt) return false;
    stmt->bind(1, event.occurredAtSecs);
    stmt->bind(2, event.track.path);
    bindOptionalText(*stmt, 3, event.track.musicBrainz.recordingId);
    stmt->bind(4, event.sessionKind);
    stmt->bind(5, event.exploration0To100);
    stmt->bind(6, event.weightsJson);
    stmt->bind(7, componentsToJson(event.components));
    stmt->bind(8, event.score);
    const bool ok = execStmtChecked(*stmt) && m_db.changes() > 0;
    if (ok && m_inBatch) {
        m_batchHasWrites = true;
        m_batchDirtiedMain = true;
    }
    return ok;
}

std::vector<ListenHistoryStore::RadioPickEvent> ListenHistoryStore::radioPickEvents(int limit) const
{
    MUZAITEN_ASSERT_NOT_GUI("ListenHistoryStore::radioPickEvents");
    std::vector<RadioPickEvent> events;
    if (!m_db.isOpen() || limit == 0) {
        return events;
    }

    std::string sql =
        "SELECT id, occurred_at, track_path, mb_recording_id, session_kind, exploration, "
        "weights_json, components_json, score "
        "FROM radio_picks ORDER BY occurred_at ASC, id ASC";
    if (limit > 0) sql += " LIMIT ?";
    auto stmt = prepareChecked(m_db, sql);
    if (!stmt) return events;
    if (limit > 0) stmt->bind(1, limit);
    while (true) {
        auto row = stepChecked(*stmt);
        if (!row || !*row) break;
        RadioPickEvent event;
        event.id = stmt->columnInt64(0);
        event.occurredAtSecs = stmt->columnInt64(1);
        event.track.path = std::string(stmt->columnTextView(2));
        event.track.musicBrainz.recordingId = std::string(stmt->columnTextView(3));
        event.sessionKind = std::string(stmt->columnTextView(4));
        event.exploration0To100 = stmt->columnInt(5);
        event.weightsJson = std::string(stmt->columnTextView(6));
        event.components = componentsFromJson(stmt->columnTextView(7));
        event.score = stmt->columnDouble(8);
        events.push_back(std::move(event));
    }
    return events;
}

int ListenHistoryStore::forgetTrackBehavior(const std::vector<std::string> &paths, bool includeImportedListens)
{
    MUZAITEN_ASSERT_NOT_GUI("ListenHistoryStore::forgetTrackBehavior");
    if (!m_db.isOpen()) {
        return 0;
    }

    std::vector<std::string> uniquePaths;
    std::unordered_set<std::string> seen;
    for (const std::string &path : paths) {
        if (!path.empty() && seen.insert(path).second) {
            uniquePaths.push_back(path);
        }
    }
    if (uniquePaths.empty()) {
        return 0;
    }

    ScopedSavepoint transaction(m_db, &m_lastError);
    if (!transaction.active()) return 0;
    const int removedPlays = deleteByPaths(m_db, "play_events", "track_path", uniquePaths, &m_lastError);
    if (removedPlays < 0) return 0;
    int removed = removedPlays;
    if (includeImportedListens) {
        const int removedImported = deleteByPaths(m_db, "imported_listens", "matched_track_path",
                                                  uniquePaths, &m_lastError);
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

int ListenHistoryStore::recordImportedListens(const std::vector<ImportedListen> &rows)
{
    MUZAITEN_ASSERT_NOT_GUI("ListenHistoryStore::recordImportedListens");
    if (!m_db.isOpen()) return -1;
    if (rows.empty()) return 0;

    auto insert = prepareChecked(m_db,
        "INSERT INTO imported_listens"
        "(source, listened_at, title, artist, album, mb_recording_id, matched_track_path,"
        " provider_account, provider_row, provider_evidence) "
        "VALUES(?, ?, ?, ?, ?, ?, ?, ?, ?, ?) ON CONFLICT DO NOTHING", &m_lastError);
    if (!insert) return -1;

    int inserted = 0;
    ScopedSavepoint transaction(m_db, &m_lastError);
    if (!transaction.active()) return -1;
    for (const ImportedListen &row : rows) {
        const std::string title = muzaiten::native::trimUnicode(row.title);
        const std::string artist = muzaiten::native::trimUnicode(row.artist);
        if (row.source.empty() || row.listenedAtSecs <= 0 || title.empty() || artist.empty()) {
            continue;
        }
        const bool keyed = !row.providerAccount.empty();
        if (keyed != !row.providerRow.empty()) {
            m_lastError = "An imported listen needs both a provider account and row coordinate";
            return -1;
        }

        insert->resetAndClear();
        insert->bind(1, row.source);
        insert->bind(2, row.listenedAtSecs);
        insert->bind(3, title);
        insert->bind(4, artist);
        bindOptionalText(*insert, 5, muzaiten::native::trimUnicode(row.album));
        bindOptionalText(*insert, 6, muzaiten::native::trimUnicode(row.mbRecordingId));
        bindOptionalText(*insert, 7, row.matchedTrackPath);
        if (keyed) {
            insert->bind(8, row.providerAccount);
            insert->bind(9, row.providerRow);
        } else {
            insert->bindNull(8);
            insert->bindNull(9);
        }
        if (row.providerEvidence.empty()) {
            insert->bindNull(10);
        } else {
            insert->bindBlob(10, toSpan(row.providerEvidence));
        }
        if (!execStmtChecked(*insert, &m_lastError)) return -1;
        if (m_db.changes() > 0) ++inserted;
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
    const std::string artist = muzaiten::native::trimUnicode(row.artist);
    const std::string title = muzaiten::native::trimUnicode(row.title);
    if (!m_db.isOpen() || row.source.empty() || artist.empty() || title.empty()) {
        return false;
    }

    auto stmt = prepareChecked(m_db,
        "INSERT INTO playcount_baselines"
        "(source, artist, title, mb_recording_id, matched_track_path, count, synced_at) "
        "VALUES(?, ?, ?, ?, ?, ?, ?) "
        "ON CONFLICT(source, artist, title) DO UPDATE SET "
        "count = excluded.count, synced_at = excluded.synced_at, "
        "mb_recording_id = excluded.mb_recording_id, matched_track_path = excluded.matched_track_path");
    if (!stmt) return false;
    stmt->bind(1, row.source);
    stmt->bind(2, artist);
    stmt->bind(3, title);
    bindOptionalText(*stmt, 4, muzaiten::native::trimUnicode(row.mbRecordingId));
    bindOptionalText(*stmt, 5, row.matchedTrackPath);
    stmt->bind(6, row.count);
    stmt->bind(7, row.syncedAtSecs);
    const bool ok = execStmtChecked(*stmt);
    if (ok && m_inBatch) {
        m_batchHasWrites = true;
        m_batchDirtiedMain = true;
    }
    return ok;
}

std::vector<ListenHistoryStore::PlaycountBaseline> ListenHistoryStore::playcountBaselines(
    const std::string &source) const
{
    MUZAITEN_ASSERT_NOT_GUI("ListenHistoryStore::playcountBaselines");
    std::vector<PlaycountBaseline> rows;
    if (!m_db.isOpen()) {
        return rows;
    }
    auto stmt = prepareChecked(m_db,
        "SELECT source, artist, title, mb_recording_id, matched_track_path, count, synced_at "
        "FROM playcount_baselines WHERE source = ? ORDER BY count DESC");
    if (!stmt) return rows;
    stmt->bind(1, source);
    while (true) {
        auto row = stepChecked(*stmt);
        if (!row || !*row) break;
        PlaycountBaseline entry;
        entry.source = std::string(stmt->columnTextView(0));
        entry.artist = std::string(stmt->columnTextView(1));
        entry.title = std::string(stmt->columnTextView(2));
        entry.mbRecordingId = std::string(stmt->columnTextView(3));
        entry.matchedTrackPath = std::string(stmt->columnTextView(4));
        entry.count = stmt->columnInt64(5);
        entry.syncedAtSecs = stmt->columnInt64(6);
        rows.push_back(std::move(entry));
    }
    return rows;
}

int ListenHistoryStore::importedListenCount(const std::string &source) const
{
    MUZAITEN_ASSERT_NOT_GUI("ListenHistoryStore::importedListenCount");
    if (!m_db.isOpen()) {
        return 0;
    }
    auto stmt = prepareChecked(m_db, "SELECT COUNT(*) FROM imported_listens WHERE source = ?");
    if (!stmt) return 0;
    stmt->bind(1, source);
    auto row = stepChecked(*stmt);
    return (row && *row) ? stmt->columnInt(0) : 0;
}

std::unordered_map<std::string, ListenHistoryStore::TrackAffinityRow> ListenHistoryStore::trackAffinities() const
{
    MUZAITEN_ASSERT_NOT_GUI("ListenHistoryStore::trackAffinities");
    std::unordered_map<std::string, TrackAffinityRow> affinities;
    if (!m_db.isOpen()) {
        return affinities;
    }

    // play_events: spins, split by outcome, plus the most recent start.
    // A "skip" only counts as a dislike signal when it happened before the
    // scrobble threshold (half the duration, capped at 4 minutes, the same
    // rule ListenTracker uses). A skip past that point already produced a
    // listens row: the user heard the song and moved on, which is a listen,
    // not a rejection ("skipped near the end" must not read as dislike).
    if (auto events = prepareChecked(m_db,
            "SELECT track_path, COUNT(*), "
            "SUM(outcome = 'finished'), "
            "SUM(outcome = 'skipped' AND played_ms < "
            " CASE WHEN duration_ms > 0 THEN MIN(duration_ms / 2, 240000) ELSE 240000 END), "
            "MAX(started_at) "
            "FROM play_events WHERE track_path <> '' GROUP BY track_path")) {
        while (true) {
            auto row = stepChecked(*events);
            if (!row || !*row) break;
            TrackAffinityRow &entry = affinities[std::string(events->columnTextView(0))];
            entry.playEvents = events->columnInt(1);
            entry.finished = events->columnInt(2);
            entry.skipped = events->columnInt(3);
            entry.lastPlayedAtSecs = events->columnInt64(4);
        }
    }

    // Affinity uses one signal per path and coarse tuple. Local, imported
    // and overlapping account observations remain independent in storage.
    if (auto listens = prepareChecked(m_db,
            "SELECT path, COUNT(*), MAX(listened_at) FROM ("
            " SELECT path, listened_at, artist, title FROM listens WHERE path IS NOT NULL AND path <> ''"
            " UNION SELECT matched_track_path, listened_at, artist, title FROM imported_listens"
            " WHERE matched_track_path IS NOT NULL AND matched_track_path <> ''"
            ") GROUP BY path")) {
        while (true) {
            auto row = stepChecked(*listens);
            if (!row || !*row) break;
            TrackAffinityRow &entry = affinities[std::string(listens->columnTextView(0))];
            entry.listenCount += listens->columnInt(1);
            const std::int64_t listenedAt = listens->columnInt64(2);
            if (listenedAt > entry.lastPlayedAtSecs) {
                entry.lastPlayedAtSecs = listenedAt;
            }
        }
    }

    // Playcount baselines: max across services (never summed, sources overlap).
    if (auto baselines = prepareChecked(m_db,
            "SELECT matched_track_path, MAX(count) FROM playcount_baselines "
            "WHERE matched_track_path IS NOT NULL AND matched_track_path <> '' GROUP BY matched_track_path")) {
        while (true) {
            auto row = stepChecked(*baselines);
            if (!row || !*row) break;
            affinities[std::string(baselines->columnTextView(0))].baselineMax = baselines->columnInt(1);
        }
    }

    return affinities;
}

std::string ListenHistoryStore::metaValue(const std::string &key) const
{
    MUZAITEN_ASSERT_NOT_GUI("ListenHistoryStore::metaValue");
    const auto found = tryMetaValue(key);
    return (found && *found) ? **found : std::string{};
}

std::expected<std::optional<std::string>, std::string> ListenHistoryStore::tryMetaValue(const std::string &key) const
{
    MUZAITEN_ASSERT_NOT_GUI("ListenHistoryStore::tryMetaValue");
    if (!m_db.isOpen()) {
        return std::unexpected(std::string("Listen history store is not open"));
    }
    std::string err;
    auto stmt = prepareChecked(m_db, "SELECT value FROM meta WHERE key = ?", &err);
    if (!stmt) return std::unexpected(err);
    stmt->bind(1, key);
    auto row = stepChecked(*stmt, &err);
    if (!row) return std::unexpected(err);
    if (!*row) return std::nullopt;
    return std::string(stmt->columnTextView(0));
}

bool ListenHistoryStore::setMetaValue(const std::string &key, const std::string &value)
{
    MUZAITEN_ASSERT_NOT_GUI("ListenHistoryStore::setMetaValue");
    if (!m_db.isOpen()) {
        return false;
    }
    auto stmt = prepareChecked(m_db,
        "INSERT INTO meta(key, value) VALUES(?, ?) "
        "ON CONFLICT(key) DO UPDATE SET value = excluded.value", &m_lastError);
    if (!stmt) return false;
    stmt->bind(1, key);
    stmt->bind(2, value);
    if (execStmtChecked(*stmt, &m_lastError)) {
        if (m_inBatch) {
            m_batchHasWrites = true;
            m_batchDirtiedMain = true;
        }
        return true;
    }
    return false;
}

bool ListenHistoryStore::removeMetaValue(const std::string &key)
{
    MUZAITEN_ASSERT_NOT_GUI("ListenHistoryStore::removeMetaValue");
    if (!m_db.isOpen() || m_readOnly) {
        return false;
    }
    auto stmt = prepareChecked(m_db, "DELETE FROM meta WHERE key = ?", &m_lastError);
    if (!stmt) return false;
    stmt->bind(1, key);
    if (execStmtChecked(*stmt, &m_lastError)) {
        if (m_inBatch) {
            m_batchHasWrites = true;
            if (m_db.changes() > 0) m_batchDirtiedMain = true;
        }
        return true;
    }
    return false;
}

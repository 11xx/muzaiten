#include "scrobble/ListenHistoryStore.h"
#include "scrobble/ScrobbleDeliveryStore.h"
#include "core/ThreadGuard.h"
#include "db/WalCheckpointer.h"
#include "native/Crypto.h"
#include "native/Fs.h"
#include "native/Json.h"

#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include "native/ScopeGuard.h"
#include <QSet>
#include <QStringList>

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unistd.h>
#include <utility>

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
constexpr auto kDeliveryMigrationKey = "deliveriesMigratedFromLegacyFlags";

std::filesystem::path toFsPath(const QString &path)
{
    const QByteArray encoded = path.toUtf8();
    return std::filesystem::path(std::string(encoded.constData(), static_cast<size_t>(encoded.size())));
}

QString fromUtf8(std::string_view view)
{
    return QString::fromUtf8(view.data(), static_cast<qsizetype>(view.size()));
}

std::string toUtf8(const QString &text)
{
    const QByteArray utf8 = text.toUtf8();
    return std::string(utf8.constData(), static_cast<size_t>(utf8.size()));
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

bool bindOptionalText(SqliteStmt &stmt, int index, const QString &value)
{
    if (value.isEmpty()) {
        return stmt.bindNull(index);
    }
    return bindText(stmt, index, value);
}

void recordErrorMessage(const QString &message)
{
    SqliteErrorCapture::record(toUtf8(message));
}

bool execChecked(SqliteDb &db, std::string_view sql, QString *errorOut = nullptr)
{
    if (auto res = db.exec(sql); !res) {
        if (errorOut != nullptr) *errorOut = fromUtf8(res.error());
        SqliteErrorCapture::record(res.error());
        return false;
    }
    return true;
}

std::optional<SqliteStmt> prepareChecked(SqliteDb &db, std::string_view sql, QString *errorOut = nullptr)
{
    auto stmt = db.prepare(sql);
    if (!stmt) {
        if (errorOut != nullptr) *errorOut = fromUtf8(stmt.error());
        SqliteErrorCapture::record(stmt.error());
        return std::nullopt;
    }
    return std::move(*stmt);
}

std::expected<bool, std::string> stepChecked(SqliteStmt &stmt, QString *errorOut = nullptr)
{
    auto res = stmt.step();
    if (!res) {
        if (errorOut != nullptr) *errorOut = fromUtf8(res.error());
        SqliteErrorCapture::record(res.error());
    }
    return res;
}

bool execStmtChecked(SqliteStmt &stmt, QString *errorOut = nullptr)
{
    if (auto res = stmt.exec(); !res) {
        if (errorOut != nullptr) *errorOut = fromUtf8(res.error());
        SqliteErrorCapture::record(res.error());
        return false;
    }
    return true;
}

class ScopedSavepoint final {
public:
    enum class Lock { Deferred, Immediate };

    ScopedSavepoint(SqliteDb &db, QString *error, Lock lock = Lock::Deferred)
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
        if (m_error != nullptr) *m_error = fromUtf8(err);
        SqliteErrorCapture::record(err);
    }

    std::optional<SqliteTransaction> m_tx;
    std::optional<SqliteSavepoint> m_sp;
    QString *m_error = nullptr;
};

QString mainPendingAckKey(const QString &destinationId)
{
    return QStringLiteral("pending-ack/") + destinationId;
}

QString mainQueueEpochKey(const QString &destinationId)
{
    return QStringLiteral("queue-epoch/") + destinationId;
}

std::expected<qint64, QString> readMainQueueEpochInTx(SqliteDb &db, const QString &destinationId)
{
    QString err;
    auto stmt = prepareChecked(db, "SELECT value FROM meta WHERE key = ?", &err);
    if (!stmt) return std::unexpected(err);
    bindText(*stmt, 1, mainQueueEpochKey(destinationId));
    auto row = stepChecked(*stmt, &err);
    if (!row) return std::unexpected(err);
    if (!*row) return qint64(0);
    bool ok = false;
    const qint64 epoch = fromUtf8(stmt->columnTextView(0)).toLongLong(&ok);
    if (!ok || epoch < 0) {
        return std::unexpected(QStringLiteral("Invalid scrobble queue epoch"));
    }
    return epoch;
}

bool writeMainQueueEpochInTx(SqliteDb &db, const QString &destinationId, qint64 epoch, QString *error)
{
    const QString key = mainQueueEpochKey(destinationId);
    const QString value = QString::number(epoch);
    {
        auto stmt = prepareChecked(db,
            "INSERT INTO meta(key, value) VALUES(?, ?) "
            "ON CONFLICT(key) DO UPDATE SET value = excluded.value", error);
        if (!stmt) return false;
        bindText(*stmt, 1, key);
        bindText(*stmt, 2, value);
        if (!execStmtChecked(*stmt, error)) return false;
    }
    {
        auto verify = prepareChecked(db, "SELECT value FROM meta WHERE key = ?", error);
        if (!verify) return false;
        bindText(*verify, 1, key);
        auto row = stepChecked(*verify, error);
        if (!row) return false;
        if (!*row || fromUtf8(verify->columnTextView(0)) != value) {
            if (error) *error = QStringLiteral("Could not update scrobble queue epoch");
            return false;
        }
    }
    return true;
}

std::expected<qint64, QString> readAdoptedQueueEpochInTx(SqliteDb &adoptedDb, const QString &destinationId)
{
    auto stmt = adoptedDb.prepare(
        "SELECT value FROM scrobble_meta WHERE generation_id='legacy-installation' AND key = ?");
    if (!stmt) return std::unexpected(fromUtf8(stmt.error()));
    bindText(*stmt, 1, mainQueueEpochKey(destinationId));
    auto row = stmt->step();
    if (!row) return std::unexpected(fromUtf8(row.error()));
    if (!*row) return qint64(0);
    bool ok = false;
    const qint64 epoch = fromUtf8(stmt->columnTextView(0)).toLongLong(&ok);
    if (!ok || epoch < 0) {
        return std::unexpected(QStringLiteral("Invalid bridged scrobble queue epoch"));
    }
    return epoch;
}

bool writeAdoptedQueueEpochInTx(SqliteDb &adoptedDb, const QString &destinationId, qint64 epoch, QString *error)
{
    const QString key = mainQueueEpochKey(destinationId);
    const QString value = QString::number(epoch);
    {
        auto stmt = adoptedDb.prepare(
            "INSERT INTO scrobble_meta(generation_id, key, value) VALUES('legacy-installation', ?, ?) "
            "ON CONFLICT(generation_id, key) DO UPDATE SET value = excluded.value");
        if (!stmt) {
            if (error) *error = fromUtf8(stmt.error());
            return false;
        }
        bindText(*stmt, 1, key);
        bindText(*stmt, 2, value);
        if (auto res = stmt->exec(); !res) {
            if (error) *error = fromUtf8(res.error());
            return false;
        }
    }
    {
        auto verify = adoptedDb.prepare(
            "SELECT value FROM scrobble_meta WHERE generation_id='legacy-installation' AND key = ?");
        if (!verify) {
            if (error) *error = fromUtf8(verify.error());
            return false;
        }
        bindText(*verify, 1, key);
        auto row = verify->step();
        if (!row) {
            if (error) *error = fromUtf8(row.error());
            return false;
        }
        if (!*row || fromUtf8(verify->columnTextView(0)) != value) {
            if (error) *error = QStringLiteral("Could not update bridged scrobble queue epoch");
            return false;
        }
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

QString placeholders(qsizetype count)
{
    return fromUtf8(sqlPlaceholders(count));
}

QString computePendingListenChecksum(const QList<qint64> &sortedIds)
{
    std::string canonical;
    canonical.reserve(static_cast<size_t>(sortedIds.size()) * 8);
    for (qsizetype i = 0; i < sortedIds.size(); ++i) {
        if (i > 0) canonical.push_back(',');
        canonical.append(std::to_string(sortedIds.at(i)));
    }
    return QString::fromStdString(muzaiten::native::sha256Hex(canonical));
}

bool insertAndVerifyPendingOp(SqliteDb &adoptedDb, const QString &opId, const QString &kind,
                              const QString &destinationId, qint64 cutoffListenId,
                              std::optional<qint64> memberCount,
                              const std::optional<QString> &memberChecksum,
                              QString *error)
{
    {
        auto ins = adoptedDb.prepare(
            "INSERT INTO scrobble_bridge_pending_op("
            "op_id, kind, destination_id, cutoff_listen_id, "
            "adopted_applied, member_count, member_checksum) "
            "VALUES(?, ?, ?, ?, 1, ?, ?)");
        if (!ins) {
            if (error) *error = fromUtf8(ins.error());
            return false;
        }
        bindText(*ins, 1, opId);
        bindText(*ins, 2, kind);
        bindText(*ins, 3, destinationId);
        ins->bind(4, cutoffListenId);
        if (memberCount) ins->bind(5, *memberCount); else ins->bindNull(5);
        if (memberChecksum) bindText(*ins, 6, *memberChecksum); else ins->bindNull(6);
        if (auto res = ins->exec(); !res) {
            if (error) *error = fromUtf8(res.error());
            return false;
        }
    }
    {
        auto verify = adoptedDb.prepare(
            "SELECT kind, destination_id, cutoff_listen_id, adopted_applied, member_count, member_checksum "
            "FROM scrobble_bridge_pending_op WHERE op_id = ?");
        if (!verify) {
            if (error) *error = fromUtf8(verify.error());
            return false;
        }
        bindText(*verify, 1, opId);
        auto row = verify->step();
        if (!row) {
            if (error) *error = fromUtf8(row.error());
            return false;
        }
        if (!*row) {
            if (error) *error = QStringLiteral("Could not record pending bridged delivery operation");
            return false;
        }
        const bool matches = fromUtf8(verify->columnTextView(0)) == kind
            && fromUtf8(verify->columnTextView(1)) == destinationId
            && !verify->columnIsNull(2) && verify->columnInt64(2) == cutoffListenId
            && !verify->columnIsNull(3) && verify->columnInt(3) == 1
            && (memberCount ? (!verify->columnIsNull(4) && verify->columnInt64(4) == *memberCount)
                            : verify->columnIsNull(4))
            && (memberChecksum ? (!verify->columnIsNull(5) && fromUtf8(verify->columnTextView(5)) == *memberChecksum)
                               : verify->columnIsNull(5));
        if (!matches) {
            if (error) *error = QStringLiteral("Could not record pending bridged delivery operation");
            return false;
        }
    }
    return true;
}

bool insertAndVerifyPendingListens(SqliteDb &adoptedDb, const QString &opId,
                                   const QString &destinationId, const QList<qint64> &sortedListenIds,
                                   const QString &expectedChecksum, QString *error)
{
    auto ins = adoptedDb.prepare(
        "INSERT INTO scrobble_bridge_pending_listen(op_id, destination_id, listen_id) "
        "VALUES(?, ?, ?)");
    if (!ins) {
        if (error) *error = fromUtf8(ins.error());
        return false;
    }
    auto verifyOne = adoptedDb.prepare(
        "SELECT COUNT(*) FROM scrobble_bridge_pending_listen "
        "WHERE op_id = ? AND destination_id = ? AND listen_id = ?");
    if (!verifyOne) {
        if (error) *error = fromUtf8(verifyOne.error());
        return false;
    }
    for (qint64 id : sortedListenIds) {
        ins->resetAndClear();
        bindText(*ins, 1, opId);
        bindText(*ins, 2, destinationId);
        ins->bind(3, id);
        if (auto res = ins->exec(); !res) {
            if (error) *error = fromUtf8(res.error());
            return false;
        }
        verifyOne->resetAndClear();
        bindText(*verifyOne, 1, opId);
        bindText(*verifyOne, 2, destinationId);
        verifyOne->bind(3, id);
        auto row = verifyOne->step();
        if (!row) {
            if (error) *error = fromUtf8(row.error());
            return false;
        }
        if (!*row || verifyOne->columnInt(0) != 1) {
            if (error) *error = QStringLiteral("Could not record pending bridged listen member");
            return false;
        }
    }
    auto verifyAll = adoptedDb.prepare(
        "SELECT destination_id, listen_id FROM scrobble_bridge_pending_listen "
        "WHERE op_id = ? ORDER BY destination_id, listen_id");
    if (!verifyAll) {
        if (error) *error = fromUtf8(verifyAll.error());
        return false;
    }
    bindText(*verifyAll, 1, opId);
    QList<qint64> persistedIds;
    persistedIds.reserve(sortedListenIds.size());
    while (true) {
        auto row = verifyAll->step();
        if (!row) {
            if (error) *error = fromUtf8(row.error());
            return false;
        }
        if (!*row) break;
        if (fromUtf8(verifyAll->columnTextView(0)) != destinationId) {
            if (error) *error = QStringLiteral("Could not verify pending bridged listen members");
            return false;
        }
        persistedIds.push_back(verifyAll->columnInt64(1));
    }
    if (persistedIds != sortedListenIds
        || computePendingListenChecksum(persistedIds) != expectedChecksum) {
        if (error) *error = QStringLiteral("Could not verify pending bridged listen members");
        return false;
    }
    return true;
}

bool deletePendingOpsInTx(SqliteDb &adoptedDb, const QStringList &opIds, QString *error)
{
    if (opIds.isEmpty()) return true;
    auto delListens = adoptedDb.prepare("DELETE FROM scrobble_bridge_pending_listen WHERE op_id = ?");
    if (!delListens) { if (error) *error = fromUtf8(delListens.error()); return false; }
    auto verifyListens = adoptedDb.prepare("SELECT COUNT(*) FROM scrobble_bridge_pending_listen WHERE op_id = ?");
    if (!verifyListens) { if (error) *error = fromUtf8(verifyListens.error()); return false; }
    auto delOp = adoptedDb.prepare("DELETE FROM scrobble_bridge_pending_op WHERE op_id = ?");
    if (!delOp) { if (error) *error = fromUtf8(delOp.error()); return false; }
    auto verifyOp = adoptedDb.prepare("SELECT COUNT(*) FROM scrobble_bridge_pending_op WHERE op_id = ?");
    if (!verifyOp) { if (error) *error = fromUtf8(verifyOp.error()); return false; }

    for (const QString &opId : opIds) {
        delListens->resetAndClear();
        bindText(*delListens, 1, opId);
        if (auto res = delListens->exec(); !res) {
            if (error) *error = fromUtf8(res.error());
            return false;
        }
        verifyListens->resetAndClear();
        bindText(*verifyListens, 1, opId);
        auto rowL = verifyListens->step();
        if (!rowL) { if (error) *error = fromUtf8(rowL.error()); return false; }
        if (!*rowL || verifyListens->columnInt(0) != 0) {
            if (error) *error = QStringLiteral("Could not retire pending bridged listen members");
            return false;
        }
        delOp->resetAndClear();
        bindText(*delOp, 1, opId);
        if (auto res = delOp->exec(); !res) {
            if (error) *error = fromUtf8(res.error());
            return false;
        }
        verifyOp->resetAndClear();
        bindText(*verifyOp, 1, opId);
        auto rowO = verifyOp->step();
        if (!rowO) { if (error) *error = fromUtf8(rowO.error()); return false; }
        if (!*rowO || verifyOp->columnInt(0) != 0) {
            if (error) *error = QStringLiteral("Could not retire pending bridged operation");
            return false;
        }
    }
    return true;
}

QString componentsToJson(const QVector<ListenHistoryStore::RadioPickComponent> &components)
{
    using muzaiten::native::Json;
    Json array = Json::array();
    for (const ListenHistoryStore::RadioPickComponent &component : components) {
        Json object = Json::object();
        object["name"] = component.name.toStdString();
        object["value"] = component.value;
        array.push_back(std::move(object));
    }
    return QString::fromStdString(muzaiten::native::dumpJson(array));
}

QVector<ListenHistoryStore::RadioPickComponent> componentsFromJson(const QByteArray &json)
{
    QVector<ListenHistoryStore::RadioPickComponent> components;
    const auto parsed = muzaiten::native::parseJson(
        std::string_view(json.constData(), static_cast<size_t>(json.size())));
    if (!parsed || !parsed->is_array()) {
        return components;
    }
    components.reserve(static_cast<qsizetype>(parsed->size()));
    for (const auto &value : *parsed) {
        if (!value.is_object()) {
            continue;
        }
        const std::string name = muzaiten::native::getString(value, "name");
        const auto *valField = muzaiten::native::findField(value, "value");
        if (name.empty() || valField == nullptr || !valField->is_number()) {
            continue;
        }
        components.push_back({QString::fromStdString(name), valField->get<double>()});
    }
    return components;
}

int deleteByPaths(SqliteDb &database, std::string_view table, std::string_view column, const QStringList &paths,
                  QString *errorOut = nullptr)
{
    if (paths.isEmpty()) {
        return 0;
    }

    constexpr qsizetype kChunkSize = 400;
    int removed = 0;
    for (qsizetype offset = 0; offset < paths.size(); offset += kChunkSize) {
        const qsizetype count = std::min(kChunkSize, paths.size() - offset);
        std::string sql = "DELETE FROM ";
        sql.append(table);
        sql.append(" WHERE ");
        sql.append(column);
        sql.append(" IN (");
        sql.append(sqlPlaceholders(count));
        sql.push_back(')');
        auto stmt = prepareChecked(database, sql, errorOut);
        if (!stmt) return -1;
        for (qsizetype i = 0; i < count; ++i) {
            bindText(*stmt, static_cast<int>(1 + i), paths.at(offset + i));
        }
        if (!execStmtChecked(*stmt, errorOut)) return -1;
        removed += database.changes();
    }
    return removed;
}

} // namespace

const QString ListenHistoryStore::LastFm = QStringLiteral("lastfm");
const QString ListenHistoryStore::ListenBrainz = QStringLiteral("listenbrainz");

QJsonObject ListenHistoryStore::trackSnapshot(const Track &track) { return trackToJson(track); }
Track ListenHistoryStore::trackFromSnapshot(const QJsonObject &snapshot) { return trackFromJson(snapshot); }

ListenHistoryStore::ListenHistoryStore(const QString &path, Access access)
    : m_readOnly(access == Access::ReadOnly)
{
    MUZAITEN_ASSERT_NOT_GUI("ListenHistoryStore::ListenHistoryStore");
    if (path.isEmpty()) {
        m_lastError = QStringLiteral("Legacy history store is unavailable");
        return;
    }
    if (access == Access::ReadOnly) {
        std::error_code ec;
        if (!std::filesystem::is_regular_file(toFsPath(path), ec) || ec) {
            m_lastError = QStringLiteral("Listening history not found");
            return;
        }
        SqliteOpenOptions opts;
        opts.readOnly = true;
        opts.createIfMissing = false;
        opts.walMode = false;
        opts.foreignKeys = false;
        opts.synchronousNormal = false;
        opts.busyTimeoutMs = 5000;
        auto opened = SqliteDb::open(toFsPath(path), opts);
        if (!opened) {
            m_lastError = fromUtf8(opened.error());
            return;
        }
        m_db = std::move(*opened);
        (void)m_db.exec("PRAGMA query_only=ON");
        auto query = prepareChecked(m_db, "SELECT value FROM meta WHERE key = 'schemaVersion'");
        if (!query) {
            m_lastError = QStringLiteral("Unsupported listening history schema");
            return;
        }
        auto row = stepChecked(*query);
        if (!row || !*row
            || (query->columnInt(0) != 8 && query->columnInt(0) != currentSchemaVersion)) {
            m_lastError = QStringLiteral("Unsupported listening history schema");
            return;
        }
        m_ready = true;
        return;
    }

    if (const auto parent = toFsPath(path).parent_path(); !parent.empty()) {
        (void)muzaiten::native::ensureDir(parent);
    }

    SqliteOpenOptions opts;
    opts.readOnly = false;
    opts.createIfMissing = true;
    opts.walMode = true;
    opts.foreignKeys = false;
    opts.synchronousNormal = true;
    opts.busyTimeoutMs = 5000;
    auto opened = SqliteDb::open(toFsPath(path), opts);
    if (!opened) {
        m_lastError = fromUtf8(opened.error());
        return;
    }
    m_db = std::move(*opened);

    // Reserve the writer before inspecting schema: concurrent opens must wait,
    // not attempt to upgrade an obsolete WAL read snapshot.
    auto tx = SqliteTransaction::begin(m_db, SqliteTransaction::Mode::Immediate);
    if (!tx) {
        m_lastError = fromUtf8(tx.error());
        return;
    }
    if (auto valid = m_db.validateSchemaVersion("meta", "schemaVersion", currentSchemaVersion); !valid) {
        m_lastError = fromUtf8(valid.error());
        return;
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
        bindText(*version, 1, QString::number(currentSchemaVersion));
        if (!execStmtChecked(*version, &m_lastError)) return;
    }
    if (!migrateLegacyDeliveries()) return;
    // On a current store the schema statements rewrite nothing, and the WAL is
    // removed when the last connection closes: without a frame here, the
    // session's first write would pay the fresh WAL's syncs.
    if (auto frame = m_db.writeWalFrame(); !frame) {
        m_lastError = fromUtf8(frame.error());
        return;
    }
    if (auto committed = tx->commit(); committed) {
        m_ready = true;
    } else {
        m_lastError = fromUtf8(committed.error());
    }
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
    ScopedSavepoint migration(m_db, &m_lastError);
    if (!migration.active()) return false;

    const auto convert = [this](std::string_view owedColumn, std::string_view sentColumn, const QString &destinationId) {
        std::string sql = "INSERT OR IGNORE INTO listen_deliveries(listen_id, destination_id, sent) SELECT id, ?, ";
        sql.append(sentColumn);
        sql.append(" FROM listens WHERE ");
        sql.append(owedColumn);
        sql.append(" = 1");
        auto stmt = prepareChecked(m_db, sql, &m_lastError);
        if (!stmt) return false;
        bindText(*stmt, 1, destinationId);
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
        marker->bind(1, std::string_view(kDeliveryMigrationKey));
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
    if (!m_bridgedDeliveriesPath.isEmpty() && !m_readOnly && !ensureMainFullSync()) {
        return false;
    }
    if (!execChecked(m_db, "SAVEPOINT muzaiten_history_batch", &m_lastError)) {
        return false;
    }
    if (!m_readOnly && !m_bridgedDeliveriesPath.isEmpty() && !acquireMainWriteLock()) {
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
        if (!m_pendingBatchCleanupOps.isEmpty()) {
            const QStringList ops = std::exchange(m_pendingBatchCleanupOps, {});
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
        WalCheckpointer::notifyWalCommit(fromUtf8(file), nFrame);
    });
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

    ScopedSavepoint transaction(m_db, &m_lastError);
    if (!transaction.active())
        return -1;

    {
        auto stmt = prepareChecked(m_db,
            "INSERT OR IGNORE INTO listens(listened_at, title, artist, album, path, duration_ms, track_json) "
            "VALUES(?, ?, ?, ?, ?, ?, ?)");
        if (!stmt) return -1;
        stmt->bind(1, listenedAtSecs);
        bindText(*stmt, 2, title);
        bindText(*stmt, 3, artist);
        bindText(*stmt, 4, display.albumTitle.trimmed());
        bindText(*stmt, 5, track.path);
        stmt->bind(6, display.durationMs);
        const QByteArray json = QJsonDocument(trackToJson(track)).toJson(QJsonDocument::Compact);
        stmt->bind(7, std::string_view(json.constData(), static_cast<size_t>(json.size())));
        if (!execStmtChecked(*stmt) || m_db.changes() <= 0) {
            return -1;
        }
    }

    const qint64 listenId = m_db.lastInsertRowId();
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
    if (!uniqueDestinations.isEmpty()) {
        auto delivery = prepareChecked(m_db,
            "INSERT OR IGNORE INTO listen_deliveries(listen_id, destination_id, sent) VALUES(?, ?, 0)");
        if (!delivery) return -1;
        for (const QString &destinationId : uniqueDestinations) {
            delivery->resetAndClear();
            delivery->bind(1, listenId);
            bindText(*delivery, 2, destinationId);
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
    std::optional<SqliteTransaction> tx;
    if (!m_inBatch) {
        auto started = SqliteTransaction::begin(m_db, SqliteTransaction::Mode::Deferred);
        if (!started) {
            SqliteErrorCapture::record(started.error());
            return std::unexpected(fromUtf8(started.error()));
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
    QString err;
    auto stmt = prepareChecked(m_db, toUtf8(sql), &err);
    if (!stmt) return std::unexpected(err);
    int idx = 1;
    bindText(*stmt, idx++, destinationId);
    if (includePendingMarkOwed) {
        bindText(*stmt, idx++, destinationId);
    }
    stmt->bind(idx++, limit);
    while (true) {
        auto row = stepChecked(*stmt, &err);
        if (!row) return std::unexpected(err);
        if (!*row) break;
        Listen listen;
        listen.id = stmt->columnInt64(0);
        listen.listenedAtSecs = stmt->columnInt64(1);
        const std::string_view jsonView = stmt->columnTextView(2);
        listen.track = trackFromJson(
            QJsonDocument::fromJson(QByteArray(jsonView.data(), static_cast<qsizetype>(jsonView.size()))).object());
        result.rows.push_back(listen);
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

bool ListenHistoryStore::ensureBridgedPendingOpSchema(SqliteDb &database, QString *error)
{
    auto recordFailure = [error](const QString &message) {
        if (error) *error = message;
        recordErrorMessage(message);
        return false;
    };
    QString ddl;
    bool tableExists = false;
    {
        auto query = database.prepare(
            "SELECT sql FROM sqlite_master WHERE type='table' AND name='scrobble_bridge_pending_op'");
        if (!query) return recordFailure(fromUtf8(query.error()));
        auto row = query->step();
        if (!row) return recordFailure(fromUtf8(row.error()));
        if (*row) {
            tableExists = true;
            ddl = fromUtf8(query->columnTextView(0));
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
            return recordFailure(fromUtf8(res.error()));
        }
    } else if (!ddl.contains(QLatin1String("mark_owed"))) {
        auto tx = SqliteTransaction::begin(database, SqliteTransaction::Mode::Immediate);
        if (!tx) return recordFailure(fromUtf8(tx.error()));
        if (auto r1 = database.exec("ALTER TABLE scrobble_bridge_pending_op RENAME TO scrobble_bridge_pending_op_old"); !r1)
            return recordFailure(fromUtf8(r1.error()));
        if (auto r2 = database.exec(R"(CREATE TABLE scrobble_bridge_pending_op(
                op_id TEXT PRIMARY KEY,
                kind TEXT NOT NULL CHECK(kind IN('clear_pending','forget_destination','mark_owed')),
                destination_id TEXT NOT NULL,
                cutoff_listen_id INTEGER NOT NULL,
                adopted_applied INTEGER,
                member_count INTEGER,
                member_checksum TEXT) WITHOUT ROWID)"); !r2)
            return recordFailure(fromUtf8(r2.error()));
        if (auto r3 = database.exec(
                "INSERT INTO scrobble_bridge_pending_op(op_id, kind, destination_id, cutoff_listen_id) "
                "SELECT op_id, kind, destination_id, cutoff_listen_id FROM scrobble_bridge_pending_op_old"); !r3)
            return recordFailure(fromUtf8(r3.error()));
        if (auto r4 = database.exec("DROP TABLE scrobble_bridge_pending_op_old"); !r4)
            return recordFailure(fromUtf8(r4.error()));
        if (auto r5 = tx->commit(); !r5)
            return recordFailure(fromUtf8(r5.error()));
    } else if (!database.tableHasColumn("scrobble_bridge_pending_op", "adopted_applied")
               || !database.tableHasColumn("scrobble_bridge_pending_op", "member_count")
               || !database.tableHasColumn("scrobble_bridge_pending_op", "member_checksum")) {
        auto tx = SqliteTransaction::begin(database, SqliteTransaction::Mode::Immediate);
        if (!tx) return recordFailure(fromUtf8(tx.error()));
        if (auto r1 = database.ensureColumn("scrobble_bridge_pending_op", "adopted_applied", "adopted_applied INTEGER"); !r1)
            return recordFailure(fromUtf8(r1.error()));
        if (auto r2 = database.ensureColumn("scrobble_bridge_pending_op", "member_count", "member_count INTEGER"); !r2)
            return recordFailure(fromUtf8(r2.error()));
        if (auto r3 = database.ensureColumn("scrobble_bridge_pending_op", "member_checksum", "member_checksum TEXT"); !r3)
            return recordFailure(fromUtf8(r3.error()));
        if (auto r4 = tx->commit(); !r4)
            return recordFailure(fromUtf8(r4.error()));
    }
    if (auto res = database.exec(R"(CREATE TABLE IF NOT EXISTS scrobble_bridge_pending_listen(
        op_id TEXT NOT NULL,
        destination_id TEXT NOT NULL,
        listen_id INTEGER NOT NULL,
        PRIMARY KEY(op_id, destination_id, listen_id)) WITHOUT ROWID)"); !res) {
        return recordFailure(fromUtf8(res.error()));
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
        m_lastError = QStringLiteral("Could not enable full durability for history WAL");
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
        m_lastError = fromUtf8(frame.error());
        SqliteErrorCapture::record(frame.error());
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
        recordErrorMessage(m_lastError);
        return false;
    }
    if (m_adoptedDb.isOpen()) {
        return true;
    }
    const auto bridgedPath = toFsPath(m_bridgedDeliveriesPath);
    std::error_code ec;
    if (!std::filesystem::is_regular_file(bridgedPath, ec) || ec
        || ::access(bridgedPath.c_str(), R_OK | W_OK) != 0) {
        m_lastError = QStringLiteral("Could not open the legacy delivery ledger");
        recordErrorMessage(m_lastError);
        return false;
    }
    auto fail = [this](const QString &error) {
        m_lastError = error.isEmpty() ? QStringLiteral("Could not open the legacy delivery ledger") : error;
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
    auto opened = SqliteDb::open(toFsPath(m_bridgedDeliveriesPath), opts);
    if (!opened) {
        return fail(fromUtf8(opened.error()));
    }
    m_adoptedDb = std::move(*opened);

    QString setupError;
    if (auto r = m_adoptedDb.exec("PRAGMA busy_timeout=5000"); !r) {
        setupError = fromUtf8(r.error());
    } else if (auto r2 = m_adoptedDb.exec("PRAGMA synchronous=FULL"); !r2) {
        setupError = fromUtf8(r2.error());
    } else {
        bool walOk = false;
        bool needSetWal = false;
        {
            auto jm = m_adoptedDb.prepare("PRAGMA journal_mode");
            if (!jm) {
                setupError = fromUtf8(jm.error());
            } else {
                auto row = jm->step();
                if (!row) {
                    setupError = fromUtf8(row.error());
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
                setupError = fromUtf8(setWal.error());
            } else {
                auto wrow = setWal->step();
                if (!wrow) setupError = fromUtf8(wrow.error());
                else if (*wrow && setWal->columnTextView(0) == "wal") walOk = true;
                else setupError = QStringLiteral("Could not enable WAL mode on legacy delivery ledger");
            }
        }
        if (walOk && setupError.isEmpty()) {
            bool hasTable = false;
            {
                auto chk = m_adoptedDb.prepare(
                    "SELECT 1 FROM sqlite_master WHERE type='table' AND name='scrobble_delivery'");
                if (!chk) {
                    setupError = fromUtf8(chk.error());
                } else {
                    auto row = chk->step();
                    if (!row) setupError = fromUtf8(row.error());
                    else if (*row) hasTable = true;
                    else setupError = QStringLiteral("Invalid legacy delivery ledger schema");
                }
            }
            if (hasTable && !ensureBridgedPendingOpSchema(m_adoptedDb, &setupError)) {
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
        const std::string marks = sqlPlaceholders(count);
        {
            auto del = prepareChecked(m_db,
                "DELETE FROM listen_deliveries WHERE destination_id = ? AND sent = 0 AND listen_id IN (" + marks + ")",
                &m_lastError);
            if (!del) return false;
            bindText(*del, 1, destinationId);
            for (qsizetype i = 0; i < count; ++i) {
                del->bind(static_cast<int>(2 + i), ids.at(offset + i));
            }
            if (!execStmtChecked(*del, &m_lastError)) return false;
            if (deletedCount) *deletedCount += m_db.changes();
        }
        {
            auto verify = prepareChecked(m_db,
                "SELECT COUNT(*) FROM listen_deliveries WHERE destination_id = ? AND sent = 0 AND listen_id IN (" + marks + ")",
                &m_lastError);
            if (!verify) return false;
            bindText(*verify, 1, destinationId);
            for (qsizetype i = 0; i < count; ++i) {
                verify->bind(static_cast<int>(2 + i), ids.at(offset + i));
            }
            auto row = stepChecked(*verify, &m_lastError);
            if (!row || !*row) return false;
            if (verify->columnInt(0) != 0) {
                m_lastError = QStringLiteral("Could not clear pending listen deliveries");
                recordErrorMessage(m_lastError);
                return false;
            }
        }
    }
    return true;
}

bool ListenHistoryStore::clearPendingBridgedOps(const QStringList &opIds, bool recordError)
{
    if (opIds.isEmpty()) {
        return true;
    }
    if (!m_adoptedDb.isOpen()) {
        if (recordError) {
            m_lastError = QStringLiteral("Legacy delivery ledger is not open");
            recordErrorMessage(m_lastError);
        }
        return false;
    }
    auto fail = [&](const QString &error) {
        if (recordError) {
            m_lastError = error.isEmpty() ? QStringLiteral("Could not retire pending bridged operation") : error;
            recordErrorMessage(m_lastError);
        }
        return false;
    };
    auto tx = SqliteTransaction::begin(m_adoptedDb, SqliteTransaction::Mode::Immediate);
    if (!tx) return fail(fromUtf8(tx.error()));
    QString retireError;
    if (!deletePendingOpsInTx(m_adoptedDb, opIds, &retireError)) {
        return fail(retireError);
    }
    if (auto res = tx->commit(); !res) {
        return fail(fromUtf8(res.error()));
    }
    return true;
}

bool ListenHistoryStore::reconcilePendingBridgedOps(const QStringList &targetDestinations,
                                                    QSet<QString> *isolatedDestinations)
{
    std::unique_ptr<SqliteSavepoint> mainTx;
    return reconcileAndLockBridged(mainTx, /*keepCleanLocks=*/false, targetDestinations, isolatedDestinations);
}

bool ListenHistoryStore::reconcileAndLockBridged(std::unique_ptr<SqliteSavepoint> &mainTx, bool keepCleanLocks,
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
            auto sp = SqliteSavepoint::begin(m_db);
            if (!sp) {
                m_lastError = fromUtf8(sp.error());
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
            m_lastError = fromUtf8(res.error());
            SqliteErrorCapture::record(res.error());
            return false;
        }
        auto rollbackAdopted = muzaiten::native::makeScopeGuard([this] { (void)m_adoptedDb.exec("ROLLBACK"); });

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
            std::string sql =
                "SELECT op_id, kind, destination_id, cutoff_listen_id, "
                "adopted_applied, member_count, member_checksum "
                "FROM scrobble_bridge_pending_op";
            if (!scopedDestinations.isEmpty()) {
                sql += " WHERE destination_id IN (" + sqlPlaceholders(scopedDestinations.size()) + ")";
            }
            sql += " ORDER BY cutoff_listen_id, op_id";
            auto pending = m_adoptedDb.prepare(sql);
            if (!pending) {
                m_lastError = fromUtf8(pending.error());
                SqliteErrorCapture::record(pending.error());
                return false;
            }
            for (qsizetype i = 0; i < scopedDestinations.size(); ++i) {
                bindText(*pending, static_cast<int>(1 + i), scopedDestinations.at(i));
            }
            while (true) {
                auto row = pending->step();
                if (!row) {
                    m_lastError = fromUtf8(row.error());
                    SqliteErrorCapture::record(row.error());
                    return false;
                }
                if (!*row) break;
                PendingOp op;
                op.opId = fromUtf8(pending->columnTextView(0));
                op.kind = fromUtf8(pending->columnTextView(1));
                op.destinationId = fromUtf8(pending->columnTextView(2));
                op.cutoffListenId = pending->columnInt64(3);
                op.hasAdoptedApplied = !pending->columnIsNull(4);
                op.adoptedApplied = op.hasAdoptedApplied ? pending->columnInt(4) : 0;
                op.hasMemberCount = !pending->columnIsNull(5);
                op.memberCount = op.hasMemberCount ? pending->columnInt64(5) : 0;
                op.hasMemberChecksum = !pending->columnIsNull(6);
                op.memberChecksum = op.hasMemberChecksum ? fromUtf8(pending->columnTextView(6)) : QString();
                ops.push_back(std::move(op));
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
                recordErrorMessage(m_lastError);
                return false;
            }
            if (!m_mainSyncFull) {
                m_lastError = QStringLiteral("Cannot flush history WAL under full sync inside an active batch");
                recordErrorMessage(m_lastError);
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
                    auto verifyAdopted = m_adoptedDb.prepare(
                        "SELECT COUNT(*) FROM scrobble_delivery WHERE destination_id = ?");
                    if (!verifyAdopted) {
                        opError = fromUtf8(verifyAdopted.error());
                        return OpOutcome::StorageError;
                    }
                    bindText(*verifyAdopted, 1, op.destinationId);
                    auto row = verifyAdopted->step();
                    if (!row) {
                        opError = fromUtf8(row.error());
                        return OpOutcome::StorageError;
                    }
                    if (!*row || verifyAdopted->columnInt(0) != 0) {
                        opError = QStringLiteral("Ambiguous legacy forget_destination recovery record");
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
                        bindText(*del, 1, op.destinationId);
                        del->bind(2, op.cutoffListenId);
                        if (!execStmtChecked(*del, &opError)) return OpOutcome::StorageError;
                        if (m_db.changes() > 0) wroteMain = true;
                    }
                    {
                        auto verify = prepareChecked(m_db,
                            "SELECT COUNT(*) FROM listen_deliveries WHERE destination_id = ? AND listen_id <= ?", &opError);
                        if (!verify) return OpOutcome::StorageError;
                        bindText(*verify, 1, op.destinationId);
                        verify->bind(2, op.cutoffListenId);
                        auto row = stepChecked(*verify, &opError);
                        if (!row || !*row) return OpOutcome::StorageError;
                        if (verify->columnInt(0) != 0) {
                            opError = QStringLiteral("Could not forget listen deliveries during recovery");
                            return OpOutcome::StorageError;
                        }
                    }
                }
                {
                    auto delAck = prepareChecked(m_db, "DELETE FROM meta WHERE key = ?", &opError);
                    if (!delAck) return OpOutcome::StorageError;
                    bindText(*delAck, 1, mainPendingAckKey(op.destinationId));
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
            if (op.kind == QLatin1String("clear_pending")) {
                if (op.cutoffListenId < 0 || op.hasMemberCount || op.hasMemberChecksum) {
                    opError = QStringLiteral("Invalid pending clear_pending recovery record");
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
                        opError = fromUtf8(verifyAdopted.error());
                        return OpOutcome::StorageError;
                    }
                    bindText(*verifyAdopted, 1, op.destinationId);
                    auto row = verifyAdopted->step();
                    if (!row) {
                        opError = fromUtf8(row.error());
                        return OpOutcome::StorageError;
                    }
                    if (!*row || verifyAdopted->columnInt(0) != 0) {
                        opError = QStringLiteral("Ambiguous legacy clear_pending recovery record");
                        return OpOutcome::DestinationRejected;
                    }
                }
                // Verified intents already cleared and checked adopted.scrobble_delivery
                // atomically during Phase 1; replay finishes only main.listen_deliveries.
                if (op.cutoffListenId > 0) {
                    QSet<qint64> bridgedIds;
                    {
                        auto bridged = m_adoptedDb.prepare(
                            "SELECT listen_id FROM scrobble_delivery "
                            "WHERE generation_id='legacy-installation' AND destination_id = ?");
                        if (!bridged) {
                            opError = fromUtf8(bridged.error());
                            return OpOutcome::StorageError;
                        }
                        bindText(*bridged, 1, op.destinationId);
                        while (true) {
                            auto row = bridged->step();
                            if (!row) {
                                opError = fromUtf8(row.error());
                                return OpOutcome::StorageError;
                            }
                            if (!*row) break;
                            const QString raw = fromUtf8(bridged->columnTextView(0));
                            if (raw.startsWith(QLatin1String("legacy:"))) {
                                bool ok = false;
                                const qint64 id = raw.mid(7).toLongLong(&ok);
                                if (ok && id > 0) bridgedIds.insert(id);
                            }
                        }
                    }
                    QList<qint64> nativeToDelete;
                    {
                        auto legacy = prepareChecked(m_db,
                            "SELECT listen_id FROM listen_deliveries "
                            "WHERE destination_id = ? AND sent = 0 AND listen_id <= ?", &opError);
                        if (!legacy) return OpOutcome::StorageError;
                        bindText(*legacy, 1, op.destinationId);
                        legacy->bind(2, op.cutoffListenId);
                        while (true) {
                            auto row = stepChecked(*legacy, &opError);
                            if (!row) return OpOutcome::StorageError;
                            if (!*row) break;
                            const qint64 id = legacy->columnInt64(0);
                            if (!bridgedIds.contains(id)) nativeToDelete.push_back(id);
                        }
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
                    auto delAck = prepareChecked(m_db, "DELETE FROM meta WHERE key = ?", &opError);
                    if (!delAck) return OpOutcome::StorageError;
                    bindText(*delAck, 1, mainPendingAckKey(op.destinationId));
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
            if (op.kind == QLatin1String("mark_owed")) {
                QList<qint64> listenIds;
                {
                    auto listensQuery = m_adoptedDb.prepare(
                        "SELECT destination_id, listen_id FROM scrobble_bridge_pending_listen "
                        "WHERE op_id = ? ORDER BY destination_id, listen_id");
                    if (!listensQuery) {
                        opError = fromUtf8(listensQuery.error());
                        return OpOutcome::StorageError;
                    }
                    bindText(*listensQuery, 1, op.opId);
                    while (true) {
                        auto row = listensQuery->step();
                        if (!row) {
                            opError = fromUtf8(row.error());
                            return OpOutcome::StorageError;
                        }
                        if (!*row) break;
                        const QString destId = fromUtf8(listensQuery->columnTextView(0));
                        const qint64 listenId = listensQuery->columnInt64(1);
                        if (destId != op.destinationId || listenId <= 0) {
                            opError = QStringLiteral("Invalid pending mark_owed recovery member");
                            return OpOutcome::DestinationRejected;
                        }
                        listenIds.push_back(listenId);
                    }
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
                    {
                        auto adoptedRows = m_adoptedDb.prepare(
                            "SELECT listen_id, ready, sent FROM scrobble_delivery "
                            "WHERE generation_id='legacy-installation' AND destination_id = ?");
                        if (!adoptedRows) {
                            opError = fromUtf8(adoptedRows.error());
                            return OpOutcome::StorageError;
                        }
                        bindText(*adoptedRows, 1, op.destinationId);
                        while (true) {
                            auto row = adoptedRows->step();
                            if (!row) {
                                opError = fromUtf8(row.error());
                                return OpOutcome::StorageError;
                            }
                            if (!*row) break;
                            const QString raw = fromUtf8(adoptedRows->columnTextView(0));
                            if (!raw.startsWith(QLatin1String("legacy:"))) continue;
                            bool ok = false;
                            const qint64 id = raw.mid(7).toLongLong(&ok);
                            if (!ok || id <= 0) continue;
                            const int ready = adoptedRows->columnInt(1);
                            const int sent = adoptedRows->columnInt(2);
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
                    }
                    {
                        auto mainListens = prepareChecked(m_db,
                            "SELECT l.id, COALESCE(d.sent, 0) FROM listens l "
                            "LEFT JOIN listen_deliveries d "
                            "  ON d.listen_id = l.id AND d.destination_id = ? "
                            "WHERE l.id <= ?", &opError);
                        if (!mainListens) return OpOutcome::StorageError;
                        bindText(*mainListens, 1, op.destinationId);
                        mainListens->bind(2, op.cutoffListenId);
                        while (true) {
                            auto row = stepChecked(*mainListens, &opError);
                            if (!row) return OpOutcome::StorageError;
                            if (!*row) break;
                            const qint64 id = mainListens->columnInt64(0);
                            const int mainSent = mainListens->columnInt(1);
                            const bool alreadySent = adoptedSentById.contains(id)
                                ? (adoptedSentById.value(id) != 0)
                                : (mainSent != 0);
                            if (!alreadySent && !memberSet.contains(id)) {
                                opError = QStringLiteral("Incomplete legacy mark_owed recovery record");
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

                for (qint64 listenId : listenIds) {
                    existing->resetAndClear();
                    existing->bind(1, listenId);
                    bindText(*existing, 2, op.destinationId);
                    auto existsRow = stepChecked(*existing, &opError);
                    if (!existsRow) return OpOutcome::StorageError;
                    if (*existsRow) continue;

                    ins->resetAndClear();
                    bindText(*ins, 1, op.destinationId);
                    ins->bind(2, listenId);
                    if (!execStmtChecked(*ins, &opError)) return OpOutcome::StorageError;
                    if (m_db.changes() > 0) wroteMain = true;

                    verify->resetAndClear();
                    verify->bind(1, listenId);
                    bindText(*verify, 2, op.destinationId);
                    auto verifyRow = stepChecked(*verify, &opError);
                    if (!verifyRow || !*verifyRow) return OpOutcome::StorageError;
                    if (verify->columnInt(0) != 0) {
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
            ScopedSavepoint applyTx(m_db, &m_lastError, ScopedSavepoint::Lock::Deferred);
            if (!applyTx.active()) {
                return false;
            }
            if (!isolatedDestinations) {
                for (const PendingOp &op : ops) {
                    QString opError;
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
                QStringList destOrder;
                QHash<QString, QList<const PendingOp *>> opsByDest;
                for (const PendingOp &op : ops) {
                    if (op.destinationId.isEmpty()) {
                        m_lastError = QStringLiteral("Invalid pending bridged delivery operation");
                        recordErrorMessage(m_lastError);
                        return false;
                    }
                    if (!opsByDest.contains(op.destinationId)) {
                        destOrder.push_back(op.destinationId);
                    }
                    opsByDest[op.destinationId].push_back(&op);
                }
                for (const QString &destId : destOrder) {
                    ScopedSavepoint destTx(m_db, &m_lastError, ScopedSavepoint::Lock::Deferred);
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
                    completed.append(destCompleted);
                }
            }

            if (completed.isEmpty()) {
                return applyTx.rollback();
            }

            // Ensure history.sqlite-wal writes and FULL-syncs a frame before
            // retiring any pending intent, even when main rows were already in
            // their target state.
            if (!mainCommittedWrite) {
                if (auto frame = m_db.writeWalFrame(); !frame) {
                    m_lastError = fromUtf8(frame.error());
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
                m_lastError = fromUtf8(rel.error());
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

        QString retireError;
        bool retired = deletePendingOpsInTx(m_adoptedDb, completed, &retireError);
        if (retired) {
            if (auto commitRes = m_adoptedDb.exec("COMMIT"); !commitRes) {
                retired = false;
                retireError = fromUtf8(commitRes.error());
            }
        }
        if (retired) {
            rollbackAdopted.dismiss();
        } else {
            (void)m_adoptedDb.exec("ROLLBACK");
            rollbackAdopted.dismiss();
            m_lastError = !retireError.isEmpty()
                ? retireError
                : QStringLiteral("Could not retire pending bridged operation");
            recordErrorMessage(m_lastError);
        }

        // Release adopted before ever re-acquiring main so lock order stays
        // strictly main -> adopted even on failure.
        if (suspendedBatch) {
            QString reopenError;
            if (execChecked(m_db, "SAVEPOINT muzaiten_history_batch", &reopenError) && acquireMainWriteLock()) {
                m_inBatch = true;
                m_batchHasWrites = false;
                m_batchDirtiedMain = false;
            } else {
                (void)m_db.exec("ROLLBACK TO SAVEPOINT muzaiten_history_batch");
                (void)m_db.exec("RELEASE SAVEPOINT muzaiten_history_batch");
                if (m_lastError.isEmpty()) m_lastError = reopenError;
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
    recordErrorMessage(m_lastError);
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
        std::error_code ec;
        if (!std::filesystem::is_regular_file(toFsPath(file), ec) || ec) {
            m_lastError = QStringLiteral("Legacy delivery ledger not found");
            return false;
        }
        {
            auto stmt = prepareChecked(m_db, "ATTACH DATABASE ? AS adopted", &m_lastError);
            if (!stmt) return false;
            bindText(*stmt, 1, file);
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
    const auto bridge = m_bridgedDeliveries ? QStringLiteral(
        " AND NOT EXISTS(SELECT 1 FROM adopted.scrobble_delivery a WHERE a.generation_id='legacy-installation'"
        " AND a.listen_id='legacy:'||d.listen_id AND a.destination_id=d.destination_id)") : QString();
    const QString sql = QStringLiteral(
        "SELECT COUNT(*) FROM listen_deliveries d WHERE destination_id = ? AND sent = ?")
        + bridge + bridgedPendingOpFilter(QStringLiteral("d"));
    int native = 0;
    {
        auto stmt = prepareChecked(m_db, toUtf8(sql));
        if (!stmt) return 0;
        bindText(*stmt, 1, destinationId);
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
            bindText(*pendingOwed, 1, destinationId);
            auto row = stepChecked(*pendingOwed);
            if (row && *row) native += pendingOwed->columnInt(0);
        }
    }
    if (auto adoptedStmt = prepareChecked(m_db,
            "SELECT COUNT(*) FROM adopted.scrobble_delivery"
            " WHERE generation_id='legacy-installation' AND destination_id=? AND ready=1 AND sent=?")) {
        bindText(*adoptedStmt, 1, destinationId);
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
            recordErrorMessage(m_lastError);
            return DeliverySettlement::Failed;
        }
        if (!seen.contains(id)) {
            seen.insert(id);
            uniqueIds.push_back(id);
        }
    }

    std::unique_ptr<SqliteSavepoint> mainTx;
    bool holdingAdoptedLock = false;
    if (!m_bridgedDeliveriesPath.isEmpty()) {
        if (m_inBatch && !m_pendingBatchCleanupOps.isEmpty()) {
            m_lastError = QStringLiteral("Pending bridged delivery recovery must finish before further batch writes");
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
    constexpr qsizetype kChunkSize = 400;
    for (qsizetype offset = 0; offset < uniqueIds.size(); offset += kChunkSize) {
        const qsizetype count = std::min(kChunkSize, uniqueIds.size() - offset);
        const std::string marks = sqlPlaceholders(count);
        {
            auto stmt = prepareChecked(m_db,
                "UPDATE listen_deliveries SET sent = 1 "
                "WHERE destination_id = ? AND sent = 0 AND listen_id IN (" + marks + ")", &m_lastError);
            if (!stmt) return DeliverySettlement::Failed;
            bindText(*stmt, 1, destinationId);
            for (qsizetype i = 0; i < count; ++i) {
                stmt->bind(static_cast<int>(2 + i), uniqueIds.at(offset + i));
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
            bindText(*verify, 1, destinationId);
            for (qsizetype i = 0; i < count; ++i) {
                verify->bind(static_cast<int>(2 + i), uniqueIds.at(offset + i));
            }
            auto row = stepChecked(*verify, &m_lastError);
            if (!row || !*row) return DeliverySettlement::Failed;
            present += verify->columnInt(0);
            remainingUnsent += verify->columnInt(1);
        }
    }
    if (remainingUnsent > 0 || (requireAllPresent && present != uniqueIds.size())) {
        m_lastError = QStringLiteral("Could not persist scrobble delivery acknowledgement");
        recordErrorMessage(m_lastError);
        return DeliverySettlement::Failed;
    }
    if (!tx.commit()) {
        return DeliverySettlement::Failed;
    }
    if (mainTx) {
        if (auto rel = mainTx->release(); !rel) {
            m_lastError = fromUtf8(rel.error());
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
    return readMainQueueEpochInTx(m_db, destinationId);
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
    const QString key = mainPendingAckKey(destinationId);
    const QString serialized = ScrobbleDeliveryStore::serializePendingAck(ack);
    {
        auto stmt = prepareChecked(m_db,
            "INSERT INTO meta(key, value) VALUES(?, ?) "
            "ON CONFLICT(key) DO UPDATE SET value = excluded.value", &m_lastError);
        if (!stmt) return PendingAckWriteResult::Failed;
        bindText(*stmt, 1, key);
        bindText(*stmt, 2, serialized);
        if (!execStmtChecked(*stmt, &m_lastError)) return PendingAckWriteResult::Failed;
    }
    {
        auto verify = prepareChecked(m_db, "SELECT value FROM meta WHERE key = ?", &m_lastError);
        if (!verify) return PendingAckWriteResult::Failed;
        bindText(*verify, 1, key);
        auto row = stepChecked(*verify, &m_lastError);
        if (!row) return PendingAckWriteResult::Failed;
        if (!*row || fromUtf8(verify->columnTextView(0)) != serialized) {
            m_lastError = QStringLiteral("Could not persist scrobble acknowledgement receipt");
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

bool ListenHistoryStore::clearPendingAck(const QString &destinationId)
{
    MUZAITEN_ASSERT_NOT_GUI("ListenHistoryStore::clearPendingAck");
    if (destinationId.isEmpty()) return true;
    if (!m_db.isOpen() || m_readOnly) return false;
    if (!ensureMainFullSync()) return false;
    const auto lock = (m_inBatch || m_bridgedDeliveries)
        ? ScopedSavepoint::Lock::Deferred : ScopedSavepoint::Lock::Immediate;
    ScopedSavepoint tx(m_db, &m_lastError, lock);
    if (!tx.active()) return false;
    if (m_bridgedDeliveries && !acquireMainWriteLock()) return false;
    const QString key = mainPendingAckKey(destinationId);
    bool deletedRow = false;
    {
        auto del = prepareChecked(m_db, "DELETE FROM meta WHERE key = ?", &m_lastError);
        if (!del) return false;
        bindText(*del, 1, key);
        if (!execStmtChecked(*del, &m_lastError)) return false;
        deletedRow = m_db.changes() > 0;
    }
    {
        auto verify = prepareChecked(m_db, "SELECT COUNT(*) FROM meta WHERE key = ?", &m_lastError);
        if (!verify) return false;
        bindText(*verify, 1, key);
        auto row = stepChecked(*verify, &m_lastError);
        if (!row) return false;
        if (!*row || verify->columnInt(0) != 0) {
            m_lastError = QStringLiteral("Could not clear scrobble acknowledgement receipt");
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
        ScopedSavepoint transaction(m_db, &m_lastError);
        if (!transaction.active()) {
            return -1;
        }
        int native = 0;
        for (const QString &destinationId : uniqueDestinations) {
            {
                auto del = prepareChecked(m_db,
                    "DELETE FROM listen_deliveries WHERE destination_id = ? AND sent = 0", &m_lastError);
                if (!del) return -1;
                bindText(*del, 1, destinationId);
                if (!execStmtChecked(*del, &m_lastError)) return -1;
                native += m_db.changes();
            }
            {
                auto verify = prepareChecked(m_db,
                    "SELECT COUNT(*) FROM listen_deliveries WHERE destination_id = ? AND sent = 0", &m_lastError);
                if (!verify) return -1;
                bindText(*verify, 1, destinationId);
                auto row = stepChecked(*verify, &m_lastError);
                if (!row || !*row) return -1;
                if (verify->columnInt(0) != 0) {
                    m_lastError = QStringLiteral("Could not clear pending listen deliveries");
                    recordErrorMessage(m_lastError);
                    return -1;
                }
            }
            {
                auto delAck = prepareChecked(m_db, "DELETE FROM meta WHERE key = ?", &m_lastError);
                if (!delAck) return -1;
                bindText(*delAck, 1, mainPendingAckKey(destinationId));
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
    if (m_inBatch && !m_pendingBatchCleanupOps.isEmpty()) {
        m_lastError = QStringLiteral("Pending bridged delivery recovery must finish before further batch writes");
        recordErrorMessage(m_lastError);
        return -1;
    }
    std::unique_ptr<SqliteSavepoint> mainTx;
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

    auto rollbackAdopted = muzaiten::native::makeScopeGuard([this] { (void)m_adoptedDb.exec("ROLLBACK"); });

    for (const QString &destinationId : uniqueDestinations) {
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

        QList<qint64> allLegacyPendingIds;
        {
            auto legacy = prepareChecked(m_db,
                "SELECT listen_id FROM listen_deliveries WHERE destination_id = ? AND sent = 0", &m_lastError);
            if (!legacy) return -1;
            bindText(*legacy, 1, destinationId);
            while (true) {
                auto row = stepChecked(*legacy, &m_lastError);
                if (!row) return -1;
                if (!*row) break;
                allLegacyPendingIds.push_back(legacy->columnInt64(0));
            }
        }

        QSet<qint64> bridgedIds;
        {
            auto bridged = m_adoptedDb.prepare(
                "SELECT listen_id FROM scrobble_delivery "
                "WHERE generation_id='legacy-installation' AND destination_id = ?");
            if (!bridged) {
                m_lastError = fromUtf8(bridged.error());
                SqliteErrorCapture::record(bridged.error());
                return -1;
            }
            bindText(*bridged, 1, destinationId);
            while (true) {
                auto row = bridged->step();
                if (!row) {
                    m_lastError = fromUtf8(row.error());
                    SqliteErrorCapture::record(row.error());
                    return -1;
                }
                if (!*row) break;
                const QString raw = fromUtf8(bridged->columnTextView(0));
                if (raw.startsWith(QLatin1String("legacy:"))) {
                    bool ok = false;
                    const qint64 id = raw.mid(7).toLongLong(&ok);
                    if (ok && id > 0) bridgedIds.insert(id);
                }
            }
        }

        for (qint64 id : allLegacyPendingIds) {
            if (!bridgedIds.contains(id)) {
                plan.nativePendingIds.push_back(id);
                if (id > plan.cutoffListenId) plan.cutoffListenId = id;
            }
        }
        if (plan.cutoffListenId > 0) {
            plan.opId = QString::fromStdString(muzaiten::native::randomUuidV4());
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
            bindText(*delAck, 1, mainPendingAckKey(plan.destinationId));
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
                m_lastError = fromUtf8(upd.error());
                SqliteErrorCapture::record(upd.error());
                return -1;
            }
            bindText(*upd, 1, plan.destinationId);
            if (auto res = upd->exec(); !res) {
                m_lastError = fromUtf8(res.error());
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
                m_lastError = fromUtf8(verify.error());
                SqliteErrorCapture::record(verify.error());
                return -1;
            }
            bindText(*verify, 1, plan.destinationId);
            auto row = verify->step();
            if (!row) {
                m_lastError = fromUtf8(row.error());
                SqliteErrorCapture::record(row.error());
                return -1;
            }
            if (!*row || verify->columnInt(0) != 0) {
                m_lastError = QStringLiteral("Could not clear bridged pending listen deliveries");
                recordErrorMessage(m_lastError);
                return -1;
            }
        }
        {
            auto delAck = m_adoptedDb.prepare("DELETE FROM scrobble_meta WHERE key=?");
            if (!delAck) {
                m_lastError = fromUtf8(delAck.error());
                SqliteErrorCapture::record(delAck.error());
                return -1;
            }
            bindText(*delAck, 1, mainPendingAckKey(plan.destinationId));
            if (auto res = delAck->exec(); !res) {
                m_lastError = fromUtf8(res.error());
                SqliteErrorCapture::record(res.error());
                return -1;
            }
        }
        if (!writeAdoptedQueueEpochInTx(m_adoptedDb, plan.destinationId, plan.nextEpoch, &m_lastError)) {
            recordErrorMessage(m_lastError);
            return -1;
        }
        if (plan.cutoffListenId > 0) {
            if (!insertAndVerifyPendingOp(m_adoptedDb, plan.opId, QStringLiteral("clear_pending"),
                                          plan.destinationId, plan.cutoffListenId,
                                          std::nullopt, std::nullopt, &m_lastError)) {
                recordErrorMessage(m_lastError);
                return -1;
            }
            createdOps.push_back(plan.opId);
        }
    }
    if (auto res = m_adoptedDb.exec("COMMIT"); !res) {
        m_lastError = fromUtf8(res.error());
        SqliteErrorCapture::record(res.error());
        return -1;
    }
    rollbackAdopted.dismiss();

    if (!m_inBatch) {
        if (!createdOps.isEmpty() && nativeCleared == 0) {
            if (auto frame = m_db.writeWalFrame(); !frame) {
                m_lastError = fromUtf8(frame.error());
                SqliteErrorCapture::record(frame.error());
                return -1;
            }
        }
        if (!mainChanges.commit()) return -1;
        if (auto rel = mainTx->release(); !rel) {
            m_lastError = fromUtf8(rel.error());
            SqliteErrorCapture::record(rel.error());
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
            for (qint64 id : req.uniqueIds) {
                existing->resetAndClear();
                existing->bind(1, id);
                bindText(*existing, 2, req.destinationId);
                auto existsRow = stepChecked(*existing, &m_lastError);
                if (!existsRow) return -1;
                if (*existsRow) continue;

                ins->resetAndClear();
                bindText(*ins, 1, req.destinationId);
                ins->bind(2, id);
                if (!execStmtChecked(*ins, &m_lastError)) return -1;
                const int added = m_db.changes();

                verify->resetAndClear();
                bindText(*verify, 1, req.destinationId);
                verify->bind(2, id);
                auto verifyRow = stepChecked(*verify, &m_lastError);
                if (!verifyRow) return -1;
                const bool found = *verifyRow;
                if (found ? (verify->columnInt(0) == 0) : requireAll) {
                    m_lastError = QStringLiteral("Could not mark listen owed for delivery");
                    recordErrorMessage(m_lastError);
                    return -1;
                }
                destAdded += added;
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
        recordErrorMessage(m_lastError);
        return -1;
    }
    QStringList requestDestinations;
    requestDestinations.reserve(requests.size());
    for (const RequestEntry &req : requests) {
        requestDestinations.push_back(req.destinationId);
    }
    std::unique_ptr<SqliteSavepoint> mainTx;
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

    auto rollbackAdopted = muzaiten::native::makeScopeGuard([this] { (void)m_adoptedDb.exec("ROLLBACK"); });

    for (const RequestEntry &req : requests) {
        DestPlan plan;
        plan.destinationId = req.destinationId;
        for (qint64 id : req.uniqueIds) {
            {
                auto exists = prepareChecked(m_db, "SELECT 1 FROM listens WHERE id = ?", &m_lastError);
                if (!exists) return -1;
                exists->bind(1, id);
                auto row = stepChecked(*exists, &m_lastError);
                if (!row) return -1;
                if (!*row) {
                    if (requireAll) {
                        m_lastError = QStringLiteral("Selected listen is unavailable");
                        return -1;
                    }
                    continue;
                }
            }

            auto bridged = m_adoptedDb.prepare(
                "SELECT ready, sent FROM scrobble_delivery "
                "WHERE generation_id='legacy-installation' AND listen_id = ? AND destination_id = ?");
            if (!bridged) {
                m_lastError = fromUtf8(bridged.error());
                SqliteErrorCapture::record(bridged.error());
                return -1;
            }
            bindText(*bridged, 1, QStringLiteral("legacy:") + QString::number(id));
            bindText(*bridged, 2, req.destinationId);
            auto brow = bridged->step();
            if (!brow) {
                m_lastError = fromUtf8(brow.error());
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
                bindText(*alreadyOwed, 2, req.destinationId);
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
        if (!plan.bridgedToRestore.isEmpty() || !plan.nativeToInsert.isEmpty()) {
            if (!plan.allMainIds.isEmpty()) {
                std::sort(plan.allMainIds.begin(), plan.allMainIds.end());
                plan.maxMainListenId = plan.allMainIds.last();
                plan.opId = QString::fromStdString(muzaiten::native::randomUuidV4());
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
            for (qint64 id : plan.nativeToInsert) {
                ins->resetAndClear();
                ins->bind(1, id);
                bindText(*ins, 2, plan.destinationId);
                if (!execStmtChecked(*ins, &m_lastError)) return -1;
                const int added = m_db.changes();

                verify->resetAndClear();
                verify->bind(1, id);
                bindText(*verify, 2, plan.destinationId);
                auto vrow = stepChecked(*verify, &m_lastError);
                if (!vrow || !*vrow) return -1;
                if (verify->columnInt(0) != 1) {
                    m_lastError = QStringLiteral("Could not mark listen owed for delivery");
                    recordErrorMessage(m_lastError);
                    return -1;
                }
                destAdded += added;
            }
            nativeAdded += destAdded;
            if (perDestinationCounts) perDestinationCounts->insert(plan.destinationId, destAdded);
        }
        if (!mainChanges.commit()) return -1;
        if (mainTx) {
            if (auto rel = mainTx->release(); !rel) {
                m_lastError = fromUtf8(rel.error());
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
            for (qint64 id : plan.nativeToInsert) {
                ins->resetAndClear();
                ins->bind(1, id);
                bindText(*ins, 2, plan.destinationId);
                if (!execStmtChecked(*ins, &m_lastError)) return -1;
                const int added = m_db.changes();

                verify->resetAndClear();
                verify->bind(1, id);
                bindText(*verify, 2, plan.destinationId);
                auto vrow = stepChecked(*verify, &m_lastError);
                if (!vrow || !*vrow) return -1;
                if (verify->columnInt(0) != 1) {
                    m_lastError = QStringLiteral("Could not mark listen owed for delivery");
                    recordErrorMessage(m_lastError);
                    return -1;
                }
                nativeAdded += added;
                mainRowsInserted += added;
                destCounts[plan.destinationId] += added;
            }
            for (qint64 id : plan.bridgedToRestore) {
                ins->resetAndClear();
                ins->bind(1, id);
                bindText(*ins, 2, plan.destinationId);
                if (!execStmtChecked(*ins, &m_lastError)) return -1;
                const int added = m_db.changes();

                verify->resetAndClear();
                verify->bind(1, id);
                bindText(*verify, 2, plan.destinationId);
                auto vrow = stepChecked(*verify, &m_lastError);
                if (!vrow || !*vrow) return -1;
                if (verify->columnInt(0) != 1) {
                    m_lastError = QStringLiteral("Could not mark listen owed for delivery");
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
        if (!plan.bridgedToRestore.isEmpty()) {
            auto upd = m_adoptedDb.prepare(
                "UPDATE scrobble_delivery SET ready = 1 "
                "WHERE generation_id='legacy-installation' AND listen_id = ? "
                "AND destination_id = ? AND sent = 0 AND ready = 0");
            if (!upd) {
                m_lastError = fromUtf8(upd.error());
                SqliteErrorCapture::record(upd.error());
                return -1;
            }
            auto verifyAdopted = m_adoptedDb.prepare(
                "SELECT COUNT(*) FROM scrobble_delivery "
                "WHERE generation_id='legacy-installation' AND listen_id = ? "
                "AND destination_id = ? AND sent = 0 AND ready = 1");
            if (!verifyAdopted) {
                m_lastError = fromUtf8(verifyAdopted.error());
                SqliteErrorCapture::record(verifyAdopted.error());
                return -1;
            }
            for (qint64 id : plan.bridgedToRestore) {
                const QString legacyId = QStringLiteral("legacy:") + QString::number(id);
                upd->resetAndClear();
                bindText(*upd, 1, legacyId);
                bindText(*upd, 2, plan.destinationId);
                if (auto res = upd->exec(); !res) {
                    m_lastError = fromUtf8(res.error());
                    SqliteErrorCapture::record(res.error());
                    return -1;
                }
                const int restored = m_adoptedDb.changes();

                verifyAdopted->resetAndClear();
                bindText(*verifyAdopted, 1, legacyId);
                bindText(*verifyAdopted, 2, plan.destinationId);
                auto vrow = verifyAdopted->step();
                if (!vrow) {
                    m_lastError = fromUtf8(vrow.error());
                    SqliteErrorCapture::record(vrow.error());
                    return -1;
                }
                if (!*vrow || verifyAdopted->columnInt(0) != 1) {
                    m_lastError = QStringLiteral("Could not restore bridged listen delivery");
                    recordErrorMessage(m_lastError);
                    return -1;
                }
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
                recordErrorMessage(m_lastError);
                return -1;
            }
            createdOps.push_back(plan.opId);
        }
    }
    if (auto res = m_adoptedDb.exec("COMMIT"); !res) {
        m_lastError = fromUtf8(res.error());
        SqliteErrorCapture::record(res.error());
        return -1;
    }
    rollbackAdopted.dismiss();

    // Phase 2: commit main under FULL sync (or merge into the active batch),
    // then retire the pending mark_owed intents after main is durable.
    if (!m_inBatch) {
        if (!createdOps.isEmpty() && mainRowsInserted == 0) {
            if (auto frame = m_db.writeWalFrame(); !frame) {
                m_lastError = fromUtf8(frame.error());
                SqliteErrorCapture::record(frame.error());
                return -1;
            }
        }
        if (!mainChanges.commit()) return -1;
        if (auto rel = mainTx->release(); !rel) {
            m_lastError = fromUtf8(rel.error());
            SqliteErrorCapture::record(rel.error());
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
        ScopedSavepoint transaction(m_db, &m_lastError);
        if (!transaction.active()) {
            return -1;
        }
        int removed = 0;
        {
            auto del = prepareChecked(m_db, "DELETE FROM listen_deliveries WHERE destination_id = ?", &m_lastError);
            if (!del) return -1;
            bindText(*del, 1, destinationId);
            if (!execStmtChecked(*del, &m_lastError)) return -1;
            removed = m_db.changes();
        }
        {
            auto verify = prepareChecked(m_db, "SELECT COUNT(*) FROM listen_deliveries WHERE destination_id = ?", &m_lastError);
            if (!verify) return -1;
            bindText(*verify, 1, destinationId);
            auto row = stepChecked(*verify, &m_lastError);
            if (!row || !*row) return -1;
            if (verify->columnInt(0) != 0) {
                m_lastError = QStringLiteral("Could not forget listen deliveries");
                recordErrorMessage(m_lastError);
                return -1;
            }
        }
        {
            auto delAck = prepareChecked(m_db, "DELETE FROM meta WHERE key = ?", &m_lastError);
            if (!delAck) return -1;
            bindText(*delAck, 1, mainPendingAckKey(destinationId));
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

    if (m_inBatch && !m_pendingBatchCleanupOps.isEmpty()) {
        m_lastError = QStringLiteral("Pending bridged delivery recovery must finish before further batch writes");
        recordErrorMessage(m_lastError);
        return -1;
    }
    std::unique_ptr<SqliteSavepoint> mainTx;
    if (!reconcileAndLockBridged(mainTx, /*keepCleanLocks=*/true, {destinationId})) {
        return -1;
    }

    qint64 cutoffListenId = 0;
    const QString opId = QString::fromStdString(muzaiten::native::randomUuidV4());
    int bridgedRemoved = 0;
    int nativeRemoved = 0;

    auto rollbackAdopted = muzaiten::native::makeScopeGuard([this] { (void)m_adoptedDb.exec("ROLLBACK"); });

    {
        auto maxQuery = prepareChecked(m_db,
            "SELECT COALESCE(MAX(listen_id), 0) FROM listen_deliveries WHERE destination_id = ?", &m_lastError);
        if (!maxQuery) return -1;
        bindText(*maxQuery, 1, destinationId);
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
    const qint64 nextEpoch = std::max(*mainEpoch, *adoptedEpoch) + 1;

    ScopedSavepoint mainChanges(m_db, &m_lastError, ScopedSavepoint::Lock::Deferred);
    if (!mainChanges.active()) {
        return -1;
    }
    if (cutoffListenId > 0) {
        {
            auto del = prepareChecked(m_db,
                "DELETE FROM listen_deliveries WHERE destination_id = ? AND listen_id <= ?", &m_lastError);
            if (!del) return -1;
            bindText(*del, 1, destinationId);
            del->bind(2, cutoffListenId);
            if (!execStmtChecked(*del, &m_lastError)) return -1;
            nativeRemoved = m_db.changes();
        }
        {
            auto verify = prepareChecked(m_db,
                "SELECT COUNT(*) FROM listen_deliveries WHERE destination_id = ? AND listen_id <= ?", &m_lastError);
            if (!verify) return -1;
            bindText(*verify, 1, destinationId);
            verify->bind(2, cutoffListenId);
            auto row = stepChecked(*verify, &m_lastError);
            if (!row || !*row) return -1;
            if (verify->columnInt(0) != 0) {
                m_lastError = QStringLiteral("Could not forget listen deliveries");
                recordErrorMessage(m_lastError);
                return -1;
            }
        }
    }
    {
        auto delAck = prepareChecked(m_db, "DELETE FROM meta WHERE key = ?", &m_lastError);
        if (!delAck) return -1;
        bindText(*delAck, 1, mainPendingAckKey(destinationId));
        if (!execStmtChecked(*delAck, &m_lastError)) return -1;
        if (!writeMainQueueEpochInTx(m_db, destinationId, nextEpoch, &m_lastError)) {
            recordErrorMessage(m_lastError);
            return -1;
        }
    }

    {
        auto del = m_adoptedDb.prepare("DELETE FROM scrobble_delivery WHERE destination_id = ?");
        if (!del) {
            m_lastError = fromUtf8(del.error());
            SqliteErrorCapture::record(del.error());
            return -1;
        }
        bindText(*del, 1, destinationId);
        if (auto res = del->exec(); !res) {
            m_lastError = fromUtf8(res.error());
            SqliteErrorCapture::record(res.error());
            return -1;
        }
        bridgedRemoved = m_adoptedDb.changes();
    }
    {
        auto verify = m_adoptedDb.prepare("SELECT COUNT(*) FROM scrobble_delivery WHERE destination_id = ?");
        if (!verify) {
            m_lastError = fromUtf8(verify.error());
            SqliteErrorCapture::record(verify.error());
            return -1;
        }
        bindText(*verify, 1, destinationId);
        auto row = verify->step();
        if (!row) {
            m_lastError = fromUtf8(row.error());
            SqliteErrorCapture::record(row.error());
            return -1;
        }
        if (!*row || verify->columnInt(0) != 0) {
            m_lastError = QStringLiteral("Could not forget bridged listen deliveries");
            recordErrorMessage(m_lastError);
            return -1;
        }
    }
    {
        auto delAck = m_adoptedDb.prepare("DELETE FROM scrobble_meta WHERE key = ?");
        if (!delAck) {
            m_lastError = fromUtf8(delAck.error());
            SqliteErrorCapture::record(delAck.error());
            return -1;
        }
        bindText(*delAck, 1, mainPendingAckKey(destinationId));
        if (auto res = delAck->exec(); !res) {
            m_lastError = fromUtf8(res.error());
            SqliteErrorCapture::record(res.error());
            return -1;
        }
    }
    if (!writeAdoptedQueueEpochInTx(m_adoptedDb, destinationId, nextEpoch, &m_lastError)) {
        recordErrorMessage(m_lastError);
        return -1;
    }
    if (cutoffListenId > 0) {
        if (!insertAndVerifyPendingOp(m_adoptedDb, opId, QStringLiteral("forget_destination"),
                                      destinationId, cutoffListenId,
                                      std::nullopt, std::nullopt, &m_lastError)) {
            recordErrorMessage(m_lastError);
            return -1;
        }
    }
    if (auto res = m_adoptedDb.exec("COMMIT"); !res) {
        m_lastError = fromUtf8(res.error());
        SqliteErrorCapture::record(res.error());
        return -1;
    }
    rollbackAdopted.dismiss();

    if (!m_inBatch) {
        if (cutoffListenId > 0 && nativeRemoved == 0) {
            if (auto frame = m_db.writeWalFrame(); !frame) {
                m_lastError = fromUtf8(frame.error());
                SqliteErrorCapture::record(frame.error());
                return -1;
            }
        }
        if (!mainChanges.commit()) return -1;
        if (auto rel = mainTx->release(); !rel) {
            m_lastError = fromUtf8(rel.error());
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

    QHash<qint64, qsizetype> rowByListenId;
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
            const std::string_view jsonView = stmt->columnTextView(2);
            entry.track = trackFromJson(
                QJsonDocument::fromJson(QByteArray(jsonView.data(), static_cast<qsizetype>(jsonView.size()))).object());
            rowByListenId.insert(entry.id, rows.size());
            rows.push_back(entry);
        }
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
        auto deliveries = prepareChecked(m_db, toUtf8(projection));
        if (!deliveries) continue;
        int idx = 1;
        for (qsizetype i = 0; i < count; ++i) {
            deliveries->bind(idx++, rows.at(chunkStart + i).id);
        }
        if (includePendingMarkOwed) {
            for (qsizetype i = 0; i < count; ++i) {
                deliveries->bind(idx++, rows.at(chunkStart + i).id);
            }
        }
        while (true) {
            auto row = stepChecked(*deliveries);
            if (!row || !*row) break;
            const auto position = rowByListenId.constFind(deliveries->columnInt64(0));
            if (position == rowByListenId.constEnd()) continue;
            Delivery delivery;
            delivery.destinationId = fromUtf8(deliveries->columnTextView(1));
            delivery.sent = deliveries->columnInt(2) != 0;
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
    const qint64 persistedDurationMs = droppedDuration ? 0 : event.durationMs;
    const double persistedCompletion = droppedDuration ? -1.0 : event.completion;
    stmt->bind(3, event.playedMs);
    if (persistedDurationMs > 0) stmt->bind(4, persistedDurationMs); else stmt->bindNull(4);
    // completion < 0 encodes "duration unknown" and is stored as SQL NULL.
    if (persistedCompletion >= 0.0) stmt->bind(5, persistedCompletion); else stmt->bindNull(5);
    bindText(*stmt, 6, event.outcome);
    stmt->bind(7, event.userInitiated ? 1 : 0);
    bindText(*stmt, 8, event.source);
    bindOptionalText(*stmt, 9, event.shuffleMode);
    bindText(*stmt, 10, event.track.path);
    bindText(*stmt, 11, event.track.musicBrainz.recordingId);
    bindText(*stmt, 12, event.previousTrackPath);
    bindText(*stmt, 13, event.sessionId);
    const QByteArray json = QJsonDocument(trackToJson(event.track)).toJson(QJsonDocument::Compact);
    stmt->bind(14, std::string_view(json.constData(), static_cast<size_t>(json.size())));
    if (!execStmtChecked(*stmt) || m_db.changes() <= 0) {
        return -1;
    }
    if (m_inBatch) {
        m_batchHasWrites = true;
        m_batchDirtiedMain = true;
    }
    return m_db.lastInsertRowId();
}

QList<ListenHistoryStore::PlayEvent> ListenHistoryStore::recentPlayEvents(int limit, int offset) const
{
    MUZAITEN_ASSERT_NOT_GUI("ListenHistoryStore::recentPlayEvents");
    QList<PlayEvent> events;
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
        event.outcome = fromUtf8(stmt->columnTextView(6));
        event.userInitiated = stmt->columnInt(7) != 0;
        event.source = fromUtf8(stmt->columnTextView(8));
        event.shuffleMode = fromUtf8(stmt->columnTextView(9));
        event.previousTrackPath = fromUtf8(stmt->columnTextView(10));
        event.sessionId = fromUtf8(stmt->columnTextView(11));
        const std::string_view jsonView = stmt->columnTextView(12);
        event.track = trackFromJson(
            QJsonDocument::fromJson(QByteArray(jsonView.data(), static_cast<qsizetype>(jsonView.size()))).object());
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
    auto stmt = prepareChecked(m_db, "SELECT COUNT(*) FROM play_events");
    if (!stmt) return 0;
    auto row = stepChecked(*stmt);
    return (row && *row) ? stmt->columnInt(0) : 0;
}

bool ListenHistoryStore::recordRatingEvent(const RatingEvent &event)
{
    MUZAITEN_ASSERT_NOT_GUI("ListenHistoryStore::recordRatingEvent");
    if (!m_db.isOpen() || event.occurredAtSecs <= 0 || event.track.path.isEmpty() || event.sourceSurface.isEmpty()) {
        return false;
    }

    auto stmt = prepareChecked(m_db,
        "INSERT INTO rating_events(occurred_at, track_path, mb_recording_id, old_user_rating, "
        "old_effective_rating, new_rating, source_surface, playing_track_path, playing_source, "
        "radio_active, track_json) "
        "VALUES(?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?)");
    if (!stmt) return false;
    stmt->bind(1, event.occurredAtSecs);
    bindText(*stmt, 2, event.track.path);
    bindText(*stmt, 3, event.track.musicBrainz.recordingId);
    if (event.hasOldUserRating) stmt->bind(4, event.oldUserRating0To100); else stmt->bindNull(4);
    if (event.oldEffectiveRating0To100 >= 0) stmt->bind(5, event.oldEffectiveRating0To100); else stmt->bindNull(5);
    if (event.newRating0To100 >= 0) stmt->bind(6, event.newRating0To100); else stmt->bindNull(6);
    bindText(*stmt, 7, event.sourceSurface);
    bindOptionalText(*stmt, 8, event.playingTrackPath);
    bindOptionalText(*stmt, 9, event.playingSource);
    stmt->bind(10, event.radioActive ? 1 : 0);
    const QByteArray json = QJsonDocument(trackToJson(event.track)).toJson(QJsonDocument::Compact);
    stmt->bind(11, std::string_view(json.constData(), static_cast<size_t>(json.size())));
    const bool ok = execStmtChecked(*stmt) && m_db.changes() > 0;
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
        event.sourceSurface = fromUtf8(stmt->columnTextView(7));
        event.playingTrackPath = fromUtf8(stmt->columnTextView(8));
        event.playingSource = fromUtf8(stmt->columnTextView(9));
        event.radioActive = stmt->columnInt(10) != 0;
        const std::string_view jsonView = stmt->columnTextView(11);
        event.track = trackFromJson(
            QJsonDocument::fromJson(QByteArray(jsonView.data(), static_cast<qsizetype>(jsonView.size()))).object());
        if (event.track.path.isEmpty()) {
            event.track.path = fromUtf8(stmt->columnTextView(2));
        }
        if (event.track.musicBrainz.recordingId.isEmpty()) {
            event.track.musicBrainz.recordingId = fromUtf8(stmt->columnTextView(3));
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

    auto stmt = prepareChecked(m_db,
        "INSERT INTO queue_removals(occurred_at, track_path, mb_recording_id, "
        "was_radio_pick, was_unheard, radio_active) "
        "VALUES(?, ?, ?, ?, ?, ?)");
    if (!stmt) return false;
    stmt->bind(1, event.occurredAtSecs);
    bindText(*stmt, 2, event.track.path);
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

QVector<ListenHistoryStore::QueueRemovalEvent> ListenHistoryStore::queueRemovalEvents(int limit) const
{
    MUZAITEN_ASSERT_NOT_GUI("ListenHistoryStore::queueRemovalEvents");
    QVector<QueueRemovalEvent> events;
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
        event.track.path = fromUtf8(stmt->columnTextView(2));
        event.track.musicBrainz.recordingId = fromUtf8(stmt->columnTextView(3));
        event.wasRadioPick = stmt->columnInt(4) != 0;
        event.wasUnheard = stmt->columnInt(5) != 0;
        event.radioActive = stmt->columnInt(6) != 0;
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

    auto stmt = prepareChecked(m_db,
        "INSERT INTO radio_picks(occurred_at, track_path, mb_recording_id, session_kind, "
        "exploration, weights_json, components_json, score) "
        "VALUES(?, ?, ?, ?, ?, ?, ?, ?)");
    if (!stmt) return false;
    stmt->bind(1, event.occurredAtSecs);
    bindText(*stmt, 2, event.track.path);
    bindOptionalText(*stmt, 3, event.track.musicBrainz.recordingId);
    bindText(*stmt, 4, event.sessionKind);
    stmt->bind(5, event.exploration0To100);
    stmt->bind(6, std::string_view(event.weightsJson.constData(), static_cast<size_t>(event.weightsJson.size())));
    bindText(*stmt, 7, componentsToJson(event.components));
    stmt->bind(8, event.score);
    const bool ok = execStmtChecked(*stmt) && m_db.changes() > 0;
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
        event.track.path = fromUtf8(stmt->columnTextView(2));
        event.track.musicBrainz.recordingId = fromUtf8(stmt->columnTextView(3));
        event.sessionKind = fromUtf8(stmt->columnTextView(4));
        event.exploration0To100 = stmt->columnInt(5);
        const std::string_view weightsView = stmt->columnTextView(6);
        event.weightsJson = QByteArray(weightsView.data(), static_cast<qsizetype>(weightsView.size()));
        const std::string_view compView = stmt->columnTextView(7);
        event.components = componentsFromJson(QByteArray(compView.data(), static_cast<qsizetype>(compView.size())));
        event.score = stmt->columnDouble(8);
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

int ListenHistoryStore::recordImportedListens(const QList<ImportedListen> &rows)
{
    MUZAITEN_ASSERT_NOT_GUI("ListenHistoryStore::recordImportedListens");
    if (!m_db.isOpen()) return -1;
    if (rows.isEmpty()) return 0;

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
        const QString title = row.title.trimmed();
        const QString artist = row.artist.trimmed();
        if (row.source.isEmpty() || row.listenedAtSecs <= 0 || title.isEmpty() || artist.isEmpty()) {
            continue;
        }
        const bool keyed = !row.providerAccount.isEmpty();
        if (keyed != !row.providerRow.isEmpty()) {
            m_lastError = QStringLiteral("An imported listen needs both a provider account and row coordinate");
            return -1;
        }

        insert->resetAndClear();
        bindText(*insert, 1, row.source);
        insert->bind(2, row.listenedAtSecs);
        bindText(*insert, 3, title);
        bindText(*insert, 4, artist);
        bindOptionalText(*insert, 5, row.album.trimmed());
        bindOptionalText(*insert, 6, row.mbRecordingId.trimmed());
        bindOptionalText(*insert, 7, row.matchedTrackPath);
        if (keyed) {
            bindText(*insert, 8, row.providerAccount);
            bindText(*insert, 9, row.providerRow);
        } else {
            insert->bindNull(8);
            insert->bindNull(9);
        }
        if (row.providerEvidence.isNull()) {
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
    const QString artist = row.artist.trimmed();
    const QString title = row.title.trimmed();
    if (!m_db.isOpen() || row.source.isEmpty() || artist.isEmpty() || title.isEmpty()) {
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
    bindText(*stmt, 1, row.source);
    bindText(*stmt, 2, artist);
    bindText(*stmt, 3, title);
    bindOptionalText(*stmt, 4, row.mbRecordingId.trimmed());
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

QList<ListenHistoryStore::PlaycountBaseline> ListenHistoryStore::playcountBaselines(const QString &source) const
{
    MUZAITEN_ASSERT_NOT_GUI("ListenHistoryStore::playcountBaselines");
    QList<PlaycountBaseline> rows;
    if (!m_db.isOpen()) {
        return rows;
    }
    auto stmt = prepareChecked(m_db,
        "SELECT source, artist, title, mb_recording_id, matched_track_path, count, synced_at "
        "FROM playcount_baselines WHERE source = ? ORDER BY count DESC");
    if (!stmt) return rows;
    bindText(*stmt, 1, source);
    while (true) {
        auto row = stepChecked(*stmt);
        if (!row || !*row) break;
        PlaycountBaseline entry;
        entry.source = fromUtf8(stmt->columnTextView(0));
        entry.artist = fromUtf8(stmt->columnTextView(1));
        entry.title = fromUtf8(stmt->columnTextView(2));
        entry.mbRecordingId = fromUtf8(stmt->columnTextView(3));
        entry.matchedTrackPath = fromUtf8(stmt->columnTextView(4));
        entry.count = stmt->columnInt64(5);
        entry.syncedAtSecs = stmt->columnInt64(6);
        rows.push_back(entry);
    }
    return rows;
}

int ListenHistoryStore::importedListenCount(const QString &source) const
{
    MUZAITEN_ASSERT_NOT_GUI("ListenHistoryStore::importedListenCount");
    if (!m_db.isOpen()) {
        return 0;
    }
    auto stmt = prepareChecked(m_db, "SELECT COUNT(*) FROM imported_listens WHERE source = ?");
    if (!stmt) return 0;
    bindText(*stmt, 1, source);
    auto row = stepChecked(*stmt);
    return (row && *row) ? stmt->columnInt(0) : 0;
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
            TrackAffinityRow &entry = affinities[fromUtf8(events->columnTextView(0))];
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
            TrackAffinityRow &entry = affinities[fromUtf8(listens->columnTextView(0))];
            entry.listenCount += listens->columnInt(1);
            const qint64 listenedAt = listens->columnInt64(2);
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
            affinities[fromUtf8(baselines->columnTextView(0))].baselineMax = baselines->columnInt(1);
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
    QString err;
    auto stmt = prepareChecked(m_db, "SELECT value FROM meta WHERE key = ?", &err);
    if (!stmt) return std::unexpected(err);
    bindText(*stmt, 1, key);
    auto row = stepChecked(*stmt, &err);
    if (!row) return std::unexpected(err);
    if (!*row) return std::nullopt;
    return fromUtf8(stmt->columnTextView(0));
}

bool ListenHistoryStore::setMetaValue(const QString &key, const QString &value)
{
    MUZAITEN_ASSERT_NOT_GUI("ListenHistoryStore::setMetaValue");
    if (!m_db.isOpen()) {
        return false;
    }
    auto stmt = prepareChecked(m_db,
        "INSERT INTO meta(key, value) VALUES(?, ?) "
        "ON CONFLICT(key) DO UPDATE SET value = excluded.value", &m_lastError);
    if (!stmt) return false;
    bindText(*stmt, 1, key);
    bindText(*stmt, 2, value);
    if (execStmtChecked(*stmt, &m_lastError)) {
        if (m_inBatch) {
            m_batchHasWrites = true;
            m_batchDirtiedMain = true;
        }
        return true;
    }
    return false;
}

bool ListenHistoryStore::removeMetaValue(const QString &key)
{
    MUZAITEN_ASSERT_NOT_GUI("ListenHistoryStore::removeMetaValue");
    if (!m_db.isOpen() || m_readOnly) {
        return false;
    }
    auto stmt = prepareChecked(m_db, "DELETE FROM meta WHERE key = ?", &m_lastError);
    if (!stmt) return false;
    bindText(*stmt, 1, key);
    if (execStmtChecked(*stmt, &m_lastError)) {
        if (m_inBatch) {
            m_batchHasWrites = true;
            if (m_db.changes() > 0) m_batchDirtiedMain = true;
        }
        return true;
    }
    return false;
}

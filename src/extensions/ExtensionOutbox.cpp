#include "extensions/ExtensionOutbox.h"

#include "native/EventLoop.h"
#include "runtime/JsonQt.h"
#include "native/Crypto.h"
#include "native/Fs.h"
#include "native/SqliteDb.h"

#include <QHash>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <pthread.h>
#include <span>
#include <string>
#include <string_view>
#include <utility>

namespace {

using muzaiten::native::SqliteDb;
using muzaiten::native::SqliteOpenOptions;
using muzaiten::native::SqliteStmt;
using muzaiten::native::SqliteTransaction;

qint64 currentWallMs() noexcept
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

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

bool bindOptionalText(SqliteStmt &stmt, int index, const QString &value)
{
    if (value.isEmpty()) {
        return stmt.bindNull(index);
    }
    return bindText(stmt, index, value);
}

QString storeError(bool ok)
{
    return ok ? QString() : QStringLiteral("Extension report storage failed; reports have not been acknowledged");
}

template<typename Callback, typename... Args>
void complete(muzaiten::native::EventLoop &loop, muzaiten::native::AliveToken alive, Callback done, Args... args)
{
    muzaiten::native::postGuarded(loop, std::move(alive), [done = std::move(done), ... values = std::move(args)]() mutable {
        if (done) done(std::move(values)...);
    });
}

} // namespace

class ExtensionOutbox::Worker final {
public:
    explicit Worker(QString file) : path(std::move(file)) {}
    QString path;
    QString lastError;
    SqliteDb db;
    ExtensionOutbox::MigrationHook migrationHook;
    bool ready = false;

    void close()
    {
        ready = false;
        db.close();
    }
    ~Worker() { close(); }

    bool exec(std::string_view sql) { return db.exec(sql).has_value(); }

    struct UnackedSnapshot {
        qint64 seq = 0;
        QString extension, session;
        qint64 eventSeq = 0;
        QByteArray payload;
        bool operator==(const UnackedSnapshot &) const = default;
    };

    bool snapshotUnacked(QVector<UnackedSnapshot> &out, qint64 &totalCount, bool verifyDecisions = false)
    {
        out.clear();
        totalCount = 0;
        {
            auto countStmt = db.prepare("SELECT COUNT(*) FROM events");
            if (!countStmt) return false;
            auto row = countStmt->step();
            if (!row || !*row) return false;
            totalCount = countStmt->columnInt64(0);
        }
        std::string sql = "SELECT seq,extension_id,session,event_seq,payload FROM events WHERE acked_ms IS NULL";
        if (verifyDecisions) sql += " AND hidden_ms IS NULL AND discarded_ms IS NULL";
        sql += " ORDER BY seq";
        auto stmt = db.prepare(sql);
        if (!stmt) return false;
        while (true) {
            auto row = stmt->step();
            if (!row) return false;
            if (!*row) break;
            out.append({stmt->columnInt64(0),
                        fromUtf8(stmt->columnTextView(1)),
                        fromUtf8(stmt->columnTextView(2)),
                        stmt->columnInt64(3),
                        fromBlob(stmt->columnBlobView(4))});
        }
        return true;
    }

    bool backfillSchema3()
    {
        struct EventMeta { qint64 seq; QString conn; qint64 gen; QString occ; QString lease; QString listen; };
        QVector<EventMeta> eventRows;
        {
            auto readEvents = db.prepare(
                "SELECT seq,payload FROM events WHERE connection_id IS NULL AND occurrence_id IS NULL AND lease_id IS NULL AND listen_id IS NULL");
            if (!readEvents) return false;
            while (true) {
                auto row = readEvents->step();
                if (!row) return false;
                if (!*row) break;
                const auto parsed = muzaiten::jsonqt::parseJsonObject(fromBlob(readEvents->columnBlobView(1)));
                const muzaiten::native::Json obj = parsed ? *parsed : muzaiten::native::Json::object();
                const QString conn = muzaiten::jsonqt::qstr(obj, "connection");
                const qint64 gen = muzaiten::jsonqt::int64Field(obj, "generation", 0);
                QString occ = muzaiten::jsonqt::qstr(obj, "occurrence");
                if (occ.isEmpty()) occ = muzaiten::jsonqt::qstr(obj, "occurrence_id");
                const QString lease = muzaiten::jsonqt::qstr(obj, "lease");
                const QString listen = muzaiten::jsonqt::qstr(obj, "listen_id");
                if (!conn.isEmpty() || gen > 0 || !occ.isEmpty() || !lease.isEmpty() || !listen.isEmpty())
                    eventRows.append({readEvents->columnInt64(0), conn, gen, occ, lease, listen});
            }
        }
        if (!eventRows.isEmpty()) {
            auto upd = db.prepare(
                "UPDATE events SET connection_id=?,connection_generation=?,occurrence_id=?,lease_id=?,listen_id=? WHERE seq=?");
            if (!upd) return false;
            for (const auto &row : eventRows) {
                upd->resetAndClear();
                bindOptionalText(*upd, 1, row.conn);
                if (row.gen > 0) upd->bind(2, row.gen); else upd->bindNull(2);
                bindOptionalText(*upd, 3, row.occ);
                bindOptionalText(*upd, 4, row.lease);
                bindOptionalText(*upd, 5, row.listen);
                upd->bind(6, row.seq);
                if (!upd->exec()) return false;
            }
        }

        struct SessionMeta { QString ext; QString sess; QString conn; qint64 gen; QString occ; QString lease; QString listen; };
        QVector<SessionMeta> sessionRows;
        {
            auto readSessions = db.prepare(
                "SELECT extension_id,session,payload FROM sessions WHERE connection_id IS NULL AND occurrence_id IS NULL AND lease_id IS NULL AND listen_id IS NULL");
            if (!readSessions) return false;
            while (true) {
                auto row = readSessions->step();
                if (!row) return false;
                if (!*row) break;
                const auto parsed = muzaiten::jsonqt::parseJsonObject(fromBlob(readSessions->columnBlobView(2)));
                const muzaiten::native::Json obj = parsed ? *parsed : muzaiten::native::Json::object();
                const QString conn = muzaiten::jsonqt::qstr(obj, "connection");
                const qint64 gen = muzaiten::jsonqt::int64Field(obj, "generation", 0);
                QString occ = muzaiten::jsonqt::qstr(obj, "occurrence");
                if (occ.isEmpty()) occ = muzaiten::jsonqt::qstr(obj, "occurrence_id");
                const QString lease = muzaiten::jsonqt::qstr(obj, "lease");
                const QString listen = muzaiten::jsonqt::qstr(obj, "listen_id");
                if (!conn.isEmpty() || gen > 0 || !occ.isEmpty() || !lease.isEmpty() || !listen.isEmpty())
                    sessionRows.append({fromUtf8(readSessions->columnTextView(0)),
                                        fromUtf8(readSessions->columnTextView(1)),
                                        conn, gen, occ, lease, listen});
            }
        }
        if (!sessionRows.isEmpty()) {
            auto upd = db.prepare(
                "UPDATE sessions SET connection_id=?,connection_generation=?,occurrence_id=?,lease_id=?,listen_id=? WHERE extension_id=? AND session=?");
            if (!upd) return false;
            for (const auto &row : sessionRows) {
                upd->resetAndClear();
                bindOptionalText(*upd, 1, row.conn);
                if (row.gen > 0) upd->bind(2, row.gen); else upd->bindNull(2);
                bindOptionalText(*upd, 3, row.occ);
                bindOptionalText(*upd, 4, row.lease);
                bindOptionalText(*upd, 5, row.listen);
                bindText(*upd, 6, row.ext);
                bindText(*upd, 7, row.sess);
                if (!upd->exec()) return false;
            }
        }
        return true;
    }

    bool initialize()
    {
        lastError.clear();
        if (ready) return true;
        if (const auto parent = toFsPath(path).parent_path(); !parent.empty() && !muzaiten::native::ensureDir(parent)) return false;
        close();

        SqliteOpenOptions opts;
        opts.readOnly = false;
        opts.createIfMissing = true;
        opts.walMode = false;
        opts.foreignKeys = false;
        opts.synchronousNormal = false;
        opts.busyTimeoutMs = 2000;
        auto opened = SqliteDb::open(toFsPath(path), opts);
        if (!opened) return false;
        db = std::move(*opened);

        if (!exec("PRAGMA synchronous=FULL")) return false;
        auto tx = SqliteTransaction::begin(db, SqliteTransaction::Mode::Deferred);
        if (!tx) return false;

        int from = 0;
        {
            auto version = db.prepare("PRAGMA user_version");
            if (!version) return false;
            auto row = version->step();
            if (!row || !*row) return false;
            from = version->columnInt(0);
            if (from < 0 || from > ExtensionOutbox::currentSchemaVersion) return false;
        }

        QVector<UnackedSnapshot> preUnacked;
        qint64 preTotal = 0;
        if (from > 0 && from < ExtensionOutbox::currentSchemaVersion && !snapshotUnacked(preUnacked, preTotal)) {
            return false;
        }

        const bool step1 = from != 0 || (
            exec("CREATE TABLE events (seq INTEGER PRIMARY KEY AUTOINCREMENT, extension_id TEXT NOT NULL, session TEXT NOT NULL, event_seq INTEGER NOT NULL, payload BLOB NOT NULL, created_ms INTEGER NOT NULL, acked_ms INTEGER, UNIQUE(extension_id,session,event_seq))")
            && exec("CREATE INDEX events_pending ON events(extension_id,acked_ms,seq)")
            && exec("CREATE TABLE sessions (extension_id TEXT NOT NULL, session TEXT NOT NULL, event_seq INTEGER NOT NULL, payload BLOB NOT NULL, ended INTEGER NOT NULL, PRIMARY KEY(extension_id,session))"));
        const bool step2 = step1 && (from >= 2 || (
            exec("CREATE TABLE connections (id TEXT PRIMARY KEY NOT NULL, extension_id TEXT NOT NULL,"
                 " fingerprint BLOB NOT NULL, account_hash BLOB NOT NULL, generation INTEGER NOT NULL,"
                 " retired INTEGER NOT NULL DEFAULT 0, pending INTEGER, unknown INTEGER, wake_ms INTEGER)")
            && exec("CREATE UNIQUE INDEX connections_current ON connections(extension_id) WHERE retired=0")));
        const bool step3 = step2 && (from >= 3 || (
            exec("ALTER TABLE events ADD COLUMN connection_id TEXT")
            && exec("ALTER TABLE events ADD COLUMN connection_generation INTEGER")
            && exec("ALTER TABLE events ADD COLUMN occurrence_id TEXT")
            && exec("ALTER TABLE events ADD COLUMN lease_id TEXT")
            && exec("ALTER TABLE events ADD COLUMN listen_id TEXT")
            && exec("CREATE INDEX events_connection_pending ON events(extension_id,connection_id,acked_ms,seq)")
            && exec("CREATE INDEX events_session_listen ON events(extension_id,session,listen_id)")
            && exec("ALTER TABLE sessions ADD COLUMN connection_id TEXT")
            && exec("ALTER TABLE sessions ADD COLUMN connection_generation INTEGER")
            && exec("ALTER TABLE sessions ADD COLUMN occurrence_id TEXT")
            && exec("ALTER TABLE sessions ADD COLUMN lease_id TEXT")
            && exec("ALTER TABLE sessions ADD COLUMN listen_id TEXT")
            && exec("CREATE TABLE session_listens (extension_id TEXT NOT NULL, session TEXT NOT NULL,"
                    " listen_id TEXT NOT NULL, recording_id TEXT, occurrence_id TEXT, connection_id TEXT,"
                    " created_ms INTEGER NOT NULL, PRIMARY KEY(extension_id,session), UNIQUE(listen_id))")
            && (from == 0 || backfillSchema3())
            && exec("PRAGMA user_version=3")));
        const bool step4 = step3 && (from >= 4 || (
            exec("ALTER TABLE connections ADD COLUMN legacy_credentials INTEGER NOT NULL DEFAULT 1")
            && exec("ALTER TABLE connections ADD COLUMN credential_fingerprint BLOB")
            && exec("ALTER TABLE connections ADD COLUMN legacy_slot_names TEXT")
            && exec("CREATE TABLE connection_credentials (connection_id TEXT NOT NULL, fingerprint BLOB NOT NULL,"
                    " slot TEXT NOT NULL, backend INTEGER NOT NULL, PRIMARY KEY(connection_id,fingerprint,slot,backend))")
            && exec("PRAGMA user_version=4")));
        const bool step5 = step4 && (from >= 5 || (
            exec("ALTER TABLE events ADD COLUMN hidden_ms INTEGER")
            && exec("ALTER TABLE events ADD COLUMN discarded_ms INTEGER")
            && exec("PRAGMA user_version=5")));
        if (!step5) return false;

        if (from > 0 && from < ExtensionOutbox::currentSchemaVersion) {
            if (migrationHook && !migrationHook(db)) {
                lastError = QStringLiteral("Extension outbox migration failed");
                return false;
            }
            QVector<UnackedSnapshot> postUnacked;
            qint64 postTotal = 0;
            if (!snapshotUnacked(postUnacked, postTotal, from < 5) || postTotal != preTotal || postUnacked != preUnacked) {
                lastError = QStringLiteral("Extension outbox migration failed: unacknowledged rows were not preserved");
                return false;
            }
        }

        struct Recovered { QString extension; muzaiten::native::Json data; };
        QVector<Recovered> recovered;
        {
            auto sessions = db.prepare("SELECT extension_id,session,event_seq,payload FROM sessions WHERE ended=0");
            if (!sessions) return false;
            while (true) {
                auto row = sessions->step();
                if (!row) return false;
                if (!*row) break;
                const auto parsed = muzaiten::jsonqt::parseJsonObject(fromBlob(sessions->columnBlobView(3)));
                if (!parsed || parsed->empty()) return false;
                muzaiten::native::Json data = *parsed;
                data["event_seq"] = static_cast<qint64>(sessions->columnInt64(2) + 1);
                data["kind"] = "ended";
                data["reason"] = "interrupted";
                data["recovered"] = true;
                data["at_ms"] = static_cast<int64_t>(currentWallMs());
                data.erase("error");
                data.erase("prospective");
                data.erase("user_initiated");
                data.erase("gapless_from");
                data.erase("from_ms");
                recovered.append({fromUtf8(sessions->columnTextView(0)), std::move(data)});
            }
        }
        for (const auto &event : recovered) {
            if (!insert(event.extension, event.data)) return false;
        }
        if (!tx->commit()) return false;
        if (!exec("PRAGMA journal_mode=WAL")) return false;
        // Migrations preserve every existing row. Retention runs when opening the current schema.
        if (from == ExtensionOutbox::currentSchemaVersion && !pruneAcknowledged()) return false;
        ready = true;
        return true;
    }

    bool pruneAcknowledged()
    {
        const qint64 cutoff = currentWallMs() - 7LL * 24 * 60 * 60 * 1000;
        {
            auto prune = db.prepare("DELETE FROM events WHERE COALESCE(acked_ms,discarded_ms)<?");
            if (!prune) return false;
            prune->bind(1, cutoff);
            if (!prune->exec()) return false;
        }
        if (!exec("DELETE FROM session_listens WHERE EXISTS ("
                  "SELECT 1 FROM sessions WHERE sessions.extension_id=session_listens.extension_id"
                  " AND sessions.session=session_listens.session AND sessions.ended=1"
                  " AND NOT EXISTS (SELECT 1 FROM events WHERE events.extension_id=sessions.extension_id"
                  " AND events.session=sessions.session))"))
            return false;
        return exec("DELETE FROM sessions WHERE ended=1 AND NOT EXISTS (SELECT 1 FROM events WHERE events.extension_id=sessions.extension_id AND events.session=sessions.session)");
    }

    bool backlogs(QVector<ExtensionBacklog> &values, const QString &extension = {})
    {
        std::string sql =
            "SELECT extension_id,connection_id,COUNT(*),MIN(created_ms),MAX(seq),"
            "SUM(hidden_ms IS NULL),MIN(CASE WHEN hidden_ms IS NULL THEN created_ms END)"
            " FROM events WHERE acked_ms IS NULL AND discarded_ms IS NULL";
        if (!extension.isEmpty()) sql += " AND extension_id=?";
        sql += " GROUP BY extension_id,connection_id ORDER BY extension_id,connection_id";
        auto stmt = db.prepare(sql);
        if (!stmt) return false;
        if (!extension.isEmpty()) bindText(*stmt, 1, extension);
        while (true) {
            auto row = stmt->step();
            if (!row) return false;
            if (!*row) break;
            ExtensionReportGroup group{fromUtf8(stmt->columnTextView(0)),
                                       fromUtf8(stmt->columnTextView(1)),
                                       stmt->columnInt64(2),
                                       stmt->columnInt64(3),
                                       stmt->columnInt64(4),
                                       stmt->columnInt64(5),
                                       stmt->columnInt64(6)};
            if (values.isEmpty() || values.last().extension != group.extension)
                values.append({group.extension, 0, group.oldestMs, {}});
            auto &backlog = values.last();
            backlog.count += group.count;
            backlog.oldestMs = std::min(backlog.oldestMs, group.oldestMs);
            backlog.groups.append(std::move(group));
        }
        return true;
    }

    bool manageReports(const ExtensionReportGroup &group, const ExtensionConnectionRef &current,
                       qsizetype connections, ExtensionReportAction action)
    {
        // Event identities are immutable and seq is AUTOINCREMENT. An append changes
        // the high-water mark, an acknowledgement or discard changes the count.
        QVector<ExtensionBacklog> values;
        if (group.extension.isEmpty() || !backlogs(values, group.extension) || values.size() != 1
            || !values.first().groups.contains(group)) return false;

        ExtensionConnectionRef active;
        const bool accountScoped = connections != 0;
        {
            auto query = db.prepare("SELECT id,generation,retired FROM connections WHERE extension_id=?");
            if (!query) return false;
            bindText(*query, 1, group.extension);
            while (true) {
                auto row = query->step();
                if (!row) return false;
                if (!*row) break;
                --connections;
                if (query->columnInt(2) == 0) {
                    active = {fromUtf8(query->columnTextView(0)), query->columnInt64(1)};
                }
            }
        }
        if (connections != 0 || current != active) return false;
        if (action == ExtensionReportAction::ValidateRetry)
            return group.connection == active.id && (!active.id.isEmpty() || !accountScoped);
        const bool hide = action == ExtensionReportAction::Hide;
        if (hide && !group.visible) return false;
        const std::string sql = std::string("UPDATE events SET ")
            + (hide ? "hidden_ms" : "discarded_ms")
            + "=? WHERE extension_id=? AND connection_id IS ? AND acked_ms IS NULL AND discarded_ms IS NULL AND seq<=?";
        auto upd = db.prepare(sql);
        if (!upd) return false;
        upd->bind(1, currentWallMs());
        bindText(*upd, 2, group.extension);
        bindOptionalText(*upd, 3, group.connection);
        upd->bind(4, group.lastSequence);
        return upd->exec().has_value() && db.changes() == group.count;
    }

    bool insert(const QString &extension, const muzaiten::native::Json &data)
    {
        namespace jsonqt = muzaiten::jsonqt;
        const QString session = jsonqt::qstr(data, "session");
        const qint64 eventSeq = jsonqt::int64Field(data, "event_seq", -1);
        if (session.isEmpty() || eventSeq < 0) return false;
        const QByteArray payload = jsonqt::toJsonBytes(data);
        {
            auto existing = db.prepare("SELECT payload FROM events WHERE extension_id=? AND session=? AND event_seq=?");
            if (!existing) return false;
            bindText(*existing, 1, extension);
            bindText(*existing, 2, session);
            existing->bind(3, eventSeq);
            auto row = existing->step();
            if (!row) return false;
            if (*row) return fromBlob(existing->columnBlobView(0)) == payload;
        }
        const QString connectionId = jsonqt::qstr(data, "connection");
        const qint64 connectionGeneration = jsonqt::int64Field(data, "generation", 0);
        QString occurrenceId = jsonqt::qstr(data, "occurrence");
        if (occurrenceId.isEmpty()) occurrenceId = jsonqt::qstr(data, "occurrence_id");
        const QString leaseId = jsonqt::qstr(data, "lease");
        const QString listenId = jsonqt::qstr(data, "listen_id");
        {
            auto ins = db.prepare(
                "INSERT INTO events(extension_id,session,event_seq,payload,created_ms,"
                "connection_id,connection_generation,occurrence_id,lease_id,listen_id)"
                " VALUES(?,?,?,?,?,?,?,?,?,?)");
            if (!ins) return false;
            bindText(*ins, 1, extension);
            bindText(*ins, 2, session);
            ins->bind(3, eventSeq);
            ins->bindBlob(4, toSpan(payload));
            ins->bind(5, jsonqt::int64Field(data, "at_ms", 0));
            bindOptionalText(*ins, 6, connectionId);
            if (connectionGeneration > 0) ins->bind(7, connectionGeneration); else ins->bindNull(7);
            bindOptionalText(*ins, 8, occurrenceId);
            bindOptionalText(*ins, 9, leaseId);
            bindOptionalText(*ins, 10, listenId);
            if (!ins->exec()) return false;
        }
        {
            auto upsert = db.prepare(
                "INSERT INTO sessions(extension_id,session,event_seq,payload,ended,"
                "connection_id,connection_generation,occurrence_id,lease_id,listen_id)"
                " VALUES(?,?,?,?,?,?,?,?,?,?) ON CONFLICT(extension_id,session) DO UPDATE SET"
                " event_seq=excluded.event_seq,payload=excluded.payload,ended=excluded.ended,"
                " connection_id=coalesce(excluded.connection_id,sessions.connection_id),"
                " connection_generation=coalesce(excluded.connection_generation,sessions.connection_generation),"
                " occurrence_id=coalesce(excluded.occurrence_id,sessions.occurrence_id),"
                " lease_id=coalesce(excluded.lease_id,sessions.lease_id),"
                " listen_id=coalesce(excluded.listen_id,sessions.listen_id)"
                " WHERE excluded.event_seq>sessions.event_seq AND sessions.ended=0");
            if (!upsert) return false;
            bindText(*upsert, 1, extension);
            bindText(*upsert, 2, session);
            upsert->bind(3, eventSeq);
            upsert->bindBlob(4, toSpan(payload));
            upsert->bind(5, muzaiten::native::getString(data, "kind") == "ended" ? 1 : 0);
            bindOptionalText(*upsert, 6, connectionId);
            if (connectionGeneration > 0) upsert->bind(7, connectionGeneration); else upsert->bindNull(7);
            bindOptionalText(*upsert, 8, occurrenceId);
            bindOptionalText(*upsert, 9, leaseId);
            bindOptionalText(*upsert, 10, listenId);
            return upsert->exec().has_value();
        }
    }

    bool correlateListen(const ExtensionSessionListen &entry)
    {
        lastError.clear();
        if (entry.extension.isEmpty() || entry.session.isEmpty() || entry.listenId.isEmpty()) return false;
        {
            auto existing = db.prepare(
                "SELECT extension_id,session,listen_id,recording_id,occurrence_id,connection_id"
                " FROM session_listens WHERE (extension_id=? AND session=?) OR listen_id=?");
            if (!existing) return false;
            bindText(*existing, 1, entry.extension);
            bindText(*existing, 2, entry.session);
            bindText(*existing, 3, entry.listenId);
            auto row = existing->step();
            if (!row) return false;
            if (*row) {
                if (fromUtf8(existing->columnTextView(0)) == entry.extension
                    && fromUtf8(existing->columnTextView(1)) == entry.session
                    && fromUtf8(existing->columnTextView(2)) == entry.listenId
                    && fromUtf8(existing->columnTextView(3)) == entry.recordingId
                    && fromUtf8(existing->columnTextView(4)) == entry.occurrenceId
                    && fromUtf8(existing->columnTextView(5)) == entry.connectionId) return true;
                lastError = QStringLiteral("listen_correlation_conflict");
                return false;
            }
        }
        {
            auto ins = db.prepare(
                "INSERT INTO session_listens(extension_id,session,listen_id,recording_id,occurrence_id,connection_id,created_ms)"
                " VALUES(?,?,?,?,?,?,?)");
            if (!ins) return false;
            bindText(*ins, 1, entry.extension);
            bindText(*ins, 2, entry.session);
            bindText(*ins, 3, entry.listenId);
            bindOptionalText(*ins, 4, entry.recordingId);
            bindOptionalText(*ins, 5, entry.occurrenceId);
            bindOptionalText(*ins, 6, entry.connectionId);
            ins->bind(7, entry.createdMs > 0 ? entry.createdMs : currentWallMs());
            if (!ins->exec()) return false;
        }
        {
            auto upd = db.prepare(
                "UPDATE sessions SET listen_id=? WHERE extension_id=? AND session=? AND listen_id IS NULL");
            if (!upd) return false;
            bindText(*upd, 1, entry.listenId);
            bindText(*upd, 2, entry.extension);
            bindText(*upd, 3, entry.session);
            return upd->exec().has_value();
        }
    }

    static ExtensionStoredConnection stored(const SqliteStmt &stmt)
    {
        ExtensionStoredConnection row;
        row.extension = fromUtf8(stmt.columnTextView(0));
        row.fingerprint = fromBlob(stmt.columnBlobView(1));
        row.status.ref = {fromUtf8(stmt.columnTextView(2)), stmt.columnInt64(3)};
        const int retired = stmt.columnInt(4);
        row.status.retired = retired != 0;
        row.removed = retired == 2;
        if (!stmt.columnIsNull(5)) row.status.work.pending = stmt.columnInt(5);
        if (!stmt.columnIsNull(6)) row.status.work.unknown = stmt.columnInt(6);
        row.status.work.nextWakeMs = stmt.columnInt64(7);
        row.accountHash = fromBlob(stmt.columnBlobView(8));
        row.legacyCredentials = stmt.columnInt(9) != 0;
        row.credentialFingerprint = fromBlob(stmt.columnBlobView(10));
        if (const auto parsedSlots = muzaiten::jsonqt::parseJsonArray(fromBlob(stmt.columnBlobView(11)))) {
            for (const auto &slot : *parsedSlots)
                row.legacySlotNames.append(muzaiten::jsonqt::qstrVal(slot));
        }
        return row;
    }

    bool loadConnections(const QString &extension, QVector<ExtensionStoredConnection> &result)
    {
        QHash<QString, qsizetype> byId;
        {
            std::string sql =
                "SELECT extension_id,fingerprint,id,generation,retired,pending,unknown,wake_ms,"
                "account_hash,legacy_credentials,COALESCE(credential_fingerprint,fingerprint),legacy_slot_names"
                " FROM connections";
            if (!extension.isEmpty()) sql += " WHERE extension_id=?";
            auto query = db.prepare(sql);
            if (!query) return false;
            if (!extension.isEmpty()) bindText(*query, 1, extension);
            while (true) {
                auto row = query->step();
                if (!row) return false;
                if (!*row) break;
                auto conn = stored(*query);
                byId.insert(conn.status.ref.id, result.size());
                result.append(std::move(conn));
            }
        }
        {
            std::string select = "SELECT s.connection_id,s.fingerprint,s.slot,s.backend FROM connection_credentials s";
            if (!extension.isEmpty()) select += " JOIN connections c ON c.id=s.connection_id WHERE c.extension_id=?";
            auto query = db.prepare(select);
            if (!query) return false;
            if (!extension.isEmpty()) bindText(*query, 1, extension);
            while (true) {
                auto row = query->step();
                if (!row) return false;
                if (!*row) break;
                const auto found = byId.constFind(fromUtf8(query->columnTextView(0)));
                const int backend = query->columnInt(3);
                if (found == byId.cend() || backend < 0 || backend > static_cast<int>(ExtensionSecretBackend::Passphrase))
                    return false;
                result[*found].credentials.append({fromBlob(query->columnBlobView(1)),
                                                   fromUtf8(query->columnTextView(2)),
                                                   static_cast<ExtensionSecretBackend>(backend)});
            }
        }
        return true;
    }

    QString openConnection(const ExtensionConnectionOperation &op, QVector<ExtensionStoredConnection> &result)
    {
        ExtensionConnectionRef current;
        bool reopen = false;
        {
            auto query = db.prepare(
                "SELECT id,generation,fingerprint,account_hash FROM connections WHERE extension_id=? AND retired=0");
            if (!query) return QStringLiteral("storage_unavailable");
            bindText(*query, 1, op.extension);
            auto row = query->step();
            if (!row) return QStringLiteral("storage_unavailable");
            if (*row) {
                current = {fromUtf8(query->columnTextView(0)), query->columnInt64(1)};
                if (fromBlob(query->columnBlobView(2)) != op.fingerprint) return QStringLiteral("stale_connection");
                reopen = fromBlob(query->columnBlobView(3)) == op.accountHash;
                if (!reopen && op.ref != current) return QStringLiteral("stale_connection");
                if (reopen && current.generation >= extensionSafeInteger) return QStringLiteral("connection_unavailable");
            }
        }
        if (op.reopenOnly && (!reopen || *op.reopenOnly != current)) return QStringLiteral("stale_connection");
        if (current.id.isEmpty() && !op.allowAfterRemoval) {
            auto query = db.prepare("SELECT 1 FROM connections WHERE extension_id=? AND retired=2 LIMIT 1");
            if (!query) return QStringLiteral("storage_unavailable");
            bindText(*query, 1, op.extension);
            auto row = query->step();
            if (!row) return QStringLiteral("storage_unavailable");
            if (*row) return QStringLiteral("connection_removed");
        }
        if (reopen) {
            auto upd = db.prepare("UPDATE connections SET generation=generation+1 WHERE id=?");
            if (!upd) return QStringLiteral("storage_unavailable");
            bindText(*upd, 1, current.id);
            if (!upd->exec()) return QStringLiteral("storage_unavailable");
        } else if (!current.id.isEmpty()) {
            auto upd = db.prepare("UPDATE connections SET retired=1,wake_ms=NULL WHERE id=?");
            if (!upd) return QStringLiteral("storage_unavailable");
            bindText(*upd, 1, current.id);
            if (!upd->exec()) return QStringLiteral("storage_unavailable");
        }
        if (!reopen) {
            auto ins = db.prepare(
                "INSERT INTO connections(extension_id,fingerprint,id,generation,account_hash,legacy_credentials) VALUES(?,?,?,1,?,0)");
            if (!ins) return QStringLiteral("storage_unavailable");
            bindText(*ins, 1, op.extension);
            ins->bindBlob(2, toSpan(op.fingerprint));
            bindText(*ins, 3, QString::fromStdString(muzaiten::native::randomHex(16)));
            ins->bindBlob(4, toSpan(op.accountHash));
            if (!ins->exec()) return QStringLiteral("storage_unavailable");
        }
        return loadConnections(op.extension, result) ? QString() : QStringLiteral("storage_unavailable");
    }

    QString updateConnection(const ExtensionConnectionOperation &op, QVector<ExtensionStoredConnection> &result)
    {
        using Kind = ExtensionConnectionOperation::Kind;
        constexpr std::string_view scope = " WHERE extension_id=? AND fingerprint=? AND id=? AND generation=? AND retired=0";
        std::string sql;
        if (op.kind == Kind::Remove) {
            sql = std::string("UPDATE connections SET retired=2,wake_ms=NULL").append(scope);
        } else if (op.kind == Kind::ConsumeWake) {
            sql = std::string("UPDATE connections SET wake_ms=NULL").append(scope).append(" AND wake_ms=?");
        } else if (op.kind == Kind::MigrateFingerprint) {
            if (op.newFingerprint.isEmpty() || op.ref.generation >= extensionSafeInteger)
                return QStringLiteral("connection_unavailable");
            sql = std::string("UPDATE connections SET credential_fingerprint=COALESCE(credential_fingerprint,fingerprint),fingerprint=?,generation=generation+1").append(scope);
        } else {
            sql = std::string("UPDATE connections SET pending=?,unknown=?,wake_ms=?").append(scope);
        }
        auto stmt = db.prepare(sql);
        if (!stmt) return QStringLiteral("storage_unavailable");
        int idx = 1;
        if (op.kind == Kind::MigrateFingerprint) {
            stmt->bindBlob(idx++, toSpan(op.newFingerprint));
        } else if (op.kind != Kind::Remove && op.kind != Kind::ConsumeWake) {
            if (op.work.pending) stmt->bind(idx++, *op.work.pending); else stmt->bindNull(idx++);
            if (op.work.unknown) stmt->bind(idx++, *op.work.unknown); else stmt->bindNull(idx++);
            if (op.work.nextWakeMs > 0) stmt->bind(idx++, op.work.nextWakeMs); else stmt->bindNull(idx++);
        }
        bindText(*stmt, idx++, op.extension);
        stmt->bindBlob(idx++, toSpan(op.fingerprint));
        bindText(*stmt, idx++, op.ref.id);
        stmt->bind(idx++, op.ref.generation);
        if (op.kind == Kind::ConsumeWake) stmt->bind(idx++, op.work.nextWakeMs);
        if (!stmt->exec()) return QStringLiteral("storage_unavailable");
        if (db.changes() != 1) return QStringLiteral("stale_connection");
        return loadConnections(op.extension, result) ? QString() : QStringLiteral("storage_unavailable");
    }

    QString credentials(const ExtensionConnectionOperation &op, QVector<ExtensionStoredConnection> &result)
    {
        using Kind = ExtensionConnectionOperation::Kind;
        bool retired = false;
        bool legacy = false;
        muzaiten::native::Json knownNames = muzaiten::native::Json::array();
        {
            auto query = db.prepare(
                "SELECT retired,legacy_credentials,legacy_slot_names FROM connections WHERE extension_id=? AND id=? AND fingerprint=? AND generation=?");
            if (!query) return QStringLiteral("storage_unavailable");
            bindText(*query, 1, op.extension);
            bindText(*query, 2, op.ref.id);
            query->bindBlob(3, toSpan(op.fingerprint));
            query->bind(4, op.ref.generation);
            auto row = query->step();
            if (!row) return QStringLiteral("storage_unavailable");
            if (!*row) return QStringLiteral("stale_connection");
            retired = query->columnInt(0) != 0;
            legacy = query->columnInt(1) != 0;
            if (const auto parsed = muzaiten::jsonqt::parseJsonArray(fromBlob(query->columnBlobView(2)))) {
                knownNames = *parsed;
            }
        }
        const bool forget = op.kind == Kind::ForgetCredential;
        if ((forget && !retired) || (op.kind == Kind::RegisterCredentials && retired))
            return QStringLiteral("stale_connection");
        if (op.kind != Kind::IndexLegacyCredentials || legacy) {
            auto stmt = db.prepare(forget
                ? "DELETE FROM connection_credentials WHERE connection_id=? AND fingerprint=? AND slot=? AND backend=?"
                : "INSERT OR IGNORE INTO connection_credentials(connection_id,fingerprint,slot,backend) VALUES(?,?,?,?)");
            if (!stmt) return QStringLiteral("storage_unavailable");
            for (const auto &slot : op.credentials) {
                stmt->resetAndClear();
                bindText(*stmt, 1, op.ref.id);
                stmt->bindBlob(2, toSpan(slot.fingerprint));
                bindText(*stmt, 3, slot.name);
                stmt->bind(4, static_cast<int>(slot.backend));
                if (!stmt->exec()) return QStringLiteral("storage_unavailable");
            }
            if (op.kind == Kind::IndexLegacyCredentials) {
                for (const auto &slot : op.credentials) {
                    const std::string name = muzaiten::jsonqt::jstr(slot.name);
                    if (std::ranges::find(knownNames, muzaiten::native::Json(name)) == knownNames.end())
                        knownNames.push_back(name);
                }
                auto upd = db.prepare("UPDATE connections SET legacy_credentials=?,legacy_slot_names=? WHERE id=?");
                if (!upd) return QStringLiteral("storage_unavailable");
                upd->bind(1, !op.completeLegacyIndex ? 1 : 0);
                const std::string json = muzaiten::native::dumpJson(knownNames);
                upd->bind(2, std::string_view(json));
                bindText(*upd, 3, op.ref.id);
                if (!upd->exec()) return QStringLiteral("storage_unavailable");
            }
        }
        return loadConnections(op.extension, result) ? QString() : QStringLiteral("storage_unavailable");
    }

    QString connections(const ExtensionConnectionOperation &op, QVector<ExtensionStoredConnection> &result)
    {
        using Kind = ExtensionConnectionOperation::Kind;
        if (!ready) return QStringLiteral("storage_unavailable");
        if (op.kind == Kind::Load)
            return loadConnections({}, result) ? QString() : QStringLiteral("storage_unavailable");
        if (op.stillRequested && !op.stillRequested()) return QStringLiteral("canceled");
        auto tx = SqliteTransaction::begin(db, SqliteTransaction::Mode::Deferred);
        if (!tx) return QStringLiteral("storage_unavailable");
        QString code;
        switch (op.kind) {
        case Kind::Open: code = openConnection(op, result); break;
        case Kind::RegisterCredentials:
        case Kind::IndexLegacyCredentials:
        case Kind::ForgetCredential: code = credentials(op, result); break;
        default: code = updateConnection(op, result); break;
        }
        if (code.isEmpty() && op.stillRequested && !op.stillRequested()) code = QStringLiteral("canceled");
        if (code.isEmpty() && tx->commit()) return {};
        result.clear();
        return code.isEmpty() ? QStringLiteral("storage_unavailable") : code;
    }
};

ExtensionOutbox::ExtensionOutbox(QString path, muzaiten::native::EventLoop *ownerLoop)
    : m_ownerLoop(ownerLoop != nullptr ? ownerLoop : &muzaiten::native::EventLoop::requireCurrent()),
      m_worker(std::make_unique<Worker>(std::move(path)))
{
    m_workerThread = std::jthread([this]() {
        ::pthread_setname_np(::pthread_self(), "extension-outbox");
        m_workerLoop.run();
        m_worker->close();
        QVector<std::function<void()>> callbacks;
        {
            std::scoped_lock lock(m_stopMutex);
            m_stopped = true;
            callbacks = std::exchange(m_stopCallbacks, {});
        }
        if (!callbacks.empty() && m_alive.token().alive()) {
            muzaiten::native::postGuarded(*m_ownerLoop, m_alive.token(),
                                          [this, callbacks = std::move(callbacks)]() mutable {
                if (m_workerThread.joinable() && std::this_thread::get_id() != m_workerThread.get_id()) {
                    m_workerThread.join();
                }
                for (auto &callback : callbacks) {
                    if (callback) callback();
                }
            });
        }
    });
}

ExtensionOutbox::~ExtensionOutbox()
{
    m_alive.invalidate();
    bool needQuit = false;
    {
        std::scoped_lock lock(m_stopMutex);
        if (!m_closed) {
            m_closed = true;
            needQuit = !m_stopped;
        }
    }
    if (needQuit) {
        auto *worker = m_worker.get();
        auto *loop = &m_workerLoop;
        m_workerLoop.post([worker, loop]() {
            worker->close();
            loop->quit();
        });
    }
    if (m_workerThread.joinable() && std::this_thread::get_id() != m_workerThread.get_id()) {
        m_workerThread.join();
    }
    m_worker.reset();
}

void ExtensionOutbox::setMigrationTestHook(MigrationHook hook)
{
    {
        std::scoped_lock lock(m_stopMutex);
        if (m_closed) return;
    }
    auto *worker = m_worker.get();
    m_workerLoop.post([worker, hook = std::move(hook)]() mutable {
        worker->migrationHook = std::move(hook);
    });
}

void ExtensionOutbox::initialize(Completion done)
{
    auto *ownerLoop = m_ownerLoop;
    const auto alive = m_alive.token();
    {
        std::scoped_lock lock(m_stopMutex);
        if (m_closed) { complete(*ownerLoop, alive, std::move(done), false, storeError(false)); return; }
    }
    auto *worker = m_worker.get();
    m_workerLoop.post([worker, ownerLoop, alive, done = std::move(done)]() mutable {
        const bool ok = worker->initialize();
        const QString err = ok ? QString() : (worker->lastError.isEmpty() ? storeError(false) : worker->lastError);
        if (alive.alive()) complete(*ownerLoop, alive, std::move(done), ok, err);
    });
}

void ExtensionOutbox::append(QString extension, muzaiten::native::Json data, Completion done)
{
    auto *ownerLoop = m_ownerLoop;
    const auto alive = m_alive.token();
    {
        std::scoped_lock lock(m_stopMutex);
        if (m_closed) { complete(*ownerLoop, alive, std::move(done), false, storeError(false)); return; }
    }
    auto *worker = m_worker.get();
    m_workerLoop.post([worker, ownerLoop, alive, extension = std::move(extension), data = std::move(data), done = std::move(done)]() mutable {
        bool ok = false;
        if (worker->ready) {
            if (auto tx = SqliteTransaction::begin(worker->db, SqliteTransaction::Mode::Deferred)) {
                ok = worker->insert(extension, data) && tx->commit().has_value();
            }
        }
        if (alive.alive()) complete(*ownerLoop, alive, std::move(done), ok, storeError(ok));
    });
}

void ExtensionOutbox::pending(QString extension, qint64 after, int limit, std::function<void(QVector<ExtensionOutboxEvent>, QString)> done)
{
    pendingForConnection(std::move(extension), {}, true, after, limit, std::move(done));
}

void ExtensionOutbox::pendingForConnection(QString extension, QString connectionId, bool allowLegacy, qint64 after, int limit,
                                           std::function<void(QVector<ExtensionOutboxEvent>, QString)> done)
{
    auto *ownerLoop = m_ownerLoop;
    const auto alive = m_alive.token();
    {
        std::scoped_lock lock(m_stopMutex);
        if (m_closed) { complete(*ownerLoop, alive, std::move(done), QVector<ExtensionOutboxEvent>{}, storeError(false)); return; }
    }
    auto *worker = m_worker.get();
    m_workerLoop.post([worker, ownerLoop, alive, extension = std::move(extension), connectionId = std::move(connectionId),
                       allowLegacy, after, limit, done = std::move(done)]() mutable {
        QVector<ExtensionOutboxEvent> events;
        bool ok = worker->ready;
        if (ok) {
            const int clampedLimit = std::clamp(limit, 1, 256);
            std::string sql =
                "SELECT seq,payload,connection_id,connection_generation,occurrence_id,lease_id,listen_id"
                " FROM events WHERE extension_id=? AND acked_ms IS NULL AND discarded_ms IS NULL AND seq>?";
            if (connectionId.isEmpty()) {
                if (!allowLegacy) sql += " AND connection_id IS NULL";
                sql += " ORDER BY seq LIMIT ?";
            } else if (allowLegacy) {
                sql += " AND (connection_id=? OR connection_id IS NULL) ORDER BY seq LIMIT ?";
            } else {
                sql += " AND connection_id=? ORDER BY seq LIMIT ?";
            }
            auto query = worker->db.prepare(sql);
            if (!query) {
                ok = false;
            } else {
                int idx = 1;
                bindText(*query, idx++, extension);
                query->bind(idx++, after);
                if (!connectionId.isEmpty()) bindText(*query, idx++, connectionId);
                query->bind(idx++, clampedLimit);
                while (ok) {
                    auto row = query->step();
                    if (!row) { ok = false; events.clear(); break; }
                    if (!*row) break;
                    const auto parsed = muzaiten::jsonqt::parseJsonObject(fromBlob(query->columnBlobView(1)));
                    if (!parsed) { ok = false; events.clear(); break; }
                    events.append({query->columnInt64(0), std::move(*parsed),
                                   fromUtf8(query->columnTextView(2)), query->columnInt64(3),
                                   fromUtf8(query->columnTextView(4)), fromUtf8(query->columnTextView(5)),
                                   fromUtf8(query->columnTextView(6))});
                }
            }
        }
        if (alive.alive()) complete(*ownerLoop, alive, std::move(done), std::move(events), storeError(ok));
    });
}

void ExtensionOutbox::correlateListen(ExtensionSessionListen correlation, Completion done)
{
    auto *ownerLoop = m_ownerLoop;
    const auto alive = m_alive.token();
    {
        std::scoped_lock lock(m_stopMutex);
        if (m_closed) { complete(*ownerLoop, alive, std::move(done), false, storeError(false)); return; }
    }
    auto *worker = m_worker.get();
    m_workerLoop.post([worker, ownerLoop, alive, correlation = std::move(correlation), done = std::move(done)]() mutable {
        worker->lastError.clear();
        bool ok = false;
        if (worker->ready) {
            if (auto tx = SqliteTransaction::begin(worker->db, SqliteTransaction::Mode::Deferred)) {
                ok = worker->correlateListen(correlation) && tx->commit().has_value();
            }
        }
        const QString err = ok ? QString() : (worker->lastError.isEmpty() ? storeError(false) : worker->lastError);
        if (alive.alive()) complete(*ownerLoop, alive, std::move(done), ok, err);
    });
}

void ExtensionOutbox::listenForSession(QString extension, QString session,
                                       std::function<void(std::optional<ExtensionSessionListen>, QString)> done)
{
    auto *ownerLoop = m_ownerLoop;
    const auto alive = m_alive.token();
    {
        std::scoped_lock lock(m_stopMutex);
        if (m_closed) { complete(*ownerLoop, alive, std::move(done), std::optional<ExtensionSessionListen>{}, storeError(false)); return; }
    }
    auto *worker = m_worker.get();
    m_workerLoop.post([worker, ownerLoop, alive, extension = std::move(extension), session = std::move(session), done = std::move(done)]() mutable {
        std::optional<ExtensionSessionListen> found;
        bool ok = worker->ready;
        if (ok) {
            auto query = worker->db.prepare(
                "SELECT listen_id,recording_id,occurrence_id,connection_id,created_ms"
                " FROM session_listens WHERE extension_id=? AND session=?");
            if (!query) {
                ok = false;
            } else {
                bindText(*query, 1, extension);
                bindText(*query, 2, session);
                auto row = query->step();
                if (!row) {
                    ok = false;
                } else if (*row) {
                    found = ExtensionSessionListen{extension, session,
                                                   fromUtf8(query->columnTextView(0)),
                                                   fromUtf8(query->columnTextView(1)),
                                                   fromUtf8(query->columnTextView(2)),
                                                   fromUtf8(query->columnTextView(3)),
                                                   query->columnInt64(4)};
                }
            }
        }
        if (alive.alive()) complete(*ownerLoop, alive, std::move(done), std::move(found), storeError(ok));
    });
}

void ExtensionOutbox::acknowledge(QString extension, QVector<qint64> delivered, Completion done)
{
    auto *ownerLoop = m_ownerLoop;
    const auto alive = m_alive.token();
    {
        std::scoped_lock lock(m_stopMutex);
        if (m_closed) { complete(*ownerLoop, alive, std::move(done), false, storeError(false)); return; }
    }
    auto *worker = m_worker.get();
    m_workerLoop.post([worker, ownerLoop, alive, extension = std::move(extension),
                       delivered = std::move(delivered), done = std::move(done)]() mutable {
        bool ok = false;
        if (worker->ready && !delivered.isEmpty() && delivered.size() <= 256) {
            if (auto tx = SqliteTransaction::begin(worker->db, SqliteTransaction::Mode::Deferred)) {
                auto query = worker->db.prepare(
                    "UPDATE events SET acked_ms=? WHERE extension_id=? AND seq=? AND acked_ms IS NULL AND discarded_ms IS NULL");
                if (query) {
                    ok = true;
                    const auto at = currentWallMs();
                    for (const auto seq : delivered) {
                        query->resetAndClear();
                        query->bind(1, at);
                        bindText(*query, 2, extension);
                        query->bind(3, seq);
                        if (!query->exec()) { ok = false; break; }
                    }
                    if (ok) ok = tx->commit().has_value();
                }
            }
        }
        if (alive.alive()) complete(*ownerLoop, alive, std::move(done), ok, storeError(ok));
    });
}

void ExtensionOutbox::backlogs(std::function<void(QVector<ExtensionBacklog>, QString)> done)
{
    auto *ownerLoop = m_ownerLoop;
    const auto alive = m_alive.token();
    {
        std::scoped_lock lock(m_stopMutex);
        if (m_closed) { complete(*ownerLoop, alive, std::move(done), QVector<ExtensionBacklog>{}, storeError(false)); return; }
    }
    auto *worker = m_worker.get();
    m_workerLoop.post([worker, ownerLoop, alive, done = std::move(done)]() mutable {
        QVector<ExtensionBacklog> values;
        const bool ok = worker->ready && worker->backlogs(values);
        if (alive.alive()) complete(*ownerLoop, alive, std::move(done), std::move(values), storeError(ok));
    });
}

void ExtensionOutbox::manageReports(ExtensionReportGroup group, ExtensionConnectionRef current, qsizetype connections,
                                    ExtensionReportAction action, Completion done)
{
    auto *ownerLoop = m_ownerLoop;
    const auto alive = m_alive.token();
    {
        std::scoped_lock lock(m_stopMutex);
        if (m_closed) { complete(*ownerLoop, alive, std::move(done), false, storeError(false)); return; }
    }
    auto *worker = m_worker.get();
    m_workerLoop.post([worker, ownerLoop, alive, group = std::move(group), current = std::move(current),
                       connections, action, done = std::move(done)]() mutable {
        bool ok = false;
        if (worker->ready) {
            if (auto tx = SqliteTransaction::begin(worker->db, SqliteTransaction::Mode::Deferred)) {
                ok = worker->manageReports(group, current, connections, action) && tx->commit().has_value();
            }
        }
        if (alive.alive()) complete(*ownerLoop, alive, std::move(done), ok, ok ? QString() :
            QStringLiteral("Reports changed or storage is unavailable. Review the reports again."));
    });
}

void ExtensionOutbox::connections(ExtensionConnectionOperation operation,
                                  std::function<void(QVector<ExtensionStoredConnection>, QString)> done)
{
    auto *ownerLoop = m_ownerLoop;
    const auto alive = m_alive.token();
    {
        std::scoped_lock lock(m_stopMutex);
        if (m_closed) { complete(*ownerLoop, alive, std::move(done), QVector<ExtensionStoredConnection>{}, QStringLiteral("storage_unavailable")); return; }
    }
    auto *worker = m_worker.get();
    m_workerLoop.post([worker, ownerLoop, alive, operation = std::move(operation), done = std::move(done)]() mutable {
        QVector<ExtensionStoredConnection> rows;
        auto code = worker->connections(operation, rows);
        if (alive.alive()) complete(*ownerLoop, alive, std::move(done), std::move(rows), std::move(code));
    });
}

void ExtensionOutbox::shutdown(std::function<void()> done)
{
    bool alreadyStopped = false;
    bool firstClose = false;
    {
        std::scoped_lock lock(m_stopMutex);
        alreadyStopped = m_stopped;
        if (!alreadyStopped && done) m_stopCallbacks.push_back(std::move(done));
        if (!m_closed) {
            m_closed = true;
            firstClose = !m_stopped;
        }
    }
    if (alreadyStopped) {
        if (m_workerThread.joinable() && std::this_thread::get_id() != m_workerThread.get_id()) {
            m_workerThread.join();
        }
        if (done) done();
        return;
    }
    if (firstClose) {
        auto *worker = m_worker.get();
        auto *loop = &m_workerLoop;
        m_workerLoop.post([worker, loop]() {
            worker->close();
            loop->quit();
        });
    }
}

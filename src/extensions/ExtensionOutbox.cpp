#include "extensions/ExtensionOutbox.h"

#include "native/Crypto.h"
#include "native/EventLoop.h"
#include "native/Fs.h"
#include "native/Json.h"
#include "native/SqliteDb.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <pthread.h>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>

namespace {

using muzaiten::native::SqliteDb;
using muzaiten::native::SqliteOpenOptions;
using muzaiten::native::SqliteStmt;
using muzaiten::native::SqliteTransaction;

std::int64_t currentWallMs() noexcept
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

std::string fromBlob(std::span<const uint8_t> bytes)
{
    return std::string(reinterpret_cast<const char *>(bytes.data()), bytes.size());
}

std::span<const uint8_t> toSpan(const std::string &bytes)
{
    return {reinterpret_cast<const uint8_t *>(bytes.data()), bytes.size()};
}

bool bindText(SqliteStmt &stmt, int index, std::string_view value)
{
    return stmt.bind(index, value);
}

bool bindOptionalText(SqliteStmt &stmt, int index, std::string_view value)
{
    if (value.empty()) {
        return stmt.bindNull(index);
    }
    return bindText(stmt, index, value);
}

std::string storeError(bool ok)
{
    return ok ? std::string() : std::string("Extension report storage failed; reports have not been acknowledged");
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
    explicit Worker(std::string file) : path(std::move(file)) {}
    std::string path;
    std::string lastError;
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
        std::int64_t seq = 0;
        std::string extension, session;
        std::int64_t eventSeq = 0;
        std::string payload;
        bool operator==(const UnackedSnapshot &) const = default;
    };

    bool snapshotUnacked(std::vector<UnackedSnapshot> &out, std::int64_t &totalCount, bool verifyDecisions = false)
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
            out.push_back({stmt->columnInt64(0),
                           std::string(stmt->columnTextView(1)),
                           std::string(stmt->columnTextView(2)),
                           stmt->columnInt64(3),
                           fromBlob(stmt->columnBlobView(4))});
        }
        return true;
    }

    bool backfillSchema3()
    {
        struct EventMeta { std::int64_t seq; std::string conn; std::int64_t gen; std::string occ; std::string lease; std::string listen; };
        std::vector<EventMeta> eventRows;
        {
            auto readEvents = db.prepare(
                "SELECT seq,payload FROM events WHERE connection_id IS NULL AND occurrence_id IS NULL AND lease_id IS NULL AND listen_id IS NULL");
            if (!readEvents) return false;
            while (true) {
                auto row = readEvents->step();
                if (!row) return false;
                if (!*row) break;
                const auto blob = readEvents->columnBlobView(1);
                const auto parsed = muzaiten::native::parseJsonObject(
                    std::string_view(reinterpret_cast<const char *>(blob.data()), blob.size()));
                const muzaiten::native::Json obj = parsed ? *parsed : muzaiten::native::Json::object();
                const std::string conn = muzaiten::native::getString(obj, "connection");
                const std::int64_t gen = muzaiten::native::getInt64(obj, "generation", 0);
                std::string occ = muzaiten::native::getString(obj, "occurrence");
                if (occ.empty()) occ = muzaiten::native::getString(obj, "occurrence_id");
                const std::string lease = muzaiten::native::getString(obj, "lease");
                const std::string listen = muzaiten::native::getString(obj, "listen_id");
                if (!conn.empty() || gen > 0 || !occ.empty() || !lease.empty() || !listen.empty())
                    eventRows.push_back({readEvents->columnInt64(0), conn, gen, occ, lease, listen});
            }
        }
        if (!eventRows.empty()) {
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

        struct SessionMeta { std::string ext; std::string sess; std::string conn; std::int64_t gen; std::string occ; std::string lease; std::string listen; };
        std::vector<SessionMeta> sessionRows;
        {
            auto readSessions = db.prepare(
                "SELECT extension_id,session,payload FROM sessions WHERE connection_id IS NULL AND occurrence_id IS NULL AND lease_id IS NULL AND listen_id IS NULL");
            if (!readSessions) return false;
            while (true) {
                auto row = readSessions->step();
                if (!row) return false;
                if (!*row) break;
                const auto blob = readSessions->columnBlobView(2);
                const auto parsed = muzaiten::native::parseJsonObject(
                    std::string_view(reinterpret_cast<const char *>(blob.data()), blob.size()));
                const muzaiten::native::Json obj = parsed ? *parsed : muzaiten::native::Json::object();
                const std::string conn = muzaiten::native::getString(obj, "connection");
                const std::int64_t gen = muzaiten::native::getInt64(obj, "generation", 0);
                std::string occ = muzaiten::native::getString(obj, "occurrence");
                if (occ.empty()) occ = muzaiten::native::getString(obj, "occurrence_id");
                const std::string lease = muzaiten::native::getString(obj, "lease");
                const std::string listen = muzaiten::native::getString(obj, "listen_id");
                if (!conn.empty() || gen > 0 || !occ.empty() || !lease.empty() || !listen.empty())
                    sessionRows.push_back({std::string(readSessions->columnTextView(0)),
                                           std::string(readSessions->columnTextView(1)),
                                           conn, gen, occ, lease, listen});
            }
        }
        if (!sessionRows.empty()) {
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
        if (const auto parent = std::filesystem::path(path).parent_path(); !parent.empty() && !muzaiten::native::ensureDir(parent)) return false;
        close();

        SqliteOpenOptions opts;
        opts.readOnly = false;
        opts.createIfMissing = true;
        opts.walMode = false;
        opts.foreignKeys = false;
        opts.synchronousNormal = false;
        opts.busyTimeoutMs = 2000;
        auto opened = SqliteDb::open(std::filesystem::path(path), opts);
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

        std::vector<UnackedSnapshot> preUnacked;
        std::int64_t preTotal = 0;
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
                lastError = "Extension outbox migration failed";
                return false;
            }
            std::vector<UnackedSnapshot> postUnacked;
            std::int64_t postTotal = 0;
            if (!snapshotUnacked(postUnacked, postTotal, from < 5) || postTotal != preTotal || postUnacked != preUnacked) {
                lastError = "Extension outbox migration failed: unacknowledged rows were not preserved";
                return false;
            }
        }

        struct Recovered { std::string extension; muzaiten::native::Json data; };
        std::vector<Recovered> recovered;
        {
            auto sessions = db.prepare("SELECT extension_id,session,event_seq,payload FROM sessions WHERE ended=0");
            if (!sessions) return false;
            while (true) {
                auto row = sessions->step();
                if (!row) return false;
                if (!*row) break;
                const auto blob = sessions->columnBlobView(3);
                const auto parsed = muzaiten::native::parseJsonObject(
                    std::string_view(reinterpret_cast<const char *>(blob.data()), blob.size()));
                if (!parsed || parsed->empty()) return false;
                muzaiten::native::Json data = *parsed;
                data["event_seq"] = static_cast<std::int64_t>(sessions->columnInt64(2) + 1);
                data["kind"] = "ended";
                data["reason"] = "interrupted";
                data["recovered"] = true;
                data["at_ms"] = static_cast<int64_t>(currentWallMs());
                data.erase("error");
                data.erase("prospective");
                data.erase("user_initiated");
                data.erase("gapless_from");
                data.erase("from_ms");
                recovered.push_back({std::string(sessions->columnTextView(0)), std::move(data)});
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
        const std::int64_t cutoff = currentWallMs() - 7LL * 24 * 60 * 60 * 1000;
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

    bool backlogs(std::vector<ExtensionBacklog> &values, const std::string &extension = {})
    {
        std::string sql =
            "SELECT extension_id,connection_id,COUNT(*),MIN(created_ms),MAX(seq),"
            "SUM(hidden_ms IS NULL),MIN(CASE WHEN hidden_ms IS NULL THEN created_ms END)"
            " FROM events WHERE acked_ms IS NULL AND discarded_ms IS NULL";
        if (!extension.empty()) sql += " AND extension_id=?";
        sql += " GROUP BY extension_id,connection_id ORDER BY extension_id,connection_id";
        auto stmt = db.prepare(sql);
        if (!stmt) return false;
        if (!extension.empty()) bindText(*stmt, 1, extension);
        while (true) {
            auto row = stmt->step();
            if (!row) return false;
            if (!*row) break;
            ExtensionReportGroup group{std::string(stmt->columnTextView(0)),
                                       std::string(stmt->columnTextView(1)),
                                       stmt->columnInt64(2),
                                       stmt->columnInt64(3),
                                       stmt->columnInt64(4),
                                       stmt->columnInt64(5),
                                       stmt->columnInt64(6)};
            if (values.empty() || values.back().extension != group.extension)
                values.push_back({group.extension, 0, group.oldestMs, {}});
            auto &backlog = values.back();
            backlog.count += group.count;
            backlog.oldestMs = std::min(backlog.oldestMs, group.oldestMs);
            backlog.groups.push_back(std::move(group));
        }
        return true;
    }

    bool manageReports(const ExtensionReportGroup &group, const ExtensionConnectionRef &current,
                       std::size_t connections, ExtensionReportAction action)
    {
        // Event identities are immutable and seq is AUTOINCREMENT. An append changes
        // the high-water mark, an acknowledgement or discard changes the count.
        std::vector<ExtensionBacklog> values;
        if (group.extension.empty() || !backlogs(values, group.extension) || values.size() != 1
            || std::ranges::find(values.front().groups, group) == values.front().groups.end()) return false;

        ExtensionConnectionRef active;
        const bool accountScoped = connections != 0;
        std::int64_t remainingConnections = static_cast<std::int64_t>(connections);
        {
            auto query = db.prepare("SELECT id,generation,retired FROM connections WHERE extension_id=?");
            if (!query) return false;
            bindText(*query, 1, group.extension);
            while (true) {
                auto row = query->step();
                if (!row) return false;
                if (!*row) break;
                --remainingConnections;
                if (query->columnInt(2) == 0) {
                    active = {std::string(query->columnTextView(0)), query->columnInt64(1)};
                }
            }
        }
        if (remainingConnections != 0 || current != active) return false;
        if (action == ExtensionReportAction::ValidateRetry)
            return group.connection == active.id && (!active.id.empty() || !accountScoped);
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

    bool insert(const std::string &extension, const muzaiten::native::Json &data)
    {
        const std::string session = muzaiten::native::getString(data, "session");
        const std::int64_t eventSeq = muzaiten::native::getInt64(data, "event_seq", -1);
        if (session.empty() || eventSeq < 0) return false;
        const std::string payload = muzaiten::native::dumpJson(data);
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
        const std::string connectionId = muzaiten::native::getString(data, "connection");
        const std::int64_t connectionGeneration = muzaiten::native::getInt64(data, "generation", 0);
        std::string occurrenceId = muzaiten::native::getString(data, "occurrence");
        if (occurrenceId.empty()) occurrenceId = muzaiten::native::getString(data, "occurrence_id");
        const std::string leaseId = muzaiten::native::getString(data, "lease");
        const std::string listenId = muzaiten::native::getString(data, "listen_id");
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
            ins->bind(5, muzaiten::native::getInt64(data, "at_ms", 0));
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
        if (entry.extension.empty() || entry.session.empty() || entry.listenId.empty()) return false;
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
                if (existing->columnTextView(0) == entry.extension
                    && existing->columnTextView(1) == entry.session
                    && existing->columnTextView(2) == entry.listenId
                    && existing->columnTextView(3) == entry.recordingId
                    && existing->columnTextView(4) == entry.occurrenceId
                    && existing->columnTextView(5) == entry.connectionId) return true;
                lastError = "listen_correlation_conflict";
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
        row.extension = std::string(stmt.columnTextView(0));
        row.fingerprint = fromBlob(stmt.columnBlobView(1));
        row.status.ref = {std::string(stmt.columnTextView(2)), stmt.columnInt64(3)};
        const int retired = stmt.columnInt(4);
        row.status.retired = retired != 0;
        row.removed = retired == 2;
        if (!stmt.columnIsNull(5)) row.status.work.pending = stmt.columnInt(5);
        if (!stmt.columnIsNull(6)) row.status.work.unknown = stmt.columnInt(6);
        row.status.work.nextWakeMs = stmt.columnInt64(7);
        row.accountHash = fromBlob(stmt.columnBlobView(8));
        row.legacyCredentials = stmt.columnInt(9) != 0;
        row.credentialFingerprint = fromBlob(stmt.columnBlobView(10));
        const auto slotsBlob = stmt.columnBlobView(11);
        if (const auto parsedSlots = muzaiten::native::parseJsonArray(
                std::string_view(reinterpret_cast<const char *>(slotsBlob.data()), slotsBlob.size()))) {
            for (const auto &slot : *parsedSlots)
                row.legacySlotNames.push_back(muzaiten::native::getString(slot).value_or(std::string{}));
        }
        return row;
    }

    bool loadConnections(const std::string &extension, std::vector<ExtensionStoredConnection> &result)
    {
        std::unordered_map<std::string, std::size_t> byId;
        {
            std::string sql =
                "SELECT extension_id,fingerprint,id,generation,retired,pending,unknown,wake_ms,"
                "account_hash,legacy_credentials,COALESCE(credential_fingerprint,fingerprint),legacy_slot_names"
                " FROM connections";
            if (!extension.empty()) sql += " WHERE extension_id=?";
            auto query = db.prepare(sql);
            if (!query) return false;
            if (!extension.empty()) bindText(*query, 1, extension);
            while (true) {
                auto row = query->step();
                if (!row) return false;
                if (!*row) break;
                auto conn = stored(*query);
                byId.emplace(conn.status.ref.id, result.size());
                result.push_back(std::move(conn));
            }
        }
        {
            std::string select = "SELECT s.connection_id,s.fingerprint,s.slot,s.backend FROM connection_credentials s";
            if (!extension.empty()) select += " JOIN connections c ON c.id=s.connection_id WHERE c.extension_id=?";
            auto query = db.prepare(select);
            if (!query) return false;
            if (!extension.empty()) bindText(*query, 1, extension);
            while (true) {
                auto row = query->step();
                if (!row) return false;
                if (!*row) break;
                const auto found = byId.find(std::string(query->columnTextView(0)));
                const int backend = query->columnInt(3);
                if (found == byId.end() || backend < 0 || backend > static_cast<int>(ExtensionSecretBackend::Passphrase))
                    return false;
                result[found->second].credentials.push_back({fromBlob(query->columnBlobView(1)),
                                                             std::string(query->columnTextView(2)),
                                                             static_cast<ExtensionSecretBackend>(backend)});
            }
        }
        return true;
    }

    std::string openConnection(const ExtensionConnectionOperation &op, std::vector<ExtensionStoredConnection> &result)
    {
        ExtensionConnectionRef current;
        bool reopen = false;
        {
            auto query = db.prepare(
                "SELECT id,generation,fingerprint,account_hash FROM connections WHERE extension_id=? AND retired=0");
            if (!query) return "storage_unavailable";
            bindText(*query, 1, op.extension);
            auto row = query->step();
            if (!row) return "storage_unavailable";
            if (*row) {
                current = {std::string(query->columnTextView(0)), query->columnInt64(1)};
                if (fromBlob(query->columnBlobView(2)) != op.fingerprint) return "stale_connection";
                reopen = fromBlob(query->columnBlobView(3)) == op.accountHash;
                if (!reopen && op.ref != current) return "stale_connection";
                if (reopen && current.generation >= extensionSafeInteger) return "connection_unavailable";
            }
        }
        if (op.reopenOnly && (!reopen || *op.reopenOnly != current)) return "stale_connection";
        if (current.id.empty() && !op.allowAfterRemoval) {
            auto query = db.prepare("SELECT 1 FROM connections WHERE extension_id=? AND retired=2 LIMIT 1");
            if (!query) return "storage_unavailable";
            bindText(*query, 1, op.extension);
            auto row = query->step();
            if (!row) return "storage_unavailable";
            if (*row) return "connection_removed";
        }
        if (reopen) {
            auto upd = db.prepare("UPDATE connections SET generation=generation+1 WHERE id=?");
            if (!upd) return "storage_unavailable";
            bindText(*upd, 1, current.id);
            if (!upd->exec()) return "storage_unavailable";
        } else if (!current.id.empty()) {
            auto upd = db.prepare("UPDATE connections SET retired=1,wake_ms=NULL WHERE id=?");
            if (!upd) return "storage_unavailable";
            bindText(*upd, 1, current.id);
            if (!upd->exec()) return "storage_unavailable";
        }
        if (!reopen) {
            auto ins = db.prepare(
                "INSERT INTO connections(extension_id,fingerprint,id,generation,account_hash,legacy_credentials) VALUES(?,?,?,1,?,0)");
            if (!ins) return "storage_unavailable";
            bindText(*ins, 1, op.extension);
            ins->bindBlob(2, toSpan(op.fingerprint));
            bindText(*ins, 3, muzaiten::native::randomHex(16));
            ins->bindBlob(4, toSpan(op.accountHash));
            if (!ins->exec()) return "storage_unavailable";
        }
        return loadConnections(op.extension, result) ? std::string() : std::string("storage_unavailable");
    }

    std::string updateConnection(const ExtensionConnectionOperation &op, std::vector<ExtensionStoredConnection> &result)
    {
        using Kind = ExtensionConnectionOperation::Kind;
        constexpr std::string_view scope = " WHERE extension_id=? AND fingerprint=? AND id=? AND generation=? AND retired=0";
        std::string sql;
        if (op.kind == Kind::Remove) {
            sql = std::string("UPDATE connections SET retired=2,wake_ms=NULL").append(scope);
        } else if (op.kind == Kind::ConsumeWake) {
            sql = std::string("UPDATE connections SET wake_ms=NULL").append(scope).append(" AND wake_ms=?");
        } else if (op.kind == Kind::MigrateFingerprint) {
            if (op.newFingerprint.empty() || op.ref.generation >= extensionSafeInteger)
                return "connection_unavailable";
            sql = std::string("UPDATE connections SET credential_fingerprint=COALESCE(credential_fingerprint,fingerprint),fingerprint=?,generation=generation+1").append(scope);
        } else {
            sql = std::string("UPDATE connections SET pending=?,unknown=?,wake_ms=?").append(scope);
        }
        auto stmt = db.prepare(sql);
        if (!stmt) return "storage_unavailable";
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
        if (!stmt->exec()) return "storage_unavailable";
        if (db.changes() != 1) return "stale_connection";
        return loadConnections(op.extension, result) ? std::string() : std::string("storage_unavailable");
    }

    std::string credentials(const ExtensionConnectionOperation &op, std::vector<ExtensionStoredConnection> &result)
    {
        using Kind = ExtensionConnectionOperation::Kind;
        bool retired = false;
        bool legacy = false;
        muzaiten::native::Json knownNames = muzaiten::native::Json::array();
        {
            auto query = db.prepare(
                "SELECT retired,legacy_credentials,legacy_slot_names FROM connections WHERE extension_id=? AND id=? AND fingerprint=? AND generation=?");
            if (!query) return "storage_unavailable";
            bindText(*query, 1, op.extension);
            bindText(*query, 2, op.ref.id);
            query->bindBlob(3, toSpan(op.fingerprint));
            query->bind(4, op.ref.generation);
            auto row = query->step();
            if (!row) return "storage_unavailable";
            if (!*row) return "stale_connection";
            retired = query->columnInt(0) != 0;
            legacy = query->columnInt(1) != 0;
            const auto blob = query->columnBlobView(2);
            if (const auto parsed = muzaiten::native::parseJsonArray(
                    std::string_view(reinterpret_cast<const char *>(blob.data()), blob.size()))) {
                knownNames = *parsed;
            }
        }
        const bool forget = op.kind == Kind::ForgetCredential;
        if ((forget && !retired) || (op.kind == Kind::RegisterCredentials && retired))
            return "stale_connection";
        if (op.kind != Kind::IndexLegacyCredentials || legacy) {
            auto stmt = db.prepare(forget
                ? "DELETE FROM connection_credentials WHERE connection_id=? AND fingerprint=? AND slot=? AND backend=?"
                : "INSERT OR IGNORE INTO connection_credentials(connection_id,fingerprint,slot,backend) VALUES(?,?,?,?)");
            if (!stmt) return "storage_unavailable";
            for (const auto &slot : op.credentials) {
                stmt->resetAndClear();
                bindText(*stmt, 1, op.ref.id);
                stmt->bindBlob(2, toSpan(slot.fingerprint));
                bindText(*stmt, 3, slot.name);
                stmt->bind(4, static_cast<int>(slot.backend));
                if (!stmt->exec()) return "storage_unavailable";
            }
            if (op.kind == Kind::IndexLegacyCredentials) {
                for (const auto &slot : op.credentials) {
                    if (std::ranges::find(knownNames, muzaiten::native::Json(slot.name)) == knownNames.end())
                        knownNames.push_back(slot.name);
                }
                auto upd = db.prepare("UPDATE connections SET legacy_credentials=?,legacy_slot_names=? WHERE id=?");
                if (!upd) return "storage_unavailable";
                upd->bind(1, !op.completeLegacyIndex ? 1 : 0);
                const std::string json = muzaiten::native::dumpJson(knownNames);
                upd->bind(2, std::string_view(json));
                bindText(*upd, 3, op.ref.id);
                if (!upd->exec()) return "storage_unavailable";
            }
        }
        return loadConnections(op.extension, result) ? std::string() : std::string("storage_unavailable");
    }

    std::string connections(const ExtensionConnectionOperation &op, std::vector<ExtensionStoredConnection> &result)
    {
        using Kind = ExtensionConnectionOperation::Kind;
        if (!ready) return "storage_unavailable";
        if (op.kind == Kind::Load)
            return loadConnections({}, result) ? std::string() : std::string("storage_unavailable");
        if (op.stillRequested && !op.stillRequested()) return "canceled";
        auto tx = SqliteTransaction::begin(db, SqliteTransaction::Mode::Deferred);
        if (!tx) return "storage_unavailable";
        std::string code;
        switch (op.kind) {
        case Kind::Open: code = openConnection(op, result); break;
        case Kind::RegisterCredentials:
        case Kind::IndexLegacyCredentials:
        case Kind::ForgetCredential: code = credentials(op, result); break;
        default: code = updateConnection(op, result); break;
        }
        if (code.empty() && op.stillRequested && !op.stillRequested()) code = "canceled";
        if (code.empty() && tx->commit()) return {};
        result.clear();
        return code.empty() ? std::string("storage_unavailable") : code;
    }
};

ExtensionOutbox::ExtensionOutbox(std::string path, muzaiten::native::EventLoop *ownerLoop)
    : m_ownerLoop(ownerLoop != nullptr ? ownerLoop : &muzaiten::native::EventLoop::requireCurrent()),
      m_worker(std::make_unique<Worker>(std::move(path)))
{
    m_workerThread = std::jthread([this]() {
        ::pthread_setname_np(::pthread_self(), "extension-outbox");
        m_workerLoop.run();
        m_worker->close();
        std::vector<std::function<void()>> callbacks;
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
        const std::string err = ok ? std::string() : (worker->lastError.empty() ? storeError(false) : worker->lastError);
        if (alive.alive()) complete(*ownerLoop, alive, std::move(done), ok, err);
    });
}

void ExtensionOutbox::append(std::string extension, muzaiten::native::Json data, Completion done)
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

void ExtensionOutbox::pending(std::string extension, std::int64_t after, int limit,
                              std::function<void(std::vector<ExtensionOutboxEvent>, std::string)> done)
{
    pendingForConnection(std::move(extension), {}, true, after, limit, std::move(done));
}

void ExtensionOutbox::pendingForConnection(std::string extension, std::string connectionId, bool allowLegacy,
                                           std::int64_t after, int limit,
                                           std::function<void(std::vector<ExtensionOutboxEvent>, std::string)> done)
{
    auto *ownerLoop = m_ownerLoop;
    const auto alive = m_alive.token();
    {
        std::scoped_lock lock(m_stopMutex);
        if (m_closed) { complete(*ownerLoop, alive, std::move(done), std::vector<ExtensionOutboxEvent>{}, storeError(false)); return; }
    }
    auto *worker = m_worker.get();
    m_workerLoop.post([worker, ownerLoop, alive, extension = std::move(extension), connectionId = std::move(connectionId),
                       allowLegacy, after, limit, done = std::move(done)]() mutable {
        std::vector<ExtensionOutboxEvent> events;
        bool ok = worker->ready;
        if (ok) {
            const int clampedLimit = std::clamp(limit, 1, 256);
            std::string sql =
                "SELECT seq,payload,connection_id,connection_generation,occurrence_id,lease_id,listen_id"
                " FROM events WHERE extension_id=? AND acked_ms IS NULL AND discarded_ms IS NULL AND seq>?";
            if (connectionId.empty()) {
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
                if (!connectionId.empty()) bindText(*query, idx++, connectionId);
                query->bind(idx++, clampedLimit);
                while (ok) {
                    auto row = query->step();
                    if (!row) { ok = false; events.clear(); break; }
                    if (!*row) break;
                    const auto blob = query->columnBlobView(1);
                    const auto parsed = muzaiten::native::parseJsonObject(
                        std::string_view(reinterpret_cast<const char *>(blob.data()), blob.size()));
                    if (!parsed) { ok = false; events.clear(); break; }
                    events.push_back({query->columnInt64(0), std::move(*parsed),
                                      std::string(query->columnTextView(2)), query->columnInt64(3),
                                      std::string(query->columnTextView(4)), std::string(query->columnTextView(5)),
                                      std::string(query->columnTextView(6))});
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
        const std::string err = ok ? std::string() : (worker->lastError.empty() ? storeError(false) : worker->lastError);
        if (alive.alive()) complete(*ownerLoop, alive, std::move(done), ok, err);
    });
}

void ExtensionOutbox::listenForSession(std::string extension, std::string session,
                                       std::function<void(std::optional<ExtensionSessionListen>, std::string)> done)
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
                                                   std::string(query->columnTextView(0)),
                                                   std::string(query->columnTextView(1)),
                                                   std::string(query->columnTextView(2)),
                                                   std::string(query->columnTextView(3)),
                                                   query->columnInt64(4)};
                }
            }
        }
        if (alive.alive()) complete(*ownerLoop, alive, std::move(done), std::move(found), storeError(ok));
    });
}

void ExtensionOutbox::acknowledge(std::string extension, std::vector<std::int64_t> delivered, Completion done)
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
        if (worker->ready && !delivered.empty() && delivered.size() <= 256) {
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

void ExtensionOutbox::checkWritable(Completion done)
{
    auto *ownerLoop = m_ownerLoop;
    const auto alive = m_alive.token();
    {
        std::scoped_lock lock(m_stopMutex);
        if (m_closed) { complete(*ownerLoop, alive, std::move(done), false, storeError(false)); return; }
    }
    auto *worker = m_worker.get();
    m_workerLoop.post([worker, ownerLoop, alive, done = std::move(done)]() mutable {
        bool ok = false;
        if (worker->ready) {
            if (auto tx = SqliteTransaction::begin(worker->db, SqliteTransaction::Mode::Immediate)) {
                ok = worker->exec("PRAGMA user_version=" + std::to_string(currentSchemaVersion))
                    && tx->commit().has_value();
            }
        }
        if (alive.alive()) complete(*ownerLoop, alive, std::move(done), ok, storeError(ok));
    });
}

void ExtensionOutbox::backlogs(std::function<void(std::vector<ExtensionBacklog>, std::string)> done)
{
    auto *ownerLoop = m_ownerLoop;
    const auto alive = m_alive.token();
    {
        std::scoped_lock lock(m_stopMutex);
        if (m_closed) { complete(*ownerLoop, alive, std::move(done), std::vector<ExtensionBacklog>{}, storeError(false)); return; }
    }
    auto *worker = m_worker.get();
    m_workerLoop.post([worker, ownerLoop, alive, done = std::move(done)]() mutable {
        std::vector<ExtensionBacklog> values;
        const bool ok = worker->ready && worker->backlogs(values);
        if (alive.alive()) complete(*ownerLoop, alive, std::move(done), std::move(values), storeError(ok));
    });
}

void ExtensionOutbox::manageReports(ExtensionReportGroup group, ExtensionConnectionRef current, std::size_t connections,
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
        if (alive.alive()) complete(*ownerLoop, alive, std::move(done), ok, ok ? std::string() :
            std::string("Reports changed or storage is unavailable. Review the reports again."));
    });
}

void ExtensionOutbox::connections(ExtensionConnectionOperation operation,
                                  std::function<void(std::vector<ExtensionStoredConnection>, std::string)> done)
{
    auto *ownerLoop = m_ownerLoop;
    const auto alive = m_alive.token();
    {
        std::scoped_lock lock(m_stopMutex);
        if (m_closed) { complete(*ownerLoop, alive, std::move(done), std::vector<ExtensionStoredConnection>{}, std::string("storage_unavailable")); return; }
    }
    auto *worker = m_worker.get();
    m_workerLoop.post([worker, ownerLoop, alive, operation = std::move(operation), done = std::move(done)]() mutable {
        std::vector<ExtensionStoredConnection> rows;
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

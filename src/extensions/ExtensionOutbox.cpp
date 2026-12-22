#include "extensions/ExtensionOutbox.h"

#include <QDateTime>
#include <QDir>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonArray>
#include <QPointer>
#include <QSqlDatabase>
#include <QSqlError>
#include <QSqlQuery>
#include <QThread>
#include <QUuid>
#include <QVariant>
#include <algorithm>

class ExtensionOutbox::Worker final : public QObject {
public:
    explicit Worker(QString file) : path(std::move(file)) {}
    QString path, connection;
    QString lastError;
    QSqlDatabase db;
    ExtensionOutbox::MigrationHook migrationHook;
    bool ready = false;
    void close()
    {
        ready = false;
        if (!connection.isEmpty()) {
            db.close(); db = {};
            QSqlDatabase::removeDatabase(connection);
            connection.clear();
        }
    }
    ~Worker() override { close(); }
    bool exec(const QString &sql) { return QSqlQuery(db).exec(sql); }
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
        QSqlQuery countQuery(db);
        if (!countQuery.exec(QStringLiteral("SELECT COUNT(*) FROM events")) || !countQuery.next()) return false;
        totalCount = countQuery.value(0).toLongLong();
        countQuery.finish();
        QSqlQuery query(db);
        QString sql = QStringLiteral("SELECT seq,extension_id,session,event_seq,payload FROM events WHERE acked_ms IS NULL");
        if (verifyDecisions) sql += QStringLiteral(" AND hidden_ms IS NULL AND discarded_ms IS NULL");
        if (!query.exec(sql + QStringLiteral(" ORDER BY seq")))
            return false;
        while (query.next()) {
            out.append({query.value(0).toLongLong(), query.value(1).toString(), query.value(2).toString(),
                        query.value(3).toLongLong(), query.value(4).toByteArray()});
        }
        return !query.lastError().isValid();
    }
    bool backfillSchema3()
    {
        QSqlQuery readEvents(db);
        if (!readEvents.exec(QStringLiteral("SELECT seq,payload FROM events WHERE connection_id IS NULL AND occurrence_id IS NULL AND lease_id IS NULL AND listen_id IS NULL")))
            return false;
        struct EventMeta { qint64 seq; QString conn; qint64 gen; QString occ; QString lease; QString listen; };
        QVector<EventMeta> eventRows;
        while (readEvents.next()) {
            const auto obj = QJsonDocument::fromJson(readEvents.value(1).toByteArray()).object();
            const QString conn = obj.value(QStringLiteral("connection")).toString();
            const qint64 gen = obj.value(QStringLiteral("generation")).toInteger(0);
            QString occ = obj.value(QStringLiteral("occurrence")).toString();
            if (occ.isEmpty()) occ = obj.value(QStringLiteral("occurrence_id")).toString();
            const QString lease = obj.value(QStringLiteral("lease")).toString();
            const QString listen = obj.value(QStringLiteral("listen_id")).toString();
            if (!conn.isEmpty() || gen > 0 || !occ.isEmpty() || !lease.isEmpty() || !listen.isEmpty())
                eventRows.append({readEvents.value(0).toLongLong(), conn, gen, occ, lease, listen});
        }
        if (readEvents.lastError().isValid()) return false;
        readEvents.finish();
        for (const auto &row : eventRows) {
            QSqlQuery upd(db);
            upd.prepare(QStringLiteral("UPDATE events SET connection_id=?,connection_generation=?,occurrence_id=?,lease_id=?,listen_id=? WHERE seq=?"));
            upd.addBindValue(optionalText(row.conn));
            upd.addBindValue(row.gen > 0 ? QVariant(row.gen) : QVariant());
            upd.addBindValue(optionalText(row.occ));
            upd.addBindValue(optionalText(row.lease));
            upd.addBindValue(optionalText(row.listen));
            upd.addBindValue(row.seq);
            if (!upd.exec()) return false;
        }

        QSqlQuery readSessions(db);
        if (!readSessions.exec(QStringLiteral("SELECT extension_id,session,payload FROM sessions WHERE connection_id IS NULL AND occurrence_id IS NULL AND lease_id IS NULL AND listen_id IS NULL")))
            return false;
        struct SessionMeta { QString ext; QString sess; QString conn; qint64 gen; QString occ; QString lease; QString listen; };
        QVector<SessionMeta> sessionRows;
        while (readSessions.next()) {
            const auto obj = QJsonDocument::fromJson(readSessions.value(2).toByteArray()).object();
            const QString conn = obj.value(QStringLiteral("connection")).toString();
            const qint64 gen = obj.value(QStringLiteral("generation")).toInteger(0);
            QString occ = obj.value(QStringLiteral("occurrence")).toString();
            if (occ.isEmpty()) occ = obj.value(QStringLiteral("occurrence_id")).toString();
            const QString lease = obj.value(QStringLiteral("lease")).toString();
            const QString listen = obj.value(QStringLiteral("listen_id")).toString();
            if (!conn.isEmpty() || gen > 0 || !occ.isEmpty() || !lease.isEmpty() || !listen.isEmpty())
                sessionRows.append({readSessions.value(0).toString(), readSessions.value(1).toString(), conn, gen, occ, lease, listen});
        }
        if (readSessions.lastError().isValid()) return false;
        readSessions.finish();
        for (const auto &row : sessionRows) {
            QSqlQuery upd(db);
            upd.prepare(QStringLiteral("UPDATE sessions SET connection_id=?,connection_generation=?,occurrence_id=?,lease_id=?,listen_id=? WHERE extension_id=? AND session=?"));
            upd.addBindValue(optionalText(row.conn));
            upd.addBindValue(row.gen > 0 ? QVariant(row.gen) : QVariant());
            upd.addBindValue(optionalText(row.occ));
            upd.addBindValue(optionalText(row.lease));
            upd.addBindValue(optionalText(row.listen));
            upd.addBindValue(row.ext);
            upd.addBindValue(row.sess);
            if (!upd.exec()) return false;
        }
        return true;
    }
    bool initialize()
    {
        lastError.clear();
        if (ready) return true;
        if (!QDir().mkpath(QFileInfo(path).absolutePath())) return false;
        close();
        connection = QStringLiteral("extension-outbox-") + QUuid::createUuid().toString(QUuid::Id128);
        db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), connection);
        db.setDatabaseName(path);
        db.setConnectOptions(QStringLiteral("QSQLITE_BUSY_TIMEOUT=2000"));
        if (!db.open() || !exec(QStringLiteral("PRAGMA synchronous=FULL")) || !db.transaction()) return false;
        QSqlQuery version(db);
        if (!version.exec(QStringLiteral("PRAGMA user_version")) || !version.next()
            || version.value(0).toInt() < 0 || version.value(0).toInt() > ExtensionOutbox::currentSchemaVersion) {
            version.finish();
            db.rollback();
            return false;
        }
        const int from = version.value(0).toInt();
        version.finish();

        QVector<UnackedSnapshot> preUnacked;
        qint64 preTotal = 0;
        if (from > 0 && from < ExtensionOutbox::currentSchemaVersion && !snapshotUnacked(preUnacked, preTotal)) {
            db.rollback();
            return false;
        }

        const bool step1 = from != 0 || (
            exec(QStringLiteral("CREATE TABLE events (seq INTEGER PRIMARY KEY AUTOINCREMENT, extension_id TEXT NOT NULL, session TEXT NOT NULL, event_seq INTEGER NOT NULL, payload BLOB NOT NULL, created_ms INTEGER NOT NULL, acked_ms INTEGER, UNIQUE(extension_id,session,event_seq))"))
            && exec(QStringLiteral("CREATE INDEX events_pending ON events(extension_id,acked_ms,seq)"))
            && exec(QStringLiteral("CREATE TABLE sessions (extension_id TEXT NOT NULL, session TEXT NOT NULL, event_seq INTEGER NOT NULL, payload BLOB NOT NULL, ended INTEGER NOT NULL, PRIMARY KEY(extension_id,session))")));
        const bool step2 = step1 && (from >= 2 || (
            exec(QStringLiteral("CREATE TABLE connections (id TEXT PRIMARY KEY NOT NULL, extension_id TEXT NOT NULL,"
                                " fingerprint BLOB NOT NULL, account_hash BLOB NOT NULL, generation INTEGER NOT NULL,"
                                " retired INTEGER NOT NULL DEFAULT 0, pending INTEGER, unknown INTEGER, wake_ms INTEGER)"))
            && exec(QStringLiteral("CREATE UNIQUE INDEX connections_current ON connections(extension_id) WHERE retired=0"))));
        const bool step3 = step2 && (from >= 3 || (
            exec(QStringLiteral("ALTER TABLE events ADD COLUMN connection_id TEXT"))
            && exec(QStringLiteral("ALTER TABLE events ADD COLUMN connection_generation INTEGER"))
            && exec(QStringLiteral("ALTER TABLE events ADD COLUMN occurrence_id TEXT"))
            && exec(QStringLiteral("ALTER TABLE events ADD COLUMN lease_id TEXT"))
            && exec(QStringLiteral("ALTER TABLE events ADD COLUMN listen_id TEXT"))
            && exec(QStringLiteral("CREATE INDEX events_connection_pending ON events(extension_id,connection_id,acked_ms,seq)"))
            && exec(QStringLiteral("CREATE INDEX events_session_listen ON events(extension_id,session,listen_id)"))
            && exec(QStringLiteral("ALTER TABLE sessions ADD COLUMN connection_id TEXT"))
            && exec(QStringLiteral("ALTER TABLE sessions ADD COLUMN connection_generation INTEGER"))
            && exec(QStringLiteral("ALTER TABLE sessions ADD COLUMN occurrence_id TEXT"))
            && exec(QStringLiteral("ALTER TABLE sessions ADD COLUMN lease_id TEXT"))
            && exec(QStringLiteral("ALTER TABLE sessions ADD COLUMN listen_id TEXT"))
            && exec(QStringLiteral("CREATE TABLE session_listens (extension_id TEXT NOT NULL, session TEXT NOT NULL,"
                                   " listen_id TEXT NOT NULL, recording_id TEXT, occurrence_id TEXT, connection_id TEXT,"
                                   " created_ms INTEGER NOT NULL, PRIMARY KEY(extension_id,session), UNIQUE(listen_id))"))
            && (from == 0 || backfillSchema3())
            && exec(QStringLiteral("PRAGMA user_version=3"))));
        const bool step4 = step3 && (from >= 4 || (
            exec(QStringLiteral("ALTER TABLE connections ADD COLUMN legacy_credentials INTEGER NOT NULL DEFAULT 1"))
            && exec(QStringLiteral("ALTER TABLE connections ADD COLUMN credential_fingerprint BLOB"))
            && exec(QStringLiteral("ALTER TABLE connections ADD COLUMN legacy_slot_names TEXT"))
            && exec(QStringLiteral("CREATE TABLE connection_credentials (connection_id TEXT NOT NULL, fingerprint BLOB NOT NULL,"
                                   " slot TEXT NOT NULL, backend INTEGER NOT NULL, PRIMARY KEY(connection_id,fingerprint,slot,backend))"))
            && exec(QStringLiteral("PRAGMA user_version=4"))));
        const bool step5 = step4 && (from >= 5 || (
            exec(QStringLiteral("ALTER TABLE events ADD COLUMN hidden_ms INTEGER"))
            && exec(QStringLiteral("ALTER TABLE events ADD COLUMN discarded_ms INTEGER"))
            && exec(QStringLiteral("PRAGMA user_version=5"))));
        if (!step5) { db.rollback(); return false; }

        if (from > 0 && from < ExtensionOutbox::currentSchemaVersion) {
            if (migrationHook && !migrationHook(db)) {
                lastError = QStringLiteral("Extension outbox migration failed");
                db.rollback();
                return false;
            }
            QVector<UnackedSnapshot> postUnacked;
            qint64 postTotal = 0;
            if (!snapshotUnacked(postUnacked, postTotal, from < 5) || postTotal != preTotal || postUnacked != preUnacked) {
                lastError = QStringLiteral("Extension outbox migration failed: unacknowledged rows were not preserved");
                db.rollback();
                return false;
            }
        }

        QSqlQuery sessions(db);
        if (!sessions.exec(QStringLiteral("SELECT extension_id,session,event_seq,payload FROM sessions WHERE ended=0"))) { db.rollback(); return false; }
        struct Recovered { QString extension; QJsonObject data; };
        QVector<Recovered> recovered;
        while (sessions.next()) {
            auto data = QJsonDocument::fromJson(sessions.value(3).toByteArray()).object();
            if (data.isEmpty()) { db.rollback(); return false; }
            data.insert(QStringLiteral("event_seq"), sessions.value(2).toLongLong() + 1);
            data.insert(QStringLiteral("kind"), QStringLiteral("ended"));
            data.insert(QStringLiteral("reason"), QStringLiteral("interrupted"));
            data.insert(QStringLiteral("recovered"), true);
            data.insert(QStringLiteral("at_ms"), QDateTime::currentMSecsSinceEpoch());
            data.remove(QStringLiteral("error"));
            data.remove(QStringLiteral("prospective"));
            data.remove(QStringLiteral("user_initiated"));
            data.remove(QStringLiteral("gapless_from"));
            data.remove(QStringLiteral("from_ms"));
            recovered.append({sessions.value(0).toString(), std::move(data)});
        }
        if (sessions.lastError().isValid()) { db.rollback(); return false; }
        sessions.finish();
        for (const auto &event : recovered) {
            if (!insert(event.extension, event.data)) { db.rollback(); return false; }
        }
        if (!db.commit()) { db.rollback(); return false; }
        if (!exec(QStringLiteral("PRAGMA journal_mode=WAL"))) return false;
        // Migrations preserve every existing row. Retention runs when opening the current schema.
        if (from == ExtensionOutbox::currentSchemaVersion && !pruneAcknowledged()) return false;
        ready = true;
        return true;
    }
    bool pruneAcknowledged()
    {
        const qint64 cutoff = QDateTime::currentMSecsSinceEpoch() - 7LL * 24 * 60 * 60 * 1000;
        QSqlQuery prune(db);
        prune.prepare(QStringLiteral("DELETE FROM events WHERE COALESCE(acked_ms,discarded_ms)<?"));
        prune.addBindValue(cutoff);
        if (!prune.exec()) return false;
        if (!exec(QStringLiteral(
                "DELETE FROM session_listens WHERE EXISTS ("
                "SELECT 1 FROM sessions WHERE sessions.extension_id=session_listens.extension_id"
                " AND sessions.session=session_listens.session AND sessions.ended=1"
                " AND NOT EXISTS (SELECT 1 FROM events WHERE events.extension_id=sessions.extension_id"
                " AND events.session=sessions.session))")))
            return false;
        return exec(QStringLiteral("DELETE FROM sessions WHERE ended=1 AND NOT EXISTS (SELECT 1 FROM events WHERE events.extension_id=sessions.extension_id AND events.session=sessions.session)"));
    }
    static QVariant optionalText(const QString &value) { return value.isEmpty() ? QVariant() : QVariant(value); }
    bool backlogs(QVector<ExtensionBacklog> &values, const QString &extension = {})
    {
        QSqlQuery query(db);
        QString sql = QStringLiteral("SELECT extension_id,connection_id,COUNT(*),MIN(created_ms),MAX(seq),"
                                     "SUM(hidden_ms IS NULL),MIN(CASE WHEN hidden_ms IS NULL THEN created_ms END)"
                                     " FROM events WHERE acked_ms IS NULL AND discarded_ms IS NULL");
        if (!extension.isEmpty()) sql += QStringLiteral(" AND extension_id=?");
        if (!query.prepare(sql + QStringLiteral(" GROUP BY extension_id,connection_id ORDER BY extension_id,connection_id")))
            return false;
        if (!extension.isEmpty()) query.addBindValue(extension);
        if (!query.exec()) return false;
        while (query.next()) {
            ExtensionReportGroup group{query.value(0).toString(), query.value(1).toString(),
                query.value(2).toLongLong(), query.value(3).toLongLong(), query.value(4).toLongLong(),
                query.value(5).toLongLong(), query.value(6).toLongLong()};
            if (values.isEmpty() || values.last().extension != group.extension)
                values.append({group.extension, 0, group.oldestMs, {}});
            auto &backlog = values.last();
            backlog.count += group.count;
            backlog.oldestMs = std::min(backlog.oldestMs, group.oldestMs);
            backlog.groups.append(std::move(group));
        }
        return !query.lastError().isValid();
    }
    bool manageReports(const ExtensionReportGroup &group, const ExtensionConnectionRef &current,
                       qsizetype connections, ExtensionReportAction action)
    {
        // Event identities are immutable and seq is AUTOINCREMENT. An append changes
        // the high-water mark, an acknowledgement or discard changes the count.
        QVector<ExtensionBacklog> values;
        if (group.extension.isEmpty() || !backlogs(values, group.extension) || values.size() != 1
            || !values.first().groups.contains(group)) return false;
        QSqlQuery query(db);
        query.prepare(QStringLiteral("SELECT id,generation,retired FROM connections WHERE extension_id=?"));
        query.addBindValue(group.extension);
        if (!query.exec()) return false;
        ExtensionConnectionRef active;
        const bool accountScoped = connections != 0;
        while (query.next()) {
            --connections;
            if (!query.value(2).toBool()) active = {query.value(0).toString(), query.value(1).toLongLong()};
        }
        if (query.lastError().isValid() || connections != 0 || current != active) return false;
        if (action == ExtensionReportAction::ValidateRetry)
            return group.connection == active.id && (!active.id.isEmpty() || !accountScoped);
        const bool hide = action == ExtensionReportAction::Hide;
        if (hide && !group.visible) return false;
        const QString assignment = hide ? QStringLiteral("hidden_ms") : QStringLiteral("discarded_ms");
        query.prepare(QStringLiteral("UPDATE events SET ") + assignment + QStringLiteral(
            "=? WHERE extension_id=? AND connection_id IS ? AND acked_ms IS NULL AND discarded_ms IS NULL AND seq<=?"));
        query.addBindValue(QDateTime::currentMSecsSinceEpoch());
        query.addBindValue(group.extension);
        query.addBindValue(optionalText(group.connection));
        query.addBindValue(group.lastSequence);
        return query.exec() && query.numRowsAffected() == group.count;
    }
    bool insert(const QString &extension, const QJsonObject &data)
    {
        const QString session = data.value(QStringLiteral("session")).toString();
        const qint64 eventSeq = data.value(QStringLiteral("event_seq")).toInteger(-1);
        if (session.isEmpty() || eventSeq < 0) return false;
        const QByteArray payload = QJsonDocument(data).toJson(QJsonDocument::Compact);
        QSqlQuery existing(db);
        existing.prepare(QStringLiteral("SELECT payload FROM events WHERE extension_id=? AND session=? AND event_seq=?"));
        existing.addBindValue(extension); existing.addBindValue(session); existing.addBindValue(eventSeq);
        if (!existing.exec()) return false;
        if (existing.next()) return existing.value(0).toByteArray() == payload;
        existing.finish();
        const QString connectionId = data.value(QStringLiteral("connection")).toString();
        const qint64 connectionGeneration = data.value(QStringLiteral("generation")).toInteger(0);
        QString occurrenceId = data.value(QStringLiteral("occurrence")).toString();
        if (occurrenceId.isEmpty()) occurrenceId = data.value(QStringLiteral("occurrence_id")).toString();
        const QString leaseId = data.value(QStringLiteral("lease")).toString();
        const QString listenId = data.value(QStringLiteral("listen_id")).toString();
        QSqlQuery query(db);
        query.prepare(QStringLiteral("INSERT INTO events(extension_id,session,event_seq,payload,created_ms,"
                                     "connection_id,connection_generation,occurrence_id,lease_id,listen_id)"
                                     " VALUES(?,?,?,?,?,?,?,?,?,?)"));
        query.addBindValue(extension); query.addBindValue(session); query.addBindValue(eventSeq);
        query.addBindValue(payload); query.addBindValue(data.value(QStringLiteral("at_ms")).toInteger());
        query.addBindValue(optionalText(connectionId));
        query.addBindValue(connectionGeneration > 0 ? QVariant(connectionGeneration) : QVariant());
        query.addBindValue(optionalText(occurrenceId));
        query.addBindValue(optionalText(leaseId));
        query.addBindValue(optionalText(listenId));
        if (!query.exec()) return false;
        query.prepare(QStringLiteral("INSERT INTO sessions(extension_id,session,event_seq,payload,ended,"
                                     "connection_id,connection_generation,occurrence_id,lease_id,listen_id)"
                                     " VALUES(?,?,?,?,?,?,?,?,?,?) ON CONFLICT(extension_id,session) DO UPDATE SET"
                                     " event_seq=excluded.event_seq,payload=excluded.payload,ended=excluded.ended,"
                                     " connection_id=coalesce(excluded.connection_id,sessions.connection_id),"
                                     " connection_generation=coalesce(excluded.connection_generation,sessions.connection_generation),"
                                     " occurrence_id=coalesce(excluded.occurrence_id,sessions.occurrence_id),"
                                     " lease_id=coalesce(excluded.lease_id,sessions.lease_id),"
                                     " listen_id=coalesce(excluded.listen_id,sessions.listen_id)"
                                     " WHERE excluded.event_seq>sessions.event_seq AND sessions.ended=0"));
        query.addBindValue(extension); query.addBindValue(session); query.addBindValue(eventSeq);
        query.addBindValue(payload); query.addBindValue(data.value(QStringLiteral("kind")).toString() == QStringLiteral("ended"));
        query.addBindValue(optionalText(connectionId));
        query.addBindValue(connectionGeneration > 0 ? QVariant(connectionGeneration) : QVariant());
        query.addBindValue(optionalText(occurrenceId));
        query.addBindValue(optionalText(leaseId));
        query.addBindValue(optionalText(listenId));
        return query.exec();
    }
    bool correlateListen(const ExtensionSessionListen &entry)
    {
        lastError.clear();
        if (entry.extension.isEmpty() || entry.session.isEmpty() || entry.listenId.isEmpty()) return false;
        QSqlQuery existing(db);
        existing.prepare(QStringLiteral("SELECT extension_id,session,listen_id,recording_id,occurrence_id,connection_id"
            " FROM session_listens WHERE (extension_id=? AND session=?) OR listen_id=?"));
        existing.addBindValue(entry.extension);
        existing.addBindValue(entry.session);
        existing.addBindValue(entry.listenId);
        if (!existing.exec()) return false;
        if (existing.next()) {
            if (existing.value(0).toString() == entry.extension && existing.value(1).toString() == entry.session
                && existing.value(2).toString() == entry.listenId && existing.value(3).toString() == entry.recordingId
                && existing.value(4).toString() == entry.occurrenceId && existing.value(5).toString() == entry.connectionId) return true;
            lastError = QStringLiteral("listen_correlation_conflict");
            return false;
        }
        if (existing.lastError().isValid()) return false;
        existing.finish();
        QSqlQuery ins(db);
        ins.prepare(QStringLiteral("INSERT INTO session_listens(extension_id,session,listen_id,recording_id,occurrence_id,connection_id,created_ms)"
                                   " VALUES(?,?,?,?,?,?,?)"));
        ins.addBindValue(entry.extension);
        ins.addBindValue(entry.session);
        ins.addBindValue(entry.listenId);
        ins.addBindValue(optionalText(entry.recordingId));
        ins.addBindValue(optionalText(entry.occurrenceId));
        ins.addBindValue(optionalText(entry.connectionId));
        ins.addBindValue(entry.createdMs > 0 ? entry.createdMs : QDateTime::currentMSecsSinceEpoch());
        if (!ins.exec()) return false;
        QSqlQuery upd(db);
        upd.prepare(QStringLiteral("UPDATE sessions SET listen_id=? WHERE extension_id=? AND session=? AND listen_id IS NULL"));
        upd.addBindValue(entry.listenId);
        upd.addBindValue(entry.extension);
        upd.addBindValue(entry.session);
        return upd.exec();
    }
    static ExtensionStoredConnection stored(const QSqlQuery &query)
    {
        ExtensionStoredConnection row;
        row.extension = query.value(0).toString();
        row.fingerprint = query.value(1).toByteArray();
        row.status.ref = {query.value(2).toString(), query.value(3).toLongLong()};
        row.status.retired = query.value(4).toInt() != 0;
        row.removed = query.value(4).toInt() == 2;
        if (!query.isNull(5)) row.status.work.pending = query.value(5).toInt();
        if (!query.isNull(6)) row.status.work.unknown = query.value(6).toInt();
        row.status.work.nextWakeMs = query.value(7).toLongLong();
        row.accountHash = query.value(8).toByteArray();
        row.legacyCredentials = query.value(9).toBool();
        row.credentialFingerprint = query.value(10).toByteArray();
        for (const auto &slot : QJsonDocument::fromJson(query.value(11).toByteArray()).array())
            row.legacySlotNames.append(slot.toString());
        return row;
    }
    bool loadConnections(const QString &extension, QVector<ExtensionStoredConnection> &result)
    {
        QSqlQuery query(db);
        const QString columns = QStringLiteral("SELECT extension_id,fingerprint,id,generation,retired,pending,unknown,wake_ms,account_hash,legacy_credentials,COALESCE(credential_fingerprint,fingerprint),legacy_slot_names FROM connections");
        if (extension.isEmpty()) query.prepare(columns);
        else {
            query.prepare(columns + QStringLiteral(" WHERE extension_id=?"));
            query.addBindValue(extension);
        }
        if (!query.exec()) return false;
        QHash<QString, qsizetype> byId;
        while (query.next()) {
            auto row = stored(query);
            byId.insert(row.status.ref.id, result.size());
            result.append(std::move(row));
        }
        if (query.lastError().isValid()) return false;
        query.finish();
        QString select = QStringLiteral("SELECT s.connection_id,s.fingerprint,s.slot,s.backend FROM connection_credentials s");
        if (!extension.isEmpty()) select += QStringLiteral(" JOIN connections c ON c.id=s.connection_id WHERE c.extension_id=?");
        query.prepare(select);
        if (!extension.isEmpty()) query.addBindValue(extension);
        if (!query.exec()) return false;
        while (query.next()) {
            const auto row = byId.constFind(query.value(0).toString());
            const auto backend = query.value(3).toInt();
            if (row == byId.cend() || backend < 0 || backend > static_cast<int>(ExtensionSecretBackend::Passphrase))
                return false;
            result[*row].credentials.append({query.value(1).toByteArray(), query.value(2).toString(),
                                             static_cast<ExtensionSecretBackend>(backend)});
        }
        return !query.lastError().isValid();
    }
    QString openConnection(const ExtensionConnectionOperation &op, QVector<ExtensionStoredConnection> &result)
    {
        QSqlQuery query(db);
        query.prepare(QStringLiteral("SELECT id,generation,fingerprint,account_hash FROM connections WHERE extension_id=? AND retired=0"));
        query.addBindValue(op.extension);
        if (!query.exec()) return QStringLiteral("storage_unavailable");
        ExtensionConnectionRef current;
        bool reopen = false;
        if (query.next()) {
            current = {query.value(0).toString(), query.value(1).toLongLong()};
            if (query.value(2).toByteArray() != op.fingerprint) return QStringLiteral("stale_connection");
            reopen = query.value(3).toByteArray() == op.accountHash;
            if (!reopen && op.ref != current) return QStringLiteral("stale_connection");
            if (reopen && current.generation >= extensionSafeInteger) return QStringLiteral("connection_unavailable");
        } else if (query.lastError().isValid()) return QStringLiteral("storage_unavailable");
        query.finish();
        if (op.reopenOnly && (!reopen || *op.reopenOnly != current)) return QStringLiteral("stale_connection");
        if (current.id.isEmpty() && !op.allowAfterRemoval) {
            query.prepare(QStringLiteral("SELECT 1 FROM connections WHERE extension_id=? AND retired=2 LIMIT 1"));
            query.addBindValue(op.extension);
            if (!query.exec()) return QStringLiteral("storage_unavailable");
            if (query.next()) return QStringLiteral("connection_removed");
            if (query.lastError().isValid()) return QStringLiteral("storage_unavailable");
            query.finish();
        }
        if (reopen) {
            query.prepare(QStringLiteral("UPDATE connections SET generation=generation+1 WHERE id=?"));
            query.addBindValue(current.id);
        } else if (!current.id.isEmpty()) {
            query.prepare(QStringLiteral("UPDATE connections SET retired=1,wake_ms=NULL WHERE id=?"));
            query.addBindValue(current.id);
        }
        if (!current.id.isEmpty() && !query.exec()) return QStringLiteral("storage_unavailable");
        if (!reopen) {
            query.prepare(QStringLiteral("INSERT INTO connections(extension_id,fingerprint,id,generation,account_hash,legacy_credentials) VALUES(?,?,?,1,?,0)"));
            query.addBindValue(op.extension);
            query.addBindValue(op.fingerprint);
            query.addBindValue(QUuid::createUuid().toString(QUuid::Id128));
            query.addBindValue(op.accountHash);
            if (!query.exec()) return QStringLiteral("storage_unavailable");
        }
        return loadConnections(op.extension, result) ? QString() : QStringLiteral("storage_unavailable");
    }
    QString updateConnection(const ExtensionConnectionOperation &op, QVector<ExtensionStoredConnection> &result)
    {
        using Kind = ExtensionConnectionOperation::Kind;
        QSqlQuery query(db);
        const auto scope = QStringLiteral(" WHERE extension_id=? AND fingerprint=? AND id=? AND generation=? AND retired=0");
        if (op.kind == Kind::Remove) {
            query.prepare(QStringLiteral("UPDATE connections SET retired=2,wake_ms=NULL") + scope);
        } else if (op.kind == Kind::ConsumeWake) {
            query.prepare(QStringLiteral("UPDATE connections SET wake_ms=NULL") + scope + QStringLiteral(" AND wake_ms=?"));
        } else if (op.kind == Kind::MigrateFingerprint) {
            if (op.newFingerprint.isEmpty() || op.ref.generation >= extensionSafeInteger)
                return QStringLiteral("connection_unavailable");
            query.prepare(QStringLiteral("UPDATE connections SET credential_fingerprint=COALESCE(credential_fingerprint,fingerprint),fingerprint=?,generation=generation+1") + scope);
            query.addBindValue(op.newFingerprint);
        } else {
            query.prepare(QStringLiteral("UPDATE connections SET pending=?,unknown=?,wake_ms=?") + scope);
            query.addBindValue(op.work.pending ? QVariant(*op.work.pending) : QVariant());
            query.addBindValue(op.work.unknown ? QVariant(*op.work.unknown) : QVariant());
            query.addBindValue(op.work.nextWakeMs > 0 ? QVariant(op.work.nextWakeMs) : QVariant());
        }
        query.addBindValue(op.extension);
        query.addBindValue(op.fingerprint);
        query.addBindValue(op.ref.id);
        query.addBindValue(op.ref.generation);
        if (op.kind == Kind::ConsumeWake) query.addBindValue(op.work.nextWakeMs);
        if (!query.exec()) return QStringLiteral("storage_unavailable");
        if (query.numRowsAffected() != 1) return QStringLiteral("stale_connection");
        return loadConnections(op.extension, result) ? QString() : QStringLiteral("storage_unavailable");
    }
    QString credentials(const ExtensionConnectionOperation &op, QVector<ExtensionStoredConnection> &result)
    {
        using Kind = ExtensionConnectionOperation::Kind;
        QSqlQuery query(db);
        query.prepare(QStringLiteral("SELECT retired,legacy_credentials,legacy_slot_names FROM connections WHERE extension_id=? AND id=? AND fingerprint=? AND generation=?"));
        query.addBindValue(op.extension);
        query.addBindValue(op.ref.id);
        query.addBindValue(op.fingerprint);
        query.addBindValue(op.ref.generation);
        if (!query.exec()) return QStringLiteral("storage_unavailable");
        if (!query.next()) return query.lastError().isValid() ? QStringLiteral("storage_unavailable") : QStringLiteral("stale_connection");
        const bool retired = query.value(0).toBool();
        const bool legacy = query.value(1).toBool();
        auto knownNames = QJsonDocument::fromJson(query.value(2).toByteArray()).array();
        query.finish();
        const bool forget = op.kind == Kind::ForgetCredential;
        if ((forget && !retired) || (op.kind == Kind::RegisterCredentials && retired))
            return QStringLiteral("stale_connection");
        if (op.kind != Kind::IndexLegacyCredentials || legacy) {
            query.prepare(forget
                ? QStringLiteral("DELETE FROM connection_credentials WHERE connection_id=? AND fingerprint=? AND slot=? AND backend=?")
                : QStringLiteral("INSERT OR IGNORE INTO connection_credentials(connection_id,fingerprint,slot,backend) VALUES(?,?,?,?)"));
            for (const auto &slot : op.credentials) {
                query.bindValue(0, op.ref.id);
                query.bindValue(1, slot.fingerprint);
                query.bindValue(2, slot.name);
                query.bindValue(3, static_cast<int>(slot.backend));
                if (!query.exec()) return QStringLiteral("storage_unavailable");
            }
            if (op.kind == Kind::IndexLegacyCredentials) {
                for (const auto &slot : op.credentials)
                    if (!knownNames.contains(slot.name)) knownNames.append(slot.name);
                query.prepare(QStringLiteral("UPDATE connections SET legacy_credentials=?,legacy_slot_names=? WHERE id=?"));
                query.addBindValue(!op.completeLegacyIndex);
                query.addBindValue(QJsonDocument(knownNames).toJson(QJsonDocument::Compact));
                query.addBindValue(op.ref.id);
                if (!query.exec()) return QStringLiteral("storage_unavailable");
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
        if (!db.transaction()) return QStringLiteral("storage_unavailable");
        QString code;
        switch (op.kind) {
        case Kind::Open: code = openConnection(op, result); break;
        case Kind::RegisterCredentials:
        case Kind::IndexLegacyCredentials:
        case Kind::ForgetCredential: code = credentials(op, result); break;
        default: code = updateConnection(op, result); break;
        }
        if (code.isEmpty() && op.stillRequested && !op.stillRequested()) code = QStringLiteral("canceled");
        if (code.isEmpty() && db.commit()) return {};
        db.rollback();
        result.clear();
        return code.isEmpty() ? QStringLiteral("storage_unavailable") : code;
    }
};

namespace {
QString storeError(bool ok) { return ok ? QString() : QStringLiteral("Extension report storage failed; reports have not been acknowledged"); }
template<typename Callback, typename... Args>
void complete(QObject *context, Callback done, Args... args)
{
    QMetaObject::invokeMethod(context, [done = std::move(done), ... values = std::move(args)]() mutable {
        if (done) done(std::move(values)...);
    }, Qt::QueuedConnection);
}
}
ExtensionOutbox::ExtensionOutbox(QString path, QObject *parent) : QObject(parent), m_worker(new Worker(std::move(path))), m_thread(new QThread)
{
    m_thread->setObjectName(QStringLiteral("extension-outbox"));
    m_worker->moveToThread(m_thread);
    connect(m_thread, &QThread::finished, m_worker, &QObject::deleteLater);
    connect(m_thread, &QThread::finished, this, [this] {
        m_thread->wait();
        m_stopped = true;
        auto callbacks = std::exchange(m_stopCallbacks, {});
        for (auto &callback : callbacks) callback();
    });
    connect(m_thread, &QThread::finished, m_thread, &QObject::deleteLater);
    m_thread->start();
}
ExtensionOutbox::~ExtensionOutbox()
{
    if (m_thread) {
        m_thread->disconnect(this);
        if (!m_closed) {
            m_closed = true;
            auto *worker = m_worker;
            QMetaObject::invokeMethod(worker, [worker] {
                worker->close();
                QThread::currentThread()->quit();
            }, Qt::QueuedConnection);
        }
        if (m_thread->isRunning()) {
            m_thread->wait(5000);
        }
    }
}
void ExtensionOutbox::setMigrationTestHook(MigrationHook hook)
{
    if (m_closed) return;
    auto *worker = m_worker;
    QMetaObject::invokeMethod(worker, [worker, hook = std::move(hook)]() mutable {
        worker->migrationHook = std::move(hook);
    }, Qt::QueuedConnection);
}
void ExtensionOutbox::initialize(Completion done)
{
    if (m_closed) { complete(this, std::move(done), false, storeError(false)); return; }
    QPointer<ExtensionOutbox> self(this);
    auto *worker = m_worker;
    QMetaObject::invokeMethod(worker, [worker, self, done = std::move(done)]() mutable {
        const bool ok = worker->initialize();
        const QString err = ok ? QString() : (worker->lastError.isEmpty() ? storeError(false) : worker->lastError);
        if (self) complete(self, std::move(done), ok, err);
    }, Qt::QueuedConnection);
}
void ExtensionOutbox::append(QString extension, QJsonObject data, Completion done)
{
    if (m_closed) { complete(this, std::move(done), false, storeError(false)); return; }
    QPointer<ExtensionOutbox> self(this);
    auto *worker = m_worker;
    QMetaObject::invokeMethod(worker, [worker, self, extension = std::move(extension), data = std::move(data), done = std::move(done)]() mutable {
        bool ok = worker->ready && worker->db.transaction();
        if (ok) {
            ok = worker->insert(extension, data) && worker->db.commit();
            if (!ok) worker->db.rollback();
        }
        if (self) complete(self, std::move(done), ok, storeError(ok));
    }, Qt::QueuedConnection);
}
void ExtensionOutbox::pending(QString extension, qint64 after, int limit, std::function<void(QVector<ExtensionOutboxEvent>, QString)> done)
{
    pendingForConnection(std::move(extension), {}, true, after, limit, std::move(done));
}
void ExtensionOutbox::pendingForConnection(QString extension, QString connectionId, bool allowLegacy, qint64 after, int limit,
                                           std::function<void(QVector<ExtensionOutboxEvent>, QString)> done)
{
    if (m_closed) { complete(this, std::move(done), QVector<ExtensionOutboxEvent>{}, storeError(false)); return; }
    QPointer<ExtensionOutbox> self(this);
    auto *worker = m_worker;
    QMetaObject::invokeMethod(worker, [worker, self, extension = std::move(extension), connectionId = std::move(connectionId),
                                       allowLegacy, after, limit, done = std::move(done)]() mutable {
        QVector<ExtensionOutboxEvent> events;
        QSqlQuery query(worker->db);
        if (connectionId.isEmpty()) {
            QString sql = QStringLiteral("SELECT seq,payload,connection_id,connection_generation,occurrence_id,lease_id,listen_id"
                                         " FROM events WHERE extension_id=? AND acked_ms IS NULL AND discarded_ms IS NULL AND seq>?");
            if (!allowLegacy) sql += QStringLiteral(" AND connection_id IS NULL");
            query.prepare(sql + QStringLiteral(" ORDER BY seq LIMIT ?"));
            query.addBindValue(extension); query.addBindValue(after); query.addBindValue(std::clamp(limit, 1, 256));
        } else if (allowLegacy) {
            query.prepare(QStringLiteral("SELECT seq,payload,connection_id,connection_generation,occurrence_id,lease_id,listen_id"
                                         " FROM events WHERE extension_id=? AND acked_ms IS NULL AND discarded_ms IS NULL AND seq>?"
                                         " AND (connection_id=? OR connection_id IS NULL) ORDER BY seq LIMIT ?"));
            query.addBindValue(extension); query.addBindValue(after); query.addBindValue(connectionId);
            query.addBindValue(std::clamp(limit, 1, 256));
        } else {
            query.prepare(QStringLiteral("SELECT seq,payload,connection_id,connection_generation,occurrence_id,lease_id,listen_id"
                                         " FROM events WHERE extension_id=? AND acked_ms IS NULL AND discarded_ms IS NULL AND seq>?"
                                         " AND connection_id=? ORDER BY seq LIMIT ?"));
            query.addBindValue(extension); query.addBindValue(after); query.addBindValue(connectionId);
            query.addBindValue(std::clamp(limit, 1, 256));
        }
        bool ok = worker->ready && query.exec();
        while (ok && query.next()) {
            const auto document = QJsonDocument::fromJson(query.value(1).toByteArray());
            if (!document.isObject()) { ok = false; events.clear(); break; }
            events.append({query.value(0).toLongLong(), document.object(),
                           query.value(2).toString(), query.value(3).toLongLong(),
                           query.value(4).toString(), query.value(5).toString(),
                           query.value(6).toString()});
        }
        ok = ok && !query.lastError().isValid();
        if (self) complete(self, std::move(done), std::move(events), storeError(ok));
    }, Qt::QueuedConnection);
}
void ExtensionOutbox::correlateListen(ExtensionSessionListen correlation, Completion done)
{
    if (m_closed) { complete(this, std::move(done), false, storeError(false)); return; }
    QPointer<ExtensionOutbox> self(this);
    auto *worker = m_worker;
    QMetaObject::invokeMethod(worker, [worker, self, correlation = std::move(correlation), done = std::move(done)]() mutable {
        worker->lastError.clear();
        bool ok = worker->ready && worker->db.transaction();
        if (ok) {
            ok = worker->correlateListen(correlation) && worker->db.commit();
            if (!ok) worker->db.rollback();
        }
        const QString err = ok ? QString() : (worker->lastError.isEmpty() ? storeError(false) : worker->lastError);
        if (self) complete(self, std::move(done), ok, err);
    }, Qt::QueuedConnection);
}
void ExtensionOutbox::listenForSession(QString extension, QString session,
                                       std::function<void(std::optional<ExtensionSessionListen>, QString)> done)
{
    if (m_closed) { complete(this, std::move(done), std::optional<ExtensionSessionListen>{}, storeError(false)); return; }
    QPointer<ExtensionOutbox> self(this);
    auto *worker = m_worker;
    QMetaObject::invokeMethod(worker, [worker, self, extension = std::move(extension), session = std::move(session), done = std::move(done)]() mutable {
        std::optional<ExtensionSessionListen> found;
        QSqlQuery query(worker->db);
        query.prepare(QStringLiteral("SELECT listen_id,recording_id,occurrence_id,connection_id,created_ms"
                                     " FROM session_listens WHERE extension_id=? AND session=?"));
        query.addBindValue(extension);
        query.addBindValue(session);
        bool ok = worker->ready && query.exec();
        if (ok && query.next()) {
            found = ExtensionSessionListen{extension, session, query.value(0).toString(), query.value(1).toString(),
                                           query.value(2).toString(), query.value(3).toString(), query.value(4).toLongLong()};
        }
        ok = ok && !query.lastError().isValid();
        if (self) complete(self, std::move(done), std::move(found), storeError(ok));
    }, Qt::QueuedConnection);
}
void ExtensionOutbox::acknowledge(QString extension, QVector<qint64> delivered, Completion done)
{
    if (m_closed) { complete(this, std::move(done), false, storeError(false)); return; }
    QPointer<ExtensionOutbox> self(this);
    auto *worker = m_worker;
    QMetaObject::invokeMethod(worker, [worker, self, extension = std::move(extension),
                                      delivered = std::move(delivered), done = std::move(done)]() mutable {
        bool ok = worker->ready && !delivered.isEmpty() && delivered.size() <= 256 && worker->db.transaction();
        if (ok) {
            QSqlQuery query(worker->db);
            ok = query.prepare(QStringLiteral("UPDATE events SET acked_ms=? WHERE extension_id=? AND seq=? AND acked_ms IS NULL AND discarded_ms IS NULL"));
            const auto at = QDateTime::currentMSecsSinceEpoch();
            for (const auto seq : delivered) {
                if (!ok) break;
                query.bindValue(0, at);
                query.bindValue(1, extension);
                query.bindValue(2, seq);
                ok = query.exec();
            }
            ok = ok && worker->db.commit();
            if (!ok) worker->db.rollback();
        }
        if (self) complete(self, std::move(done), ok, storeError(ok));
    }, Qt::QueuedConnection);
}
void ExtensionOutbox::backlogs(std::function<void(QVector<ExtensionBacklog>, QString)> done)
{
    if (m_closed) { complete(this, std::move(done), QVector<ExtensionBacklog>{}, storeError(false)); return; }
    QPointer<ExtensionOutbox> self(this);
    auto *worker = m_worker;
    QMetaObject::invokeMethod(worker, [worker, self, done = std::move(done)]() mutable {
        QVector<ExtensionBacklog> values;
        const bool ok = worker->ready && worker->backlogs(values);
        if (self) complete(self, std::move(done), std::move(values), storeError(ok));
    }, Qt::QueuedConnection);
}
void ExtensionOutbox::manageReports(ExtensionReportGroup group, ExtensionConnectionRef current, qsizetype connections,
                                    ExtensionReportAction action, Completion done)
{
    if (m_closed) { complete(this, std::move(done), false, storeError(false)); return; }
    QPointer<ExtensionOutbox> self(this);
    auto *worker = m_worker;
    QMetaObject::invokeMethod(worker, [worker, self, group = std::move(group), current = std::move(current),
                                       connections, action, done = std::move(done)]() mutable {
        bool ok = worker->ready && worker->db.transaction();
        if (ok) {
            ok = worker->manageReports(group, current, connections, action) && worker->db.commit();
            if (!ok) worker->db.rollback();
        }
        if (self) complete(self, std::move(done), ok, ok ? QString() :
            QStringLiteral("Reports changed or storage is unavailable. Review the reports again."));
    }, Qt::QueuedConnection);
}
void ExtensionOutbox::connections(ExtensionConnectionOperation operation,
                                  std::function<void(QVector<ExtensionStoredConnection>, QString)> done)
{
    if (m_closed) { complete(this, std::move(done), QVector<ExtensionStoredConnection>{}, QStringLiteral("storage_unavailable")); return; }
    QPointer<ExtensionOutbox> self(this);
    auto *worker = m_worker;
    QMetaObject::invokeMethod(worker, [worker, self, operation = std::move(operation), done = std::move(done)]() mutable {
        QVector<ExtensionStoredConnection> rows;
        auto code = worker->connections(operation, rows);
        if (self) complete(self, std::move(done), std::move(rows), std::move(code));
    }, Qt::QueuedConnection);
}
void ExtensionOutbox::shutdown(std::function<void()> done)
{
    if (m_stopped) { if (done) done(); return; }
    if (done) m_stopCallbacks.push_back(std::move(done));
    if (std::exchange(m_closed, true)) return;
    auto *worker = m_worker;
    QMetaObject::invokeMethod(worker, [worker] {
        worker->close();
        QThread::currentThread()->quit();
    }, Qt::QueuedConnection);
}

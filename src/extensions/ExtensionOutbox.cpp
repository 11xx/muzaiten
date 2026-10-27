#include "extensions/ExtensionOutbox.h"

#include <QDateTime>
#include <QDir>
#include <QFileInfo>
#include <QJsonDocument>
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
    QSqlDatabase db;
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
    bool initialize()
    {
        if (ready) return true;
        if (!QDir().mkpath(QFileInfo(path).absolutePath())) return false;
        connection = QStringLiteral("extension-outbox-") + QUuid::createUuid().toString(QUuid::Id128);
        db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), connection);
        db.setDatabaseName(path);
        db.setConnectOptions(QStringLiteral("QSQLITE_BUSY_TIMEOUT=2000"));
        if (!db.open() || !exec(QStringLiteral("PRAGMA journal_mode=WAL"))
            || !exec(QStringLiteral("PRAGMA synchronous=FULL"))) return false;
        QSqlQuery version(db);
        if (!version.exec(QStringLiteral("PRAGMA user_version")) || !version.next()
            || version.value(0).toInt() < 0 || version.value(0).toInt() > 1) return false;
        version.finish();
        if (!db.transaction()) return false;
        const bool schema = exec(QStringLiteral("CREATE TABLE IF NOT EXISTS events (seq INTEGER PRIMARY KEY AUTOINCREMENT, extension_id TEXT NOT NULL, session TEXT NOT NULL, event_seq INTEGER NOT NULL, payload BLOB NOT NULL, created_ms INTEGER NOT NULL, acked_ms INTEGER, UNIQUE(extension_id,session,event_seq))"))
            && exec(QStringLiteral("CREATE INDEX IF NOT EXISTS events_pending ON events(extension_id,acked_ms,seq)"))
            && exec(QStringLiteral("CREATE TABLE IF NOT EXISTS sessions (extension_id TEXT NOT NULL, session TEXT NOT NULL, event_seq INTEGER NOT NULL, payload BLOB NOT NULL, ended INTEGER NOT NULL, PRIMARY KEY(extension_id,session))"))
            && exec(QStringLiteral("PRAGMA user_version=1"));
        if (!schema) { db.rollback(); return false; }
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
            recovered.append({sessions.value(0).toString(), std::move(data)});
        }
        if (sessions.lastError().isValid()) { db.rollback(); return false; }
        sessions.finish();
        for (const auto &event : recovered) {
            if (!insert(event.extension, event.data)) { db.rollback(); return false; }
        }
        if (!db.commit()) { db.rollback(); return false; }
        QSqlQuery prune(db);
        prune.prepare(QStringLiteral("DELETE FROM events WHERE acked_ms IS NOT NULL AND acked_ms<?"));
        prune.addBindValue(QDateTime::currentMSecsSinceEpoch() - 7LL * 24 * 60 * 60 * 1000);
        if (!prune.exec() || !exec(QStringLiteral("DELETE FROM sessions WHERE ended=1 AND NOT EXISTS (SELECT 1 FROM events WHERE events.extension_id=sessions.extension_id AND events.session=sessions.session)"))) return false;
        ready = true;
        return true;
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
        QSqlQuery query(db);
        query.prepare(QStringLiteral("INSERT INTO events(extension_id,session,event_seq,payload,created_ms) VALUES(?,?,?,?,?)"));
        query.addBindValue(extension); query.addBindValue(session); query.addBindValue(eventSeq);
        query.addBindValue(payload); query.addBindValue(data.value(QStringLiteral("at_ms")).toInteger());
        if (!query.exec()) return false;
        query.prepare(QStringLiteral("INSERT INTO sessions(extension_id,session,event_seq,payload,ended) VALUES(?,?,?,?,?) ON CONFLICT(extension_id,session) DO UPDATE SET event_seq=excluded.event_seq,payload=excluded.payload,ended=excluded.ended WHERE excluded.event_seq>sessions.event_seq AND sessions.ended=0"));
        query.addBindValue(extension); query.addBindValue(session); query.addBindValue(eventSeq);
        query.addBindValue(payload); query.addBindValue(data.value(QStringLiteral("kind")).toString() == QStringLiteral("ended"));
        return query.exec();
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
    connect(m_thread, &QThread::finished, m_thread, &QObject::deleteLater);
    m_thread->start();
}
ExtensionOutbox::~ExtensionOutbox()
{
    if (!m_closed) {
        auto *worker = m_worker;
        QMetaObject::invokeMethod(worker, [worker] { worker->close(); QThread::currentThread()->quit(); }, Qt::QueuedConnection);
    }
}
void ExtensionOutbox::initialize(Completion done)
{
    if (m_closed) { complete(this, std::move(done), false, storeError(false)); return; }
    QPointer<ExtensionOutbox> self(this);
    auto *worker = m_worker;
    QMetaObject::invokeMethod(worker, [worker, self, done = std::move(done)]() mutable {
        const bool ok = worker->initialize();
        if (self) complete(self, std::move(done), ok, storeError(ok));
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
    if (m_closed) { complete(this, std::move(done), QVector<ExtensionOutboxEvent>{}, storeError(false)); return; }
    QPointer<ExtensionOutbox> self(this);
    auto *worker = m_worker;
    QMetaObject::invokeMethod(worker, [worker, self, extension = std::move(extension), after, limit, done = std::move(done)]() mutable {
        QVector<ExtensionOutboxEvent> events;
        QSqlQuery query(worker->db);
        query.prepare(QStringLiteral("SELECT seq,payload FROM events WHERE extension_id=? AND acked_ms IS NULL AND seq>? ORDER BY seq LIMIT ?"));
        query.addBindValue(extension); query.addBindValue(after); query.addBindValue(std::clamp(limit, 1, 256));
        bool ok = worker->ready && query.exec();
        while (ok && query.next()) {
            const auto document = QJsonDocument::fromJson(query.value(1).toByteArray());
            if (!document.isObject()) { ok = false; events.clear(); break; }
            events.append({query.value(0).toLongLong(), document.object()});
        }
        ok = ok && !query.lastError().isValid();
        if (self) complete(self, std::move(done), std::move(events), storeError(ok));
    }, Qt::QueuedConnection);
}
void ExtensionOutbox::acknowledge(QString extension, qint64 sequence, Completion done)
{
    if (m_closed) { complete(this, std::move(done), false, storeError(false)); return; }
    QPointer<ExtensionOutbox> self(this);
    auto *worker = m_worker;
    QMetaObject::invokeMethod(worker, [worker, self, extension = std::move(extension), sequence, done = std::move(done)]() mutable {
        bool ok = worker->ready && worker->db.transaction();
        if (ok) {
            QSqlQuery query(worker->db);
            query.prepare(QStringLiteral("UPDATE events SET acked_ms=? WHERE extension_id=? AND seq<=? AND acked_ms IS NULL"));
            query.addBindValue(QDateTime::currentMSecsSinceEpoch()); query.addBindValue(extension); query.addBindValue(sequence);
            ok = query.exec() && worker->db.commit();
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
        QSqlQuery query(worker->db);
        bool ok = worker->ready && query.exec(QStringLiteral("SELECT extension_id,COUNT(*),MIN(created_ms) FROM events WHERE acked_ms IS NULL GROUP BY extension_id"));
        while (ok && query.next()) values.append({query.value(0).toString(), query.value(1).toLongLong(), query.value(2).toLongLong()});
        ok = ok && !query.lastError().isValid();
        if (self) complete(self, std::move(done), std::move(values), storeError(ok));
    }, Qt::QueuedConnection);
}
void ExtensionOutbox::shutdown(std::function<void()> done)
{
    if (m_closed) { if (done) done(); return; }
    m_closed = true;
    QPointer<ExtensionOutbox> self(this);
    auto *worker = m_worker;
    QMetaObject::invokeMethod(worker, [worker, self, done = std::move(done)]() mutable {
        worker->close();
        if (self) complete(self, std::move(done));
        QThread::currentThread()->quit();
    }, Qt::QueuedConnection);
}

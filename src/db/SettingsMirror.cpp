#include "db/SettingsMirror.h"
#include "db/SqlUtil.h"
#include "native/SqliteDb.h"

#include <QCoreApplication>
#include <QMetaObject>
#include <QPointer>
#include <QThread>
#include <QTimer>
#include <cstdint>
#include <filesystem>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <utility>

namespace {
struct PendingEdit {
    std::optional<QString> value;
    std::uint64_t seq = 0;
};

struct MirrorState {
    std::shared_mutex lock;
    QHash<QString, QString> values;
    QHash<QString, PendingEdit> pending;
    QHash<QString, std::uint64_t> keyEditSeq;
    QHash<QString, std::uint64_t> persistedKeySeq;
    std::uint64_t editSeq = 0;
    Async::Revision revision = 0;
    Async::Revision persisted = 0;
    bool stopping = false;
    bool stopped = false;
    bool autoCheckpointDisabled = false;
    QString path;
    SettingsMirror::Table table;
    QPointer<SettingsMirror> owner;
};

class SettingsWorker final : public QObject {
public:
    explicit SettingsWorker(std::shared_ptr<MirrorState> sharedState) : state(std::move(sharedState))
    {
        timer = new QTimer(this);
        timer->setSingleShot(true);
        timer->setInterval(250);
        connect(timer, &QTimer::timeout, this, [this] { drain(); });
        idleCloseTimer = new QTimer(this);
        idleCloseTimer->setSingleShot(true);
        idleCloseTimer->setTimerType(Qt::CoarseTimer);
        idleCloseTimer->setInterval(30000);
        connect(idleCloseTimer, &QTimer::timeout, this, [this] {
            std::shared_lock guard(state->lock);
            if (!state->pending.isEmpty()) return;
            guard.unlock();
            closeDb();
        });
    }
    ~SettingsWorker() override
    {
        closeDb();
    }
    void closeDb()
    {
        if (idleCloseTimer) idleCloseTimer->stop();
        db.close();
        policyReady = false;
        checkpointDisabled = false;
    }
    void shrinkMemory()
    {
        if (!db.isOpen()) return;
        {
            std::shared_lock guard(state->lock);
            if (state->pending.isEmpty()) {
                guard.unlock();
                closeDb();
                return;
            }
        }
        (void)db.exec("PRAGMA shrink_memory;");
    }
    void schedule()
    {
        if (idleCloseTimer) idleCloseTimer->stop();
        if (!timer->isActive()) timer->start();
    }
    bool drain()
    {
        timer->stop();
        if (idleCloseTimer) idleCloseTimer->stop();
        QHash<QString, PendingEdit> pendingEdits;
        Async::Revision revision;
        {
            std::unique_lock guard(state->lock);
            pendingEdits.swap(state->pending);
            revision = state->revision;
        }
        QHash<QString, std::optional<QString>> edits;
        {
            std::shared_lock guard(state->lock);
            for (auto it = pendingEdits.cbegin(); it != pendingEdits.cend(); ++it) {
                if (state->persistedKeySeq.value(it.key(), 0) < it.value().seq) {
                    edits.insert(it.key(), it.value().value);
                }
            }
        }
        QString error;
        bool ok = true;
        if (!edits.isEmpty()) {
            ok = open(error) && persist(edits, error);
            std::unique_lock guard(state->lock);
            if (ok) {
                for (auto it = pendingEdits.cbegin(); it != pendingEdits.cend(); ++it) {
                    if (edits.contains(it.key())) {
                        auto &persistedSeq = state->persistedKeySeq[it.key()];
                        if (it.value().seq > persistedSeq) {
                            persistedSeq = it.value().seq;
                        }
                    }
                }
                if (state->pending.isEmpty()) {
                    state->persisted = revision;
                }
            } else {
                for (auto it = pendingEdits.cbegin(); it != pendingEdits.cend(); ++it) {
                    if (!state->pending.contains(it.key())
                        && state->persistedKeySeq.value(it.key(), 0) < it.value().seq) {
                        state->pending.insert(it.key(), it.value());
                    }
                }
            }
        } else if (!pendingEdits.isEmpty()) {
            std::unique_lock guard(state->lock);
            if (state->pending.isEmpty()) {
                state->persisted = revision;
            }
        }
        if (db.isOpen()) {
            std::shared_lock guard(state->lock);
            if (state->pending.isEmpty() && idleCloseTimer) idleCloseTimer->start();
        }
        const auto owner = state->owner;
        if (owner) QMetaObject::invokeMethod(owner, [owner, revision, ok, error] {
            if (!owner) return;
            if (ok) emit owner->persisted(revision);
            else emit owner->writeFailed(revision, error);
        }, Qt::QueuedConnection);
        // A failed write stays pending for an explicit flush or a later edit.
        // Retrying on a timer would hide a persistent storage failure in a loop.
        return ok;
    }
    bool persistSingle(const QString &key, const QString &value, QString &error)
    {
        if (idleCloseTimer) idleCloseTimer->stop();
        if (!open(error)) {
            return false;
        }
        QHash<QString, std::optional<QString>> single;
        single.insert(key, value);
        const bool ok = persist(single, error);
        if (db.isOpen()) {
            std::shared_lock guard(state->lock);
            if (state->pending.isEmpty() && idleCloseTimer) idleCloseTimer->start();
        }
        return ok;
    }
    bool applyPolicy(QString &error)
    {
        if (!db.isOpen()) return true;
        bool disableCheckpoint;
        {
            std::shared_lock guard(state->lock);
            disableCheckpoint = state->autoCheckpointDisabled;
        }
        if (!policyReady) {
            if (!SqlUtil::exec(db, "PRAGMA foreign_keys=ON;", &error)
                || !SqlUtil::exec(db, "PRAGMA synchronous=NORMAL;", &error)) {
                return false;
            }
            policyReady = true;
        }
        if (disableCheckpoint && !checkpointDisabled) {
            if (!SqlUtil::disableAutoCheckpoint(db, &error)) {
                return false;
            }
            checkpointDisabled = true;
        }
        return true;
    }
    std::shared_ptr<MirrorState> state;
    QTimer *timer = nullptr;
    QTimer *idleCloseTimer = nullptr;
private:
    bool open(QString &error)
    {
        if (db.isOpen()) return applyPolicy(error);
        muzaiten::native::SqliteOpenOptions opts;
        opts.readOnly = false;
        opts.createIfMissing = true;
        opts.walMode = false;
        opts.foreignKeys = false;
        opts.synchronousNormal = false;
        opts.busyTimeoutMs = 5000;
        auto opened = muzaiten::native::SqliteDb::open(SqlUtil::fsPath(state->path), opts);
        if (!opened) {
            error = SqlUtil::fromUtf8(opened.error());
            return false;
        }
        db = std::move(*opened);
        return applyPolicy(error);
    }
    bool persist(const QHash<QString, std::optional<QString>> &edits, QString &error)
    {
        auto tx = muzaiten::native::SqliteTransaction::begin(db, muzaiten::native::SqliteTransaction::Mode::Immediate);
        if (!tx) {
            error = SqlUtil::fromUtf8(tx.error());
            return false;
        }
        const std::string table = state->table == SettingsMirror::Table::State ? "settings" : "app_settings";
        auto insert = SqlUtil::prepare(
            db,
            "INSERT INTO " + table + "(key,value,updated_at) VALUES(?,?,datetime('now')) "
            "ON CONFLICT(key) DO UPDATE SET value=excluded.value,updated_at=excluded.updated_at;",
            &error);
        if (!insert) return false;
        auto remove = SqlUtil::prepare(db, "DELETE FROM " + table + " WHERE key=?;", &error);
        if (!remove) return false;
        for (auto it = edits.cbegin(); it != edits.cend(); ++it) {
            auto &stmt = it.value().has_value() ? *insert : *remove;
            stmt.resetAndClear();
            SqlUtil::bindText(stmt, 1, it.key());
            if (it.value()) SqlUtil::bindText(stmt, 2, *it.value());
            if (!SqlUtil::execStmt(stmt, &error)) return false;
        }
        insert.reset();
        remove.reset();
        if (auto committed = tx->commit(); !committed) {
            error = SqlUtil::fromUtf8(committed.error());
            return false;
        }
        return true;
    }
    muzaiten::native::SqliteDb db;
    bool policyReady = false;
    bool checkpointDisabled = false;
};

std::mutex registryLock;
QHash<QString, std::weak_ptr<SettingsMirror>> registry;
}

class SettingsMirror::Impl final {
public:
    Impl(SettingsMirror *owner, QString path, Table table, QHash<QString, QString> values)
        : state(std::make_shared<MirrorState>())
    {
        state->owner = owner;
        state->path = std::move(path);
        state->table = table;
        state->values = std::move(values);
        // The mirror owns its writer's handle. The handle follows the mirror
        // to the application thread and lives until the mirror is destroyed,
        // so the finished handler, which runs on the mirror's thread, always
        // waits on this writer. The destructor joins the writer before
        // QObject deletes the handle with the mirror's other children.
        thread = new QThread(owner);
        thread->setObjectName(QStringLiteral("muzaiten-settings-writer"));
        worker = new SettingsWorker(state);
        worker->moveToThread(thread);
        QObject::connect(thread, &QThread::finished, owner, [state = state, owner, writer = thread.data()] {
            writer->wait();
            {
                std::unique_lock guard(state->lock);
                state->stopped = true;
            }
            emit owner->stopped();
        });
        QObject::connect(thread, &QThread::finished, worker, &QObject::deleteLater);
        thread->start();
    }
    std::shared_ptr<MirrorState> state;
    QPointer<QThread> thread;
    SettingsWorker *worker = nullptr;
};

std::shared_ptr<SettingsMirror> SettingsMirror::acquire(const QString &path, Table table,
                                                       QHash<QString, QString> initialValues)
{
    const std::filesystem::path rawPath = SqlUtil::fsPath(path);
    std::error_code ec;
    std::filesystem::path resolved = std::filesystem::canonical(rawPath, ec);
    if (ec) {
        ec.clear();
        resolved = std::filesystem::absolute(rawPath, ec).lexically_normal();
    }
    const QString absolute = SqlUtil::fromUtf8((ec ? rawPath : resolved).string());
    const QString key = absolute + (table == Table::State ? QStringLiteral(":state") : QStringLiteral(":library"));
    std::scoped_lock guard(registryLock);
    if (auto existing = registry.value(key).lock()) {
        std::shared_lock stateGuard(existing->m_impl->state->lock);
        if (!existing->m_impl->state->stopping && !existing->m_impl->state->stopped)
            return existing;
    }
    auto mirror = std::shared_ptr<SettingsMirror>(new SettingsMirror(absolute, table, std::move(initialValues)),
        [](SettingsMirror *instance) {
            if (instance->thread() == QThread::currentThread()) delete instance;
            else instance->deleteLater();
        });
    if (QCoreApplication::instance() && mirror->thread() != QCoreApplication::instance()->thread())
        mirror->moveToThread(QCoreApplication::instance()->thread());
    registry.insert(key, mirror);
    return mirror;
}

SettingsMirror::SettingsMirror(QString path, Table table, QHash<QString, QString> values)
    : m_impl(std::make_unique<Impl>(this, std::move(path), table, std::move(values))) {}

SettingsMirror::~SettingsMirror()
{
    stop();
    if (m_impl && m_impl->thread && m_impl->thread != QThread::currentThread()) {
        m_impl->thread->wait();
    }
}

QString SettingsMirror::setting(const QString &key, const QString &fallback) const
{
    std::shared_lock guard(m_impl->state->lock);
    return m_impl->state->values.value(key, fallback);
}

QStringList SettingsMirror::settingKeys(const QString &prefix) const
{
    std::shared_lock guard(m_impl->state->lock);
    QStringList keys;
    for (auto it = m_impl->state->values.cbegin(); it != m_impl->state->values.cend(); ++it)
        if (it.key().startsWith(prefix)) keys.push_back(it.key());
    keys.sort();
    return keys;
}

bool SettingsMirror::setSetting(const QString &key, const QString &value)
{
    if (key.isEmpty()) return false;
    {
        std::unique_lock guard(m_impl->state->lock);
        if (m_impl->state->stopping) return false;
        const std::uint64_t seq = ++m_impl->state->editSeq;
        m_impl->state->values.insert(key, value);
        m_impl->state->pending.insert(key, PendingEdit{value, seq});
        m_impl->state->keyEditSeq.insert(key, seq);
        ++m_impl->state->revision;
        // Queue while holding the edit lock, so stop/flush cannot overtake an
        // accepted edit's scheduling from a different thread.
        QMetaObject::invokeMethod(m_impl->worker, [worker = m_impl->worker] { worker->schedule(); }, Qt::QueuedConnection);
    }
    emit changed(key, value, false);
    return true;
}

void SettingsMirror::persistSetting(const QString &key, const QString &value,
                                    QObject *context, std::function<void(bool, QString)> done)
{
    QPointer<QObject> recipient(context ? context : this);
    QPointer<SettingsMirror> owner(this);
    if (key.isEmpty()) {
        if (recipient && done) {
            QMetaObject::invokeMethod(recipient, [recipient, done = std::move(done)] {
                if (recipient && done) done(false, QStringLiteral("Setting key is empty."));
            }, Qt::QueuedConnection);
        }
        return;
    }
    std::unique_lock guard(m_impl->state->lock);
    if (m_impl->state->stopping) {
        if (recipient && done) {
            QMetaObject::invokeMethod(recipient, [recipient, done = std::move(done)] {
                if (recipient && done) done(false, QStringLiteral("Settings store is shutting down."));
            }, Qt::QueuedConnection);
        }
        return;
    }
    const std::uint64_t mySeq = ++m_impl->state->editSeq;
    m_impl->state->keyEditSeq.insert(key, mySeq);
    const auto queuedRevision = m_impl->state->revision;
    QMetaObject::invokeMethod(m_impl->worker,
        [worker = m_impl->worker, state = m_impl->state, owner, recipient, key, value, mySeq, queuedRevision,
         done = std::move(done)]() mutable {
            QString error;
            bool alreadySupersededOnDisk = false;
            {
                std::shared_lock lock(state->lock);
                alreadySupersededOnDisk = state->persistedKeySeq.value(key, 0) > mySeq;
            }
            const bool ok = alreadySupersededOnDisk ? true : worker->persistSingle(key, value, error);
            Async::Revision committedRevision = queuedRevision;
            bool appliedToMemory = false;
            if (ok) {
                std::unique_lock lock(state->lock);
                auto &persistedSeq = state->persistedKeySeq[key];
                if (mySeq > persistedSeq) {
                    persistedSeq = mySeq;
                }
                const auto pendingIt = state->pending.find(key);
                if (pendingIt != state->pending.end() && pendingIt->seq < mySeq) {
                    state->pending.erase(pendingIt);
                }
                if (state->keyEditSeq.value(key, 0) == mySeq) {
                    state->values.insert(key, value);
                    ++state->revision;
                    committedRevision = state->revision;
                    appliedToMemory = true;
                } else {
                    committedRevision = state->revision;
                }
                if (state->pending.isEmpty()) {
                    state->persisted = committedRevision;
                }
            }
            if (owner) {
                QMetaObject::invokeMethod(owner, [owner, key, value, committedRevision, ok, appliedToMemory, error] {
                    if (!owner) return;
                    if (ok) {
                        if (appliedToMemory) {
                            emit owner->changed(key, value, false);
                        }
                        emit owner->persisted(committedRevision);
                    } else {
                        emit owner->writeFailed(committedRevision, error);
                    }
                }, Qt::QueuedConnection);
            }
            if (recipient && done) {
                QMetaObject::invokeMethod(recipient, [recipient, ok, error, done = std::move(done)] {
                    if (recipient && done) done(ok, error);
                }, Qt::QueuedConnection);
            }
        },
        Qt::QueuedConnection);
}

bool SettingsMirror::removeSetting(const QString &key)
{
    if (key.isEmpty()) return false;
    {
        std::unique_lock guard(m_impl->state->lock);
        if (m_impl->state->stopping) return false;
        const std::uint64_t seq = ++m_impl->state->editSeq;
        m_impl->state->values.remove(key);
        m_impl->state->pending.insert(key, PendingEdit{std::nullopt, seq});
        m_impl->state->keyEditSeq.insert(key, seq);
        ++m_impl->state->revision;
        QMetaObject::invokeMethod(m_impl->worker, [worker = m_impl->worker] { worker->schedule(); }, Qt::QueuedConnection);
    }
    emit changed(key, {}, true);
    return true;
}

Async::Revision SettingsMirror::revision() const { std::shared_lock guard(m_impl->state->lock); return m_impl->state->revision; }
Async::Revision SettingsMirror::persistedRevision() const { std::shared_lock guard(m_impl->state->lock); return m_impl->state->persisted; }

bool SettingsMirror::disableAutoCheckpoint()
{
    std::unique_lock guard(m_impl->state->lock);
    if (m_impl->state->stopping) return false;
    m_impl->state->autoCheckpointDisabled = true;
    const auto revision = m_impl->state->revision;
    const QPointer<SettingsMirror> owner(this);
    QMetaObject::invokeMethod(m_impl->worker, [worker = m_impl->worker, owner, revision] {
        QString error;
        if (!worker->applyPolicy(error) && owner)
            QMetaObject::invokeMethod(owner, [owner, revision, error] {
                if (owner) emit owner->writeFailed(revision, error);
            }, Qt::QueuedConnection);
    }, Qt::QueuedConnection);
    return true;
}

void SettingsMirror::flush(QObject *context, std::function<void(bool)> done)
{
    std::unique_lock guard(m_impl->state->lock);
    const auto revision = m_impl->state->revision;
    QPointer<QObject> recipient(context ? context : this);
    QPointer<SettingsMirror> owner(this);
    if (m_impl->state->stopping) {
        if (recipient) QMetaObject::invokeMethod(recipient, [done = std::move(done)] { if (done) done(false); }, Qt::QueuedConnection);
        return;
    }
    QMetaObject::invokeMethod(m_impl->worker, [worker = m_impl->worker, recipient, owner, revision, done = std::move(done)]() mutable {
        const bool ok = worker->drain();
        if (owner) QMetaObject::invokeMethod(owner, [owner, revision, ok] { if (owner) emit owner->flushFinished(revision, ok); }, Qt::QueuedConnection);
        if (recipient) QMetaObject::invokeMethod(recipient, [recipient, ok, done = std::move(done)] { if (recipient && done) done(ok); }, Qt::QueuedConnection);
    }, Qt::QueuedConnection);
}

void SettingsMirror::releaseCacheMemory()
{
    std::shared_lock guard(m_impl->state->lock);
    if (m_impl->state->stopping || m_impl->state->stopped) return;
    QMetaObject::invokeMethod(m_impl->worker, [worker = m_impl->worker] {
        worker->shrinkMemory();
    }, Qt::QueuedConnection);
}

void SettingsMirror::stop()
{
    std::unique_lock guard(m_impl->state->lock);
    if (m_impl->state->stopped) {
        QMetaObject::invokeMethod(this, [this] { emit stopped(); }, Qt::QueuedConnection);
        return;
    }
    if (m_impl->state->stopping) return;
    m_impl->state->stopping = true;
    QMetaObject::invokeMethod(m_impl->worker, [worker = m_impl->worker, thread = m_impl->thread] {
        worker->drain();
        worker->closeDb();
        if (thread) thread->quit();
    }, Qt::QueuedConnection);
}

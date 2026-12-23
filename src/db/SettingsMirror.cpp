#include "db/SettingsMirror.h"
#include "db/SqlUtil.h"
#include "native/EventLoop.h"
#include "native/SqliteDb.h"

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <mutex>
#include <optional>
#include <pthread.h>
#include <shared_mutex>
#include <thread>
#include <unordered_map>
#include <utility>

namespace {
struct PendingEdit {
    std::optional<std::string> value;
    std::uint64_t seq = 0;
};

std::uint64_t seqOrZero(const std::unordered_map<std::string, std::uint64_t> &map, const std::string &key)
{
    const auto it = map.find(key);
    return it != map.end() ? it->second : 0;
}

struct MirrorState {
    std::shared_mutex lock;
    std::unordered_map<std::string, std::string> values;
    std::unordered_map<std::string, PendingEdit> pending;
    std::unordered_map<std::string, std::uint64_t> keyEditSeq;
    std::unordered_map<std::string, std::uint64_t> persistedKeySeq;
    std::uint64_t editSeq = 0;
    Async::Revision revision = 0;
    Async::Revision persisted = 0;
    bool stopping = false;
    bool stopped = false;
    bool autoCheckpointDisabled = false;
    std::string path;
    SettingsMirror::Table table;
    SettingsMirror *owner = nullptr;
    muzaiten::native::AliveToken ownerAlive;
    muzaiten::native::EventLoop *ownerLoop = nullptr;
};

class SettingsWorker final {
public:
    SettingsWorker(std::shared_ptr<MirrorState> sharedState, muzaiten::native::EventLoop &loop)
        : state(std::move(sharedState))
        , timer(loop)
        , idleCloseTimer(loop)
    {
        timer.setSingleShot(true);
        timer.setInterval(250);
        timer.onTimeout([this] { drain(); });

        idleCloseTimer.setSingleShot(true);
        idleCloseTimer.setInterval(30000);
        idleCloseTimer.onTimeout([this] {
            std::shared_lock guard(state->lock);
            if (!state->pending.empty()) return;
            guard.unlock();
            closeDb();
        });
    }

    ~SettingsWorker()
    {
        closeDb();
    }

    void closeDb()
    {
        timer.stop();
        idleCloseTimer.stop();
        db.close();
        policyReady = false;
        checkpointDisabled = false;
    }

    void shrinkMemory()
    {
        if (!db.isOpen()) return;
        {
            std::shared_lock guard(state->lock);
            if (state->pending.empty()) {
                guard.unlock();
                closeDb();
                return;
            }
        }
        (void)db.exec("PRAGMA shrink_memory;");
    }

    void schedule()
    {
        idleCloseTimer.stop();
        if (!timer.isActive()) timer.start();
    }

    bool drain()
    {
        timer.stop();
        idleCloseTimer.stop();
        std::unordered_map<std::string, PendingEdit> pendingEdits;
        Async::Revision revision;
        {
            std::unique_lock guard(state->lock);
            pendingEdits.swap(state->pending);
            revision = state->revision;
        }
        std::unordered_map<std::string, std::optional<std::string>> edits;
        {
            std::shared_lock guard(state->lock);
            for (const auto &[k, pe] : pendingEdits) {
                if (seqOrZero(state->persistedKeySeq, k) < pe.seq) {
                    edits[k] = pe.value;
                }
            }
        }
        std::string error;
        bool ok = true;
        if (!edits.empty()) {
            ok = open(error) && persist(edits, error);
            std::unique_lock guard(state->lock);
            if (ok) {
                for (const auto &[k, pe] : pendingEdits) {
                    if (edits.contains(k)) {
                        auto &persistedSeq = state->persistedKeySeq[k];
                        if (pe.seq > persistedSeq) {
                            persistedSeq = pe.seq;
                        }
                    }
                }
                if (state->pending.empty()) {
                    state->persisted = revision;
                }
            } else {
                for (const auto &[k, pe] : pendingEdits) {
                    if (!state->pending.contains(k)
                        && seqOrZero(state->persistedKeySeq, k) < pe.seq) {
                        state->pending[k] = pe;
                    }
                }
            }
        } else if (!pendingEdits.empty()) {
            std::unique_lock guard(state->lock);
            if (state->pending.empty()) {
                state->persisted = revision;
            }
        }
        if (db.isOpen()) {
            std::shared_lock guard(state->lock);
            if (state->pending.empty()) idleCloseTimer.start();
        }
        if (state->ownerLoop != nullptr && state->ownerAlive.alive()) {
            auto *owner = state->owner;
            muzaiten::native::postGuarded(*state->ownerLoop, state->ownerAlive, [owner, revision, ok, error]() {
                if (ok) owner->persisted(revision);
                else owner->writeFailed(revision, error);
            });
        }
        // A failed write stays pending for an explicit flush or a later edit.
        // Retrying on a timer would hide a persistent storage failure in a loop.
        return ok;
    }

    bool persistSingle(const std::string &key, const std::string &value, std::string &error)
    {
        idleCloseTimer.stop();
        if (!open(error)) {
            return false;
        }
        std::unordered_map<std::string, std::optional<std::string>> single;
        single[key] = value;
        const bool ok = persist(single, error);
        if (db.isOpen()) {
            std::shared_lock guard(state->lock);
            if (state->pending.empty()) idleCloseTimer.start();
        }
        return ok;
    }

    bool applyPolicy(std::string &error)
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
    muzaiten::native::NativeTimer timer;
    muzaiten::native::NativeTimer idleCloseTimer;

private:
    bool open(std::string &error)
    {
        if (db.isOpen()) return applyPolicy(error);
        muzaiten::native::SqliteOpenOptions opts;
        opts.readOnly = false;
        opts.createIfMissing = true;
        opts.walMode = false;
        opts.foreignKeys = false;
        opts.synchronousNormal = false;
        opts.busyTimeoutMs = 5000;
        auto opened = muzaiten::native::SqliteDb::open(std::filesystem::path(state->path), opts);
        if (!opened) {
            error = opened.error();
            return false;
        }
        db = std::move(*opened);
        return applyPolicy(error);
    }

    bool persist(const std::unordered_map<std::string, std::optional<std::string>> &edits, std::string &error)
    {
        auto tx = muzaiten::native::SqliteTransaction::begin(db, muzaiten::native::SqliteTransaction::Mode::Immediate);
        if (!tx) {
            error = tx.error();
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
        for (const auto &[k, v] : edits) {
            auto &stmt = v.has_value() ? *insert : *remove;
            stmt.resetAndClear();
            stmt.bind(1, k);
            if (v) stmt.bind(2, *v);
            if (!SqlUtil::execStmt(stmt, &error)) return false;
        }
        insert.reset();
        remove.reset();
        if (auto committed = tx->commit(); !committed) {
            error = committed.error();
            return false;
        }
        return true;
    }

    muzaiten::native::SqliteDb db;
    bool policyReady = false;
    bool checkpointDisabled = false;
};

std::mutex registryLock;
std::unordered_map<std::string, std::weak_ptr<SettingsMirror>> registry;
} // namespace

class SettingsMirror::Impl final {
public:
    Impl(SettingsMirror *owner, muzaiten::native::AliveToken ownerAlive,
         std::string path, Table table, std::unordered_map<std::string, std::string> values)
        : state(std::make_shared<MirrorState>())
        , worker(std::make_unique<SettingsWorker>(state, workerLoop))
    {
        state->owner = owner;
        state->ownerAlive = std::move(ownerAlive);
        state->ownerLoop = &muzaiten::native::EventLoop::requireCurrent();
        state->path = std::move(path);
        state->table = table;
        state->values = std::move(values);

        workerThread = std::jthread([this]() {
            ::pthread_setname_np(::pthread_self(), "mzt-settings");
            workerLoop.run();
            worker->closeDb();
            {
                std::unique_lock guard(state->lock);
                state->stopped = true;
            }
            if (state->ownerLoop != nullptr && state->ownerAlive.alive()) {
                auto *ownerPtr = state->owner;
                muzaiten::native::postGuarded(*state->ownerLoop, state->ownerAlive, [ownerPtr]() {
                    ownerPtr->stopped();
                });
            }
        });
    }

    ~Impl()
    {
        {
            std::unique_lock guard(state->lock);
            if (!state->stopping && !state->stopped) {
                state->stopping = true;
                workerLoop.post([this]() {
                    worker->drain();
                    worker->closeDb();
                    workerLoop.quit();
                });
            } else if (!state->stopped) {
                workerLoop.wakeup();
            }
        }
        if (workerThread.joinable() && std::this_thread::get_id() != workerThread.get_id()) {
            workerThread.join();
        }
        worker.reset();
    }

    std::shared_ptr<MirrorState> state;
    muzaiten::native::EventLoop workerLoop;
    std::unique_ptr<SettingsWorker> worker;
    std::jthread workerThread;
};

std::shared_ptr<SettingsMirror> SettingsMirror::acquire(const std::string &path, Table table,
                                                       std::unordered_map<std::string, std::string> initialValues)
{
    const std::filesystem::path rawPath(path);
    std::error_code ec;
    std::filesystem::path resolved = std::filesystem::canonical(rawPath, ec);
    if (ec) {
        ec.clear();
        resolved = std::filesystem::absolute(rawPath, ec).lexically_normal();
    }
    const std::string absolute = (ec ? rawPath : resolved).string();
    const std::string key = absolute + (table == Table::State ? ":state" : ":library");
    std::scoped_lock guard(registryLock);
    if (const auto it = registry.find(key); it != registry.end()) {
        if (auto existing = it->second.lock()) {
            std::shared_lock stateGuard(existing->m_impl->state->lock);
            if (!existing->m_impl->state->stopping && !existing->m_impl->state->stopped)
                return existing;
        }
    }
    auto mirror = std::shared_ptr<SettingsMirror>(new SettingsMirror(absolute, table, std::move(initialValues)));
    registry[key] = mirror;
    return mirror;
}

SettingsMirror::SettingsMirror(std::string path, Table table, std::unordered_map<std::string, std::string> values)
    : m_impl(std::make_unique<Impl>(this, m_alive.token(), std::move(path), table, std::move(values)))
{
}

SettingsMirror::~SettingsMirror()
{
    m_alive.invalidate();
    m_impl.reset();
}

std::string SettingsMirror::setting(const std::string &key, const std::string &fallback) const
{
    std::shared_lock guard(m_impl->state->lock);
    const auto it = m_impl->state->values.find(key);
    return it != m_impl->state->values.end() ? it->second : fallback;
}

std::vector<std::string> SettingsMirror::settingKeys(const std::string &prefix) const
{
    std::shared_lock guard(m_impl->state->lock);
    std::vector<std::string> keys;
    for (const auto &[k, v] : m_impl->state->values) {
        (void)v;
        if (k.starts_with(prefix)) keys.push_back(k);
    }
    std::sort(keys.begin(), keys.end());
    return keys;
}

bool SettingsMirror::setSetting(const std::string &key, const std::string &value)
{
    if (key.empty()) return false;
    {
        std::unique_lock guard(m_impl->state->lock);
        if (m_impl->state->stopping) return false;
        const std::uint64_t seq = ++m_impl->state->editSeq;
        m_impl->state->values[key] = value;
        m_impl->state->pending[key] = PendingEdit{value, seq};
        m_impl->state->keyEditSeq[key] = seq;
        ++m_impl->state->revision;
        // Queue while holding the edit lock, so stop/flush cannot overtake an
        // accepted edit's scheduling from a different thread.
        auto *worker = m_impl->worker.get();
        m_impl->workerLoop.post([worker]() { worker->schedule(); });
    }
    changed(key, value, false);
    return true;
}

void SettingsMirror::persistSetting(const std::string &key, const std::string &value,
                                    muzaiten::native::AliveToken context, std::function<void(bool, std::string)> done)
{
    auto *ownerLoop = m_impl->state->ownerLoop;
    const auto ownerAlive = m_alive.token();
    const auto postDone = [ownerLoop, ownerAlive, context](std::function<void()> fn) {
        if (!context.isEmpty()) {
            muzaiten::native::postGuarded(*ownerLoop, context, std::move(fn));
        } else {
            muzaiten::native::postGuarded(*ownerLoop, ownerAlive, std::move(fn));
        }
    };
    if (key.empty()) {
        if (done) {
            postDone([done = std::move(done)]() mutable {
                done(false, "Setting key is empty.");
            });
        }
        return;
    }
    std::unique_lock guard(m_impl->state->lock);
    if (m_impl->state->stopping) {
        if (done) {
            postDone([done = std::move(done)]() mutable {
                done(false, "Settings store is shutting down.");
            });
        }
        return;
    }
    const std::uint64_t mySeq = ++m_impl->state->editSeq;
    m_impl->state->keyEditSeq[key] = mySeq;
    const auto queuedRevision = m_impl->state->revision;
    auto *worker = m_impl->worker.get();
    auto state = m_impl->state;
    auto *owner = this;
    m_impl->workerLoop.post(
        [worker, state, owner, ownerAlive, ownerLoop, context, key, value, mySeq, queuedRevision,
         done = std::move(done)]() mutable {
            std::string error;
            bool alreadySupersededOnDisk = false;
            {
                std::shared_lock lock(state->lock);
                alreadySupersededOnDisk = seqOrZero(state->persistedKeySeq, key) > mySeq;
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
                if (pendingIt != state->pending.end() && pendingIt->second.seq < mySeq) {
                    state->pending.erase(pendingIt);
                }
                if (seqOrZero(state->keyEditSeq, key) == mySeq) {
                    state->values[key] = value;
                    ++state->revision;
                    committedRevision = state->revision;
                    appliedToMemory = true;
                } else {
                    committedRevision = state->revision;
                }
                if (state->pending.empty()) {
                    state->persisted = committedRevision;
                }
            }
            if (ownerAlive.alive()) {
                muzaiten::native::postGuarded(*ownerLoop, ownerAlive,
                                              [owner, key, value, committedRevision, ok, appliedToMemory, error]() {
                    if (ok) {
                        if (appliedToMemory) {
                            owner->changed(key, value, false);
                        }
                        owner->persisted(committedRevision);
                    } else {
                        owner->writeFailed(committedRevision, error);
                    }
                });
            }
            if (done) {
                const auto deliveryToken = !context.isEmpty() ? context : ownerAlive;
                muzaiten::native::postGuarded(*ownerLoop, deliveryToken, [ok, error, done = std::move(done)]() mutable {
                    done(ok, error);
                });
            }
        });
}

bool SettingsMirror::removeSetting(const std::string &key)
{
    if (key.empty()) return false;
    {
        std::unique_lock guard(m_impl->state->lock);
        if (m_impl->state->stopping) return false;
        const std::uint64_t seq = ++m_impl->state->editSeq;
        m_impl->state->values.erase(key);
        m_impl->state->pending[key] = PendingEdit{std::nullopt, seq};
        m_impl->state->keyEditSeq[key] = seq;
        ++m_impl->state->revision;
        auto *worker = m_impl->worker.get();
        m_impl->workerLoop.post([worker]() { worker->schedule(); });
    }
    changed(key, {}, true);
    return true;
}

Async::Revision SettingsMirror::revision() const
{
    std::shared_lock guard(m_impl->state->lock);
    return m_impl->state->revision;
}

Async::Revision SettingsMirror::persistedRevision() const
{
    std::shared_lock guard(m_impl->state->lock);
    return m_impl->state->persisted;
}

bool SettingsMirror::disableAutoCheckpoint()
{
    std::unique_lock guard(m_impl->state->lock);
    if (m_impl->state->stopping) return false;
    m_impl->state->autoCheckpointDisabled = true;
    const auto revision = m_impl->state->revision;
    auto *worker = m_impl->worker.get();
    auto *owner = this;
    auto *ownerLoop = m_impl->state->ownerLoop;
    const auto ownerAlive = m_alive.token();
    m_impl->workerLoop.post([worker, owner, ownerLoop, ownerAlive, revision]() {
        std::string error;
        if (!worker->applyPolicy(error) && ownerAlive.alive()) {
            muzaiten::native::postGuarded(*ownerLoop, ownerAlive, [owner, revision, error]() {
                owner->writeFailed(revision, error);
            });
        }
    });
    return true;
}

void SettingsMirror::flush(muzaiten::native::AliveToken context, std::function<void(bool)> done)
{
    std::unique_lock guard(m_impl->state->lock);
    const auto revision = m_impl->state->revision;
    auto *ownerLoop = m_impl->state->ownerLoop;
    const auto ownerAlive = m_alive.token();
    const auto deliveryToken = !context.isEmpty() ? context : ownerAlive;
    if (m_impl->state->stopping) {
        if (done) {
            muzaiten::native::postGuarded(*ownerLoop, deliveryToken, [done = std::move(done)]() mutable {
                done(false);
            });
        }
        return;
    }
    auto *worker = m_impl->worker.get();
    auto *owner = this;
    m_impl->workerLoop.post([worker, owner, ownerLoop, ownerAlive, deliveryToken, revision, done = std::move(done)]() mutable {
        const bool ok = worker->drain();
        if (ownerAlive.alive()) {
            muzaiten::native::postGuarded(*ownerLoop, ownerAlive, [owner, revision, ok]() {
                owner->flushFinished(revision, ok);
            });
        }
        if (done) {
            muzaiten::native::postGuarded(*ownerLoop, deliveryToken, [ok, done = std::move(done)]() mutable {
                done(ok);
            });
        }
    });
}

void SettingsMirror::releaseCacheMemory()
{
    std::shared_lock guard(m_impl->state->lock);
    if (m_impl->state->stopping || m_impl->state->stopped) return;
    auto *worker = m_impl->worker.get();
    m_impl->workerLoop.post([worker]() {
        worker->shrinkMemory();
    });
}

void SettingsMirror::stop()
{
    std::unique_lock guard(m_impl->state->lock);
    if (m_impl->state->stopped) {
        auto *owner = this;
        muzaiten::native::postGuarded(*m_impl->state->ownerLoop, m_alive.token(), [owner]() {
            owner->stopped();
        });
        return;
    }
    if (m_impl->state->stopping) return;
    m_impl->state->stopping = true;
    auto *worker = m_impl->worker.get();
    auto *workerLoop = &m_impl->workerLoop;
    m_impl->workerLoop.post([worker, workerLoop]() {
        worker->drain();
        worker->closeDb();
        workerLoop->quit();
    });
}

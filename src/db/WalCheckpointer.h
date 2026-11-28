#pragma once

#include "app/StoreFile.h"

#include <QString>
#include <QThread>

#include <chrono>
#include <functional>
#include <memory>
#include <atomic>

class WalCheckpointWorker;

// Checkpoints WAL-mode SQLite databases from its own thread, for stores whose
// writes run on a runtime connection with automatic checkpointing turned off. A
// checkpoint copies the WAL into the database and syncs both, and the first
// commit after a complete one restarts the WAL and syncs its header; here both
// happen on this thread instead of inside an interactive write.
//
// Watched connections install a SQLite WAL commit hook: once a commit brings
// the WAL to kForcedCheckpointFrames, the checkpointer wakes immediately rather
// than waiting for the poll timer. If a burst reaches kMaxWalFrames before that
// pass finishes, non-GUI writers wait for the checkpointer thread to confirm
// progress through the commit. If a concurrent reader snapshot prevents PASSIVE
// checkpoint completion, the checkpointer distinguishes the attempt from
// durability progress, retries briefly within a bounded wait budget so
// reader-dependent callers never deadlock, keeps a short retry timer armed to
// drain the WAL promptly once readers finish, and reports CommitOutcome::BlockedByReader
// via notifyWalCommit() and slotStatus(). GUI-thread writes never wait and
// return CommitOutcome::DeferredGui. Between forced checkpoints, each poll
// interval checkpoints (PASSIVE) a WAL of kIdleCheckpointFrames frames or more
// once commits by other connections pause. A checkpoint that copied every frame
// is followed by a one-frame write that restarts the WAL and truncates it, so
// the next write on the runtime thread appends without syncing.
//
// Another connection may write the same database with its automatic
// checkpoints on (the library's scan writer): a checkpoint that finds one of
// its checkpoints running is skipped, and so is a restart that finds it
// holding the write lock.
class WalCheckpointer final {
public:
    enum class CommitOutcome {
        BelowThreshold,
        Checkpointed,
        BlockedByReader,
        DeferredGui,
        Unavailable,
    };
    struct SlotStatus {
        bool watched = false;
        int lastLogFrames = 0;
        int lastCheckpointedFrames = 0;
        CommitOutcome lastOutcome = CommitOutcome::BelowThreshold;
        quint64 requestedEpoch = 0;
        quint64 attemptEpoch = 0;
        quint64 checkpointedEpoch = 0;
    };

    static constexpr int kIdleCheckpointFrames = 500;
    static constexpr int kForcedCheckpointFrames = 900;
    static constexpr int kMaxWalFrames = 1000;

    explicit WalCheckpointer(std::chrono::milliseconds pollInterval = std::chrono::seconds(1));
    ~WalCheckpointer();

    WalCheckpointer(const WalCheckpointer &) = delete;
    WalCheckpointer &operator=(const WalCheckpointer &) = delete;

    // Opens this thread's connection to the database at path. True once the
    // database is checkpointed from here; only then may its writer turn off
    // automatic checkpointing.
    bool watch(const StoreFile &file);
    // Called from a watched connection's SQLite WAL commit hook. Wakes the
    // checkpointer thread immediately once the WAL reaches the forced threshold
    // and enforces the kMaxWalFrames durability boundary for non-GUI writers.
    static CommitOutcome notifyWalCommit(const QString &databasePath, int walFrames);
    // Returns the latest checkpoint attempt/progress status for a watched store.
    static SlotStatus slotStatus(const StoreFile &file);
    // Optional synchronization hook invoked on the worker thread immediately
    // after PRAGMA wal_checkpoint(PASSIVE) returns and before publishing the
    // attempt/progress epochs, used by tests to exercise exact interleavings.
    static void setAfterCheckpointHookForTest(std::function<void(const QString &databasePath, bool fromPoll)> hook);
    // Returns without joining. Completion follows worker cleanup and thread exit.
    void shutdown(QObject *context, std::function<void()> done = {});
    bool isStopped() const;
    bool isIdleTimerActiveForTest() const;

private:
    struct State;
    std::shared_ptr<State> m_state;
    bool m_shutdownRequested = false;
    QThread *m_thread = nullptr;
    WalCheckpointWorker *m_worker = nullptr;
};

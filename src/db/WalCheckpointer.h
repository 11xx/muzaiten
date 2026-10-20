#pragma once

#include <QString>
#include <QThread>

#include <chrono>

class WalCheckpointWorker;

// Checkpoints WAL-mode SQLite databases from its own thread, for stores whose
// writes run on the GUI thread with automatic checkpointing turned off. A
// checkpoint copies the WAL into the database and syncs both, and the first
// commit after a complete one restarts the WAL and syncs its header; here both
// happen on this thread instead of inside an interactive write.
//
// Every poll interval, each watched database is checked for commits by other
// connections. Once its writes pause for a whole interval, a PASSIVE
// checkpoint runs; one that copied every frame is followed by a one-frame
// write that restarts the WAL, so the next write on the GUI thread appends
// without syncing. Writes that never pause are checkpointed after
// kMaxDeferredPolls intervals, so the WAL is synced at least that often while
// they last.
class WalCheckpointer final {
public:
    static constexpr int kMaxDeferredPolls = 30;

    explicit WalCheckpointer(std::chrono::milliseconds pollInterval = std::chrono::seconds(1));
    ~WalCheckpointer();

    WalCheckpointer(const WalCheckpointer &) = delete;
    WalCheckpointer &operator=(const WalCheckpointer &) = delete;

    // Opens this thread's connection to the database at path. True once the
    // database is checkpointed from here; only then may its writer turn off
    // automatic checkpointing.
    bool watch(const QString &path);

private:
    QThread m_thread;
    WalCheckpointWorker *m_worker = nullptr;
};

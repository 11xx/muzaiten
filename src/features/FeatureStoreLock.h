#pragma once

#include <cstdint>
#include <string>

// Writer-lock identity and POSIX RAII lockfile for a feature store (and other
// local single-writer stores). Every spelling that reaches one database file
// (directory or file symlinks, relative paths, and symlinks to a store or
// directory that does not exist yet) takes the same lock path. Hard links name
// one inode through two paths; they are not resolved and do not share a lock.
namespace FeatureStoreLock {

// Absolute path of the store with every symlink replaced by its target, whether
// or not the target exists. Names that do not exist are kept, and `.` and `..`
// among them are applied lexically, as realpath -m applies them. Returns an empty
// string when the path cannot be resolved, such as a symlink cycle: no
// coordinate is safe to lock on in that case.
std::string identity(const std::string &storePath);

// identity(storePath) with ".lock" appended, or an empty string when identity()
// is empty.
std::string lockPath(const std::string &storePath);

// Creates the directory that holds identity(storePath) when it is absent, so the
// writer lock can exist before the first write creates the store. Returns false
// when the path does not resolve or the directory cannot be created.
bool prepareDirectory(const std::string &storePath);

// Exclusive advisory + O_CREAT|O_EXCL RAII file lock with three-line owner
// record (PID / executable name / hostname + flock(LOCK_EX)). Automatically
// recovers stale locks whose owner process died or released its advisory flock.
class FileLock final {
public:
    enum class Error {
        None,
        LockFailed,
        PermissionError,
        UnknownError,
    };

    explicit FileLock(const std::string &path);
    ~FileLock();

    FileLock(const FileLock &) = delete;
    FileLock &operator=(const FileLock &) = delete;

    // Attempts to acquire the lock, retrying up to timeoutMs (0 = single probe).
    bool tryLock(int timeoutMs = 0);
    void unlock() noexcept;

    [[nodiscard]] bool isLocked() const noexcept { return m_fd >= 0; }
    [[nodiscard]] Error error() const noexcept { return m_error; }
    [[nodiscard]] std::string errorString() const;

private:
    bool tryCreateExclusive();
    bool tryRemoveStale();

    std::string m_path;
    int m_fd = -1;
    std::uint64_t m_dev = 0;
    std::uint64_t m_ino = 0;
    Error m_error = Error::None;
};

// Largest write-ahead log that stays beside an idle store. SQLite reads a whole
// log when a store is first opened after a restart.
constexpr std::int64_t idleLogBytes = 8 * 1024 * 1024;

// Folds the log of a store back into it and empties the log when it is larger
// than `keepBytes`. A writer cannot do that at its end while a player reads the
// store, and the player opens it for reading only, so the log of a long analysis
// would stay for good. Returns false, without waiting, when an analysis holds
// the writer lock or a reader holds a snapshot.
bool shrinkLog(const std::string &storePath, std::int64_t keepBytes = idleLogBytes);

} // namespace FeatureStoreLock

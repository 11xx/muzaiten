#include "db/StoreSnapshot.h"

#include "native/Fs.h"
#include "native/SqliteDb.h"

#include <fcntl.h>
#include <sqlite3.h>
#include <unistd.h>

#include <format>
#include <optional>
#include <vector>

namespace StoreSnapshot {
namespace {

using muzaiten::native::SqliteDb;
using muzaiten::native::SqliteOpenOptions;
namespace fs = std::filesystem;

// 1 MiB at the default page size, so a cancel is noticed quickly.
constexpr int pagesPerStep = 256;

std::unexpected<std::string> failure(const fs::path &file, std::string_view detail)
{
    return std::unexpected(std::format("{}: {}", file.filename().string(), detail));
}

std::expected<SqliteDb, std::string> openLive(const fs::path &file, int busyTimeoutMs)
{
    SqliteOpenOptions options;
    options.createIfMissing = false;
    options.walMode = false;
    options.foreignKeys = false;
    options.synchronousNormal = false;
    options.busyTimeoutMs = busyTimeoutMs;
    return SqliteDb::open(file, options);
}

// A dangling reference is left alone. The program lives with it, and refusing
// the copy would leave the listener without any backup.
std::expected<void, std::string> checkOpen(SqliteDb &db)
{
    auto statement = db.prepare("PRAGMA quick_check(1)");
    if (!statement) return std::unexpected(statement.error());
    const auto row = statement->step();
    if (!row) return std::unexpected(row.error());
    if (!*row || statement->columnText(0) != "ok")
        return std::unexpected("the database is damaged: " + statement->columnText(0));
    return {};
}

// Nobody else knows the copy yet. Opening it without SQLite's file locks lets
// it live on a phone or network folder that has none.
std::expected<SqliteDb, std::string> openCopy(const fs::path &file, bool readOnly)
{
    SqliteOpenOptions options;
    options.readOnly = readOnly;
    options.createIfMissing = false;
    options.walMode = false;
    options.foreignKeys = false;
    options.synchronousNormal = false;
    options.openUri = true;
    std::error_code ec;
    const auto address = "file:" + muzaiten::native::percentEncodePath(fs::absolute(file, ec).string())
        + (readOnly ? "?immutable=1" : "?vfs=unix-none");
    return SqliteDb::open(address, options);
}

std::expected<void, std::string> syncFile(const fs::path &file)
{
    const int fd = ::open(file.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) return std::unexpected(std::string("cannot open the copy to sync it"));
    const bool synced = ::fsync(fd) == 0;
    ::close(fd);
    if (!synced) return std::unexpected(std::string("cannot sync the copy"));
    return {};
}

std::expected<void, std::string> copyPinned(const SqliteDb &source, const fs::path &destination, const Options &options)
{
    // Claim the name first, because SQLite would open and overwrite an existing file.
    const int claimed = ::open(destination.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (claimed < 0) return std::unexpected(std::string("the destination exists or cannot be created"));
    ::close(claimed);

    auto output = openCopy(destination, false);
    if (!output) return std::unexpected(output.error());
    // The copy starts out in WAL mode, which needs shared memory unless one
    // connection owns the file.
    if (auto owned = output->exec("PRAGMA locking_mode = EXCLUSIVE"); !owned) return owned;
    auto *backup = ::sqlite3_backup_init(output->raw(), "main", source.raw(), "main");
    if (backup == nullptr) return std::unexpected(output->lastError());
    int step = SQLITE_OK;
    bool stopped = false;
    while (step == SQLITE_OK) {
        if (options.cancelled && options.cancelled()) {
            stopped = true;
            break;
        }
        step = ::sqlite3_backup_step(backup, pagesPerStep);
    }
    const int finished = ::sqlite3_backup_finish(backup);
    if (stopped) return std::unexpected(std::string("cancelled"));
    if (step != SQLITE_DONE) return std::unexpected(std::string(::sqlite3_errstr(step)));
    if (finished != SQLITE_OK) return std::unexpected(std::string(::sqlite3_errstr(finished)));

    // The copied header still asks for a WAL. A finished copy has no companions.
    if (auto single = output->exec("PRAGMA journal_mode = DELETE"); !single) return single;
    if (auto intact = checkOpen(*output); !intact) return intact;
    output->close();
    return syncFile(destination);
}

} // namespace

std::expected<Result, std::string> copyTogether(std::span<const Copy> copies, const Options &options)
{
    Result result;
    std::vector<SqliteDb> pinned;
    pinned.reserve(copies.size());
    {
        std::vector<SqliteDb> writers;
        writers.reserve(copies.size());
        // Open everything before the first lock, so that the writers wait for
        // the locks and the pins alone.
        for (const auto &copy : copies) {
            auto writer = openLive(copy.source, options.busyTimeoutMs);
            if (!writer) return failure(copy.source, writer.error());
            auto reader = openLive(copy.source, options.busyTimeoutMs);
            if (!reader) return failure(copy.source, reader.error());
            writers.push_back(std::move(*writer));
            pinned.push_back(std::move(*reader));
        }
        std::optional<std::chrono::steady_clock::time_point> firstLock;
        for (std::size_t i = 0; i < copies.size(); ++i) {
            if (auto locked = writers[i].exec("BEGIN IMMEDIATE"); !locked)
                return failure(copies[i].source, locked.error());
            if (!firstLock) firstLock = std::chrono::steady_clock::now();
        }
        for (std::size_t i = 0; i < copies.size(); ++i) {
            // BEGIN alone is deferred. The read takes the snapshot.
            if (auto begun = pinned[i].exec("BEGIN; SELECT COUNT(*) FROM sqlite_schema"); !begun)
                return failure(copies[i].source, begun.error());
        }
        for (auto &writer : writers) (void)writer.exec("ROLLBACK");
        if (firstLock) {
            result.writersHeld = std::chrono::duration_cast<std::chrono::microseconds>(
                std::chrono::steady_clock::now() - *firstLock);
        }
    }

    for (std::size_t i = 0; i < copies.size(); ++i) {
        const auto copied = copyPinned(pinned[i], copies[i].destination, options);
        std::error_code ec;
        if (!copied) {
            // The failed name may belong to someone else, so remove it only if it was claimed here.
            const bool foreign = copied.error().starts_with("the destination exists");
            for (std::size_t made = 0; made < i + (foreign ? 0U : 1U); ++made) fs::remove(copies[made].destination, ec);
            return failure(copies[i].source, copied.error());
        }
        // Let the checkpointer reclaim this store's WAL while the others are copied.
        pinned[i].close();
        result.bytes += fs::file_size(copies[i].destination, ec);
    }
    return result;
}

std::expected<void, std::string> check(const std::filesystem::path &file)
{
    auto db = openCopy(file, true);
    if (!db) return failure(file, db.error());
    if (auto intact = checkOpen(*db); !intact) return failure(file, intact.error());
    return {};
}

} // namespace StoreSnapshot

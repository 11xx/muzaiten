#include "AdapterDatabase.h"

#include <cerrno>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace muzaiten::musicdata {
namespace {

constexpr auto applicationId = 0x4d444d41;

void validateDirectory(const std::filesystem::path &state)
{
    struct stat info {};
    requireRule(::lstat(state.c_str(), &info) == 0 && S_ISDIR(info.st_mode)
        && info.st_uid == geteuid() && !(info.st_mode & (S_IWGRP | S_IWOTH)), "ADAPTER-IO");
}

void createPrivateFile(const std::filesystem::path &file)
{
    const auto fd = ::open(file.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd >= 0)
        requireRule(::close(fd) == 0, "ADAPTER-IO");
    else
        requireRule(errno == EEXIST, "ADAPTER-IO");
}

void validateFile(const std::filesystem::path &file)
{
    struct stat info {};
    requireRule(::lstat(file.c_str(), &info) == 0 && S_ISREG(info.st_mode) && info.st_uid == geteuid()
        && !(info.st_mode & (S_IRWXG | S_IRWXO)) && info.st_nlink == 1, "ADAPTER-IO");
}

}

AdapterDatabase::AdapterDatabase(const std::filesystem::path &state, const TransformContext &context,
    bool initialize) : cancelled(context.options.cancelled)
{
    checkpoint();
    requireRule(!state.empty(), "ADAPTER-IO");
    if (initialize && ::mkdir(state.c_str(), 0700) != 0)
        requireRule(errno == EEXIST, "ADAPTER-IO");
    validateDirectory(state);
    const auto file = state / "music-data.sqlite3";
    if (initialize)
        createPrivateFile(file);
    validateFile(file);
    sqlite3 *handle = nullptr;
    // A reader may need to recover a hot rollback journal before reading.
    const auto status = sqlite3_open_v2(file.c_str(), &handle, SQLITE_OPEN_READWRITE | SQLITE_OPEN_NOFOLLOW, nullptr);
    db.reset(handle);
    check(status);
    check(sqlite3_busy_handler(handle, [](void *owner, int attempt) {
        const auto &ownerDb = *static_cast<AdapterDatabase *>(owner);
        if (attempt >= 1500 || (ownerDb.cancelled && ownerDb.cancelled()))
            return 0;
        sqlite3_sleep(20);
        return 1;
    }, this));
    sqlite3_progress_handler(handle, 10000, [](void *owner) {
        const auto &ownerDb = *static_cast<AdapterDatabase *>(owner);
        return ownerDb.cancelled && ownerDb.cancelled() ? 1 : 0;
    }, this);
    execute("PRAGMA trusted_schema=OFF; PRAGMA foreign_keys=ON; PRAGMA synchronous=FULL; PRAGMA temp_store=FILE");
}

void AdapterDatabase::checkpoint() const
{
    requireRule(!cancelled || !cancelled(), "CANCELLED");
}

void AdapterDatabase::check(int status) const
{
    if (status == SQLITE_OK)
        return;
    checkpoint();
    const int primary = status & 0xff;
    if (primary == SQLITE_FULL || primary == SQLITE_NOMEM || primary == SQLITE_TOOBIG)
        throw CodecError("RESOURCE-REFUSED");
    throw CodecError("ADAPTER-IO");
}

void AdapterDatabase::execute(const char *sql)
{
    check(sqlite3_exec(db.get(), sql, nullptr, nullptr, nullptr));
}

sqlite3_int64 AdapterDatabase::schemaVersion()
{
    AdapterQuery id(*this, "PRAGMA application_id");
    AdapterQuery version(*this, "PRAGMA user_version");
    requireRule(id.next() && id.integer(0) == applicationId && version.next()
        && version.integer(0) >= 1 && version.integer(0) <= 3, "ADAPTER-STATE");
    return version.integer(0);
}

AdapterQuery::AdapterQuery(AdapterDatabase &owner, const char *sql) : db(owner)
{
    db.check(sqlite3_prepare_v2(db.db.get(), sql, -1, &statement, nullptr));
}

void AdapterQuery::bind(int index, sqlite3_int64 value)
{
    db.check(sqlite3_bind_int64(statement, index, value));
}

void AdapterQuery::bind(int index, std::string_view value)
{
    db.check(sqlite3_bind_text64(statement, index, value.empty() ? "" : value.data(),
        value.size(), SQLITE_TRANSIENT, SQLITE_UTF8));
}

void AdapterQuery::bind(int index, ByteView value)
{
    db.check(sqlite3_bind_blob64(statement, index, value.empty() ? "" : static_cast<const void *>(value.data()),
        value.size(), SQLITE_TRANSIENT));
}

bool AdapterQuery::next()
{
    const auto status = sqlite3_step(statement);
    if (status == SQLITE_ROW)
        return true;
    if (status != SQLITE_DONE)
        db.check(status);
    return false;
}

void AdapterQuery::write()
{
    requireRule(!next(), "ADAPTER-IO");
    reset();
}

void AdapterQuery::reset()
{
    db.check(sqlite3_reset(statement));
    db.check(sqlite3_clear_bindings(statement));
}

std::string_view AdapterQuery::text(int index) const
{
    const auto *string = sqlite3_column_text(statement, index);
    return string ? std::string_view(reinterpret_cast<const char *>(string),
        static_cast<std::size_t>(sqlite3_column_bytes(statement, index))) : std::string_view{};
}

ByteView AdapterQuery::bytes(int index) const
{
    return {static_cast<const std::uint8_t *>(sqlite3_column_blob(statement, index)),
        static_cast<std::size_t>(sqlite3_column_bytes(statement, index))};
}

AdapterTransaction::AdapterTransaction(AdapterDatabase &owner, bool write) : database(owner)
{
    database.execute(write ? "BEGIN IMMEDIATE" : "BEGIN");
}

AdapterTransaction::~AdapterTransaction()
{
    if (pending) {
        try {
            database.execute("ROLLBACK");
        } catch (...) {
            // Closing the connection also abandons an uncommitted transaction.
        }
    }
}

void AdapterTransaction::commit()
{
    database.checkpoint();
    database.execute("COMMIT");
    pending = false;
}

}

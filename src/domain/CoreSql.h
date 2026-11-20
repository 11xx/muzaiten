#pragma once

#include "domain/CoreStore.h"

#include <sqlite3.h>

namespace muzaiten::domain::detail {

struct Failure {
    CoreError error;
};

[[noreturn]] inline void fail(CoreErrorCode code, std::string message)
{
    throw Failure{{code, std::move(message)}};
}

using RowId = sqlite3_int64;

class Database {
public:
    explicit Database(const std::filesystem::path &file, bool writable);
    void check(int status) const;
    void exec(const char *sql) const { check(sqlite3_exec(handle.get(), sql, nullptr, nullptr, nullptr)); }
    RowId inserted() const { return sqlite3_last_insert_rowid(handle.get()); }
    sqlite3 *get() const { return handle.get(); }

private:
    std::unique_ptr<sqlite3, decltype(&sqlite3_close_v2)> handle{nullptr, sqlite3_close_v2};
};

class Query {
public:
    template<class... Args>
    Query(const Database &owner, std::string_view sql, const Args &...args) : db(owner)
    {
        sqlite3_stmt *prepared = nullptr;
        const int status = sqlite3_prepare_v2(db.get(), sql.data(), static_cast<int>(sql.size()), &prepared, nullptr);
        statement.reset(prepared);
        db.check(status);
        [[maybe_unused]] int index = 0;
        (bind(++index, args), ...);
    }

    bool next()
    {
        const int status = sqlite3_step(statement.get());
        if (status == SQLITE_ROW) return true;
        if (status != SQLITE_DONE) db.check(status);
        return false;
    }
    RowId integer(int col) const { return sqlite3_column_int64(statement.get(), col); }
    bool null(int col) const { return sqlite3_column_type(statement.get(), col) == SQLITE_NULL; }
    std::string_view text(int col) const
    {
        const auto *value = reinterpret_cast<const char *>(sqlite3_column_text(statement.get(), col));
        return value ? std::string_view(value, static_cast<std::size_t>(sqlite3_column_bytes(statement.get(), col)))
                     : std::string_view{};
    }
    musicdata::ByteView bytes(int col) const
    {
        return {static_cast<const std::uint8_t *>(sqlite3_column_blob(statement.get(), col)),
            static_cast<std::size_t>(sqlite3_column_bytes(statement.get(), col))};
    }

private:
    void bind(int index, RowId value)
    {
        db.check(sqlite3_bind_int64(statement.get(), index, value));
    }
    void bind(int index, std::string_view value)
    {
        db.check(sqlite3_bind_text64(statement.get(), index, value.empty() ? "" : value.data(),
            value.size(), SQLITE_TRANSIENT, SQLITE_UTF8));
    }
    void bind(int index, musicdata::ByteView value)
    {
        const void *data = value.empty() ? static_cast<const void *>("") : value.data();
        db.check(sqlite3_bind_blob64(statement.get(), index, data, value.size(), SQLITE_TRANSIENT));
    }
    void bind(int index, std::optional<RowId> value)
    {
        if (value) bind(index, *value);
        else db.check(sqlite3_bind_null(statement.get(), index));
    }

    const Database &db;
    std::unique_ptr<sqlite3_stmt, decltype(&sqlite3_finalize)> statement{nullptr, sqlite3_finalize};
};

template<class... Args>
void write(const Database &db, std::string_view sql, const Args &...args)
{
    Query statement(db, sql, args...);
    if (statement.next()) fail(CoreErrorCode::Storage, "Unexpected result from Core write");
}

class Transaction {
public:
    explicit Transaction(const Database &database, bool writable = true) : db(database)
    {
        db.exec(writable ? "BEGIN IMMEDIATE" : "BEGIN");
    }
    ~Transaction()
    {
        if (pending) sqlite3_exec(db.get(), "ROLLBACK", nullptr, nullptr, nullptr);
    }
    Transaction(const Transaction &) = delete;
    Transaction &operator=(const Transaction &) = delete;

    void commit()
    {
        db.exec("COMMIT");
        pending = false;
    }

private:
    const Database &db;
    bool pending = true;
};

CoreInstallation readInstallation(const Database &db);
CatalogueCommit acceptCatalogue(const Database &db, const CatalogueBatch &batch,
    const std::function<bool()> &cancelled);

}

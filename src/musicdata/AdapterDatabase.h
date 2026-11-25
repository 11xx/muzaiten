#pragma once

#include "TransformIO.h"

#include <sqlite3.h>

#include <filesystem>
#include <functional>

namespace muzaiten::musicdata {

class AdapterDatabase;

class AdapterQuery {
public:
    AdapterQuery(AdapterDatabase &db, const char *sql);
    ~AdapterQuery() { sqlite3_finalize(statement); }
    AdapterQuery(const AdapterQuery &) = delete;
    AdapterQuery &operator=(const AdapterQuery &) = delete;

    void bind(int index, sqlite3_int64 value);
    void bind(int index, std::string_view value);
    void bind(int index, ByteView value);
    bool next();
    void write();
    void reset();
    [[nodiscard]] sqlite3_int64 integer(int index) const { return sqlite3_column_int64(statement, index); }
    [[nodiscard]] bool isBlob(int index) const { return sqlite3_column_type(statement, index) == SQLITE_BLOB; }
    [[nodiscard]] std::string_view text(int index) const;
    [[nodiscard]] ByteView bytes(int index) const;

private:
    AdapterDatabase &db;
    sqlite3_stmt *statement = nullptr;
};

class AdapterDatabase {
public:
    AdapterDatabase(const std::filesystem::path &state, const TransformContext &context,
        bool initialize = false);
    AdapterDatabase(const std::filesystem::path &, TransformContext &&, bool = false) = delete;
    void check(int status) const;
    void execute(const char *sql);
    [[nodiscard]] sqlite3_int64 schemaVersion();
    [[nodiscard]] sqlite3_int64 lastInsert() const { return sqlite3_last_insert_rowid(db.get()); }
    void checkpoint() const;

private:
    friend class AdapterQuery;
    std::unique_ptr<sqlite3, decltype(&sqlite3_close_v2)> db{nullptr, sqlite3_close_v2};
    const std::function<bool()> &cancelled;
};

class AdapterTransaction {
public:
    explicit AdapterTransaction(AdapterDatabase &database, bool write = false);
    ~AdapterTransaction();
    AdapterTransaction(const AdapterTransaction &) = delete;
    AdapterTransaction &operator=(const AdapterTransaction &) = delete;
    void commit();

private:
    AdapterDatabase &database;
    bool pending = true;
};

}

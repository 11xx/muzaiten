#pragma once

#include "native/SqliteDb.h"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace SqlUtil {

inline std::string columnString(const muzaiten::native::SqliteStmt &stmt, int col)
{
    if (stmt.columnIsNull(col)) return {};
    return std::string(stmt.columnTextView(col));
}

inline std::vector<std::uint8_t> columnBytes(const muzaiten::native::SqliteStmt &stmt, int col)
{
    if (stmt.columnIsNull(col)) return {};
    const auto view = stmt.columnBlobView(col);
    return std::vector<std::uint8_t>(view.begin(), view.end());
}

inline bool bindText(muzaiten::native::SqliteStmt &stmt, int index, std::string_view value)
{
    return stmt.bind(index, value);
}

inline bool bindText(muzaiten::native::SqliteStmt &stmt, std::string_view name, std::string_view value)
{
    return stmt.bind(name, value);
}

inline bool bindNullableText(muzaiten::native::SqliteStmt &stmt, int index, std::string_view value)
{
    return value.empty() ? stmt.bindNull(index) : stmt.bind(index, value);
}

inline bool bindNullableText(muzaiten::native::SqliteStmt &stmt, std::string_view name, std::string_view value)
{
    return value.empty() ? stmt.bindNull(name) : stmt.bind(name, value);
}

inline bool bindBlob(muzaiten::native::SqliteStmt &stmt, int index, std::span<const std::uint8_t> value)
{
    return stmt.bindBlob(index, value);
}

inline bool bindNullableBlob(muzaiten::native::SqliteStmt &stmt, int index, std::span<const std::uint8_t> value)
{
    return value.empty() ? stmt.bindNull(index) : stmt.bindBlob(index, value);
}

// Records failures to muzaiten::native::SqliteErrorCapture and optionally *error.
bool exec(muzaiten::native::SqliteDb &db, std::string_view sql, std::string *error = nullptr);
inline bool exec(muzaiten::native::SqliteDb &db, const char *sql, std::string *error = nullptr)
{
    return exec(db, std::string_view(sql ? sql : ""), error);
}
std::optional<muzaiten::native::SqliteStmt> prepare(const muzaiten::native::SqliteDb &db,
                                                    std::string_view sql,
                                                    std::string *error = nullptr);
inline std::optional<muzaiten::native::SqliteStmt> prepare(const muzaiten::native::SqliteDb &db,
                                                           const char *sql,
                                                           std::string *error = nullptr)
{
    return prepare(db, std::string_view(sql ? sql : ""), error);
}
bool step(muzaiten::native::SqliteStmt &stmt, std::string *error = nullptr);
bool stepChecked(muzaiten::native::SqliteStmt &stmt, bool *hadError, std::string *error = nullptr);
bool execStmt(muzaiten::native::SqliteStmt &stmt, std::string *error = nullptr);

std::string likeEscaped(std::string_view value);
bool tableHasColumn(const muzaiten::native::SqliteDb &database, std::string_view table, std::string_view column);
bool ensureColumn(muzaiten::native::SqliteDb &database, std::string_view table, std::string_view column,
                  std::string_view definition, std::string *error);
std::string sqlPlaceholders(std::size_t count);

class Savepoint final {
public:
    // Immediate starts a transaction with BEGIN IMMEDIATE before the savepoint,
    // so the first statement takes the write lock through the connection's busy
    // handler. A deferred savepoint that later upgrades a read transaction to a
    // write gets SQLITE_BUSY at once, without consulting the handler.
    enum class Lock { Deferred, Immediate };
    Savepoint(muzaiten::native::SqliteDb &database, std::string *error, Lock lock = Lock::Deferred);
    ~Savepoint();
    Savepoint(const Savepoint &) = delete;
    Savepoint &operator=(const Savepoint &) = delete;
    bool active() const { return m_active; }
    bool commit();
    bool rollback();

private:
    muzaiten::native::SqliteDb &m_database;
    std::string m_name;
    std::string *m_error;
    bool m_active = false;
    bool m_outerTransaction = false;
};

// Puts the store in WAL mode. SQLite reports a busy store at once when two
// connections switch a new file together, without consulting the busy handler,
// so this retries for as long as the handler would wait.
bool enableWal(muzaiten::native::SqliteDb &database, std::string *error);

bool validateSchemaVersion(muzaiten::native::SqliteDb &database, std::string_view table,
                           std::string_view key, int supported, std::string *error);

// Rewrites user_version with its own value inside the caller's write
// transaction. That always dirties the header page, so the commit appends a
// WAL frame even when nothing else changed. The first frame of an empty or
// restarted WAL syncs the WAL header (and, for a new WAL file, its
// directory); a store calls this where those syncs belong, so the next write
// on its connection appends without syncing.
bool writeWalFrame(muzaiten::native::SqliteDb &database, std::string *error);

// Turns off the connection's automatic WAL checkpoints (wal_autocheckpoint=0)
// and installs the WalCheckpointer commit hook on the underlying SQLite handle.
// Closing the last connection still checkpoints and removes the WAL.
bool disableAutoCheckpoint(muzaiten::native::SqliteDb &database, std::string *error = nullptr);

} // namespace SqlUtil

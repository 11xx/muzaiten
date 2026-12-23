#pragma once

#include "native/SqliteDb.h"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <string_view>

namespace SqlUtil {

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

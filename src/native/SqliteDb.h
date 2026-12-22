#pragma once

#include <concepts>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

struct sqlite3;
struct sqlite3_stmt;

namespace muzaiten::native {

struct SqliteOpenOptions {
    bool readOnly = false;
    bool createIfMissing = true;
    bool walMode = true;
    bool foreignKeys = true;
    bool synchronousNormal = true;
    bool openUri = false;
    int busyTimeoutMs = 5000;
};

enum class WalCheckpointMode {
    Passive,
    Full,
    Restart,
    Truncate
};

struct WalCheckpointResult {
    int logFrames = 0;
    int checkpointedFrames = 0;
};

// RAII prepared statement wrapper for sqlite3_stmt.
// Positional bind indices are 1-based; column indices are 0-based.
class SqliteStmt {
public:
    SqliteStmt() noexcept = default;
    SqliteStmt(sqlite3 *db, sqlite3_stmt *stmt) noexcept;
    ~SqliteStmt();

    SqliteStmt(const SqliteStmt &) = delete;
    SqliteStmt &operator=(const SqliteStmt &) = delete;
    SqliteStmt(SqliteStmt &&other) noexcept;
    SqliteStmt &operator=(SqliteStmt &&other) noexcept;

    [[nodiscard]] bool valid() const noexcept { return stmt_ != nullptr; }
    explicit operator bool() const noexcept { return valid(); }
    [[nodiscard]] sqlite3_stmt *raw() const noexcept { return stmt_; }

    // 1-based positional bindings.
    bool bind(int index, int64_t value) noexcept;
    bool bind(int index, int value) noexcept { return bind(index, static_cast<int64_t>(value)); }
    template <std::signed_integral T>
        requires(!std::same_as<T, int64_t> && !std::same_as<T, int>)
    bool bind(int index, T value) noexcept
    {
        return bind(index, static_cast<int64_t>(value));
    }
    bool bind(int index, double value) noexcept;
    bool bind(int index, std::string_view value) noexcept;
    bool bind(int index, const char *value) noexcept;
    bool bindBlob(int index, std::span<const uint8_t> value) noexcept;
    bool bindNull(int index) noexcept;

    // Named bindings (e.g., ":id", "@name", "$key").
    [[nodiscard]] int parameterIndex(std::string_view name) const noexcept;
    bool bind(std::string_view name, int64_t value) noexcept;
    bool bind(std::string_view name, int value) noexcept { return bind(name, static_cast<int64_t>(value)); }
    template <std::signed_integral T>
        requires(!std::same_as<T, int64_t> && !std::same_as<T, int>)
    bool bind(std::string_view name, T value) noexcept
    {
        return bind(name, static_cast<int64_t>(value));
    }
    bool bind(std::string_view name, double value) noexcept;
    bool bind(std::string_view name, std::string_view value) noexcept;
    bool bind(std::string_view name, const char *value) noexcept;
    bool bindBlob(std::string_view name, std::span<const uint8_t> value) noexcept;
    bool bindNull(std::string_view name) noexcept;

    // Steps the statement: returns true for SQLITE_ROW, false for SQLITE_DONE,
    // or unexpected(error) on failure.
    [[nodiscard]] std::expected<bool, std::string> step();

    // Runs a statement to completion (expects SQLITE_DONE).
    [[nodiscard]] std::expected<void, std::string> exec();

    bool reset() noexcept;
    bool clearBindings() noexcept;
    bool resetAndClear() noexcept;

    // 0-based column accessors (valid while step() returned true).
    [[nodiscard]] int columnCount() const noexcept;
    [[nodiscard]] bool columnIsNull(int col) const noexcept;
    [[nodiscard]] int64_t columnInt64(int col) const noexcept;
    [[nodiscard]] int columnInt(int col) const noexcept;
    [[nodiscard]] double columnDouble(int col) const noexcept;
    [[nodiscard]] std::string columnText(int col) const;
    [[nodiscard]] std::string_view columnTextView(int col) const noexcept;
    [[nodiscard]] std::vector<uint8_t> columnBlob(int col) const;
    [[nodiscard]] std::span<const uint8_t> columnBlobView(int col) const noexcept;
    [[nodiscard]] std::string_view columnName(int col) const noexcept;

    [[nodiscard]] std::string lastError() const;
    [[nodiscard]] int lastErrorCode() const noexcept;

private:
    void finalize() noexcept;

    sqlite3 *db_ = nullptr;
    sqlite3_stmt *stmt_ = nullptr;
};

// Isolated RAII SQLite database connection (no global connection pool).
class SqliteDb {
public:
    using WalHook = std::function<void(std::string_view dbFilename, int walFrames)>;

    SqliteDb() noexcept;
    ~SqliteDb();

    SqliteDb(const SqliteDb &) = delete;
    SqliteDb &operator=(const SqliteDb &) = delete;
    SqliteDb(SqliteDb &&other) noexcept;
    SqliteDb &operator=(SqliteDb &&other) noexcept;

    [[nodiscard]] static std::expected<SqliteDb, std::string> open(
        const std::filesystem::path &path,
        const SqliteOpenOptions &options = {});

    [[nodiscard]] static std::expected<SqliteDb, std::string> openMemory(
        const SqliteOpenOptions &options = {});

    void close() noexcept;
    [[nodiscard]] bool isOpen() const noexcept { return db_ != nullptr; }
    explicit operator bool() const noexcept { return isOpen(); }
    [[nodiscard]] sqlite3 *raw() const noexcept { return db_; }
    [[nodiscard]] const std::filesystem::path &path() const noexcept { return path_; }

    [[nodiscard]] std::expected<void, std::string> exec(std::string_view sql);
    [[nodiscard]] std::expected<SqliteStmt, std::string> prepare(std::string_view sql) const;

    [[nodiscard]] int64_t lastInsertRowId() const noexcept;
    [[nodiscard]] int changes() const noexcept;
    [[nodiscard]] bool isInTransaction() const noexcept;

    [[nodiscard]] std::expected<WalCheckpointResult, std::string> walCheckpoint(
        WalCheckpointMode mode = WalCheckpointMode::Passive);

    // Registers or clears a SQLite WAL commit hook. Passing an empty callback
    // clears any installed hook. Returns false if the database is closed.
    bool setWalHook(WalHook hook);

    [[nodiscard]] bool hasTable(std::string_view table) const;
    [[nodiscard]] bool tableHasColumn(std::string_view table, std::string_view column) const;
    [[nodiscard]] std::expected<void, std::string> ensureColumn(
        std::string_view table,
        std::string_view column,
        std::string_view definition);
    [[nodiscard]] std::expected<void, std::string> writeWalFrame();
    [[nodiscard]] std::expected<void, std::string> validateSchemaVersion(
        std::string_view table,
        std::string_view key,
        int supported);

    [[nodiscard]] std::string lastError() const;
    [[nodiscard]] int lastErrorCode() const noexcept;

private:
    struct WalHookState;

    explicit SqliteDb(sqlite3 *db, std::filesystem::path path = {}) noexcept;

    static std::expected<SqliteDb, std::string> openImpl(
        const char *filename,
        bool isMemory,
        const SqliteOpenOptions &options);

    sqlite3 *db_ = nullptr;
    std::filesystem::path path_;
    std::unique_ptr<WalHookState> walHook_;
};

// Thread-local error capture scope for store methods whose return value alone
// cannot distinguish an empty result from a SQLite error.
class SqliteErrorCapture final {
public:
    SqliteErrorCapture() noexcept;
    ~SqliteErrorCapture() noexcept;
    SqliteErrorCapture(const SqliteErrorCapture &) = delete;
    SqliteErrorCapture &operator=(const SqliteErrorCapture &) = delete;

    [[nodiscard]] const std::string &error() const noexcept { return error_; }
    static void record(std::string_view message);

private:
    SqliteErrorCapture *previous_ = nullptr;
    std::string error_;
};

// RAII transaction guard. Automatically rolls back on scope exit unless
// commit() or rollback() has already completed.
class SqliteTransaction {
public:
    enum class Mode {
        Deferred,
        Immediate,
        Exclusive
    };

    SqliteTransaction() noexcept = default;
    ~SqliteTransaction();

    SqliteTransaction(const SqliteTransaction &) = delete;
    SqliteTransaction &operator=(const SqliteTransaction &) = delete;
    SqliteTransaction(SqliteTransaction &&other) noexcept;
    SqliteTransaction &operator=(SqliteTransaction &&other) noexcept;

    [[nodiscard]] static std::expected<SqliteTransaction, std::string> begin(
        SqliteDb &db,
        Mode mode = Mode::Immediate);

    [[nodiscard]] std::expected<void, std::string> commit();
    [[nodiscard]] std::expected<void, std::string> rollback();

    [[nodiscard]] bool active() const noexcept { return active_; }

private:
    explicit SqliteTransaction(SqliteDb *db) noexcept
        : db_(db)
        , active_(true)
    {
    }

    SqliteDb *db_ = nullptr;
    bool active_ = false;
};

// RAII savepoint guard supporting nested rollback scopes.
class SqliteSavepoint {
public:
    SqliteSavepoint() noexcept = default;
    ~SqliteSavepoint();

    SqliteSavepoint(const SqliteSavepoint &) = delete;
    SqliteSavepoint &operator=(const SqliteSavepoint &) = delete;
    SqliteSavepoint(SqliteSavepoint &&other) noexcept;
    SqliteSavepoint &operator=(SqliteSavepoint &&other) noexcept;

    [[nodiscard]] static std::expected<SqliteSavepoint, std::string> begin(
        SqliteDb &db,
        std::string_view name = {});

    [[nodiscard]] std::expected<void, std::string> release();
    [[nodiscard]] std::expected<void, std::string> rollback();

    [[nodiscard]] bool active() const noexcept { return active_; }
    [[nodiscard]] const std::string &name() const noexcept { return name_; }

private:
    SqliteSavepoint(SqliteDb *db, std::string quotedName) noexcept
        : db_(db)
        , name_(std::move(quotedName))
        , active_(true)
    {
    }

    SqliteDb *db_ = nullptr;
    std::string name_;
    bool active_ = false;
};

// Quotes a SQLite identifier with double quotes, doubling embedded quotes.
[[nodiscard]] std::string quoteIdent(std::string_view ident);

// Escapes %, _, and escapeChar for use in a SQL LIKE ... ESCAPE clause.
[[nodiscard]] std::string escapeLike(std::string_view value, char escapeChar = '\\');

// True when a SQLite extended error code represents SQLITE_BUSY or SQLITE_LOCKED.
[[nodiscard]] inline bool isBusyErrorCode(int extendedCode) noexcept
{
    const int primary = extendedCode & 0xff;
    return primary == 5 || primary == 6;
}

} // namespace muzaiten::native

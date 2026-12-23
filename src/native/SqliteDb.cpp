#include "native/SqliteDb.h"

#include <sqlite3.h>

#include <atomic>
#include <charconv>
#include <cstring>
#include <limits>
#include <utility>

namespace muzaiten::native {

struct SqliteDb::WalHookState {
    SqliteDb::WalHook callback;

    static int trampoline(void *ctx, sqlite3 *db, const char *zDb, int nFrames)
    {
        auto *state = static_cast<WalHookState *>(ctx);
        if (state != nullptr && state->callback) {
            const char *file = ::sqlite3_db_filename(db, zDb);
            if (file != nullptr && *file != '\0') {
                state->callback(std::string_view(file), nFrames);
            }
        }
        return SQLITE_OK;
    }
};

namespace {

std::atomic<uint64_t> gNextSavepointId{1};
thread_local SqliteErrorCapture *gActiveErrorCapture = nullptr;

bool parseStrictInt64(std::string_view text, int64_t &out) noexcept
{
    while (!text.empty() && (text.front() == ' ' || text.front() == '\t' || text.front() == '\r' || text.front() == '\n')) {
        text.remove_prefix(1);
    }
    while (!text.empty() && (text.back() == ' ' || text.back() == '\t' || text.back() == '\r' || text.back() == '\n')) {
        text.remove_suffix(1);
    }
    if (text.empty()) {
        return false;
    }
    const char *begin = text.data();
    const char *end = begin + text.size();
    int64_t value = 0;
    const auto [ptr, ec] = std::from_chars(begin, end, value);
    if (ec != std::errc{} || ptr != end) {
        return false;
    }
    out = value;
    return true;
}

std::string formatSqliteError(sqlite3 *db, int rc, std::string_view context)
{
    std::string msg;
    if (!context.empty()) {
        msg.append(context);
        msg.append(": ");
    }
    if (db != nullptr) {
        const char *err = ::sqlite3_errmsg(db);
        if (err != nullptr) {
            msg.append(err);
            return msg;
        }
    }
    const char *str = ::sqlite3_errstr(rc);
    msg.append(str != nullptr ? str : "sqlite error");
    return msg;
}

int toCheckpointMode(WalCheckpointMode mode) noexcept
{
    switch (mode) {
    case WalCheckpointMode::Passive:
        return SQLITE_CHECKPOINT_PASSIVE;
    case WalCheckpointMode::Full:
        return SQLITE_CHECKPOINT_FULL;
    case WalCheckpointMode::Restart:
        return SQLITE_CHECKPOINT_RESTART;
    case WalCheckpointMode::Truncate:
        return SQLITE_CHECKPOINT_TRUNCATE;
    }
    return SQLITE_CHECKPOINT_PASSIVE;
}

} // namespace

// ---------------------------------------------------------------------------
// SqliteStmt
// ---------------------------------------------------------------------------

SqliteStmt::SqliteStmt(sqlite3 *db, sqlite3_stmt *stmt) noexcept
    : db_(db)
    , stmt_(stmt)
{
}

SqliteStmt::~SqliteStmt()
{
    finalize();
}

SqliteStmt::SqliteStmt(SqliteStmt &&other) noexcept
    : db_(std::exchange(other.db_, nullptr))
    , stmt_(std::exchange(other.stmt_, nullptr))
{
}

SqliteStmt &SqliteStmt::operator=(SqliteStmt &&other) noexcept
{
    if (this != &other) {
        finalize();
        db_ = std::exchange(other.db_, nullptr);
        stmt_ = std::exchange(other.stmt_, nullptr);
    }
    return *this;
}

void SqliteStmt::finalize() noexcept
{
    if (stmt_ != nullptr) {
        ::sqlite3_finalize(stmt_);
        stmt_ = nullptr;
    }
    db_ = nullptr;
}

bool SqliteStmt::bind(int index, int64_t value) noexcept
{
    if (stmt_ == nullptr || index <= 0) {
        return false;
    }
    return ::sqlite3_bind_int64(stmt_, index, static_cast<sqlite3_int64>(value)) == SQLITE_OK;
}

bool SqliteStmt::bind(int index, double value) noexcept
{
    if (stmt_ == nullptr || index <= 0) {
        return false;
    }
    return ::sqlite3_bind_double(stmt_, index, value) == SQLITE_OK;
}

bool SqliteStmt::bind(int index, std::string_view value) noexcept
{
    if (stmt_ == nullptr || index <= 0) {
        return false;
    }
    if (value.size() > static_cast<size_t>(std::numeric_limits<int>::max())) {
        return false;
    }
    const char *ptr = value.empty() ? "" : value.data();
    return ::sqlite3_bind_text(stmt_, index, ptr, static_cast<int>(value.size()), SQLITE_TRANSIENT) == SQLITE_OK;
}

bool SqliteStmt::bind(int index, const char *value) noexcept
{
    if (value == nullptr) {
        return bindNull(index);
    }
    return bind(index, std::string_view(value));
}

bool SqliteStmt::bindBlob(int index, std::span<const uint8_t> value) noexcept
{
    if (stmt_ == nullptr || index <= 0) {
        return false;
    }
    if (value.size() > static_cast<size_t>(std::numeric_limits<int>::max())) {
        return false;
    }
    static constexpr uint8_t kEmptyByte = 0;
    const void *ptr = value.empty() ? static_cast<const void *>(&kEmptyByte) : static_cast<const void *>(value.data());
    return ::sqlite3_bind_blob(stmt_, index, ptr, static_cast<int>(value.size()), SQLITE_TRANSIENT) == SQLITE_OK;
}

bool SqliteStmt::bindNull(int index) noexcept
{
    if (stmt_ == nullptr || index <= 0) {
        return false;
    }
    return ::sqlite3_bind_null(stmt_, index) == SQLITE_OK;
}

int SqliteStmt::parameterIndex(std::string_view name) const noexcept
{
    if (stmt_ == nullptr || name.empty()) {
        return 0;
    }
    char stackBuf[128];
    if (name.size() < sizeof(stackBuf)) {
        std::memcpy(stackBuf, name.data(), name.size());
        stackBuf[name.size()] = '\0';
        return ::sqlite3_bind_parameter_index(stmt_, stackBuf);
    }
    try {
        const std::string nullTerminated(name);
        return ::sqlite3_bind_parameter_index(stmt_, nullTerminated.c_str());
    } catch (...) {
        return 0;
    }
}

bool SqliteStmt::bind(std::string_view name, int64_t value) noexcept
{
    return bind(parameterIndex(name), value);
}

bool SqliteStmt::bind(std::string_view name, double value) noexcept
{
    return bind(parameterIndex(name), value);
}

bool SqliteStmt::bind(std::string_view name, std::string_view value) noexcept
{
    return bind(parameterIndex(name), value);
}

bool SqliteStmt::bind(std::string_view name, const char *value) noexcept
{
    return bind(parameterIndex(name), value);
}

bool SqliteStmt::bindBlob(std::string_view name, std::span<const uint8_t> value) noexcept
{
    return bindBlob(parameterIndex(name), value);
}

bool SqliteStmt::bindNull(std::string_view name) noexcept
{
    return bindNull(parameterIndex(name));
}

std::expected<bool, std::string> SqliteStmt::step()
{
    if (stmt_ == nullptr) {
        return std::unexpected(std::string("SqliteStmt is null"));
    }
    const int rc = ::sqlite3_step(stmt_);
    if (rc == SQLITE_ROW) {
        return true;
    }
    if (rc == SQLITE_DONE) {
        return false;
    }
    return std::unexpected(formatSqliteError(db_, rc, "sqlite3_step"));
}

std::expected<void, std::string> SqliteStmt::exec()
{
    for (;;) {
        auto res = step();
        if (!res) {
            return std::unexpected(std::move(res.error()));
        }
        if (!*res) {
            return {};
        }
    }
}

bool SqliteStmt::reset() noexcept
{
    if (stmt_ == nullptr) {
        return false;
    }
    return ::sqlite3_reset(stmt_) == SQLITE_OK;
}

bool SqliteStmt::clearBindings() noexcept
{
    if (stmt_ == nullptr) {
        return false;
    }
    return ::sqlite3_clear_bindings(stmt_) == SQLITE_OK;
}

bool SqliteStmt::resetAndClear() noexcept
{
    return reset() && clearBindings();
}

int SqliteStmt::columnCount() const noexcept
{
    return stmt_ != nullptr ? ::sqlite3_column_count(stmt_) : 0;
}

bool SqliteStmt::columnIsNull(int col) const noexcept
{
    if (stmt_ == nullptr || col < 0) {
        return true;
    }
    return ::sqlite3_column_type(stmt_, col) == SQLITE_NULL;
}

int64_t SqliteStmt::columnInt64(int col) const noexcept
{
    if (stmt_ == nullptr || col < 0) {
        return 0;
    }
    return static_cast<int64_t>(::sqlite3_column_int64(stmt_, col));
}

int SqliteStmt::columnInt(int col) const noexcept
{
    if (stmt_ == nullptr || col < 0) {
        return 0;
    }
    return ::sqlite3_column_int(stmt_, col);
}

double SqliteStmt::columnDouble(int col) const noexcept
{
    if (stmt_ == nullptr || col < 0) {
        return 0.0;
    }
    return ::sqlite3_column_double(stmt_, col);
}

std::string_view SqliteStmt::columnTextView(int col) const noexcept
{
    if (stmt_ == nullptr || col < 0) {
        return {};
    }
    const unsigned char *text = ::sqlite3_column_text(stmt_, col);
    if (text == nullptr) {
        return {};
    }
    const int len = ::sqlite3_column_bytes(stmt_, col);
    if (len <= 0) {
        return {};
    }
    return std::string_view(reinterpret_cast<const char *>(text), static_cast<size_t>(len));
}

std::string SqliteStmt::columnText(int col) const
{
    return std::string(columnTextView(col));
}

std::span<const uint8_t> SqliteStmt::columnBlobView(int col) const noexcept
{
    if (stmt_ == nullptr || col < 0) {
        return {};
    }
    const void *blob = ::sqlite3_column_blob(stmt_, col);
    const int len = ::sqlite3_column_bytes(stmt_, col);
    if (blob == nullptr || len <= 0) {
        return {};
    }
    return std::span<const uint8_t>(static_cast<const uint8_t *>(blob), static_cast<size_t>(len));
}

std::vector<uint8_t> SqliteStmt::columnBlob(int col) const
{
    const auto view = columnBlobView(col);
    return std::vector<uint8_t>(view.begin(), view.end());
}

std::string_view SqliteStmt::columnName(int col) const noexcept
{
    if (stmt_ == nullptr || col < 0) {
        return {};
    }
    const char *name = ::sqlite3_column_name(stmt_, col);
    return name != nullptr ? std::string_view(name) : std::string_view{};
}

std::string SqliteStmt::lastError() const
{
    if (db_ == nullptr) {
        return {};
    }
    const char *msg = ::sqlite3_errmsg(db_);
    return msg != nullptr ? std::string(msg) : std::string{};
}

int SqliteStmt::lastErrorCode() const noexcept
{
    return db_ != nullptr ? ::sqlite3_extended_errcode(db_) : SQLITE_MISUSE;
}

// ---------------------------------------------------------------------------
// SqliteDb
// ---------------------------------------------------------------------------

SqliteDb::SqliteDb() noexcept = default;

SqliteDb::SqliteDb(sqlite3 *db, std::filesystem::path path) noexcept
    : db_(db)
    , path_(std::move(path))
{
}

SqliteDb::~SqliteDb()
{
    close();
}

SqliteDb::SqliteDb(SqliteDb &&other) noexcept
    : db_(std::exchange(other.db_, nullptr))
    , path_(std::move(other.path_))
    , walHook_(std::move(other.walHook_))
{
}

SqliteDb &SqliteDb::operator=(SqliteDb &&other) noexcept
{
    if (this != &other) {
        close();
        db_ = std::exchange(other.db_, nullptr);
        path_ = std::move(other.path_);
        walHook_ = std::move(other.walHook_);
    }
    return *this;
}

void SqliteDb::close() noexcept
{
    if (db_ != nullptr) {
        if (walHook_) {
            ::sqlite3_wal_hook(db_, nullptr, nullptr);
        }
        ::sqlite3_close_v2(db_);
        db_ = nullptr;
    }
    path_.clear();
    walHook_.reset();
}

std::expected<SqliteDb, std::string> SqliteDb::open(
    const std::filesystem::path &path,
    const SqliteOpenOptions &options)
{
    const std::string pathStr = path.string();
    return openImpl(pathStr.c_str(), pathStr == ":memory:", options);
}

std::expected<SqliteDb, std::string> SqliteDb::openMemory(const SqliteOpenOptions &options)
{
    return openImpl(":memory:", true, options);
}

std::expected<SqliteDb, std::string> SqliteDb::openImpl(
    const char *filename,
    bool isMemory,
    const SqliteOpenOptions &options)
{
    int flags = SQLITE_OPEN_NOMUTEX | SQLITE_OPEN_EXRESCODE;
    if (options.openUri) {
        flags |= SQLITE_OPEN_URI;
    }
    if (options.readOnly) {
        flags |= SQLITE_OPEN_READONLY;
    } else {
        flags |= SQLITE_OPEN_READWRITE;
        if (options.createIfMissing) {
            flags |= SQLITE_OPEN_CREATE;
        }
    }

    sqlite3 *rawDb = nullptr;
    const int rc = ::sqlite3_open_v2(filename, &rawDb, flags, nullptr);
    if (rc != SQLITE_OK) {
        std::string err = formatSqliteError(rawDb, rc, "sqlite3_open_v2");
        if (rawDb != nullptr) {
            ::sqlite3_close_v2(rawDb);
        }
        return std::unexpected(std::move(err));
    }

    SqliteDb db(rawDb, isMemory ? std::filesystem::path(":memory:") : std::filesystem::path(filename));

    if (options.busyTimeoutMs >= 0) {
        ::sqlite3_busy_timeout(db.db_, options.busyTimeoutMs);
    }

    if (options.foreignKeys) {
        if (auto res = db.exec("PRAGMA foreign_keys = ON;"); !res) {
            return std::unexpected(std::move(res.error()));
        }
    }

    if (!options.readOnly && !isMemory) {
        if (options.walMode) {
            if (auto res = db.exec("PRAGMA journal_mode = WAL;"); !res) {
                return std::unexpected(std::move(res.error()));
            }
        }
        if (options.synchronousNormal) {
            if (auto res = db.exec("PRAGMA synchronous = NORMAL;"); !res) {
                return std::unexpected(std::move(res.error()));
            }
        }
    }

    return db;
}

std::expected<void, std::string> SqliteDb::exec(std::string_view sql)
{
    if (db_ == nullptr) {
        return std::unexpected(std::string("SqliteDb is not open"));
    }
    const std::string sqlStr(sql);
    char *errMsg = nullptr;
    const int rc = ::sqlite3_exec(db_, sqlStr.c_str(), nullptr, nullptr, &errMsg);
    if (rc != SQLITE_OK) {
        std::string err = errMsg != nullptr ? std::string(errMsg) : formatSqliteError(db_, rc, "sqlite3_exec");
        if (errMsg != nullptr) {
            ::sqlite3_free(errMsg);
        }
        return std::unexpected(std::move(err));
    }
    return {};
}

std::expected<SqliteStmt, std::string> SqliteDb::prepare(std::string_view sql) const
{
    if (db_ == nullptr) {
        return std::unexpected(std::string("SqliteDb is not open"));
    }
    if (sql.size() > static_cast<size_t>(std::numeric_limits<int>::max())) {
        return std::unexpected(std::string("SQL statement exceeds maximum length"));
    }
    sqlite3_stmt *stmt = nullptr;
    const int rc = ::sqlite3_prepare_v2(
        db_,
        sql.data(),
        static_cast<int>(sql.size()),
        &stmt,
        nullptr);
    if (rc != SQLITE_OK) {
        return std::unexpected(formatSqliteError(db_, rc, "sqlite3_prepare_v2"));
    }
    return SqliteStmt(db_, stmt);
}

int64_t SqliteDb::lastInsertRowId() const noexcept
{
    return db_ != nullptr ? static_cast<int64_t>(::sqlite3_last_insert_rowid(db_)) : 0;
}

int SqliteDb::changes() const noexcept
{
    return db_ != nullptr ? ::sqlite3_changes(db_) : 0;
}

bool SqliteDb::isInTransaction() const noexcept
{
    return db_ != nullptr && ::sqlite3_get_autocommit(db_) == 0;
}

bool SqliteDb::setWalHook(WalHook hook)
{
    if (db_ == nullptr) {
        return false;
    }
    if (!hook) {
        ::sqlite3_wal_hook(db_, nullptr, nullptr);
        walHook_.reset();
        return true;
    }
    auto state = std::make_unique<WalHookState>();
    state->callback = std::move(hook);
    ::sqlite3_wal_hook(db_, &WalHookState::trampoline, state.get());
    walHook_ = std::move(state);
    return true;
}

bool SqliteDb::hasTable(std::string_view table) const
{
    auto stmt = prepare("SELECT 1 FROM sqlite_master WHERE type = 'table' AND name = ?;");
    if (!stmt) {
        return false;
    }
    if (!stmt->bind(1, table)) {
        return false;
    }
    auto row = stmt->step();
    return row.has_value() && *row;
}

bool SqliteDb::tableHasColumn(std::string_view table, std::string_view column) const
{
    auto stmt = prepare("PRAGMA table_info(" + quoteIdent(table) + ");");
    if (!stmt) {
        return false;
    }
    while (true) {
        auto row = stmt->step();
        if (!row || !*row) {
            return false;
        }
        if (stmt->columnTextView(1) == column) {
            return true;
        }
    }
}

std::expected<void, std::string> SqliteDb::ensureColumn(
    std::string_view table,
    std::string_view column,
    std::string_view definition)
{
    if (tableHasColumn(table, column)) {
        return {};
    }
    std::string sql = "ALTER TABLE ";
    sql.append(quoteIdent(table));
    sql.append(" ADD COLUMN ");
    sql.append(definition);
    sql.push_back(';');
    return exec(sql);
}

std::expected<void, std::string> SqliteDb::writeWalFrame()
{
    int userVersion = 0;
    {
        auto stmt = prepare("PRAGMA user_version;");
        if (!stmt) {
            return std::unexpected(std::move(stmt.error()));
        }
        auto row = stmt->step();
        if (!row) {
            return std::unexpected(std::move(row.error()));
        }
        if (!*row) {
            return std::unexpected(std::string("PRAGMA user_version returned no row"));
        }
        userVersion = stmt->columnInt(0);
    }
    return exec("PRAGMA user_version = " + std::to_string(userVersion) + ";");
}

std::expected<void, std::string> SqliteDb::validateSchemaVersion(
    std::string_view table,
    std::string_view key,
    int supported)
{
    {
        auto stmt = prepare("SELECT 1 FROM sqlite_master WHERE type = 'table' AND name = ?;");
        if (!stmt) {
            return std::unexpected(std::move(stmt.error()));
        }
        stmt->bind(1, table);
        auto row = stmt->step();
        if (!row) {
            return std::unexpected(std::move(row.error()));
        }
        if (!*row) {
            return {};
        }
    }

    const std::string sql = key.empty()
        ? ("SELECT MAX(version) FROM " + quoteIdent(table) + ";")
        : ("SELECT value FROM " + quoteIdent(table) + " WHERE key = ?;");
    auto stmt = prepare(sql);
    if (!stmt) {
        return std::unexpected(std::move(stmt.error()));
    }
    if (!key.empty()) {
        stmt->bind(1, key);
    }
    auto row = stmt->step();
    if (!row) {
        return std::unexpected(std::move(row.error()));
    }
    if (!*row || stmt->columnIsNull(0)) {
        return {};
    }
    int64_t version = 0;
    if (!parseStrictInt64(stmt->columnTextView(0), version) || version < 0) {
        return std::unexpected(std::string("Invalid schema version metadata"));
    }
    if (version > supported) {
        return std::unexpected(
            "Unsupported schema version " + std::to_string(version)
            + " (maximum supported: " + std::to_string(supported) + ")");
    }
    return {};
}

// ---------------------------------------------------------------------------
// SqliteErrorCapture
// ---------------------------------------------------------------------------

SqliteErrorCapture::SqliteErrorCapture() noexcept
    : previous_(std::exchange(gActiveErrorCapture, this))
{
}

SqliteErrorCapture::~SqliteErrorCapture() noexcept
{
    gActiveErrorCapture = previous_;
}

void SqliteErrorCapture::record(std::string_view message)
{
    if (gActiveErrorCapture != nullptr && gActiveErrorCapture->error_.empty()) {
        gActiveErrorCapture->error_.assign(message);
    }
}

std::expected<WalCheckpointResult, std::string> SqliteDb::walCheckpoint(WalCheckpointMode mode)
{
    if (db_ == nullptr) {
        return std::unexpected(std::string("SqliteDb is not open"));
    }
    WalCheckpointResult result;
    const int rc = ::sqlite3_wal_checkpoint_v2(
        db_,
        "main",
        toCheckpointMode(mode),
        &result.logFrames,
        &result.checkpointedFrames);
    if (rc != SQLITE_OK) {
        return std::unexpected(formatSqliteError(db_, rc, "sqlite3_wal_checkpoint_v2"));
    }
    return result;
}

std::string SqliteDb::lastError() const
{
    if (db_ == nullptr) {
        return {};
    }
    const char *msg = ::sqlite3_errmsg(db_);
    return msg != nullptr ? std::string(msg) : std::string{};
}

int SqliteDb::lastErrorCode() const noexcept
{
    return db_ != nullptr ? ::sqlite3_extended_errcode(db_) : SQLITE_MISUSE;
}

// ---------------------------------------------------------------------------
// SqliteTransaction
// ---------------------------------------------------------------------------

SqliteTransaction::~SqliteTransaction()
{
    if (active_ && db_ != nullptr && db_->isOpen()) {
        (void)db_->exec("ROLLBACK;");
    }
    active_ = false;
    db_ = nullptr;
}

SqliteTransaction::SqliteTransaction(SqliteTransaction &&other) noexcept
    : db_(std::exchange(other.db_, nullptr))
    , active_(std::exchange(other.active_, false))
{
}

SqliteTransaction &SqliteTransaction::operator=(SqliteTransaction &&other) noexcept
{
    if (this != &other) {
        if (active_ && db_ != nullptr && db_->isOpen()) {
            (void)db_->exec("ROLLBACK;");
        }
        db_ = std::exchange(other.db_, nullptr);
        active_ = std::exchange(other.active_, false);
    }
    return *this;
}

std::expected<SqliteTransaction, std::string> SqliteTransaction::begin(SqliteDb &db, Mode mode)
{
    std::string_view sql;
    switch (mode) {
    case Mode::Deferred:
        sql = "BEGIN DEFERRED;";
        break;
    case Mode::Immediate:
        sql = "BEGIN IMMEDIATE;";
        break;
    case Mode::Exclusive:
        sql = "BEGIN EXCLUSIVE;";
        break;
    }
    if (auto res = db.exec(sql); !res) {
        return std::unexpected(std::move(res.error()));
    }
    return SqliteTransaction(&db);
}

std::expected<void, std::string> SqliteTransaction::commit()
{
    if (!active_ || db_ == nullptr) {
        return std::unexpected(std::string("SqliteTransaction is not active"));
    }
    auto res = db_->exec("COMMIT;");
    if (res) {
        active_ = false;
    }
    return res;
}

std::expected<void, std::string> SqliteTransaction::rollback()
{
    if (!active_ || db_ == nullptr) {
        return std::unexpected(std::string("SqliteTransaction is not active"));
    }
    active_ = false;
    return db_->exec("ROLLBACK;");
}

// ---------------------------------------------------------------------------
// SqliteSavepoint
// ---------------------------------------------------------------------------

SqliteSavepoint::~SqliteSavepoint()
{
    if (active_ && db_ != nullptr && db_->isOpen()) {
        (void)db_->exec("ROLLBACK TO SAVEPOINT " + name_ + ";");
        (void)db_->exec("RELEASE SAVEPOINT " + name_ + ";");
    }
    active_ = false;
    db_ = nullptr;
}

SqliteSavepoint::SqliteSavepoint(SqliteSavepoint &&other) noexcept
    : db_(std::exchange(other.db_, nullptr))
    , name_(std::move(other.name_))
    , active_(std::exchange(other.active_, false))
{
}

SqliteSavepoint &SqliteSavepoint::operator=(SqliteSavepoint &&other) noexcept
{
    if (this != &other) {
        if (active_ && db_ != nullptr && db_->isOpen()) {
            (void)db_->exec("ROLLBACK TO SAVEPOINT " + name_ + ";");
            (void)db_->exec("RELEASE SAVEPOINT " + name_ + ";");
        }
        db_ = std::exchange(other.db_, nullptr);
        name_ = std::move(other.name_);
        active_ = std::exchange(other.active_, false);
    }
    return *this;
}

std::expected<SqliteSavepoint, std::string> SqliteSavepoint::begin(SqliteDb &db, std::string_view name)
{
    std::string rawName;
    if (name.empty()) {
        rawName = "mzt_sp_" + std::to_string(gNextSavepointId.fetch_add(1, std::memory_order_relaxed));
    } else {
        rawName = std::string(name);
    }
    std::string quoted = quoteIdent(rawName);
    if (auto res = db.exec("SAVEPOINT " + quoted + ";"); !res) {
        return std::unexpected(std::move(res.error()));
    }
    return SqliteSavepoint(&db, std::move(quoted));
}

std::expected<void, std::string> SqliteSavepoint::release()
{
    if (!active_ || db_ == nullptr) {
        return std::unexpected(std::string("SqliteSavepoint is not active"));
    }
    auto res = db_->exec("RELEASE SAVEPOINT " + name_ + ";");
    if (res) {
        active_ = false;
    }
    return res;
}

std::expected<void, std::string> SqliteSavepoint::rollback()
{
    if (!active_ || db_ == nullptr) {
        return std::unexpected(std::string("SqliteSavepoint is not active"));
    }
    active_ = false;
    auto rb = db_->exec("ROLLBACK TO SAVEPOINT " + name_ + ";");
    auto rel = db_->exec("RELEASE SAVEPOINT " + name_ + ";");
    if (!rb) {
        return rb;
    }
    return rel;
}

// ---------------------------------------------------------------------------
// SQL helpers
// ---------------------------------------------------------------------------

std::string quoteIdent(std::string_view ident)
{
    std::string out;
    out.reserve(ident.size() + 2);
    out.push_back('"');
    for (const char ch : ident) {
        if (ch == '"') {
            out.push_back('"');
        }
        out.push_back(ch);
    }
    out.push_back('"');
    return out;
}

std::string escapeLike(std::string_view value, char escapeChar)
{
    std::string out;
    out.reserve(value.size());
    for (const char ch : value) {
        if (ch == escapeChar || ch == '%' || ch == '_') {
            out.push_back(escapeChar);
        }
        out.push_back(ch);
    }
    return out;
}

} // namespace muzaiten::native

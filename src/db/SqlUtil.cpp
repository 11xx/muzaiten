#include "db/SqlUtil.h"
#include "db/WalCheckpointer.h"

#include "native/Crypto.h"

#include <chrono>
#include <thread>
#include <utility>

namespace SqlUtil {

namespace {

void recordError(std::string_view message, std::string *error)
{
    muzaiten::native::SqliteErrorCapture::record(message);
    if (error != nullptr) {
        error->assign(message.data(), message.size());
    }
}

} // namespace

bool exec(muzaiten::native::SqliteDb &db, std::string_view sql, std::string *error)
{
    auto res = db.exec(sql);
    if (!res) {
        recordError(res.error(), error);
        return false;
    }
    return true;
}

std::optional<muzaiten::native::SqliteStmt> prepare(const muzaiten::native::SqliteDb &db,
                                                    std::string_view sql,
                                                    std::string *error)
{
    auto res = db.prepare(sql);
    if (!res) {
        recordError(res.error(), error);
        return std::nullopt;
    }
    return std::move(*res);
}

bool step(muzaiten::native::SqliteStmt &stmt, std::string *error)
{
    auto res = stmt.step();
    if (!res) {
        recordError(res.error(), error);
        return false;
    }
    return *res;
}

bool stepChecked(muzaiten::native::SqliteStmt &stmt, bool *hadError, std::string *error)
{
    auto res = stmt.step();
    if (!res) {
        recordError(res.error(), error);
        if (hadError != nullptr) *hadError = true;
        return false;
    }
    return *res;
}

bool execStmt(muzaiten::native::SqliteStmt &stmt, std::string *error)
{
    auto res = stmt.exec();
    if (!res) {
        recordError(res.error(), error);
        return false;
    }
    return true;
}

Savepoint::Savepoint(muzaiten::native::SqliteDb &database, std::string *error, Lock lock)
    : m_database(database)
    , m_name("sp_" + muzaiten::native::randomHex(16))
    , m_error(error)
{
    if (lock == Lock::Immediate) {
        if (!exec(m_database, "BEGIN IMMEDIATE;", m_error)) {
            return;
        }
        m_outerTransaction = true;
    }
    m_active = exec(m_database, "SAVEPOINT " + m_name + ";", m_error);
    if (!m_active && m_outerTransaction) {
        (void)m_database.exec("ROLLBACK;");
        m_outerTransaction = false;
    }
}

Savepoint::~Savepoint()
{
    if (m_active && m_database.isOpen()) {
        (void)m_database.exec("ROLLBACK TO " + m_name + ";");
        (void)m_database.exec("RELEASE " + m_name + ";");
    }
    if (m_outerTransaction && m_database.isOpen()) {
        (void)m_database.exec("ROLLBACK;");
    }
}

bool Savepoint::commit()
{
    if (!m_active) return false;
    if (!exec(m_database, "RELEASE " + m_name + ";", m_error)) {
        return false;
    }
    m_active = false;
    if (m_outerTransaction) {
        if (!exec(m_database, "COMMIT;", m_error)) {
            return false;
        }
        m_outerTransaction = false;
    }
    return true;
}

bool Savepoint::rollback()
{
    if (!m_active) return true;
    if (!exec(m_database, "ROLLBACK TO " + m_name + ";", m_error)) {
        return false;
    }
    if (!exec(m_database, "RELEASE " + m_name + ";", m_error)) {
        return false;
    }
    m_active = false;
    if (m_outerTransaction) {
        if (!exec(m_database, "ROLLBACK;", m_error)) {
            return false;
        }
        m_outerTransaction = false;
    }
    return true;
}

bool enableWal(muzaiten::native::SqliteDb &database, std::string *error)
{
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (true) {
        auto res = database.exec("PRAGMA journal_mode = WAL;");
        if (res) return true;
        if (!muzaiten::native::isBusyErrorCode(database.lastErrorCode())
            || std::chrono::steady_clock::now() >= deadline) {
            recordError(res.error(), error);
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
}

bool validateSchemaVersion(muzaiten::native::SqliteDb &database, std::string_view table,
                           std::string_view key, int supported, std::string *error)
{
    auto res = database.validateSchemaVersion(table, key, supported);
    if (!res) {
        recordError(res.error(), error);
        return false;
    }
    return true;
}

bool writeWalFrame(muzaiten::native::SqliteDb &database, std::string *error)
{
    auto res = database.writeWalFrame();
    if (!res) {
        recordError(res.error(), error);
        return false;
    }
    return true;
}

bool disableAutoCheckpoint(muzaiten::native::SqliteDb &database, std::string *error)
{
    if (!exec(database, "PRAGMA wal_autocheckpoint=0;", error)) {
        return false;
    }
    if (!database.setWalHook([](std::string_view file, int nFrame) {
            if (nFrame < WalCheckpointer::kForcedCheckpointFrames) return;
            WalCheckpointer::notifyWalCommit(file, nFrame);
        })) {
        recordError("SQLite connection handle is null", error);
        return false;
    }
    return true;
}

std::string likeEscaped(std::string_view value)
{
    std::string out;
    out.reserve(value.size());
    for (char ch : value) {
        if (ch == '\\' || ch == '%' || ch == '_') {
            out.push_back('\\');
        }
        out.push_back(ch);
    }
    return out;
}

bool tableHasColumn(const muzaiten::native::SqliteDb &database, std::string_view table, std::string_view column)
{
    return database.tableHasColumn(table, column);
}

bool ensureColumn(muzaiten::native::SqliteDb &database, std::string_view table, std::string_view column,
                  std::string_view definition, std::string *error)
{
    auto res = database.ensureColumn(table, column, definition);
    if (!res) {
        recordError(res.error(), error);
        return false;
    }
    return true;
}

std::string sqlPlaceholders(std::size_t count)
{
    if (count == 0) return {};
    std::string out;
    out.reserve(count * 3 - 2);
    for (std::size_t i = 0; i < count; ++i) {
        if (i > 0) out.append(", ");
        out.push_back('?');
    }
    return out;
}

} // namespace SqlUtil

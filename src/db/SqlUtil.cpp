#include "db/SqlUtil.h"
#include "db/WalCheckpointer.h"

#include <QSqlDriver>
#include <QSqlError>
#include <QSqlQuery>
#include <QStringList>
#include <QVariant>
#include <QUuid>
#include <sqlite3.h>
#include <cstring>
#include <utility>

namespace SqlUtil {

namespace {
thread_local ErrorCapture *activeErrors = nullptr;

int walCommitHook(void *, sqlite3 *db, const char *zDb, int nFrame)
{
    if (nFrame < WalCheckpointer::kForcedCheckpointFrames) return SQLITE_OK;
    const char *file = sqlite3_db_filename(db, zDb);
    if (file != nullptr && *file != '\0') {
        WalCheckpointer::notifyWalCommit(QString::fromUtf8(file), nFrame);
    }
    return SQLITE_OK;
}
}

ErrorCapture::ErrorCapture() : m_previous(std::exchange(activeErrors, this)) {}
ErrorCapture::~ErrorCapture() { activeErrors = m_previous; }
void ErrorCapture::record(const QString &message)
{
    if (activeErrors != nullptr && activeErrors->m_error.isEmpty())
        activeErrors->m_error = message;
}

bool Query::checked(bool ok)
{
    if (!ok && lastError().isValid())
        ErrorCapture::record(lastError().text());
    return ok;
}
bool Query::prepare(const QString &sql) { return checked(QSqlQuery::prepare(sql)); }
bool Query::exec() { return checked(QSqlQuery::exec()); }
bool Query::exec(const QString &sql) { return checked(QSqlQuery::exec(sql)); }
bool Query::next() { return checked(QSqlQuery::next()); }
bool Query::execBatch(BatchExecutionMode mode) { return checked(QSqlQuery::execBatch(mode)); }


Savepoint::Savepoint(QSqlDatabase database, QString *error, Lock lock)
    : m_database(std::move(database))
    , m_name(QStringLiteral("sp_") + QUuid::createUuid().toString(QUuid::Id128))
    , m_error(error)
{
    if (lock == Lock::Immediate) {
        SqlUtil::Query begin(m_database);
        if (!begin.exec(QStringLiteral("BEGIN IMMEDIATE"))) {
            if (m_error != nullptr) *m_error = begin.lastError().text();
            return;
        }
        m_outerTransaction = true;
    }
    SqlUtil::Query query(m_database);
    m_active = query.exec(QStringLiteral("SAVEPOINT ") + m_name);
    if (!m_active) {
        if (m_error != nullptr) *m_error = query.lastError().text();
        if (m_outerTransaction) {
            SqlUtil::Query rollback(m_database);
            rollback.exec(QStringLiteral("ROLLBACK"));
            m_outerTransaction = false;
        }
    }
}

Savepoint::~Savepoint()
{
    if (m_active) {
        SqlUtil::Query query(m_database);
        query.exec(QStringLiteral("ROLLBACK TO ") + m_name);
        query.exec(QStringLiteral("RELEASE ") + m_name);
    }
    if (m_outerTransaction) {
        SqlUtil::Query query(m_database);
        query.exec(QStringLiteral("ROLLBACK"));
    }
}

bool Savepoint::commit()
{
    if (!m_active) return false;
    SqlUtil::Query query(m_database);
    if (!query.exec(QStringLiteral("RELEASE ") + m_name)) {
        if (m_error != nullptr) *m_error = query.lastError().text();
        return false;
    }
    m_active = false;
    if (m_outerTransaction) {
        if (!query.exec(QStringLiteral("COMMIT"))) {
            if (m_error != nullptr) *m_error = query.lastError().text();
            return false;
        }
        m_outerTransaction = false;
    }
    return true;
}

bool Savepoint::rollback()
{
    if (!m_active) return true;
    SqlUtil::Query query(m_database);
    if (!query.exec(QStringLiteral("ROLLBACK TO ") + m_name)) {
        if (m_error != nullptr) *m_error = query.lastError().text();
        return false;
    }
    if (!query.exec(QStringLiteral("RELEASE ") + m_name)) {
        if (m_error != nullptr) *m_error = query.lastError().text();
        return false;
    }
    m_active = false;
    if (m_outerTransaction) {
        if (!query.exec(QStringLiteral("ROLLBACK"))) {
            if (m_error != nullptr) *m_error = query.lastError().text();
            return false;
        }
        m_outerTransaction = false;
    }
    return true;
}

bool validateSchemaVersion(QSqlDatabase database, const QString &table,
                           const QString &key, int supported, QString *error)
{
    SqlUtil::Query query(database);
    query.prepare(QStringLiteral("SELECT 1 FROM sqlite_master WHERE type = 'table' AND name = ?"));
    query.addBindValue(table);
    if (!query.exec()) {
        if (error != nullptr) *error = query.lastError().text();
        return false;
    }
    if (!query.next()) return true;
    query.finish();
    query.prepare(key.isEmpty() ? QStringLiteral("SELECT MAX(version) FROM %1").arg(table)
                                : QStringLiteral("SELECT value FROM %1 WHERE key = ?").arg(table));
    if (!key.isEmpty()) query.addBindValue(key);
    if (!query.exec()) {
        if (error != nullptr) *error = query.lastError().text();
        return false;
    }
    if (!query.next() || query.value(0).isNull()) return true;
    bool ok = false;
    const qint64 version = query.value(0).toLongLong(&ok);
    if (!ok || version < 0 || version > supported) {
        if (error != nullptr) *error = !ok || version < 0 ? QStringLiteral("Invalid schema version metadata")
            : QStringLiteral("Unsupported schema version %1 (maximum supported: %2)").arg(version).arg(supported);
        return false;
    }
    return true;
}

bool writeWalFrame(QSqlDatabase database, QString *error)
{
    SqlUtil::Query header(database);
    if (!header.exec(QStringLiteral("PRAGMA user_version")) || !header.next()) {
        if (error != nullptr) *error = header.lastError().text();
        return false;
    }
    const int userVersion = header.value(0).toInt();
    header.finish();
    if (!header.exec(QStringLiteral("PRAGMA user_version = %1").arg(userVersion))) {
        if (error != nullptr) *error = header.lastError().text();
        return false;
    }
    return true;
}

bool disableAutoCheckpoint(QSqlDatabase database, QString *error)
{
    SqlUtil::Query query(database);
    if (!query.exec(QStringLiteral("PRAGMA wal_autocheckpoint=0"))) {
        if (error != nullptr) *error = query.lastError().text();
        return false;
    }
    QSqlDriver *driver = database.driver();
    const QVariant handle = driver ? driver->handle() : QVariant();
    if (!handle.isValid() || std::strcmp(handle.typeName(), "sqlite3*") != 0) {
        if (error != nullptr) *error = QStringLiteral("SQLite driver handle is unavailable");
        return false;
    }
    sqlite3 *sqlite = *static_cast<sqlite3 *const *>(handle.constData());
    if (sqlite == nullptr) {
        if (error != nullptr) *error = QStringLiteral("SQLite connection handle is null");
        return false;
    }
    sqlite3_wal_hook(sqlite, &walCommitHook, nullptr);
    return true;
}

QString likeEscaped(QString value)
{
    value.replace(QLatin1Char('\\'), QStringLiteral("\\\\"));
    value.replace(QLatin1Char('%'), QStringLiteral("\\%"));
    value.replace(QLatin1Char('_'), QStringLiteral("\\_"));
    return value;
}

bool tableHasColumn(QSqlDatabase database, const QString &table, const QString &column)
{
    SqlUtil::Query query(database);
    if (!query.exec(QStringLiteral("PRAGMA table_info(%1)").arg(table))) {
        return false;
    }
    while (query.next()) {
        if (query.value(1).toString() == column) {
            return true;
        }
    }
    return false;
}

bool ensureColumn(QSqlDatabase database, const QString &table, const QString &column,
                  const QString &definition, QString *error)
{
    if (tableHasColumn(database, table, column)) {
        return true;
    }
    SqlUtil::Query query(database);
    if (!query.exec(QStringLiteral("ALTER TABLE %1 ADD COLUMN %2").arg(table, definition))) {
        if (error != nullptr) {
            *error = query.lastError().text();
        }
        return false;
    }
    return true;
}

QString sqlPlaceholders(qsizetype count)
{
    QStringList marks;
    marks.reserve(count);
    for (qsizetype i = 0; i < count; ++i) {
        marks << QStringLiteral("?");
    }
    return marks.join(QStringLiteral(", "));
}

} // namespace SqlUtil

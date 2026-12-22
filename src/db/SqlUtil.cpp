#include "db/SqlUtil.h"
#include "db/WalCheckpointer.h"

#include <QStringList>
#include <QUuid>

#include <utility>

namespace SqlUtil {

namespace {

void recordError(std::string_view message, QString *error)
{
    muzaiten::native::SqliteErrorCapture::record(message);
    if (error != nullptr) {
        *error = fromUtf8(message);
    }
}

} // namespace

bool exec(muzaiten::native::SqliteDb &db, std::string_view sql, QString *error)
{
    auto res = db.exec(sql);
    if (!res) {
        recordError(res.error(), error);
        return false;
    }
    return true;
}

bool exec(muzaiten::native::SqliteDb &db, const QString &sql, QString *error)
{
    return exec(db, toUtf8(sql), error);
}

std::optional<muzaiten::native::SqliteStmt> prepare(const muzaiten::native::SqliteDb &db,
                                                    std::string_view sql,
                                                    QString *error)
{
    auto res = db.prepare(sql);
    if (!res) {
        recordError(res.error(), error);
        return std::nullopt;
    }
    return std::move(*res);
}

std::optional<muzaiten::native::SqliteStmt> prepare(const muzaiten::native::SqliteDb &db,
                                                    const QString &sql,
                                                    QString *error)
{
    return prepare(db, toUtf8(sql), error);
}

bool step(muzaiten::native::SqliteStmt &stmt, QString *error)
{
    auto res = stmt.step();
    if (!res) {
        recordError(res.error(), error);
        return false;
    }
    return *res;
}

bool stepChecked(muzaiten::native::SqliteStmt &stmt, bool *hadError, QString *error)
{
    auto res = stmt.step();
    if (!res) {
        recordError(res.error(), error);
        if (hadError != nullptr) *hadError = true;
        return false;
    }
    return *res;
}

bool execStmt(muzaiten::native::SqliteStmt &stmt, QString *error)
{
    auto res = stmt.exec();
    if (!res) {
        recordError(res.error(), error);
        return false;
    }
    return true;
}

Savepoint::Savepoint(muzaiten::native::SqliteDb &database, QString *error, Lock lock)
    : m_database(database)
    , m_name("sp_" + QUuid::createUuid().toString(QUuid::Id128).toStdString())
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

bool validateSchemaVersion(muzaiten::native::SqliteDb &database, const QString &table,
                           const QString &key, int supported, QString *error)
{
    auto res = database.validateSchemaVersion(toUtf8(table), toUtf8(key), supported);
    if (!res) {
        recordError(res.error(), error);
        return false;
    }
    return true;
}

bool writeWalFrame(muzaiten::native::SqliteDb &database, QString *error)
{
    auto res = database.writeWalFrame();
    if (!res) {
        recordError(res.error(), error);
        return false;
    }
    return true;
}

bool disableAutoCheckpoint(muzaiten::native::SqliteDb &database, QString *error)
{
    if (!exec(database, "PRAGMA wal_autocheckpoint=0;", error)) {
        return false;
    }
    if (!database.setWalHook([](std::string_view file, int nFrame) {
            if (nFrame < WalCheckpointer::kForcedCheckpointFrames) return;
            WalCheckpointer::notifyWalCommit(fromUtf8(file), nFrame);
        })) {
        recordError("SQLite connection handle is null", error);
        return false;
    }
    return true;
}

QString likeEscaped(QString value)
{
    value.replace(QLatin1Char('\\'), QStringLiteral("\\\\"));
    value.replace(QLatin1Char('%'), QStringLiteral("\\%"));
    value.replace(QLatin1Char('_'), QStringLiteral("\\_"));
    return value;
}

bool tableHasColumn(const muzaiten::native::SqliteDb &database, const QString &table, const QString &column)
{
    return database.tableHasColumn(toUtf8(table), toUtf8(column));
}

bool ensureColumn(muzaiten::native::SqliteDb &database, const QString &table, const QString &column,
                  const QString &definition, QString *error)
{
    auto res = database.ensureColumn(toUtf8(table), toUtf8(column), toUtf8(definition));
    if (!res) {
        recordError(res.error(), error);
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

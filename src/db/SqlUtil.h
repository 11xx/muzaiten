#pragma once

#include <QSqlDatabase>
#include <QSqlQuery>
#include <QString>

namespace SqlUtil {

// Collects query failures within one worker operation, including failures from
// store methods whose value return alone cannot distinguish an empty result.
class ErrorCapture final {
public:
    ErrorCapture();
    ~ErrorCapture();
    ErrorCapture(const ErrorCapture &) = delete;
    ErrorCapture &operator=(const ErrorCapture &) = delete;
    const QString &error() const { return m_error; }
    static void record(const QString &message);
private:
    ErrorCapture *m_previous = nullptr;
    QString m_error;
};

class Query : public QSqlQuery {
public:
    using QSqlQuery::QSqlQuery;
    bool prepare(const QString &sql);
    bool exec();
    bool exec(const QString &sql);
    bool next();
    bool execBatch(BatchExecutionMode mode = ValuesAsRows);
private:
    bool checked(bool ok);
};

QString likeEscaped(QString value);
bool tableHasColumn(QSqlDatabase database, const QString &table, const QString &column);
bool ensureColumn(QSqlDatabase database, const QString &table, const QString &column,
                  const QString &definition, QString *error);
QString sqlPlaceholders(qsizetype count);

class Savepoint final {
public:
    // Immediate starts a transaction with BEGIN IMMEDIATE before the savepoint,
    // so the first statement takes the write lock through the connection's busy
    // handler. A deferred savepoint that later upgrades a read transaction to a
    // write gets SQLITE_BUSY at once, without consulting the handler.
    enum class Lock { Deferred, Immediate };
    Savepoint(QSqlDatabase database, QString *error, Lock lock = Lock::Deferred);
    ~Savepoint();
    Savepoint(const Savepoint &) = delete;
    Savepoint &operator=(const Savepoint &) = delete;
    bool active() const { return m_active; }
    bool commit();
    bool rollback();
private:
    QSqlDatabase m_database;
    QString m_name;
    QString *m_error;
    bool m_active = false;
    bool m_outerTransaction = false;
};

bool validateSchemaVersion(QSqlDatabase database, const QString &table,
                           const QString &key, int supported, QString *error);

// Rewrites user_version with its own value inside the caller's write
// transaction. That always dirties the header page, so the commit appends a
// WAL frame even when nothing else changed. The first frame of an empty or
// restarted WAL syncs the WAL header (and, for a new WAL file, its
// directory); a store calls this where those syncs belong, so the next write
// on its connection appends without syncing.
bool writeWalFrame(QSqlDatabase database, QString *error);

// Turns off the connection's automatic WAL checkpoints (wal_autocheckpoint=0)
// and installs the WalCheckpointer commit hook on the underlying SQLite handle.
// Closing the last connection still checkpoints and removes the WAL.
bool disableAutoCheckpoint(QSqlDatabase database, QString *error = nullptr);

} // namespace SqlUtil

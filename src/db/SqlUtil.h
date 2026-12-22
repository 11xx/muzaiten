#pragma once

#include "native/SqliteDb.h"

#include <QByteArray>
#include <QString>

#include <cstdint>
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <string_view>

namespace SqlUtil {

inline std::string toUtf8(const QString &value)
{
    const QByteArray bytes = value.toUtf8();
    return std::string(bytes.constData(), static_cast<std::size_t>(bytes.size()));
}

inline QString fromUtf8(std::string_view value)
{
    return QString::fromUtf8(value.data(), static_cast<qsizetype>(value.size()));
}

inline std::filesystem::path fsPath(const QString &path)
{
    const QByteArray bytes = path.toUtf8();
    return std::filesystem::path(std::string(bytes.constData(), static_cast<std::size_t>(bytes.size())));
}

inline std::span<const uint8_t> blobSpan(const QByteArray &bytes) noexcept
{
    return std::span<const uint8_t>(
        reinterpret_cast<const uint8_t *>(bytes.constData()),
        static_cast<std::size_t>(bytes.size()));
}

inline QByteArray columnBytes(const muzaiten::native::SqliteStmt &stmt, int col)
{
    if (stmt.columnIsNull(col)) return QByteArray();
    const auto view = stmt.columnBlobView(col);
    if (view.empty()) return QByteArray("");
    return QByteArray(reinterpret_cast<const char *>(view.data()), static_cast<qsizetype>(view.size()));
}

inline QString columnString(const muzaiten::native::SqliteStmt &stmt, int col)
{
    if (stmt.columnIsNull(col)) return QString();
    return fromUtf8(stmt.columnTextView(col));
}

inline bool bindText(muzaiten::native::SqliteStmt &stmt, int index, const QString &value)
{
    if (value.isNull()) return stmt.bindNull(index);
    return stmt.bind(index, toUtf8(value));
}

inline bool bindText(muzaiten::native::SqliteStmt &stmt, std::string_view name, const QString &value)
{
    if (value.isNull()) return stmt.bindNull(name);
    return stmt.bind(name, toUtf8(value));
}

inline bool bindBlob(muzaiten::native::SqliteStmt &stmt, int index, const QByteArray &value)
{
    if (value.isNull()) return stmt.bindNull(index);
    return stmt.bindBlob(index, blobSpan(value));
}

inline bool bindBlob(muzaiten::native::SqliteStmt &stmt, std::string_view name, const QByteArray &value)
{
    if (value.isNull()) return stmt.bindNull(name);
    return stmt.bindBlob(name, blobSpan(value));
}

// Records failures to muzaiten::native::SqliteErrorCapture and optionally *error.
bool exec(muzaiten::native::SqliteDb &db, std::string_view sql, QString *error = nullptr);
inline bool exec(muzaiten::native::SqliteDb &db, const char *sql, QString *error = nullptr)
{
    return exec(db, std::string_view(sql ? sql : ""), error);
}
bool exec(muzaiten::native::SqliteDb &db, const QString &sql, QString *error = nullptr);
std::optional<muzaiten::native::SqliteStmt> prepare(const muzaiten::native::SqliteDb &db,
                                                    std::string_view sql,
                                                    QString *error = nullptr);
inline std::optional<muzaiten::native::SqliteStmt> prepare(const muzaiten::native::SqliteDb &db,
                                                           const char *sql,
                                                           QString *error = nullptr)
{
    return prepare(db, std::string_view(sql ? sql : ""), error);
}
std::optional<muzaiten::native::SqliteStmt> prepare(const muzaiten::native::SqliteDb &db,
                                                    const QString &sql,
                                                    QString *error = nullptr);
bool step(muzaiten::native::SqliteStmt &stmt, QString *error = nullptr);
bool stepChecked(muzaiten::native::SqliteStmt &stmt, bool *hadError, QString *error = nullptr);
bool execStmt(muzaiten::native::SqliteStmt &stmt, QString *error = nullptr);

QString likeEscaped(QString value);
bool tableHasColumn(const muzaiten::native::SqliteDb &database, const QString &table, const QString &column);
bool ensureColumn(muzaiten::native::SqliteDb &database, const QString &table, const QString &column,
                  const QString &definition, QString *error);
QString sqlPlaceholders(qsizetype count);

class Savepoint final {
public:
    // Immediate starts a transaction with BEGIN IMMEDIATE before the savepoint,
    // so the first statement takes the write lock through the connection's busy
    // handler. A deferred savepoint that later upgrades a read transaction to a
    // write gets SQLITE_BUSY at once, without consulting the handler.
    enum class Lock { Deferred, Immediate };
    Savepoint(muzaiten::native::SqliteDb &database, QString *error, Lock lock = Lock::Deferred);
    ~Savepoint();
    Savepoint(const Savepoint &) = delete;
    Savepoint &operator=(const Savepoint &) = delete;
    bool active() const { return m_active; }
    bool commit();
    bool rollback();
private:
    muzaiten::native::SqliteDb &m_database;
    std::string m_name;
    QString *m_error;
    bool m_active = false;
    bool m_outerTransaction = false;
};

bool validateSchemaVersion(muzaiten::native::SqliteDb &database, const QString &table,
                           const QString &key, int supported, QString *error);

// Rewrites user_version with its own value inside the caller's write
// transaction. That always dirties the header page, so the commit appends a
// WAL frame even when nothing else changed. The first frame of an empty or
// restarted WAL syncs the WAL header (and, for a new WAL file, its
// directory); a store calls this where those syncs belong, so the next write
// on its connection appends without syncing.
bool writeWalFrame(muzaiten::native::SqliteDb &database, QString *error);

// Turns off the connection's automatic WAL checkpoints (wal_autocheckpoint=0)
// and installs the WalCheckpointer commit hook on the underlying SQLite handle.
// Closing the last connection still checkpoints and removes the WAL.
bool disableAutoCheckpoint(muzaiten::native::SqliteDb &database, QString *error = nullptr);

} // namespace SqlUtil

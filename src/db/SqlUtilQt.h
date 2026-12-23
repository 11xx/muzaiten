#pragma once

#include "db/SqlUtil.h"

#include <QByteArray>
#include <QString>
#include <QStringList>

#include <cstdint>
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <string_view>

// Transitional QString/QByteArray helpers for Qt-bearing DB/feature callers.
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

inline std::span<const std::uint8_t> blobSpan(const QByteArray &bytes) noexcept
{
    return std::span<const std::uint8_t>(
        reinterpret_cast<const std::uint8_t *>(bytes.constData()),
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

inline bool bindText(muzaiten::native::SqliteStmt &stmt, int index, std::string_view value)
{
    return stmt.bind(index, value);
}

inline bool bindText(muzaiten::native::SqliteStmt &stmt, std::string_view name, const QString &value)
{
    if (value.isNull()) return stmt.bindNull(name);
    return stmt.bind(name, toUtf8(value));
}

inline bool bindText(muzaiten::native::SqliteStmt &stmt, std::string_view name, std::string_view value)
{
    return stmt.bind(name, value);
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

inline bool exec(muzaiten::native::SqliteDb &db, std::string_view sql, QString *error)
{
    std::string err;
    const bool ok = exec(db, sql, error ? &err : nullptr);
    if (!ok && error) *error = fromUtf8(err);
    return ok;
}

inline bool exec(muzaiten::native::SqliteDb &db, const char *sql, QString *error)
{
    return exec(db, std::string_view(sql ? sql : ""), error);
}

inline bool exec(muzaiten::native::SqliteDb &db, const QString &sql, QString *error = nullptr)
{
    return exec(db, std::string_view(toUtf8(sql)), error);
}

inline std::optional<muzaiten::native::SqliteStmt> prepare(const muzaiten::native::SqliteDb &db,
                                                           std::string_view sql,
                                                           QString *error)
{
    std::string err;
    auto stmt = prepare(db, sql, error ? &err : nullptr);
    if (!stmt && error) *error = fromUtf8(err);
    return stmt;
}

inline std::optional<muzaiten::native::SqliteStmt> prepare(const muzaiten::native::SqliteDb &db,
                                                           const char *sql,
                                                           QString *error)
{
    return prepare(db, std::string_view(sql ? sql : ""), error);
}

inline std::optional<muzaiten::native::SqliteStmt> prepare(const muzaiten::native::SqliteDb &db,
                                                           const QString &sql,
                                                           QString *error = nullptr)
{
    return prepare(db, std::string_view(toUtf8(sql)), error);
}

inline bool step(muzaiten::native::SqliteStmt &stmt, QString *error)
{
    std::string err;
    const bool ok = step(stmt, error ? &err : nullptr);
    if (!ok && error && !err.empty()) *error = fromUtf8(err);
    return ok;
}

inline bool stepChecked(muzaiten::native::SqliteStmt &stmt, bool *hadError, QString *error)
{
    std::string err;
    const bool ok = stepChecked(stmt, hadError, error ? &err : nullptr);
    if (!ok && error && !err.empty()) *error = fromUtf8(err);
    return ok;
}

inline bool execStmt(muzaiten::native::SqliteStmt &stmt, QString *error)
{
    std::string err;
    const bool ok = execStmt(stmt, error ? &err : nullptr);
    if (!ok && error) *error = fromUtf8(err);
    return ok;
}

inline QString likeEscaped(const QString &value)
{
    return fromUtf8(likeEscaped(std::string_view(toUtf8(value))));
}

inline bool tableHasColumn(const muzaiten::native::SqliteDb &database, const QString &table, const QString &column)
{
    return tableHasColumn(database, std::string_view(toUtf8(table)), std::string_view(toUtf8(column)));
}

inline bool ensureColumn(muzaiten::native::SqliteDb &database, const QString &table, const QString &column,
                         const QString &definition, QString *error)
{
    std::string err;
    const bool ok = ensureColumn(database, std::string_view(toUtf8(table)), std::string_view(toUtf8(column)),
                                 std::string_view(toUtf8(definition)), error ? &err : nullptr);
    if (!ok && error) *error = fromUtf8(err);
    return ok;
}

inline QString sqlPlaceholdersQt(qsizetype count)
{
    return fromUtf8(sqlPlaceholders(count > 0 ? static_cast<std::size_t>(count) : 0u));
}

inline bool validateSchemaVersion(muzaiten::native::SqliteDb &database, const QString &table,
                                  const QString &key, int supported, QString *error)
{
    std::string err;
    const bool ok = validateSchemaVersion(database, std::string_view(toUtf8(table)),
                                          std::string_view(toUtf8(key)), supported, error ? &err : nullptr);
    if (!ok && error) *error = fromUtf8(err);
    return ok;
}

inline bool writeWalFrame(muzaiten::native::SqliteDb &database, QString *error)
{
    std::string err;
    const bool ok = writeWalFrame(database, error ? &err : nullptr);
    if (!ok && error) *error = fromUtf8(err);
    return ok;
}

inline bool disableAutoCheckpoint(muzaiten::native::SqliteDb &database, QString *error)
{
    std::string err;
    const bool ok = disableAutoCheckpoint(database, error ? &err : nullptr);
    if (!ok && error) *error = fromUtf8(err);
    return ok;
}

class SavepointQt final {
public:
    using Lock = Savepoint::Lock;
    SavepointQt(muzaiten::native::SqliteDb &database, QString *error, Lock lock = Lock::Deferred)
        : m_error(error)
        , m_inner(database, error ? &m_errBuf : nullptr, lock)
    {
        syncError();
    }
    ~SavepointQt() = default;
    SavepointQt(const SavepointQt &) = delete;
    SavepointQt &operator=(const SavepointQt &) = delete;
    bool active() const { return m_inner.active(); }
    bool commit()
    {
        const bool ok = m_inner.commit();
        syncError();
        return ok;
    }
    bool rollback()
    {
        const bool ok = m_inner.rollback();
        syncError();
        return ok;
    }

private:
    void syncError()
    {
        if (m_error != nullptr && !m_errBuf.empty()) {
            *m_error = fromUtf8(m_errBuf);
        }
    }

    QString *m_error;
    std::string m_errBuf;
    Savepoint m_inner;
};

} // namespace SqlUtil

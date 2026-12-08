#pragma once

#include <QMetaType>
#include <QString>
#include <QVector>
#include <QtTypes>
#include <optional>

namespace Async {
using RequestId = quint64;
using Revision = quint64;
enum class Status { Ok, Canceled, Superseded, Failed };

enum class ErrorKind {
    None,
    Busy,
    DiskSpace,
    BudgetRefused,
    MalformedData,
    Cancelled,
    IoFault,
};

struct Error {
    QString code;
    QString message;
    ErrorKind kind = ErrorKind::None;
    QString operation;
    QString resourceKind;
    QString unit;
    std::optional<qint64> budget;
    std::optional<qint64> observed;
    std::optional<qint64> retryAfterMs;
    QString reason;

    Error() = default;
    Error(QString codeIn, QString messageIn, ErrorKind kindIn = ErrorKind::None,
          QString operationIn = {}, QString resourceKindIn = {}, QString unitIn = {},
          std::optional<qint64> budgetIn = std::nullopt, std::optional<qint64> observedIn = std::nullopt)
        : code(std::move(codeIn))
        , message(std::move(messageIn))
        , kind(kindIn)
        , operation(std::move(operationIn))
        , resourceKind(std::move(resourceKindIn))
        , unit(std::move(unitIn))
        , budget(budgetIn)
        , observed(observedIn)
    {
    }

    bool isEmpty() const
    {
        return kind == ErrorKind::None && code.isEmpty() && message.isEmpty() && reason.isEmpty();
    }
};

struct DiagnosticEntry {
    qint64 timestampMs = 0;
    QString surface;
    ErrorKind kind = ErrorKind::None;
    QString code;
    QString operation;
    QString resourceKind;
    QString unit;
    std::optional<qint64> budget;
    std::optional<qint64> observed;
};

QString errorKindCode(ErrorKind kind);
QString errorKindLabel(ErrorKind kind);
Error classifyStorageMessage(const QString &message, const QString &operation = {});
QString formatErrorSummary(const Error &error);
QString formatDiagnosticLine(const DiagnosticEntry &entry);

// Records structured, non-private failure metadata in a bounded ring buffer.
// Private file paths and track metadata are excluded by design.
void recordDiagnostic(const QString &surface, const Error &error);
QVector<DiagnosticEntry> recentDiagnostics();
void clearDiagnostics();

template <typename T> struct Result {
    RequestId request = 0;
    Revision revision = 0;
    Status status = Status::Failed;
    std::optional<T> value;
    Error error;
    bool ok() const { return status == Status::Ok && value.has_value(); }
};
class Fence {
public:
    RequestId issue() { return ++m_latest; }
    bool current(RequestId request) const { return request == m_latest; }
    void invalidate() { ++m_latest; }
private:
    RequestId m_latest = 0;
};
}

Q_DECLARE_METATYPE(Async::Error)

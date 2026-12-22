#include "core/AsyncResult.h"

#include <chrono>
#include <deque>
#include <mutex>

namespace Async {
namespace {

constexpr std::size_t kMaxDiagnosticEntries = 200;

struct DiagnosticRing {
    std::mutex mutex;
    std::deque<DiagnosticEntry> entries;
};

DiagnosticRing &diagnosticRing()
{
    static DiagnosticRing ring;
    return ring;
}

bool containsAny(const QString &haystack, std::initializer_list<QLatin1StringView> needles)
{
    for (const auto needle : needles) {
        if (haystack.contains(needle, Qt::CaseInsensitive)) {
            return true;
        }
    }
    return false;
}

} // namespace

QString errorKindCode(ErrorKind kind)
{
    switch (kind) {
    case ErrorKind::Busy: return QStringLiteral("busy");
    case ErrorKind::DiskSpace: return QStringLiteral("disk_space");
    case ErrorKind::BudgetRefused: return QStringLiteral("budget_refused");
    case ErrorKind::MalformedData: return QStringLiteral("malformed_data");
    case ErrorKind::Cancelled: return QStringLiteral("cancelled");
    case ErrorKind::IoFault: return QStringLiteral("io_fault");
    case ErrorKind::None: return QStringLiteral("none");
    }
    return QStringLiteral("io_fault");
}

QString errorKindLabel(ErrorKind kind)
{
    switch (kind) {
    case ErrorKind::Busy: return QStringLiteral("Library is temporarily busy");
    case ErrorKind::DiskSpace: return QStringLiteral("Disk or scratch space exhausted");
    case ErrorKind::BudgetRefused: return QStringLiteral("Read budget exceeded");
    case ErrorKind::MalformedData: return QStringLiteral("Malformed or unsupported store data");
    case ErrorKind::Cancelled: return QStringLiteral("Operation cancelled");
    case ErrorKind::IoFault: return QStringLiteral("Storage I/O error");
    case ErrorKind::None: return {};
    }
    return QStringLiteral("Storage error");
}

Error classifyStorageMessage(const QString &message, const QString &operation)
{
    Error error;
    error.message = message.trimmed();
    error.operation = operation;

    if (containsAny(error.message, {
            QLatin1StringView("interrupted"),
            QLatin1StringView("cancelled"),
            QLatin1StringView("canceled")})) {
        error.kind = ErrorKind::Cancelled;
    } else if (containsAny(error.message, {
            QLatin1StringView("database or disk is full"),
            QLatin1StringView("disk limit exceeded"),
            QLatin1StringView("no space left"),
            QLatin1StringView("disk quota"),
            QLatin1StringView("sqlite_full"),
            QLatin1StringView("enospc"),
            QLatin1StringView("edquot"),
            QLatin1StringView("scratch space")})) {
        error.kind = ErrorKind::DiskSpace;
        error.resourceKind = QStringLiteral("disk");
        error.unit = QStringLiteral("bytes");
    } else if (containsAny(error.message, {
            QLatin1StringView("database is locked"),
            QLatin1StringView("database table is locked"),
            QLatin1StringView("sqlite_busy"),
            QLatin1StringView("sqlite_locked"),
            QLatin1StringView("store is busy"),
            QLatin1StringView("is busy")})) {
        error.kind = ErrorKind::Busy;
        error.resourceKind = QStringLiteral("lock");
    } else if (containsAny(error.message, {
            QLatin1StringView("malformed"),
            QLatin1StringView("not a database"),
            QLatin1StringView("not a domain database"),
            QLatin1StringView("corrupt"),
            QLatin1StringView("unsupported schema"),
            QLatin1StringView("unsupported core schema"),
            QLatin1StringView("unexpected core schema"),
            QLatin1StringView("incomplete core schema"),
            QLatin1StringView("invalid local file capture"),
            QLatin1StringView("belongs to another sqlite application")})) {
        error.kind = ErrorKind::MalformedData;
        error.resourceKind = QStringLiteral("schema");
    } else {
        error.kind = ErrorKind::IoFault;
    }

    error.code = errorKindCode(error.kind);
    if (error.message.isEmpty()) {
        error.message = errorKindLabel(error.kind);
    }
    return error;
}

QString formatErrorSummary(const Error &error)
{
    QString text = error.message.trimmed();
    if (text.isEmpty()) {
        text = errorKindLabel(error.kind);
    }
    if (text.isEmpty()) {
        text = QStringLiteral("Storage operation failed");
    }
    if (error.budget.has_value() && error.observed.has_value()) {
        const QString unit = error.unit.isEmpty() ? QString() : (QLatin1Char(' ') + error.unit);
        const QString detail = QStringLiteral(" (limit %1%2, observed %3%2)")
                                   .arg(*error.budget)
                                   .arg(unit)
                                   .arg(*error.observed);
        if (!text.contains(QStringLiteral("limit "), Qt::CaseInsensitive)) {
            text += detail;
        }
    }
    return text;
}

QString formatDiagnosticLine(const DiagnosticEntry &entry)
{
    QString line = QStringLiteral("surface=%1 kind=%2 code=%3")
                       .arg(entry.surface.isEmpty() ? QStringLiteral("unknown") : entry.surface,
                            errorKindCode(entry.kind),
                            entry.code.isEmpty() ? errorKindCode(entry.kind) : entry.code);
    if (!entry.operation.isEmpty()) {
        line += QStringLiteral(" operation=%1").arg(entry.operation);
    }
    if (!entry.resourceKind.isEmpty()) {
        line += QStringLiteral(" resource=%1").arg(entry.resourceKind);
    }
    if (!entry.unit.isEmpty()) {
        line += QStringLiteral(" unit=%1").arg(entry.unit);
    }
    if (entry.budget.has_value()) {
        line += QStringLiteral(" budget=%1").arg(*entry.budget);
    }
    if (entry.observed.has_value()) {
        line += QStringLiteral(" observed=%1").arg(*entry.observed);
    }
    return line;
}

void recordDiagnostic(const QString &surface, const Error &error)
{
    if (error.kind == ErrorKind::Cancelled) {
        return;
    }
    const ErrorKind kind = error.kind == ErrorKind::None ? ErrorKind::IoFault : error.kind;
    DiagnosticEntry entry;
    entry.timestampMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::system_clock::now().time_since_epoch())
                            .count();
    entry.surface = surface;
    entry.kind = kind;
    entry.code = error.code.isEmpty() ? errorKindCode(kind) : error.code;
    entry.operation = error.operation;
    entry.resourceKind = error.resourceKind;
    entry.unit = error.unit;
    entry.budget = error.budget;
    entry.observed = error.observed;

    auto &ring = diagnosticRing();
    std::scoped_lock locker(ring.mutex);
    if (ring.entries.size() >= kMaxDiagnosticEntries) {
        ring.entries.pop_front();
    }
    ring.entries.push_back(std::move(entry));
}

QVector<DiagnosticEntry> recentDiagnostics()
{
    auto &ring = diagnosticRing();
    std::scoped_lock locker(ring.mutex);
    QVector<DiagnosticEntry> out;
    out.reserve(static_cast<qsizetype>(ring.entries.size()));
    for (const auto &entry : ring.entries) {
        out.push_back(entry);
    }
    return out;
}

void clearDiagnostics()
{
    auto &ring = diagnosticRing();
    std::scoped_lock locker(ring.mutex);
    ring.entries.clear();
}

} // namespace Async

#include "core/AsyncResult.h"

#include "native/Utf8.h"

#include <chrono>
#include <deque>
#include <initializer_list>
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

bool containsAny(std::string_view haystack, std::initializer_list<std::string_view> needles)
{
    for (const auto needle : needles) {
        if (muzaiten::native::containsCaseInsensitive(haystack, needle)) {
            return true;
        }
    }
    return false;
}

} // namespace

std::string errorKindCode(ErrorKind kind)
{
    switch (kind) {
    case ErrorKind::Busy: return "busy";
    case ErrorKind::DiskSpace: return "disk_space";
    case ErrorKind::BudgetRefused: return "budget_refused";
    case ErrorKind::MalformedData: return "malformed_data";
    case ErrorKind::Cancelled: return "cancelled";
    case ErrorKind::IoFault: return "io_fault";
    case ErrorKind::None: return "none";
    }
    return "io_fault";
}

std::string errorKindLabel(ErrorKind kind)
{
    switch (kind) {
    case ErrorKind::Busy: return "Library is temporarily busy";
    case ErrorKind::DiskSpace: return "Disk or scratch space exhausted";
    case ErrorKind::BudgetRefused: return "Read budget exceeded";
    case ErrorKind::MalformedData: return "Malformed or unsupported store data";
    case ErrorKind::Cancelled: return "Operation cancelled";
    case ErrorKind::IoFault: return "Storage I/O error";
    case ErrorKind::None: return {};
    }
    return "Storage error";
}

Error classifyStorageMessage(std::string_view message, std::string_view operation)
{
    Error error;
    error.message = muzaiten::native::trimUnicode(message);
    error.operation.assign(operation);

    if (containsAny(error.message, {
            "interrupted",
            "cancelled",
            "canceled"})) {
        error.kind = ErrorKind::Cancelled;
    } else if (containsAny(error.message, {
            "database or disk is full",
            "disk limit exceeded",
            "no space left",
            "disk quota",
            "sqlite_full",
            "enospc",
            "edquot",
            "scratch space"})) {
        error.kind = ErrorKind::DiskSpace;
        error.resourceKind = "disk";
        error.unit = "bytes";
    } else if (containsAny(error.message, {
            "database is locked",
            "database table is locked",
            "sqlite_busy",
            "sqlite_locked",
            "store is busy",
            "is busy"})) {
        error.kind = ErrorKind::Busy;
        error.resourceKind = "lock";
    } else if (containsAny(error.message, {
            "malformed",
            "not a database",
            "not a domain database",
            "corrupt",
            "unsupported schema",
            "unsupported core schema",
            "unexpected core schema",
            "incomplete core schema",
            "invalid local file capture",
            "belongs to another sqlite application"})) {
        error.kind = ErrorKind::MalformedData;
        error.resourceKind = "schema";
    } else {
        error.kind = ErrorKind::IoFault;
    }

    error.code = errorKindCode(error.kind);
    if (error.message.empty()) {
        error.message = errorKindLabel(error.kind);
    }
    return error;
}

std::string formatErrorSummary(const Error &error)
{
    std::string text = muzaiten::native::trimUnicode(error.message);
    if (text.empty()) {
        text = errorKindLabel(error.kind);
    }
    if (text.empty()) {
        text = "Storage operation failed";
    }
    if (error.budget.has_value() && error.observed.has_value()) {
        const std::string unit = error.unit.empty() ? std::string() : (" " + error.unit);
        const std::string detail = " (limit " + std::to_string(*error.budget) + unit
            + ", observed " + std::to_string(*error.observed) + unit + ")";
        if (!muzaiten::native::containsCaseInsensitive(text, "limit ")) {
            text += detail;
        }
    }
    return text;
}

std::string formatDiagnosticLine(const DiagnosticEntry &entry)
{
    std::string line = "surface=" + (entry.surface.empty() ? std::string("unknown") : entry.surface)
        + " kind=" + errorKindCode(entry.kind)
        + " code=" + (entry.code.empty() ? errorKindCode(entry.kind) : entry.code);
    if (!entry.operation.empty()) {
        line += " operation=" + entry.operation;
    }
    if (!entry.resourceKind.empty()) {
        line += " resource=" + entry.resourceKind;
    }
    if (!entry.unit.empty()) {
        line += " unit=" + entry.unit;
    }
    if (entry.budget.has_value()) {
        line += " budget=" + std::to_string(*entry.budget);
    }
    if (entry.observed.has_value()) {
        line += " observed=" + std::to_string(*entry.observed);
    }
    return line;
}

void recordDiagnostic(std::string_view surface, const Error &error)
{
    if (error.kind == ErrorKind::Cancelled) {
        return;
    }
    const ErrorKind kind = error.kind == ErrorKind::None ? ErrorKind::IoFault : error.kind;
    DiagnosticEntry entry;
    entry.timestampMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::system_clock::now().time_since_epoch())
                            .count();
    entry.surface.assign(surface);
    entry.kind = kind;
    entry.code = error.code.empty() ? errorKindCode(kind) : error.code;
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

std::vector<DiagnosticEntry> recentDiagnostics()
{
    auto &ring = diagnosticRing();
    std::scoped_lock locker(ring.mutex);
    std::vector<DiagnosticEntry> out;
    out.reserve(ring.entries.size());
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

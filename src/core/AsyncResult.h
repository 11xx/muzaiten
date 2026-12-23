#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace Async {
using RequestId = std::uint64_t;
using Revision = std::uint64_t;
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
    std::string code;
    std::string message;
    ErrorKind kind = ErrorKind::None;
    std::string operation;
    std::string resourceKind;
    std::string unit;
    std::optional<std::int64_t> budget;
    std::optional<std::int64_t> observed;
    std::optional<std::int64_t> retryAfterMs;
    std::string reason;

    Error() = default;
    Error(std::string codeIn, std::string messageIn, ErrorKind kindIn = ErrorKind::None,
          std::string operationIn = {}, std::string resourceKindIn = {}, std::string unitIn = {},
          std::optional<std::int64_t> budgetIn = std::nullopt, std::optional<std::int64_t> observedIn = std::nullopt)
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
        return kind == ErrorKind::None && code.empty() && message.empty() && reason.empty();
    }
};

struct DiagnosticEntry {
    std::int64_t timestampMs = 0;
    std::string surface;
    ErrorKind kind = ErrorKind::None;
    std::string code;
    std::string operation;
    std::string resourceKind;
    std::string unit;
    std::optional<std::int64_t> budget;
    std::optional<std::int64_t> observed;
};

std::string errorKindCode(ErrorKind kind);
std::string errorKindLabel(ErrorKind kind);
Error classifyStorageMessage(std::string_view message, std::string_view operation = {});
std::string formatErrorSummary(const Error &error);
std::string formatDiagnosticLine(const DiagnosticEntry &entry);

// Records structured, non-private failure metadata in a bounded ring buffer.
// Private file paths and track metadata are excluded by design.
void recordDiagnostic(std::string_view surface, const Error &error);
std::vector<DiagnosticEntry> recentDiagnostics();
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

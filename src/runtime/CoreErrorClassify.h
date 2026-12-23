#pragma once

#include "core/AsyncResult.h"
#include "domain/CoreStore.h"
#include "native/Utf8.h"

#include <string>

namespace Async {

inline Error errorFromCore(const muzaiten::domain::CoreError &coreError, const std::string &operation = {})
{
    using muzaiten::domain::CoreErrorCode;
    const std::string detail = muzaiten::native::trimUnicode(coreError.detail);
    Error error;
    error.message = detail;
    error.operation = operation;

    switch (coreError.code) {
    case CoreErrorCode::Busy:
        error.kind = ErrorKind::Busy;
        error.resourceKind = "lock";
        break;
    case CoreErrorCode::Cancelled:
        error.kind = ErrorKind::Cancelled;
        break;
    case CoreErrorCode::ResourceRefused: {
        const Error classified = classifyStorageMessage(detail, operation);
        if (classified.kind == ErrorKind::DiskSpace) {
            error = classified;
        } else {
            error.kind = ErrorKind::BudgetRefused;
            error.resourceKind = "budget";
        }
        break;
    }
    case CoreErrorCode::WrongApplication:
    case CoreErrorCode::UnknownSchema:
    case CoreErrorCode::MigrationRequired:
    case CoreErrorCode::RecoveryRequired:
    case CoreErrorCode::InvalidAncestry:
        error.kind = ErrorKind::MalformedData;
        error.resourceKind = "schema";
        break;
    case CoreErrorCode::Storage:
    case CoreErrorCode::Unopened:
    case CoreErrorCode::UnsafePath:
    case CoreErrorCode::Rejected:
    case CoreErrorCode::StaleRevision:
    case CoreErrorCode::WrongOwner:
    case CoreErrorCode::Unheld:
    case CoreErrorCode::Unrouted:
        error = classifyStorageMessage(detail, operation);
        break;
    }

    error.code = errorKindCode(error.kind);
    if (error.message.empty()) {
        error.message = errorKindLabel(error.kind);
    }
    return error;
}

} // namespace Async

#pragma once

#include "core/AsyncResult.h"
#include "domain/CoreStore.h"

namespace Async {

inline Error errorFromCore(const muzaiten::domain::CoreError &coreError, const QString &operation = {})
{
    using muzaiten::domain::CoreErrorCode;
    const QString detail = QString::fromStdString(coreError.detail).trimmed();
    Error error;
    error.message = detail;
    error.operation = operation;

    switch (coreError.code) {
    case CoreErrorCode::Busy:
        error.kind = ErrorKind::Busy;
        error.resourceKind = QStringLiteral("lock");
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
            error.resourceKind = QStringLiteral("budget");
        }
        break;
    }
    case CoreErrorCode::WrongApplication:
    case CoreErrorCode::UnknownSchema:
    case CoreErrorCode::MigrationRequired:
    case CoreErrorCode::RecoveryRequired:
    case CoreErrorCode::InvalidAncestry:
        error.kind = ErrorKind::MalformedData;
        error.resourceKind = QStringLiteral("schema");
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
    if (error.message.isEmpty()) {
        error.message = errorKindLabel(error.kind);
    }
    return error;
}

} // namespace Async

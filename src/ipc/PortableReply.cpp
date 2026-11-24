#include "ipc/PortableReply.h"

#include "domain/PortableCommands.h"

namespace IpcSocket {
using namespace muzaiten::domain;
using muzaiten::musicdata::Carrier;

QJsonObject portableError(const CoreError &error)
{
    using enum CoreErrorCode;
    const char *code = "document";
    switch (error.code) {
    case Cancelled: code = "cancelled"; break;
    case ResourceRefused: code = "resource-limit"; break;
    case StaleRevision: code = "stale"; break;
    case InvalidAncestry: code = "invalid-ancestry"; break;
    case Unopened: code = "unavailable"; break;
    case Busy: code = "busy"; break;
    case UnsafePath: code = "unsafe-path"; break;
    case WrongOwner: code = "wrong-owner"; break;
    case Storage: code = "storage"; break;
    case RecoveryRequired: code = "recovery-required"; break;
    default: break;
    }
    auto message = QString::fromStdString(error.detail);
    if (error.code == Rejected && error.detail == "FRAME-MAGIC") {
        message += QStringLiteral(". Use Mahaf to convert foreign playlists to MZT.");
    }
    return {{QStringLiteral("code"), QString::fromLatin1(code)}, {QStringLiteral("error"), message}};
}

QJsonObject portableReceipt(const PortableImportOutcome &result)
{
    const auto format = result.carrier == Carrier::Mzt ? "mzt" : result.carrier == Carrier::Mhm ? "mhm" : "mlb";
    return {{QStringLiteral("format"), QString::fromLatin1(format)},
        {QStringLiteral("playlists"), qint64(result.playlists)},
        {QStringLiteral("proposals"), qint64(result.proposals)},
        {QStringLiteral("listens"), qint64(result.listens)},
        {QStringLiteral("core_frontier"), qint64(result.coreFrontier)},
        {QStringLiteral("history_frontier"), qint64(result.historyFrontier)},
        {QStringLiteral("replayed"), result.replayed}};
}

}

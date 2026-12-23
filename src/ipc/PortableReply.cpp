#include "ipc/PortableReply.h"

#include "domain/PortableCommands.h"
#include "native/Json.h"

namespace IpcSocket {
using namespace muzaiten::domain;
using muzaiten::musicdata::Carrier;

muzaiten::native::Json portableError(const CoreError &error)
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
    std::string message = error.detail;
    if (error.code == Rejected && error.detail == "FRAME-MAGIC") {
        message += ". Use Mahaf to convert foreign playlists to MZT.";
    }
    return {{"code", code}, {"error", std::move(message)}};
}

muzaiten::native::Json portableReceipt(const PortableImportOutcome &result)
{
    const auto format = result.carrier == Carrier::Mzt ? "mzt" : result.carrier == Carrier::Mhm ? "mhm" : "mlb";
    return {
        {"format", format},
        {"playlists", static_cast<std::int64_t>(result.playlists)},
        {"proposals", static_cast<std::int64_t>(result.proposals)},
        {"listens", static_cast<std::int64_t>(result.listens)},
        {"core_frontier", static_cast<std::int64_t>(result.coreFrontier)},
        {"history_frontier", static_cast<std::int64_t>(result.historyFrontier)},
        {"replayed", result.replayed},
    };
}

}

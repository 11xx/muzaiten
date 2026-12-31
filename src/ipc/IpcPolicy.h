#pragma once

#include "core/RuntimeIdentity.h"
#include "native/JsonFwd.h"

#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace muzaiten::ipc {

// Capability lattice for an IPC client connection or request.
//
// Default local connections retain full local-user authority so existing CLI
// and desktop callers remain unaffected. Explicit tier selection (via session
// handshake or per-request downgrade) narrows capabilities monotonically; a
// connection can never escalate beyond its ceiling.
struct ClientCapabilities {
    AccessTier tier = AccessTier::Administrative;
    bool semanticRead = true;
    bool semanticWrite = true;
    bool interactivePrompt = true;
    bool diagnostic = true;
    bool administrative = true;

    static ClientCapabilities legacyDefault();
    static ClientCapabilities forTier(AccessTier tier, std::optional<bool> interactiveOverride = std::nullopt);

    bool canNarrowTo(const ClientCapabilities &target) const;
    ClientCapabilities narrowTo(const ClientCapabilities &target) const;
    ClientAccessTier promptAccessTier() const;
    muzaiten::native::Json toJson() const;

    bool operator==(const ClientCapabilities &) const = default;
};

enum class CommandCategory {
    SessionHandshake,
    SemanticRead,
    SemanticWrite,
    PrivilegedPrompt,
    DiagnosticRead,
    InteractiveUi,
    Administrative,
};

// The commands that read or change music, playback and playlists, sorted.
std::vector<std::string_view> semanticCommands(CommandCategory category);

CommandCategory classifyRuntimeCommand(std::string_view command, const muzaiten::native::Json &args);
CommandCategory classifyDesktopCommand(std::string_view command, const muzaiten::native::Json &args);

bool isCategoryAllowed(const ClientCapabilities &caps, CommandCategory category, std::string *denialReason = nullptr);
bool isRuntimeCommandAllowed(const ClientCapabilities &caps, std::string_view command, const muzaiten::native::Json &args,
                             std::string *denialReason = nullptr);
bool isDesktopCommandAllowed(const ClientCapabilities &caps, std::string_view command, const muzaiten::native::Json &args,
                             std::string *denialReason = nullptr);

} // namespace muzaiten::ipc

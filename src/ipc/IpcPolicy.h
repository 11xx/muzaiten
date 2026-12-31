#pragma once

#include "core/RuntimeIdentity.h"
#include "native/JsonFwd.h"

#include <optional>
#include <string>
#include <string_view>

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

// The part of the player that a command changes. Subscribers read it again.
enum class CommandDomain {
    Playback,
    Queue,
    Library,
    Playlists,
    Radio,
    Scrobble,
    Extensions,
};

std::string_view commandDomainName(CommandDomain domain);

// What the runtime knows about a command before it runs.
struct CommandTraits {
    CommandCategory category = CommandCategory::Administrative;
    CommandDomain domain = CommandDomain::Playback;
    // Its request or reply can hold a secret, so no copy of the reply is kept.
    bool secret = false;
    // It changes nothing, although its category alone does not say so.
    bool readOnly = false;

    // A repeated request may run again.
    bool repeatable() const;
    // A successful run is announced to every subscriber.
    bool announced() const;
};

// Every runtime command has an entry in the table in IpcPolicy.cpp. An unknown
// one gets the defaults above, which only an administrative client may use.
CommandTraits runtimeCommandTraits(std::string_view command, const muzaiten::native::Json &args);
CommandCategory classifyRuntimeCommand(std::string_view command, const muzaiten::native::Json &args);
CommandCategory classifyDesktopCommand(std::string_view command, const muzaiten::native::Json &args);

bool isCategoryAllowed(const ClientCapabilities &caps, CommandCategory category, std::string *denialReason = nullptr);
bool isRuntimeCommandAllowed(const ClientCapabilities &caps, std::string_view command, const muzaiten::native::Json &args,
                             std::string *denialReason = nullptr);
bool isDesktopCommandAllowed(const ClientCapabilities &caps, std::string_view command, const muzaiten::native::Json &args,
                             std::string *denialReason = nullptr);

} // namespace muzaiten::ipc

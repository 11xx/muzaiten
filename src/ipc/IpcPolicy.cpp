#include "ipc/IpcPolicy.h"

#include "native/Json.h"
#include "native/Utf8.h"

#include <string>
#include <string_view>
#include <unordered_set>

namespace muzaiten::ipc {

ClientCapabilities ClientCapabilities::legacyDefault()
{
    return {
        AccessTier::Administrative,
        /*semanticRead=*/true,
        /*semanticWrite=*/true,
        /*interactivePrompt=*/true,
        /*diagnostic=*/true,
        /*administrative=*/true,
    };
}

ClientCapabilities ClientCapabilities::forTier(AccessTier tier, std::optional<bool> interactiveOverride)
{
    switch (tier) {
    case AccessTier::Semantic:
        return {
            AccessTier::Semantic,
            /*semanticRead=*/true,
            /*semanticWrite=*/true,
            /*interactivePrompt=*/false,
            /*diagnostic=*/false,
            /*administrative=*/false,
        };
    case AccessTier::Diagnostic:
        return {
            AccessTier::Diagnostic,
            /*semanticRead=*/true,
            /*semanticWrite=*/false,
            /*interactivePrompt=*/false,
            /*diagnostic=*/true,
            /*administrative=*/false,
        };
    case AccessTier::Interactive:
        return {
            AccessTier::Interactive,
            /*semanticRead=*/true,
            /*semanticWrite=*/true,
            /*interactivePrompt=*/interactiveOverride.value_or(true),
            /*diagnostic=*/false,
            /*administrative=*/false,
        };
    case AccessTier::Administrative:
        return {
            AccessTier::Administrative,
            /*semanticRead=*/true,
            /*semanticWrite=*/true,
            /*interactivePrompt=*/interactiveOverride.value_or(false),
            /*diagnostic=*/true,
            /*administrative=*/true,
        };
    }
    return forTier(AccessTier::Semantic);
}

bool ClientCapabilities::canNarrowTo(const ClientCapabilities &target) const
{
    if (target.semanticRead && !semanticRead) return false;
    if (target.semanticWrite && !semanticWrite) return false;
    if (target.interactivePrompt && !interactivePrompt) return false;
    if (target.diagnostic && !diagnostic) return false;
    if (target.administrative && !administrative) return false;
    return true;
}

ClientCapabilities ClientCapabilities::narrowTo(const ClientCapabilities &target) const
{
    ClientCapabilities out;
    out.tier = target.tier;
    out.semanticRead = semanticRead && target.semanticRead;
    out.semanticWrite = semanticWrite && target.semanticWrite;
    out.interactivePrompt = interactivePrompt && target.interactivePrompt;
    out.diagnostic = diagnostic && target.diagnostic;
    out.administrative = administrative && target.administrative;
    return out;
}

ClientAccessTier ClientCapabilities::promptAccessTier() const
{
    if (interactivePrompt) {
        return ClientAccessTier::Interactive;
    }
    if (tier == ClientAccessTier::Interactive) {
        return ClientAccessTier::Semantic;
    }
    return tier;
}

muzaiten::native::Json ClientCapabilities::toJson() const
{
    return {
        {"tier", std::string(accessTierName(tier))},
        {"semantic_read", semanticRead},
        {"semantic_write", semanticWrite},
        {"interactive", interactivePrompt},
        {"diagnostic", diagnostic},
        {"administrative", administrative},
    };
}

CommandCategory classifyRuntimeCommand(std::string_view command, const muzaiten::native::Json &args)
{
    if (command == "hello"
        || command == "subscribe"
        || command == "unsubscribe"
        || command == "ack"
        || command == "sync") {
        return CommandCategory::SessionHandshake;
    }

    if (command == "prompt-resolve"
        || command == "resolve-dsd-takeover") {
        return CommandCategory::PrivilegedPrompt;
    }

    if (command == "diagnostic-status"
        || command == "playback-timing"
        || command == "ipc-diagnostics"
        || command == "extensions-log"
        || command == "extensions-status"
        || command == "extensions-list"
        || command == "debug-telemetry-status"
        || command == "debug-telemetry-explain-artwork") {
        return CommandCategory::DiagnosticRead;
    }

    if (command == "files-list") {
        const std::string mode = muzaiten::native::toLowerAscii(
            muzaiten::native::trim(muzaiten::native::getString(args, "mode")));
        if (mode == "system") {
            return CommandCategory::Administrative;
        }
        return CommandCategory::SemanticRead;
    }

    if (command == "library-scan-start") {
        const std::string rawRoot = muzaiten::native::getString(args, "root");
        if (!muzaiten::native::trim(rawRoot).empty()) {
            return CommandCategory::Administrative;
        }
        return CommandCategory::SemanticWrite;
    }

    if (command == "scrobble-backfill") {
        const std::string service = muzaiten::native::toLowerAscii(
            muzaiten::native::trim(muzaiten::native::getString(args, "service")));
        if (service == "status") {
            return CommandCategory::DiagnosticRead;
        }
        return CommandCategory::Administrative;
    }

    static const std::unordered_set<std::string_view> semanticReads{
        "status",
        "queue",
        "queue-slice",
        "queue-history",
        "runtime-info",
        "search",
        "search-query",
        "search-status",
        "library-artists",
        "library-albums",
        "library-tracks",
        "library-track-details",
        "library-roots-list",
        "library-link-roots-list",
        "library-scan-status",
        "artwork-resolve",
        "artwork-sync",
        "artwork-cache-status",
        "playback-spectrum",
        "audio-profile-status",
        "playback-resume-status",
        "stop-after-status",
        "playlists-list",
        "playlist-tracks",
        "queue-playlist-diff",
        "queue-snapshots-list",
        "queue-snapshot-tracks",
        "files-roots",
        "history-list",
        "history-stats",
        "scrobblers-status",
        "rating-review-list",
        "personal-annotation-inspect",
        "duplicate-copies-list",
        "track-flags-get",
        "extension-catalogue-open",
        "extension-catalogue-browse",
        "extension-catalogue-search",
        "extension-catalogue-detail",
        "extension-catalogue-close",
        "extension-accounts-list",
        "radio-status",
        "radio-profiles-list",
        "radio-reasons",
        "taste-profile-status",
        "ranking-config-get",
        "genre-curation-status",
        "analysis-status",
        "semantic-search-status",
        "semantic-search-query",
        "checkpoints-list",
        "legacy-adoption-status",
        "older-library-status",
        "ui-legacy-settings-export",
        "prompt-status",
    };
    if (semanticReads.contains(command)) {
        return CommandCategory::SemanticRead;
    }

    static const std::unordered_set<std::string_view> semanticWrites{
        "play",
        "pause",
        "play-pause",
        "stop",
        "next",
        "prev",
        "seek",
        "volume",
        "repeat",
        "shuffle",
        "shuffle-percent",
        "stop-after-set",
        "library-notice-dismiss",
        "playback-resume-apply",
        "queue-jump",
        "play-file",
        "enqueue",
        "play-extension",
        "queue-append",
        "queue-insert",
        "queue-play-next",
        "queue-deduplicate",
        "queue-collapse-play-next",
        "queue-set-autoplay",
        "queue-set-autoplay-source",
        "queue-play-config",
        "queue-set-live-mirror",
        "queue-load-more",
        "queue-playlist-sync",
        "queue-playlist-edit-diff",
        "queue-move",
        "queue-remove",
        "queue-clear",
        "queue-replace",
        "queue-undo",
        "queue-redo",
        "library-scan-cancel",
        "library-scan-resume",
        "library-scan-discard",
        "search-rebuild",
        "playlist-create",
        "playlist-rename",
        "playlist-delete",
        "playlist-add-items",
        "playlist-remove-items",
        "playlist-reorder-items",
        "playlist-move-items",
        "playlist-insert-items",
        "playlist-play",
        "playlist-enqueue",
        "playlist-import-file",
        "playlist-edit-match",
        "playlist-edit-comment",
        "playlist-resolve-multi-matches",
        "playlist-remove-missing",
        "playlist-remove-duplicates",
        "playlist-undo",
        "playlist-redo",
        "playlist-export",
        "queue-snapshot-restore",
        "queue-snapshot-merge",
        "queue-snapshot-save-as",
        "queue-snapshots-remove",
        "scrobblers-set-offline",
        "history-scrobble-selected",
        "history-forget-behavior",
        "scrobbler-retry-pending",
        "scrobbler-clear-backlog",
        "rate",
        "prefer",
        "rate-album",
        "track-flags-set",
        "extension-catalogue-action",
        "extension-catalogue-direct-action",
        "extension-account-switch",
        "start-radio",
        "start-artist-radio",
        "start-taste-radio",
        "start-mix",
        "stop-radio",
        "radio-toggle",
        "extension-radio-start",
        "queue-radio-cancel",
        "radio-refresh",
        "radio-config-set",
        "radio-profile-select",
        "radio-profile-edit",
        "rating-tags-sync",
        "rating-review-resolve",
        "personal-annotation-resolve",
        "personal-annotation-clear-rating",
        "duplicate-copy-pin",
        "radio-profile-undo",
        "radio-profile-redo",
        "taste-profile-exclude",
        "ranking-config-set",
        "genre-curation-set",
    };
    if (semanticWrites.contains(command)) {
        return CommandCategory::SemanticWrite;
    }

    if (command == "raise") {
        return CommandCategory::InteractiveUi;
    }

    if (command == "runtime-shutdown"
        || command == "artwork-cache-set-budget"
        || command == "artwork-cache-clear"
        || command == "scrobblers-set-threshold"
        || command == "scrobbler-set-enabled"
        || command == "scrobbler-add"
        || command == "scrobbler-remove"
        || command == "scrobbler-credentials-set"
        || command == "scrobbler-test"
        || command == "scrobbler-lastfm-auth-begin"
        || command == "scrobbler-backfill-start"
        || command == "scrobbler-backfill-cancel"
        || command == "scrobbler-backfill-reset"
        || command == "library-roots-add"
        || command == "library-roots-remove"
        || command == "library-link-roots-apply"
        || command == "files-import-directory"
        || command == "audio-profile-set"
        || command == "audio-device-takeover"
        || command == "audio-device-release"
        || command == "analysis-start"
        || command == "analysis-semantic-config"
        || command == "library-scan-config"
        || command == "library-remove-missing"
        || command == "library-mpd"
        || command == "queue-playlist-remote"
        || command == "observed-playlists"
        || command == "observed-diff"
        || command == "extensions-reports"
        || command == "semantic-provider-status"
        || command == "semantic-model-download"
        || command == "radio-profile-exchange"
        || command == "scrobbler-credential-action"
        || command == "analysis-cancel"
        || command == "checkpoint-restore"
        || command == "recovery-folder-set"
        || command == "legacy-adoption-run"
        || command == "older-library-remove"
        || command == "extension-management-options"
        || command == "extension-capability-grant"
        || command == "extension-settings-get"
        || command == "extension-settings-set"
        || command == "extension-credentials-copy"
        || command == "extension-signin-begin"
        || command == "extension-signin-view"
        || command == "extension-signin-answer"
        || command == "extension-signin-launch"
        || command == "extension-signin-cancel"
        || command == "extension-vault-status"
        || command == "extension-vault-select-backend"
        || command == "extension-vault-open"
        || command == "extension-vault-lock") {
        return CommandCategory::Administrative;
    }

    // All remaining commands (extensions-install/enable/disable/connect/update/
    // remove-connection/invoke/auto-update/online-checks, portable-*,
    // genre-settings-edit, apply-playback-profile, release-output-device,
    // runtime-shutdown, quit, and any unknown privileged verbs) default to Administrative.
    return CommandCategory::Administrative;
}

CommandCategory classifyDesktopCommand(std::string_view command, const muzaiten::native::Json &)
{
    if (command == "hello") {
        return CommandCategory::SessionHandshake;
    }
    if (command == "instance"
        || command == "ui-state"
        || command == "startup"
        || command == "playback-timing") {
        return CommandCategory::DiagnosticRead;
    }
    if (command == "raise"
        || command == "navigate"
        || command == "quit") {
        return CommandCategory::InteractiveUi;
    }
    return CommandCategory::Administrative;
}

bool isCategoryAllowed(const ClientCapabilities &caps, CommandCategory category, std::string *denialReason)
{
    const auto deny = [denialReason](std::string_view reason) {
        if (denialReason != nullptr) {
            *denialReason = std::string(reason);
        }
        return false;
    };
    switch (category) {
    case CommandCategory::SessionHandshake:
        return true;
    case CommandCategory::SemanticRead:
        return caps.semanticRead ? true : deny("Client tier is not authorized for semantic reads");
    case CommandCategory::SemanticWrite:
        return caps.semanticWrite ? true : deny("Diagnostic or read-only client tier cannot mutate playback or queue state");
    case CommandCategory::PrivilegedPrompt:
        return caps.interactivePrompt ? true : deny("Client access tier is not authorized to respond to privileged runtime prompts");
    case CommandCategory::DiagnosticRead:
        return caps.diagnostic ? true : deny("Client access tier is not authorized for diagnostic inspection");
    case CommandCategory::InteractiveUi:
        return (caps.interactivePrompt || caps.administrative)
            ? true
            : deny("Client access tier is not authorized for interactive desktop control");
    case CommandCategory::Administrative:
        return caps.administrative ? true : deny("Client access tier is not authorized for administrative commands");
    }
    return deny("Client access tier is not authorized for this command");
}

bool isRuntimeCommandAllowed(const ClientCapabilities &caps, std::string_view command, const muzaiten::native::Json &args,
                             std::string *denialReason)
{
    return isCategoryAllowed(caps, classifyRuntimeCommand(command, args), denialReason);
}

bool isDesktopCommandAllowed(const ClientCapabilities &caps, std::string_view command, const muzaiten::native::Json &args,
                             std::string *denialReason)
{
    return isCategoryAllowed(caps, classifyDesktopCommand(command, args), denialReason);
}

} // namespace muzaiten::ipc

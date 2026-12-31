#include "ipc/IpcPolicy.h"

#include "native/Json.h"
#include "native/Utf8.h"

#include <algorithm>
#include <functional>
#include <string>
#include <string_view>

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

namespace {

std::string normalizedArgument(const muzaiten::native::Json &args, std::string_view key)
{
    return muzaiten::native::toLowerAscii(muzaiten::native::trim(muzaiten::native::getString(args, key)));
}

CommandCategory filesListAccess(const muzaiten::native::Json &args)
{
    return normalizedArgument(args, "mode") == "system" ? CommandCategory::Administrative
                                                        : CommandCategory::SemanticRead;
}

CommandCategory scanStartAccess(const muzaiten::native::Json &args)
{
    return normalizedArgument(args, "root").empty() ? CommandCategory::SemanticWrite
                                                    : CommandCategory::Administrative;
}

CommandCategory backfillAccess(const muzaiten::native::Json &args)
{
    return normalizedArgument(args, "service") == "status" ? CommandCategory::DiagnosticRead
                                                           : CommandCategory::Administrative;
}

enum : unsigned { Plain = 0, Secret = 1, ReadOnly = 2 };

struct CommandEntry {
    std::string_view name;
    CommandCategory category;
    CommandDomain domain;
    unsigned flags = Plain;
    // For a command whose arguments decide its category.
    CommandCategory (*categoryFor)(const muzaiten::native::Json &args) = nullptr;
};

using enum CommandCategory;
using enum CommandDomain;

// Sorted by name. tests/check_command_table.py compares it with the commands
// that the runtime handles.
constexpr CommandEntry kRuntimeCommands[] = {
    {"ack", SessionHandshake, Playback},
    {"analysis-cancel", Administrative, Library},
    {"analysis-semantic-config", Administrative, Library},
    {"analysis-start", Administrative, Library},
    {"analysis-status", SemanticRead, Library},
    {"artwork-cache-clear", Administrative, Playback},
    {"artwork-cache-set-budget", Administrative, Playback},
    {"artwork-cache-status", SemanticRead, Playback},
    {"artwork-resolve", SemanticRead, Playback},
    {"artwork-sync", SemanticRead, Playback},
    {"audio-device-release", Administrative, Playback},
    {"audio-device-takeover", Administrative, Playback},
    {"audio-profile-set", Administrative, Playback},
    {"audio-profile-status", SemanticRead, Playback},
    {"checkpoint-restore", Administrative, Playback},
    {"checkpoints-list", SemanticRead, Playback},
    {"debug-telemetry-client-state", Administrative, Playback},
    {"debug-telemetry-explain-artwork", DiagnosticRead, Playback, ReadOnly},
    {"debug-telemetry-set", Administrative, Playback},
    {"debug-telemetry-status", DiagnosticRead, Playback, ReadOnly},
    {"diagnostic-status", DiagnosticRead, Playback},
    {"duplicate-copies-list", SemanticRead, Playback},
    {"duplicate-copy-pin", SemanticWrite, Playback},
    {"enqueue", SemanticWrite, Queue},
    {"extension-account-switch", SemanticWrite, Extensions},
    {"extension-accounts-list", SemanticRead, Extensions},
    {"extension-capability-grant", Administrative, Extensions},
    {"extension-catalogue-action", SemanticWrite, Extensions},
    {"extension-catalogue-browse", SemanticRead, Extensions},
    {"extension-catalogue-close", SemanticRead, Extensions},
    {"extension-catalogue-detail", SemanticRead, Extensions},
    {"extension-catalogue-direct-action", SemanticWrite, Extensions},
    {"extension-catalogue-open", SemanticRead, Extensions},
    {"extension-catalogue-search", SemanticRead, Extensions},
    {"extension-credentials-copy", Administrative, Extensions},
    {"extension-management-options", Administrative, Extensions, ReadOnly},
    {"extension-radio-start", SemanticWrite, Extensions},
    {"extension-settings-get", Administrative, Extensions, ReadOnly},
    {"extension-settings-set", Administrative, Extensions},
    {"extension-signin-answer", Administrative, Extensions, Secret},
    {"extension-signin-begin", Administrative, Extensions, Secret},
    {"extension-signin-cancel", Administrative, Extensions, Secret},
    {"extension-signin-launch", Administrative, Extensions, Secret},
    {"extension-signin-view", Administrative, Extensions, Secret | ReadOnly},
    {"extension-vault-lock", Administrative, Extensions, Secret},
    {"extension-vault-open", Administrative, Extensions, Secret},
    {"extension-vault-select-backend", Administrative, Extensions, Secret},
    {"extension-vault-status", Administrative, Extensions, Secret | ReadOnly},
    {"extensions-auto-update", Administrative, Extensions},
    {"extensions-check-updates", Administrative, Extensions},
    {"extensions-connect", Administrative, Extensions},
    {"extensions-disable", Administrative, Extensions},
    {"extensions-enable", Administrative, Extensions},
    {"extensions-install", Administrative, Extensions},
    {"extensions-install-update", Administrative, Extensions},
    {"extensions-invoke", Administrative, Extensions},
    {"extensions-list", DiagnosticRead, Extensions},
    {"extensions-log", DiagnosticRead, Extensions},
    {"extensions-online-checks", Administrative, Extensions},
    {"extensions-remove-connection", Administrative, Extensions},
    {"extensions-reports", Administrative, Extensions},
    {"extensions-status", DiagnosticRead, Extensions},
    {"extensions-update", Administrative, Extensions},
    {"files-import-directory", Administrative, Playback},
    {"files-list", SemanticRead, Playback, Plain, filesListAccess},
    {"files-roots", SemanticRead, Playback},
    {"genre-curation-set", SemanticWrite, Library},
    {"genre-curation-status", SemanticRead, Library},
    {"genre-settings-edit", Administrative, Playback},
    {"hello", SessionHandshake, Playback},
    {"history-forget-behavior", SemanticWrite, Playback},
    {"history-list", SemanticRead, Playback},
    {"history-scrobble-selected", SemanticWrite, Playback},
    {"history-stats", SemanticRead, Playback},
    {"ipc-diagnostics", DiagnosticRead, Playback},
    {"legacy-adoption-run", Administrative, Playback},
    {"legacy-adoption-status", SemanticRead, Playback},
    {"library-albums", SemanticRead, Library},
    {"library-artists", SemanticRead, Library},
    {"library-link-roots-apply", Administrative, Library},
    {"library-link-roots-list", SemanticRead, Library},
    {"library-mpd", Administrative, Library},
    {"library-remove-missing", Administrative, Library},
    {"library-roots-add", Administrative, Library},
    {"library-roots-list", SemanticRead, Library},
    {"library-roots-remove", Administrative, Library},
    {"library-scan-cancel", SemanticWrite, Library},
    {"library-scan-config", Administrative, Library},
    {"library-scan-discard", SemanticWrite, Library},
    {"library-scan-resume", SemanticWrite, Library},
    {"library-scan-start", SemanticWrite, Library, Plain, scanStartAccess},
    {"library-scan-status", SemanticRead, Library},
    {"library-track-details", SemanticRead, Library},
    {"library-tracks", SemanticRead, Library},
    {"next", SemanticWrite, Playback},
    {"observed-diff", Administrative, Playback},
    {"observed-playlists", Administrative, Playback},
    {"pause", SemanticWrite, Playback},
    {"personal-annotation-clear-rating", SemanticWrite, Playback},
    {"personal-annotation-inspect", SemanticRead, Playback},
    {"personal-annotation-resolve", SemanticWrite, Playback},
    {"play", SemanticWrite, Playback},
    {"play-extension", SemanticWrite, Playback},
    {"play-file", SemanticWrite, Queue},
    {"play-pause", SemanticWrite, Playback},
    {"playback-resume-apply", SemanticWrite, Playback},
    {"playback-resume-status", SemanticRead, Playback},
    {"playback-spectrum", SemanticRead, Playback},
    {"playback-timing", DiagnosticRead, Playback},
    {"playlist-add-items", SemanticWrite, Playlists},
    {"playlist-create", SemanticWrite, Playlists},
    {"playlist-delete", SemanticWrite, Playlists},
    {"playlist-edit-comment", SemanticWrite, Playlists},
    {"playlist-edit-match", SemanticWrite, Playlists},
    {"playlist-enqueue", SemanticWrite, Playlists},
    {"playlist-export", SemanticWrite, Playlists},
    {"playlist-import-file", SemanticWrite, Playlists},
    {"playlist-insert-items", SemanticWrite, Playlists},
    {"playlist-move-items", SemanticWrite, Playlists},
    {"playlist-play", SemanticWrite, Playlists},
    {"playlist-redo", SemanticWrite, Playlists},
    {"playlist-remove-duplicates", SemanticWrite, Playlists},
    {"playlist-remove-items", SemanticWrite, Playlists},
    {"playlist-remove-missing", SemanticWrite, Playlists},
    {"playlist-rename", SemanticWrite, Playlists},
    {"playlist-reorder-items", SemanticWrite, Playlists},
    {"playlist-resolve-multi-matches", SemanticWrite, Playlists},
    {"playlist-tracks", SemanticRead, Playlists},
    {"playlist-undo", SemanticWrite, Playlists},
    {"playlists-list", SemanticRead, Playback},
    {"portable-export", Administrative, Playback},
    {"portable-import", Administrative, Playback},
    {"portable-match", Administrative, Playback},
    {"portable-matches", Administrative, Playback, ReadOnly},
    {"portable-prepare", Administrative, Playback},
    {"prefer", SemanticWrite, Playback},
    {"prev", SemanticWrite, Playback},
    {"prompt-resolve", PrivilegedPrompt, Playback},
    {"prompt-status", SemanticRead, Playback},
    {"queue", SemanticRead, Playback},
    {"queue-append", SemanticWrite, Queue},
    {"queue-clear", SemanticWrite, Queue},
    {"queue-collapse-play-next", SemanticWrite, Queue},
    {"queue-deduplicate", SemanticWrite, Queue},
    {"queue-history", SemanticRead, Queue},
    {"queue-insert", SemanticWrite, Queue},
    {"queue-jump", SemanticWrite, Queue},
    {"queue-load-more", SemanticWrite, Queue},
    {"queue-move", SemanticWrite, Queue},
    {"queue-play-config", SemanticWrite, Queue},
    {"queue-play-next", SemanticWrite, Queue},
    {"queue-playlist-diff", SemanticRead, Queue},
    {"queue-playlist-edit-diff", SemanticWrite, Queue},
    {"queue-playlist-remote", Administrative, Queue},
    {"queue-playlist-sync", SemanticWrite, Queue},
    {"queue-radio-cancel", SemanticWrite, Queue},
    {"queue-redo", SemanticWrite, Queue},
    {"queue-remove", SemanticWrite, Queue},
    {"queue-replace", SemanticWrite, Queue},
    {"queue-set-autoplay", SemanticWrite, Queue},
    {"queue-set-autoplay-source", SemanticWrite, Queue},
    {"queue-set-live-mirror", SemanticWrite, Queue},
    {"queue-slice", SemanticRead, Queue},
    {"queue-snapshot-merge", SemanticWrite, Queue},
    {"queue-snapshot-restore", SemanticWrite, Queue},
    {"queue-snapshot-save-as", SemanticWrite, Queue},
    {"queue-snapshot-tracks", SemanticRead, Queue},
    {"queue-snapshots-list", SemanticRead, Queue},
    {"queue-snapshots-remove", SemanticWrite, Queue},
    {"queue-undo", SemanticWrite, Queue},
    {"radio-config-set", SemanticWrite, Radio},
    {"radio-profile-edit", SemanticWrite, Radio},
    {"radio-profile-exchange", Administrative, Radio},
    {"radio-profile-redo", SemanticWrite, Radio},
    {"radio-profile-select", SemanticWrite, Radio},
    {"radio-profile-undo", SemanticWrite, Radio},
    {"radio-profiles-list", SemanticRead, Radio},
    {"radio-reasons", SemanticRead, Radio},
    {"radio-refresh", SemanticWrite, Radio},
    {"radio-status", SemanticRead, Radio},
    {"radio-toggle", SemanticWrite, Radio},
    {"raise", InteractiveUi, Playback},
    {"ranking-config-get", SemanticRead, Playback},
    {"ranking-config-set", SemanticWrite, Playback},
    {"rate", SemanticWrite, Playback},
    {"rate-album", SemanticWrite, Playback},
    {"rating-review-list", SemanticRead, Playback},
    {"rating-review-resolve", SemanticWrite, Playback},
    {"rating-tags-sync", SemanticWrite, Playback},
    {"recovery-folder-set", Administrative, Library},
    {"repeat", SemanticWrite, Playback},
    {"resolve-dsd-takeover", PrivilegedPrompt, Playback},
    {"runtime-info", SemanticRead, Playback},
    {"runtime-shutdown", Administrative, Playback},
    {"scrobble-backfill", Administrative, Playback, Plain, backfillAccess},
    {"scrobbler-add", Administrative, Scrobble, Secret},
    {"scrobbler-backfill-cancel", Administrative, Scrobble},
    {"scrobbler-backfill-reset", Administrative, Scrobble},
    {"scrobbler-backfill-start", Administrative, Scrobble},
    {"scrobbler-clear-backlog", SemanticWrite, Scrobble},
    {"scrobbler-credential-action", Administrative, Scrobble},
    {"scrobbler-credentials-set", Administrative, Scrobble, Secret},
    {"scrobbler-lastfm-auth-begin", Administrative, Scrobble, Secret},
    {"scrobbler-remove", Administrative, Scrobble},
    {"scrobbler-retry-pending", SemanticWrite, Scrobble},
    {"scrobbler-set-enabled", Administrative, Scrobble},
    {"scrobbler-test", Administrative, Scrobble, Secret},
    {"scrobblers-set-offline", SemanticWrite, Scrobble},
    {"scrobblers-set-threshold", Administrative, Scrobble},
    {"scrobblers-status", SemanticRead, Scrobble},
    {"search", SemanticRead, Playback},
    {"search-query", SemanticRead, Playback},
    {"search-rebuild", SemanticWrite, Playback},
    {"search-status", SemanticRead, Playback},
    {"seek", SemanticWrite, Playback},
    {"semantic-model-download", Administrative, Playback},
    {"semantic-provider-status", Administrative, Playback, ReadOnly},
    {"semantic-search-query", SemanticRead, Playback},
    {"semantic-search-status", SemanticRead, Playback},
    {"shuffle", SemanticWrite, Playback},
    {"shuffle-percent", SemanticWrite, Playback},
    {"start-artist-radio", SemanticWrite, Radio},
    {"start-mix", SemanticWrite, Radio},
    {"start-radio", SemanticWrite, Playback},
    {"start-taste-radio", SemanticWrite, Radio},
    {"status", SemanticRead, Playback},
    {"stop", SemanticWrite, Playback},
    {"stop-after-set", SemanticWrite, Playback},
    {"stop-after-status", SemanticRead, Playback},
    {"stop-radio", SemanticWrite, Playback},
    {"subscribe", SessionHandshake, Playback},
    {"sync", SessionHandshake, Playback},
    {"taste-profile-exclude", SemanticWrite, Radio},
    {"taste-profile-status", SemanticRead, Radio},
    {"track-flags-get", SemanticRead, Playback},
    {"track-flags-set", SemanticWrite, Playback},
    {"ui-legacy-settings-export", SemanticRead, Playback},
    {"unsubscribe", SessionHandshake, Playback},
    {"volume", SemanticWrite, Playback},
};

static_assert(std::ranges::adjacent_find(kRuntimeCommands, std::ranges::greater_equal{}, &CommandEntry::name)
                  == std::ranges::end(kRuntimeCommands),
              "The command table is sorted by name and names each command once");

} // namespace

std::string_view commandDomainName(CommandDomain domain)
{
    switch (domain) {
    case Playback: return "playback";
    case Queue: return "queue";
    case Library: return "library";
    case Playlists: return "playlists";
    case Radio: return "radio";
    case Scrobble: return "scrobble";
    case Extensions: return "extensions";
    }
    return "playback";
}

bool CommandTraits::repeatable() const
{
    return readOnly || category == SessionHandshake || category == SemanticRead || category == DiagnosticRead;
}

bool CommandTraits::announced() const
{
    return !readOnly && (category == SemanticWrite || category == PrivilegedPrompt || category == Administrative);
}

CommandTraits runtimeCommandTraits(std::string_view command, const muzaiten::native::Json &args)
{
    const auto it = std::ranges::lower_bound(kRuntimeCommands, command, {}, &CommandEntry::name);
    if (it == std::ranges::end(kRuntimeCommands) || it->name != command) return {};
    return {
        .category = it->categoryFor ? it->categoryFor(args) : it->category,
        .domain = it->domain,
        .secret = (it->flags & Secret) != 0,
        .readOnly = (it->flags & ReadOnly) != 0,
    };
}

CommandCategory classifyRuntimeCommand(std::string_view command, const muzaiten::native::Json &args)
{
    return runtimeCommandTraits(command, args).category;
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

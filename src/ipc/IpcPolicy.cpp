#include "ipc/IpcPolicy.h"

#include <QSet>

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

QJsonObject ClientCapabilities::toJson() const
{
    return {
        {QStringLiteral("tier"), accessTierName(tier)},
        {QStringLiteral("semantic_read"), semanticRead},
        {QStringLiteral("semantic_write"), semanticWrite},
        {QStringLiteral("interactive"), interactivePrompt},
        {QStringLiteral("diagnostic"), diagnostic},
        {QStringLiteral("administrative"), administrative},
    };
}

CommandCategory classifyRuntimeCommand(const QString &command, const QJsonObject &args)
{
    if (command == QLatin1String("hello")
        || command == QLatin1String("subscribe")
        || command == QLatin1String("unsubscribe")
        || command == QLatin1String("ack")
        || command == QLatin1String("sync")) {
        return CommandCategory::SessionHandshake;
    }

    if (command == QLatin1String("prompt-resolve")
        || command == QLatin1String("resolve-dsd-takeover")) {
        return CommandCategory::PrivilegedPrompt;
    }

    if (command == QLatin1String("diagnostic-status")
        || command == QLatin1String("playback-timing")
        || command == QLatin1String("ipc-diagnostics")
        || command == QLatin1String("extensions-log")
        || command == QLatin1String("extensions-status")
        || command == QLatin1String("extensions-list")
        || command == QLatin1String("debug-telemetry-status")
        || command == QLatin1String("debug-telemetry-explain-artwork")) {
        return CommandCategory::DiagnosticRead;
    }

    if (command == QLatin1String("files-list")) {
        const QString mode = args.value(QStringLiteral("mode")).toString().trimmed().toLower();
        if (mode == QLatin1String("system")) {
            return CommandCategory::Administrative;
        }
        return CommandCategory::SemanticRead;
    }

    if (command == QLatin1String("library-scan-start")) {
        const QString root = args.value(QStringLiteral("root")).toString().trimmed();
        if (!root.isEmpty()) {
            return CommandCategory::Administrative;
        }
        return CommandCategory::SemanticWrite;
    }

    if (command == QLatin1String("scrobble-backfill")) {
        const QString service = args.value(QStringLiteral("service")).toString().trimmed().toLower();
        if (service == QLatin1String("status")) {
            return CommandCategory::DiagnosticRead;
        }
        return CommandCategory::Administrative;
    }

    static const QSet<QString> semanticReads{
        QStringLiteral("status"),
        QStringLiteral("queue"),
        QStringLiteral("queue-slice"),
        QStringLiteral("queue-history"),
        QStringLiteral("runtime-info"),
        QStringLiteral("search"),
        QStringLiteral("search-query"),
        QStringLiteral("search-status"),
        QStringLiteral("library-artists"),
        QStringLiteral("library-albums"),
        QStringLiteral("library-tracks"),
        QStringLiteral("library-track-details"),
        QStringLiteral("library-roots-list"),
        QStringLiteral("library-link-roots-list"),
        QStringLiteral("library-scan-status"),
        QStringLiteral("artwork-resolve"),
        QStringLiteral("artwork-sync"),
        QStringLiteral("artwork-cache-status"),
        QStringLiteral("playback-spectrum"),
        QStringLiteral("audio-profile-status"),
        QStringLiteral("playback-resume-status"),
        QStringLiteral("stop-after-status"),
        QStringLiteral("playlists-list"),
        QStringLiteral("playlist-tracks"),
        QStringLiteral("queue-playlist-diff"),
        QStringLiteral("queue-snapshots-list"),
        QStringLiteral("queue-snapshot-tracks"),
        QStringLiteral("files-roots"),
        QStringLiteral("history-list"),
        QStringLiteral("history-stats"),
        QStringLiteral("scrobblers-status"),
        QStringLiteral("rating-review-list"),
        QStringLiteral("personal-annotation-inspect"),
        QStringLiteral("duplicate-copies-list"),
        QStringLiteral("track-flags-get"),
        QStringLiteral("extension-catalogue-open"),
        QStringLiteral("extension-catalogue-browse"),
        QStringLiteral("extension-catalogue-search"),
        QStringLiteral("extension-catalogue-detail"),
        QStringLiteral("extension-catalogue-close"),
        QStringLiteral("extension-accounts-list"),
        QStringLiteral("radio-status"),
        QStringLiteral("radio-profiles-list"),
        QStringLiteral("radio-reasons"),
        QStringLiteral("taste-profile-status"),
        QStringLiteral("ranking-config-get"),
        QStringLiteral("genre-curation-status"),
        QStringLiteral("analysis-status"),
        QStringLiteral("semantic-search-status"),
        QStringLiteral("semantic-search-query"),
        QStringLiteral("checkpoints-list"),
        QStringLiteral("legacy-adoption-status"),
        QStringLiteral("ui-legacy-settings-export"),
        QStringLiteral("prompt-status"),
    };
    if (semanticReads.contains(command)) {
        return CommandCategory::SemanticRead;
    }

    static const QSet<QString> semanticWrites{
        QStringLiteral("play"),
        QStringLiteral("pause"),
        QStringLiteral("play-pause"),
        QStringLiteral("stop"),
        QStringLiteral("next"),
        QStringLiteral("prev"),
        QStringLiteral("seek"),
        QStringLiteral("volume"),
        QStringLiteral("repeat"),
        QStringLiteral("shuffle"),
        QStringLiteral("shuffle-percent"),
        QStringLiteral("stop-after-set"),
        QStringLiteral("playback-resume-apply"),
        QStringLiteral("queue-jump"),
        QStringLiteral("play-file"),
        QStringLiteral("enqueue"),
        QStringLiteral("play-extension"),
        QStringLiteral("queue-append"),
        QStringLiteral("queue-insert"),
        QStringLiteral("queue-play-next"),
        QStringLiteral("queue-deduplicate"),
        QStringLiteral("queue-collapse-play-next"),
        QStringLiteral("queue-set-autoplay"),
        QStringLiteral("queue-set-autoplay-source"),
        QStringLiteral("queue-play-config"),
        QStringLiteral("queue-set-live-mirror"),
        QStringLiteral("queue-load-more"),
        QStringLiteral("queue-playlist-sync"),
        QStringLiteral("queue-playlist-edit-diff"),
        QStringLiteral("queue-move"),
        QStringLiteral("queue-remove"),
        QStringLiteral("queue-clear"),
        QStringLiteral("queue-replace"),
        QStringLiteral("queue-undo"),
        QStringLiteral("queue-redo"),
        QStringLiteral("library-scan-cancel"),
        QStringLiteral("library-scan-resume"),
        QStringLiteral("library-scan-discard"),
        QStringLiteral("search-rebuild"),
        QStringLiteral("playlist-create"),
        QStringLiteral("playlist-rename"),
        QStringLiteral("playlist-delete"),
        QStringLiteral("playlist-add-items"),
        QStringLiteral("playlist-remove-items"),
        QStringLiteral("playlist-reorder-items"),
        QStringLiteral("playlist-move-items"),
        QStringLiteral("playlist-insert-items"),
        QStringLiteral("playlist-play"),
        QStringLiteral("playlist-enqueue"),
        QStringLiteral("playlist-import-file"),
        QStringLiteral("playlist-edit-match"),
        QStringLiteral("playlist-edit-comment"),
        QStringLiteral("playlist-resolve-multi-matches"),
        QStringLiteral("playlist-remove-missing"),
        QStringLiteral("playlist-remove-duplicates"),
        QStringLiteral("playlist-undo"),
        QStringLiteral("playlist-redo"),
        QStringLiteral("playlist-export"),
        QStringLiteral("queue-snapshot-restore"),
        QStringLiteral("queue-snapshot-merge"),
        QStringLiteral("queue-snapshot-save-as"),
        QStringLiteral("queue-snapshots-remove"),
        QStringLiteral("scrobblers-set-offline"),
        QStringLiteral("history-scrobble-selected"),
        QStringLiteral("history-forget-behavior"),
        QStringLiteral("scrobbler-retry-pending"),
        QStringLiteral("scrobbler-clear-backlog"),
        QStringLiteral("rate"),
        QStringLiteral("prefer"),
        QStringLiteral("rate-album"),
        QStringLiteral("track-flags-set"),
        QStringLiteral("extension-catalogue-action"),
        QStringLiteral("extension-catalogue-direct-action"),
        QStringLiteral("extension-account-switch"),
        QStringLiteral("start-radio"),
        QStringLiteral("start-artist-radio"),
        QStringLiteral("start-taste-radio"),
        QStringLiteral("start-mix"),
        QStringLiteral("stop-radio"),
        QStringLiteral("radio-toggle"),
        QStringLiteral("extension-radio-start"),
        QStringLiteral("radio-refresh"),
        QStringLiteral("radio-config-set"),
        QStringLiteral("radio-profile-select"),
        QStringLiteral("radio-profile-edit"),
        QStringLiteral("rating-tags-sync"),
        QStringLiteral("rating-review-resolve"),
        QStringLiteral("personal-annotation-resolve"),
        QStringLiteral("personal-annotation-clear-rating"),
        QStringLiteral("duplicate-copy-pin"),
        QStringLiteral("radio-profile-undo"),
        QStringLiteral("radio-profile-redo"),
        QStringLiteral("taste-profile-exclude"),
        QStringLiteral("ranking-config-set"),
        QStringLiteral("genre-curation-set"),
    };
    if (semanticWrites.contains(command)) {
        return CommandCategory::SemanticWrite;
    }

    if (command == QLatin1String("raise")) {
        return CommandCategory::InteractiveUi;
    }

    if (command == QLatin1String("runtime-shutdown")
        || command == QLatin1String("artwork-cache-set-budget")
        || command == QLatin1String("artwork-cache-clear")
        || command == QLatin1String("scrobblers-set-threshold")
        || command == QLatin1String("scrobbler-set-enabled")
        || command == QLatin1String("scrobbler-add")
        || command == QLatin1String("scrobbler-remove")
        || command == QLatin1String("scrobbler-credentials-set")
        || command == QLatin1String("scrobbler-test")
        || command == QLatin1String("scrobbler-lastfm-auth-begin")
        || command == QLatin1String("scrobbler-backfill-start")
        || command == QLatin1String("scrobbler-backfill-cancel")
        || command == QLatin1String("scrobbler-backfill-reset")
        || command == QLatin1String("library-roots-add")
        || command == QLatin1String("library-roots-remove")
        || command == QLatin1String("library-link-roots-apply")
        || command == QLatin1String("files-import-directory")
        || command == QLatin1String("audio-profile-set")
        || command == QLatin1String("audio-device-takeover")
        || command == QLatin1String("audio-device-release")
        || command == QLatin1String("analysis-start")
        || command == QLatin1String("analysis-semantic-config")
        || command == QLatin1String("library-scan-config")
        || command == QLatin1String("library-remove-missing")
        || command == QLatin1String("library-mpd")
        || command == QLatin1String("queue-playlist-remote")
        || command == QLatin1String("observed-playlists")
        || command == QLatin1String("observed-diff")
        || command == QLatin1String("extensions-reports")
        || command == QLatin1String("semantic-provider-status")
        || command == QLatin1String("semantic-model-download")
        || command == QLatin1String("radio-profile-exchange")
        || command == QLatin1String("scrobbler-credential-action")
        || command == QLatin1String("analysis-cancel")
        || command == QLatin1String("checkpoint-restore")
        || command == QLatin1String("recovery-folder-set")
        || command == QLatin1String("legacy-adoption-run")
        || command == QLatin1String("extension-management-options")
        || command == QLatin1String("extension-capability-grant")
        || command == QLatin1String("extension-settings-get")
        || command == QLatin1String("extension-settings-set")
        || command == QLatin1String("extension-credentials-copy")
        || command == QLatin1String("extension-signin-begin")
        || command == QLatin1String("extension-signin-view")
        || command == QLatin1String("extension-signin-answer")
        || command == QLatin1String("extension-signin-launch")
        || command == QLatin1String("extension-signin-cancel")
        || command == QLatin1String("extension-vault-status")
        || command == QLatin1String("extension-vault-select-backend")
        || command == QLatin1String("extension-vault-open")
        || command == QLatin1String("extension-vault-lock")) {
        return CommandCategory::Administrative;
    }

    // All remaining commands (extensions-install/enable/disable/connect/update/
    // remove-connection/invoke/auto-update/online-checks, portable-*,
    // genre-settings-edit, apply-playback-profile, release-output-device,
    // runtime-shutdown, quit, and any unknown privileged verbs) default to Administrative.
    return CommandCategory::Administrative;
}

CommandCategory classifyDesktopCommand(const QString &command, const QJsonObject &args)
{
    Q_UNUSED(args);
    if (command == QLatin1String("hello")) {
        return CommandCategory::SessionHandshake;
    }
    if (command == QLatin1String("instance")
        || command == QLatin1String("ui-state")
        || command == QLatin1String("startup")
        || command == QLatin1String("playback-timing")) {
        return CommandCategory::DiagnosticRead;
    }
    if (command == QLatin1String("raise")
        || command == QLatin1String("navigate")
        || command == QLatin1String("quit")) {
        return CommandCategory::InteractiveUi;
    }
    return CommandCategory::Administrative;
}

bool isCategoryAllowed(const ClientCapabilities &caps, CommandCategory category, QString *denialReason)
{
    const auto deny = [denialReason](const QString &reason) {
        if (denialReason != nullptr) {
            *denialReason = reason;
        }
        return false;
    };
    switch (category) {
    case CommandCategory::SessionHandshake:
        return true;
    case CommandCategory::SemanticRead:
        return caps.semanticRead ? true : deny(QStringLiteral("Client tier is not authorized for semantic reads"));
    case CommandCategory::SemanticWrite:
        return caps.semanticWrite ? true : deny(QStringLiteral("Diagnostic or read-only client tier cannot mutate playback or queue state"));
    case CommandCategory::PrivilegedPrompt:
        return caps.interactivePrompt ? true : deny(QStringLiteral("Client access tier is not authorized to respond to privileged runtime prompts"));
    case CommandCategory::DiagnosticRead:
        return caps.diagnostic ? true : deny(QStringLiteral("Client access tier is not authorized for diagnostic inspection"));
    case CommandCategory::InteractiveUi:
        return (caps.interactivePrompt || caps.administrative)
            ? true
            : deny(QStringLiteral("Client access tier is not authorized for interactive desktop control"));
    case CommandCategory::Administrative:
        return caps.administrative ? true : deny(QStringLiteral("Client access tier is not authorized for administrative commands"));
    }
    return deny(QStringLiteral("Client access tier is not authorized for this command"));
}

bool isRuntimeCommandAllowed(const ClientCapabilities &caps, const QString &command, const QJsonObject &args,
                             QString *denialReason)
{
    return isCategoryAllowed(caps, classifyRuntimeCommand(command, args), denialReason);
}

bool isDesktopCommandAllowed(const ClientCapabilities &caps, const QString &command, const QJsonObject &args,
                             QString *denialReason)
{
    return isCategoryAllowed(caps, classifyDesktopCommand(command, args), denialReason);
}

} // namespace muzaiten::ipc

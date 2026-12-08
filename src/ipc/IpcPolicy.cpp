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
        || command == QLatin1String("ipc-diagnostics")
        || command == QLatin1String("extensions-log")
        || command == QLatin1String("extensions-status")
        || command == QLatin1String("extensions-list")) {
        return CommandCategory::DiagnosticRead;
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
        QStringLiteral("radio-reasons"),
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
        QStringLiteral("queue-jump"),
        QStringLiteral("play-file"),
        QStringLiteral("enqueue"),
        QStringLiteral("play-extension"),
        QStringLiteral("queue-append"),
        QStringLiteral("queue-insert"),
        QStringLiteral("queue-move"),
        QStringLiteral("queue-remove"),
        QStringLiteral("queue-clear"),
        QStringLiteral("queue-replace"),
        QStringLiteral("queue-undo"),
        QStringLiteral("queue-redo"),
        QStringLiteral("rate"),
        QStringLiteral("prefer"),
        QStringLiteral("start-radio"),
        QStringLiteral("start-artist-radio"),
        QStringLiteral("start-taste-radio"),
        QStringLiteral("start-mix"),
        QStringLiteral("stop-radio"),
    };
    if (semanticWrites.contains(command)) {
        return CommandCategory::SemanticWrite;
    }

    if (command == QLatin1String("raise")) {
        return CommandCategory::InteractiveUi;
    }

    if (command == QLatin1String("runtime-shutdown")) {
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

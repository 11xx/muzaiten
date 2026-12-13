#include "player/PlaybackSourceBreaker.h"

#include <algorithm>

namespace {

bool isImmediateTerminalCode(const QString &code)
{
    using namespace Qt::StringLiterals;
    return code == "needs_sign_in"_L1
        || code == "auth_expired"_L1
        || code == "choose_account"_L1
        || code == "extension_disabled"_L1
        || code == "storage_unavailable"_L1;
}

bool isSystemicToken(const QString &token)
{
    using namespace Qt::StringLiterals;
    return token == "challenge_solver_unavailable"_L1
        || token == "player_js_missing"_L1
        || token == "player_js_unsupported"_L1
        || token == "sig_solve_failed"_L1
        || token == "n_solve_failed"_L1
        || token == "local_storage"_L1
        || token == "extension_unavailable"_L1
        || token == "extension_exited"_L1
        || token == "extension_failed_to_start"_L1;
}

bool isTransientToken(const QString &token)
{
    using namespace Qt::StringLiterals;
    return token == "po_token_unavailable"_L1
        || token == "upstream_unavailable"_L1
        || token == "upstream_request_failed"_L1
        || token == "timeout"_L1
        || token == "sabr_error"_L1
        || token == "unexpected_response"_L1
        || token == "extension_busy"_L1
        || token == "capacity_exhausted"_L1;
}

QString causeDescription(const QString &code, const QString &reason, const QString &fallbackMessage)
{
    using namespace Qt::StringLiterals;
    const QString &primary = !reason.isEmpty() ? reason : code;
    if (primary == "challenge_solver_unavailable"_L1) return QStringLiteral("challenge solver unavailable");
    if (primary == "po_token_unavailable"_L1) return QStringLiteral("PO token unavailable");
    if (primary == "player_js_missing"_L1) return QStringLiteral("player script missing");
    if (primary == "player_js_unsupported"_L1) return QStringLiteral("player script unsupported");
    if (primary == "sig_solve_failed"_L1) return QStringLiteral("signature solver failed");
    if (primary == "n_solve_failed"_L1) return QStringLiteral("challenge solver failed");
    if (primary == "local_storage"_L1) return QStringLiteral("local extension storage unavailable");
    if (primary == "upstream_request_failed"_L1) return QStringLiteral("upstream request failed");
    if (primary == "upstream_unavailable"_L1) return QStringLiteral("upstream service unavailable");
    if (primary == "sabr_protection_blocked"_L1) return QStringLiteral("blocked by upstream protection");
    if (primary == "sabr_error"_L1) return QStringLiteral("stream transport error");
    if (primary == "unexpected_response"_L1) return QStringLiteral("unexpected upstream response");
    if (primary == "timeout"_L1) return QStringLiteral("request timed out");
    if (primary == "extension_busy"_L1) return QStringLiteral("extension is busy");
    if (primary == "extension_unavailable"_L1 || primary == "extension_exited"_L1
        || primary == "extension_failed_to_start"_L1) {
        return QStringLiteral("extension process unavailable");
    }
    if (primary == "player_declined"_L1) return QStringLiteral("items declined by upstream service");
    if (primary == "bad_signature_cipher"_L1) return QStringLiteral("unsupported stream cipher");
    if (primary == "below_floor"_L1 || primary == "rendition_unavailable"_L1)
        return QStringLiteral("requested audio quality unavailable");
    if (primary == "unknown_item"_L1) return QStringLiteral("items not found");
    if (primary == "storage_unavailable"_L1) return QStringLiteral("extension report storage unavailable");
    if (primary == "degraded"_L1) return QStringLiteral("service degraded");
    if (!fallbackMessage.isEmpty()) return fallbackMessage;
    return QStringLiteral("playback unavailable");
}

} // namespace

PlaybackFailureClass PlaybackSourceBreaker::classifyFailure(const QString &code, const QString &reason,
                                                            std::optional<qint64> retryAfterMs)
{
    using namespace Qt::StringLiterals;
    if (isImmediateTerminalCode(code)) {
        return PlaybackFailureClass::ImmediateTerminal;
    }
    if (isSystemicToken(code) || isSystemicToken(reason)) {
        return PlaybackFailureClass::Systemic;
    }
    if (code == "sabr_protection_blocked"_L1) {
        return PlaybackFailureClass::ProtectionOrRetryHint;
    }
    if (retryAfterMs.has_value()
        && (code == "upstream_unavailable"_L1 || reason == "upstream_request_failed"_L1)) {
        return PlaybackFailureClass::ProtectionOrRetryHint;
    }
    if (isTransientToken(code) || isTransientToken(reason)) {
        return PlaybackFailureClass::Transient;
    }
    return PlaybackFailureClass::PerItem;
}

int PlaybackSourceBreaker::strikeThreshold(PlaybackFailureClass failureClass)
{
    switch (failureClass) {
    case PlaybackFailureClass::ImmediateTerminal:
        return PlaybackBreakerPolicy::kImmediateTerminalStrikes;
    case PlaybackFailureClass::Systemic:
        return PlaybackBreakerPolicy::kSystemicStrikeThreshold;
    case PlaybackFailureClass::ProtectionOrRetryHint:
        return PlaybackBreakerPolicy::kProtectionStrikeThreshold;
    case PlaybackFailureClass::Transient:
        return PlaybackBreakerPolicy::kTransientStrikeThreshold;
    case PlaybackFailureClass::PerItem:
        return PlaybackBreakerPolicy::kPerItemStrikeThreshold;
    }
    return PlaybackBreakerPolicy::kPerItemStrikeThreshold;
}

QString PlaybackSourceBreaker::formatBlockMessage(const QString &sourceDisplayName, const QString &code,
                                                  const QString &reason, const QString &fallbackMessage)
{
    using namespace Qt::StringLiterals;
    if (code == "needs_sign_in"_L1 || code == "auth_expired"_L1) {
        return QStringLiteral("Sign-in required. Open Accounts and activity to connect or sign in.");
    }
    if (code == "storage_unavailable"_L1) {
        return !fallbackMessage.isEmpty()
            ? fallbackMessage
            : QStringLiteral("Extension report storage is unavailable");
    }
    const QString cause = causeDescription(code, reason, fallbackMessage);
    if (!sourceDisplayName.isEmpty()) {
        return QStringLiteral("Paused %1 playback: %2.").arg(sourceDisplayName, cause);
    }
    return QStringLiteral("Paused extension playback: %1.").arg(cause);
}

qint64 PlaybackSourceBreaker::computeBackoffMs(int backoffTier, std::optional<qint64> retryAfterMs)
{
    qint64 delayMs = PlaybackBreakerPolicy::kBackoffTier1Ms;
    if (backoffTier == 1) {
        delayMs = PlaybackBreakerPolicy::kBackoffTier2Ms;
    } else if (backoffTier >= 2) {
        delayMs = PlaybackBreakerPolicy::kBackoffMaxMs;
    }
    if (retryAfterMs.has_value()) {
        const qint64 clampedHint = std::clamp(
            *retryAfterMs, PlaybackBreakerPolicy::kRetryAfterMinMs, PlaybackBreakerPolicy::kRetryAfterMaxMs);
        delayMs = std::max(delayMs, clampedHint);
    }
    return delayMs;
}

bool PlaybackSourceBreaker::isStateOpenAt(const SourceState &state, qint64 nowMs)
{
    if (!state.open) return false;
    if (state.latched) return true;
    return nowMs < state.openUntilMs;
}

bool PlaybackSourceBreaker::isOpen(const PlaybackSourceKey &key, qint64 nowMs) const
{
    if (!key.valid()) return false;
    if (const auto it = m_sources.constFind(key); it != m_sources.cend()) {
        if (isStateOpenAt(it.value(), nowMs)) return true;
    }
    if (!key.connectionId.isEmpty()) {
        const PlaybackSourceKey extWide{key.extensionId, {}};
        if (const auto it = m_sources.constFind(extWide); it != m_sources.cend()) {
            if (isStateOpenAt(it.value(), nowMs)) return true;
        }
    }
    return false;
}

std::optional<PlaybackSourceBreaker::SourceState> PlaybackSourceBreaker::state(const PlaybackSourceKey &key) const
{
    if (!key.valid()) return std::nullopt;
    if (const auto it = m_sources.constFind(key); it != m_sources.cend()) {
        return it.value();
    }
    if (!key.connectionId.isEmpty()) {
        const PlaybackSourceKey extWide{key.extensionId, {}};
        if (const auto it = m_sources.constFind(extWide); it != m_sources.cend()) {
            return it.value();
        }
    }
    return std::nullopt;
}

PlaybackSourceBreaker::FailureOutcome PlaybackSourceBreaker::recordFailure(
    const PlaybackSourceKey &key, const QString &code, const QString &reason,
    const QString &message, std::optional<qint64> retryAfterMs, qint64 nowMs,
    bool halfOpenProbe)
{
    FailureOutcome outcome;
    outcome.failureClass = classifyFailure(code, reason, retryAfterMs);
    if (!key.valid()) return outcome;

    auto &entry = m_sources[key];
    const bool wasExpiredOpen = entry.open && !entry.latched && nowMs >= entry.openUntilMs;
    const bool wasLatched = entry.open && entry.latched;

    entry.lastCode = code;
    entry.lastReason = reason;
    entry.lastMessage = message;

    if (outcome.failureClass == PlaybackFailureClass::ImmediateTerminal) {
        entry.open = true;
        entry.latched = true;
        entry.openUntilMs = 0;
        outcome.trippedNow = true;
        outcome.open = true;
        outcome.latched = true;
        return outcome;
    }

    if (outcome.failureClass == PlaybackFailureClass::Systemic || (halfOpenProbe && wasLatched)) {
        ++entry.consecutiveStrikes;
        entry.open = true;
        entry.latched = true;
        entry.openUntilMs = 0;
        outcome.trippedNow = true;
        outcome.open = true;
        outcome.latched = true;
        return outcome;
    }

    if (halfOpenProbe || wasExpiredOpen) {
        ++entry.consecutiveStrikes;
        const qint64 cooldown = computeBackoffMs(entry.backoffTier, retryAfterMs);
        entry.open = true;
        entry.latched = false;
        entry.openUntilMs = nowMs + cooldown;
        entry.backoffTier = std::min(entry.backoffTier + 1, 2);
        outcome.trippedNow = true;
        outcome.open = true;
        outcome.latched = false;
        outcome.cooldownMs = cooldown;
        return outcome;
    }

    ++entry.consecutiveStrikes;
    const int threshold = strikeThreshold(outcome.failureClass);
    if (entry.consecutiveStrikes >= threshold) {
        const qint64 cooldown = computeBackoffMs(entry.backoffTier, retryAfterMs);
        entry.open = true;
        entry.latched = false;
        entry.openUntilMs = nowMs + cooldown;
        entry.backoffTier = std::min(entry.backoffTier + 1, 2);
        outcome.trippedNow = true;
        outcome.open = true;
        outcome.latched = false;
        outcome.cooldownMs = cooldown;
    }
    return outcome;
}

void PlaybackSourceBreaker::tripLatched(const PlaybackSourceKey &key, const QString &code,
                                        const QString &reason, const QString &message)
{
    if (!key.valid()) return;
    auto &entry = m_sources[key];
    entry.open = true;
    entry.latched = true;
    entry.openUntilMs = 0;
    entry.lastCode = code;
    entry.lastReason = reason;
    entry.lastMessage = message;
}

void PlaybackSourceBreaker::recordSuccess(const PlaybackSourceKey &key)
{
    if (!key.valid()) return;
    m_sources.remove(key);
    if (!key.connectionId.isEmpty()) {
        m_sources.remove(PlaybackSourceKey{key.extensionId, {}});
    }
}

void PlaybackSourceBreaker::clearForRecovery(const QString &extensionId, const QString &connectionId)
{
    if (extensionId.isEmpty()) return;
    for (auto it = m_sources.begin(); it != m_sources.end();) {
        const bool extMatches = it.key().extensionId == extensionId;
        const bool connMatches = connectionId.isEmpty()
            || it.key().connectionId == connectionId
            || it.key().connectionId.isEmpty();
        if (extMatches && connMatches) {
            it = m_sources.erase(it);
        } else {
            ++it;
        }
    }
}

void PlaybackSourceBreaker::clearAll()
{
    m_sources.clear();
}

#include "player/PlaybackSourceBreaker.h"

#include <algorithm>

namespace {

bool isImmediateTerminalCode(std::string_view code)
{
    return code == "needs_sign_in"
        || code == "auth_expired"
        || code == "choose_account"
        || code == "extension_disabled"
        || code == "storage_unavailable";
}

bool isSystemicToken(std::string_view token)
{
    return token == "challenge_solver_unavailable"
        || token == "player_js_missing"
        || token == "player_js_unsupported"
        || token == "sig_solve_failed"
        || token == "n_solve_failed"
        || token == "local_storage"
        || token == "extension_unavailable"
        || token == "extension_exited"
        || token == "extension_failed_to_start";
}

bool isTransientToken(std::string_view token)
{
    return token == "po_token_unavailable"
        || token == "upstream_unavailable"
        || token == "upstream_request_failed"
        || token == "timeout"
        || token == "sabr_error"
        || token == "unexpected_response"
        || token == "extension_busy"
        || token == "capacity_exhausted";
}

std::string causeDescription(std::string_view code, std::string_view reason, const std::string &fallbackMessage)
{
    const std::string_view primary = !reason.empty() ? reason : code;
    if (primary == "challenge_solver_unavailable") return "challenge solver unavailable";
    if (primary == "po_token_unavailable") return "PO token unavailable";
    if (primary == "player_js_missing") return "player script missing";
    if (primary == "player_js_unsupported") return "player script unsupported";
    if (primary == "sig_solve_failed") return "signature solver failed";
    if (primary == "n_solve_failed") return "challenge solver failed";
    if (primary == "local_storage") return "local extension storage unavailable";
    if (primary == "upstream_request_failed") return "upstream request failed";
    if (primary == "upstream_unavailable") return "upstream service unavailable";
    if (primary == "sabr_protection_blocked") return "blocked by upstream protection";
    if (primary == "sabr_error") return "stream transport error";
    if (primary == "unexpected_response") return "unexpected upstream response";
    if (primary == "timeout") return "request timed out";
    if (primary == "extension_busy") return "extension is busy";
    if (primary == "extension_unavailable" || primary == "extension_exited"
        || primary == "extension_failed_to_start") {
        return "extension process unavailable";
    }
    if (primary == "player_declined") return "items declined by upstream service";
    if (primary == "bad_signature_cipher") return "unsupported stream cipher";
    if (primary == "below_floor" || primary == "rendition_unavailable")
        return "requested audio quality unavailable";
    if (primary == "unknown_item") return "items not found";
    if (primary == "storage_unavailable") return "extension report storage unavailable";
    if (primary == "degraded") return "service degraded";
    if (!fallbackMessage.empty()) return fallbackMessage;
    return "playback unavailable";
}

} // namespace

PlaybackFailureClass PlaybackSourceBreaker::classifyFailure(std::string_view code, std::string_view reason,
                                                            std::optional<std::int64_t> retryAfterMs)
{
    if (isImmediateTerminalCode(code)) {
        return PlaybackFailureClass::ImmediateTerminal;
    }
    if (isSystemicToken(code) || isSystemicToken(reason)) {
        return PlaybackFailureClass::Systemic;
    }
    if (code == "sabr_protection_blocked") {
        return PlaybackFailureClass::ProtectionOrRetryHint;
    }
    if (retryAfterMs.has_value()
        && (code == "upstream_unavailable" || reason == "upstream_request_failed")) {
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

std::string PlaybackSourceBreaker::formatBlockMessage(const std::string &sourceDisplayName, std::string_view code,
                                                      std::string_view reason, const std::string &fallbackMessage)
{
    if (code == "needs_sign_in" || code == "auth_expired") {
        return "Sign-in required. Open Accounts and activity to connect or sign in.";
    }
    if (code == "storage_unavailable") {
        return !fallbackMessage.empty()
            ? fallbackMessage
            : "Extension report storage is unavailable";
    }
    const std::string cause = causeDescription(code, reason, fallbackMessage);
    if (!sourceDisplayName.empty()) {
        return "Paused " + sourceDisplayName + " playback: " + cause + ".";
    }
    return "Paused extension playback: " + cause + ".";
}

std::int64_t PlaybackSourceBreaker::computeBackoffMs(int backoffTier, std::optional<std::int64_t> retryAfterMs)
{
    std::int64_t delayMs = PlaybackBreakerPolicy::kBackoffTier1Ms;
    if (backoffTier == 1) {
        delayMs = PlaybackBreakerPolicy::kBackoffTier2Ms;
    } else if (backoffTier >= 2) {
        delayMs = PlaybackBreakerPolicy::kBackoffMaxMs;
    }
    if (retryAfterMs.has_value()) {
        const std::int64_t clampedHint = std::clamp(
            *retryAfterMs, PlaybackBreakerPolicy::kRetryAfterMinMs, PlaybackBreakerPolicy::kRetryAfterMaxMs);
        delayMs = std::max(delayMs, clampedHint);
    }
    return delayMs;
}

bool PlaybackSourceBreaker::isStateOpenAt(const SourceState &state, std::int64_t nowMs)
{
    if (!state.open) return false;
    if (state.latched) return true;
    return nowMs < state.openUntilMs;
}

bool PlaybackSourceBreaker::isOpen(const PlaybackSourceKey &key, std::int64_t nowMs) const
{
    if (!key.valid()) return false;
    if (const auto it = m_sources.find(key); it != m_sources.end()) {
        if (isStateOpenAt(it->second, nowMs)) return true;
    }
    if (!key.connectionId.empty()) {
        const PlaybackSourceKey extWide{key.extensionId, {}};
        if (const auto it = m_sources.find(extWide); it != m_sources.end()) {
            if (isStateOpenAt(it->second, nowMs)) return true;
        }
    }
    return false;
}

std::optional<PlaybackSourceBreaker::SourceState> PlaybackSourceBreaker::state(const PlaybackSourceKey &key) const
{
    if (!key.valid()) return std::nullopt;
    if (const auto it = m_sources.find(key); it != m_sources.end()) {
        return it->second;
    }
    if (!key.connectionId.empty()) {
        const PlaybackSourceKey extWide{key.extensionId, {}};
        if (const auto it = m_sources.find(extWide); it != m_sources.end()) {
            return it->second;
        }
    }
    return std::nullopt;
}

PlaybackSourceBreaker::FailureOutcome PlaybackSourceBreaker::recordFailure(
    const PlaybackSourceKey &key, const std::string &code, const std::string &reason,
    const std::string &message, std::optional<std::int64_t> retryAfterMs, std::int64_t nowMs,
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
        const std::int64_t cooldown = computeBackoffMs(entry.backoffTier, retryAfterMs);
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
        const std::int64_t cooldown = computeBackoffMs(entry.backoffTier, retryAfterMs);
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

void PlaybackSourceBreaker::tripLatched(const PlaybackSourceKey &key, const std::string &code,
                                        const std::string &reason, const std::string &message)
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
    m_sources.erase(key);
    if (!key.connectionId.empty()) {
        m_sources.erase(PlaybackSourceKey{key.extensionId, {}});
    }
}

void PlaybackSourceBreaker::clearForRecovery(const std::string &extensionId, const std::string &connectionId)
{
    if (extensionId.empty()) return;
    for (auto it = m_sources.begin(); it != m_sources.end();) {
        const bool extMatches = it->first.extensionId == extensionId;
        const bool connMatches = connectionId.empty()
            || it->first.connectionId == connectionId
            || it->first.connectionId.empty();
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

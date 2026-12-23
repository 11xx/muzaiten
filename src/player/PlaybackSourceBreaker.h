#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>

struct PlaybackSourceKey {
    std::string extensionId;
    std::string connectionId;

    bool valid() const { return !extensionId.empty(); }
    bool operator==(const PlaybackSourceKey &) const = default;
};

namespace std {
template <>
struct hash<PlaybackSourceKey> {
    std::size_t operator()(const PlaybackSourceKey &key) const noexcept
    {
        std::size_t h = std::hash<std::string>{}(key.extensionId);
        h ^= std::hash<std::string>{}(key.connectionId) + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2);
        return h;
    }
};
} // namespace std

enum class PlaybackFailureClass {
    ImmediateTerminal,
    Systemic,
    ProtectionOrRetryHint,
    Transient,
    PerItem,
};

namespace PlaybackBreakerPolicy {
inline constexpr int kImmediateTerminalStrikes = 0;
inline constexpr int kSystemicStrikeThreshold = 1;
inline constexpr int kProtectionStrikeThreshold = 1;
inline constexpr int kTransientStrikeThreshold = 2;
inline constexpr int kPerItemStrikeThreshold = 4;

inline constexpr std::int64_t kBackoffTier1Ms = 15'000;
inline constexpr std::int64_t kBackoffTier2Ms = 45'000;
inline constexpr std::int64_t kBackoffMaxMs = 120'000;

inline constexpr std::int64_t kRetryAfterMinMs = 5'000;
inline constexpr std::int64_t kRetryAfterMaxMs = 300'000;

inline constexpr int kMaxTrippedInjectedSkips = 4;
} // namespace PlaybackBreakerPolicy

class PlaybackSourceBreaker final {
public:
    struct SourceState {
        int consecutiveStrikes = 0;
        int backoffTier = 0;
        bool open = false;
        bool latched = false;
        std::int64_t openUntilMs = 0;
        std::string lastCode;
        std::string lastReason;
        std::string lastMessage;
    };

    struct FailureOutcome {
        PlaybackFailureClass failureClass = PlaybackFailureClass::PerItem;
        bool trippedNow = false;
        bool open = false;
        bool latched = false;
        std::int64_t cooldownMs = 0;
    };

    static PlaybackFailureClass classifyFailure(std::string_view code, std::string_view reason,
                                                std::optional<std::int64_t> retryAfterMs = std::nullopt);
    static int strikeThreshold(PlaybackFailureClass failureClass);
    static std::string formatBlockMessage(const std::string &sourceDisplayName, std::string_view code,
                                          std::string_view reason, const std::string &fallbackMessage = {});

    bool isOpen(const PlaybackSourceKey &key, std::int64_t nowMs) const;
    std::optional<SourceState> state(const PlaybackSourceKey &key) const;

    FailureOutcome recordFailure(const PlaybackSourceKey &key, const std::string &code,
                                 const std::string &reason, const std::string &message,
                                 std::optional<std::int64_t> retryAfterMs, std::int64_t nowMs,
                                 bool halfOpenProbe = false);
    void tripLatched(const PlaybackSourceKey &key, const std::string &code,
                     const std::string &reason, const std::string &message = {});
    void recordSuccess(const PlaybackSourceKey &key);
    void clearForRecovery(const std::string &extensionId, const std::string &connectionId = {});
    void clearAll();

private:
    static std::int64_t computeBackoffMs(int backoffTier, std::optional<std::int64_t> retryAfterMs);
    static bool isStateOpenAt(const SourceState &state, std::int64_t nowMs);

    std::unordered_map<PlaybackSourceKey, SourceState> m_sources;
};

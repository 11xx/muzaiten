#pragma once

#include <QHash>
#include <QString>
#include <QtTypes>
#include <optional>

struct PlaybackSourceKey {
    QString extensionId;
    QString connectionId;

    bool valid() const { return !extensionId.isEmpty(); }
    bool operator==(const PlaybackSourceKey &) const = default;
};

inline size_t qHash(const PlaybackSourceKey &key, size_t seed = 0) noexcept
{
    return qHashMulti(seed, key.extensionId, key.connectionId);
}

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

inline constexpr qint64 kBackoffTier1Ms = 15'000;
inline constexpr qint64 kBackoffTier2Ms = 45'000;
inline constexpr qint64 kBackoffMaxMs = 120'000;

inline constexpr qint64 kRetryAfterMinMs = 5'000;
inline constexpr qint64 kRetryAfterMaxMs = 300'000;

inline constexpr int kMaxTrippedInjectedSkips = 4;
} // namespace PlaybackBreakerPolicy

class PlaybackSourceBreaker final {
public:
    struct SourceState {
        int consecutiveStrikes = 0;
        int backoffTier = 0;
        bool open = false;
        bool latched = false;
        qint64 openUntilMs = 0;
        QString lastCode;
        QString lastReason;
        QString lastMessage;
    };

    struct FailureOutcome {
        PlaybackFailureClass failureClass = PlaybackFailureClass::PerItem;
        bool trippedNow = false;
        bool open = false;
        bool latched = false;
        qint64 cooldownMs = 0;
    };

    static PlaybackFailureClass classifyFailure(const QString &code, const QString &reason,
                                                std::optional<qint64> retryAfterMs = std::nullopt);
    static int strikeThreshold(PlaybackFailureClass failureClass);
    static QString formatBlockMessage(const QString &sourceDisplayName, const QString &code,
                                      const QString &reason, const QString &fallbackMessage = {});

    bool isOpen(const PlaybackSourceKey &key, qint64 nowMs) const;
    std::optional<SourceState> state(const PlaybackSourceKey &key) const;

    FailureOutcome recordFailure(const PlaybackSourceKey &key, const QString &code,
                                 const QString &reason, const QString &message,
                                 std::optional<qint64> retryAfterMs, qint64 nowMs,
                                 bool halfOpenProbe = false);
    void tripLatched(const PlaybackSourceKey &key, const QString &code,
                     const QString &reason, const QString &message = {});
    void recordSuccess(const PlaybackSourceKey &key);
    void clearForRecovery(const QString &extensionId, const QString &connectionId = {});
    void clearAll();

private:
    static qint64 computeBackoffMs(int backoffTier, std::optional<qint64> retryAfterMs);
    static bool isStateOpenAt(const SourceState &state, qint64 nowMs);

    QHash<PlaybackSourceKey, SourceState> m_sources;
};

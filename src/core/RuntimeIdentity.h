#pragma once

#include <QMetaType>
#include <QString>
#include <QStringView>
#include <QVector>
#include <QtTypes>

#include <optional>

namespace muzaiten {

// Typed namespaced identity carrying the owning store_generation alongside its
// local identifier so cross-generation references can be fenced before dispatch.
template <typename Tag>
struct TypedId {
    QString storeGeneration;
    QString value;

    bool isEmpty() const { return value.isEmpty(); }
    bool hasGeneration() const { return !storeGeneration.isEmpty(); }
    bool isValid() const { return !storeGeneration.isEmpty() && !value.isEmpty(); }
    bool matchesGeneration(QStringView expectedGeneration) const
    {
        return !expectedGeneration.isEmpty() && storeGeneration == expectedGeneration;
    }

    bool operator==(const TypedId &) const = default;
};

struct OccurrenceIdTag {};
struct PlayInstanceIdTag {};
struct RecordingIdTag {};
struct CommandIdTag {};

using OccurrenceIdRef = TypedId<OccurrenceIdTag>;
using PlayInstanceIdRef = TypedId<PlayInstanceIdTag>;
using RecordingIdRef = TypedId<RecordingIdTag>;
using CommandIdRef = TypedId<CommandIdTag>;

using PlayInstanceId = QString;

enum class PlayInstanceState {
    None,
    Pending,
    Audible,
    Paused,
    Ended,
    Refused,
};

struct TimebaseSnapshot {
    PlayInstanceId playInstanceId;
    QString occurrenceId;
    PlayInstanceState state = PlayInstanceState::None;
    qint64 positionMs = 0;
    double rate = 0.0;
    qint64 monotonicAtMs = 0;

    bool operator==(const TimebaseSnapshot &) const = default;
};

enum class ClientAccessTier {
    Interactive,
    Semantic,
    Diagnostic,
    Admin,
    Administrative = Admin,
};
using AccessTier = ClientAccessTier;

inline QString accessTierName(ClientAccessTier tier)
{
    switch (tier) {
    case ClientAccessTier::Interactive: return QStringLiteral("interactive");
    case ClientAccessTier::Semantic: return QStringLiteral("semantic");
    case ClientAccessTier::Diagnostic: return QStringLiteral("diagnostic");
    case ClientAccessTier::Admin: return QStringLiteral("administrative");
    }
    return QStringLiteral("semantic");
}

inline std::optional<ClientAccessTier> parseAccessTier(QStringView text)
{
    const QString normalized = text.trimmed().toString().toLower();
    if (normalized == QLatin1String("interactive")) return ClientAccessTier::Interactive;
    if (normalized == QLatin1String("semantic")) return ClientAccessTier::Semantic;
    if (normalized == QLatin1String("diagnostic")) return ClientAccessTier::Diagnostic;
    if (normalized == QLatin1String("admin") || normalized == QLatin1String("administrative")) {
        return ClientAccessTier::Administrative;
    }
    return std::nullopt;
}

struct RuntimePrompt {
    enum class Kind { DsdTakeover };
    enum class Action { Decline, Accept };

    quint64 requestId = 0;
    Kind kind = Kind::DsdTakeover;
    QString deviceLabel;
    qint64 issuedMonotonicMs = 0;
    qint64 deadlineMonotonicMs = 0;
    Action defaultAction = Action::Decline;
    QVector<ClientAccessTier> allowedTiers{ClientAccessTier::Interactive};

    bool allowsTier(ClientAccessTier tier) const { return allowedTiers.contains(tier); }
    bool operator==(const RuntimePrompt &) const = default;
};

enum class PromptReplyStatus {
    Accepted,
    AlreadyResolved,
    Unauthorized,
    Expired,
};

struct PromptReplyResult {
    PromptReplyStatus status = PromptReplyStatus::AlreadyResolved;
    QString errorCode;
    QString errorMessage;
    quint64 requestId = 0;
};

} // namespace muzaiten

Q_DECLARE_METATYPE(muzaiten::PlayInstanceState)
Q_DECLARE_METATYPE(muzaiten::TimebaseSnapshot)
Q_DECLARE_METATYPE(muzaiten::ClientAccessTier)
Q_DECLARE_METATYPE(muzaiten::RuntimePrompt)
Q_DECLARE_METATYPE(muzaiten::PromptReplyStatus)
Q_DECLARE_METATYPE(muzaiten::PromptReplyResult)

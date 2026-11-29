#pragma once

#include "domain/DomainCommands.h"
#include "extensions/ExtensionCatalogue.h"

#include <QHash>
#include <expected>

class ExtensionHost;

namespace ExtensionCatalogue {

struct ObservationSelection {
    QUuid route;
    quint64 serial;
    Async::RequestId request;
    std::optional<qsizetype> row; // Absent for a detail result.
    Detail expected;
};

struct AdmissionRequest {
    ObservationSelection selection;
    QUuid id; // Reused for retries of the same explicit act.
};
using AdmissionResult = muzaiten::domain::CoreResult<muzaiten::domain::CoreCommandOutcome>;
using AdmissionReply = std::function<void(AdmissionResult)>;

// Durable lookup coordinate within the host profile.
struct ObservationIdentity {
    QString extension, account;
    Reference ref;
    SubjectKind subjectKind;
    muzaiten::musicdata::RecordKind recordKind;

    bool operator==(const ObservationIdentity &) const = default;
    friend size_t qHash(const ObservationIdentity &key, size_t seed = 0) noexcept
    {
        return qHashMulti(seed, key.extension, key.account, key.ref.service, key.ref.item, key.ref.key,
                          static_cast<int>(key.subjectKind), static_cast<int>(key.recordKind));
    }
};

// Canonical profile-scoped observation coordinate for an extension media track
// (independent of ephemeral connection UUIDs so Core ratings, flags, and local
// playlists survive extension updates and re-sign-in).
inline ObservationIdentity mediaTrackIdentity(const QString &extension, const QString &itemKey,
                                              muzaiten::musicdata::RecordKind recordKind)
{
    return {extension, QStringLiteral("media"), {extension, QStringLiteral("recording"), itemKey},
            SubjectKind::Recording, recordKind};
}

using ObservationAssignments = QHash<ObservationIdentity, std::string>;

struct ObservationFact {
    std::string evidence, origin;
    std::int64_t at; // Unix milliseconds of the observation.
};

struct ObservationError {
    enum Code {
        StaleSelection, SubjectMismatch, BrowseOnly, MissingTrackOwnership,
        MissingAssignment, InvalidAssignment, ConflictingAssignment, InvalidFact, InvalidRecord, RecordTooLarge
    };
    Code code;
    std::optional<ObservationIdentity> identity = {};
};

class PreparedObservation {
public:
    const Item &checkedItem() const { return item; }
    const QList<ObservationIdentity> &requiredIdentities() const { return required; }

    // Encodes the durable act before the writer allocates IDs or timestamps it.
    [[nodiscard]] muzaiten::musicdata::Bytes encodeAct() const;

    // The host authorizes admission at the write handoff.
    [[nodiscard]] std::expected<muzaiten::domain::AdmitCatalogue, ObservationError>
    materialize(const ObservationAssignments &assignments, const ObservationFact &fact) const;

private:
    friend class ::ExtensionHost;
    PreparedObservation(const Session &session, const Item &selected, muzaiten::musicdata::RecordKind kind);
    ObservationIdentity artistIdentity(const Source &artist) const;

    Item item;
    QList<ObservationIdentity> required;
};

using PrepareObservation = std::expected<PreparedObservation, ObservationError>;
}

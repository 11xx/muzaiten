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

    // The caller authorizes admission and checks the selection again at the write handoff.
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

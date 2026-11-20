#pragma once

#include "domain/HistoryStore.h"

namespace muzaiten::domain {

struct CatalogueItem {
    musicdata::RecordKind kind;
    musicdata::Bytes body;
};

struct AdmitCatalogue {
    musicdata::Carrier carrier = musicdata::Carrier::Mlb;
    std::string origin, exportGeneration, playlist;
    musicdata::ValueProfile profile = musicdata::ValueProfile::Muzaiten;
    std::vector<CatalogueItem> records;
};

struct SetOriginTrust {
    std::string origin;
    UserTrust decision;
};

struct RatingEdit { std::optional<unsigned> score; };
struct PreferenceEdit { std::optional<Preference> preference; };

struct EditAnnotation {
    std::string listener, subject;
    std::int64_t at;
    std::variant<RatingEdit, PreferenceEdit> value;
};

struct CoreCommand {
    // For an annotation this is also the portable edit TypeID. Catalogue
    // and trust commands use an independent, opaque client ID.
    std::string id;
    std::variant<AdmitCatalogue, SetOriginTrust, EditAnnotation> body;
    std::optional<std::uint64_t> expectedFrontier;
};

struct CoreCommandOutcome {
    // Absent when replaying a forwarded edit with no local acceptance receipt.
    std::optional<std::uint64_t> acceptedFrontier;
    bool changed, replayed;
    std::vector<std::string> revisions;
};

struct ListenCommand {
    std::string id, recording;
    musicdata::Bytes at, source;
    std::optional<std::uint64_t> expectedFrontier;
};

// Two scoped passages from one admitted observation. The explicit recording
// is a required local witness. Other cross-store references retain wire scope.
struct MixedObservation {
    AdmitCatalogue catalogue;
    std::string requiredRecording;
    std::vector<CatalogueItem> history;
};

struct CrossStoreCommand {
    std::string id;
    MixedObservation body;
};

struct CrossStoreOutcome {
    std::uint64_t sequence, coreFrontier, historyFrontier;
    bool coreChanged, historyChanged, replayed;
    std::optional<std::string> quarantine;
};

struct PairedCut {
    std::uint64_t coreFrontier, historyFrontier;
    std::uint64_t admitted, settled, applied, quarantined;
    std::optional<std::string> firstQuarantine;

    bool complete() const { return admitted == settled && settled == applied && quarantined == 0; }
};

enum class PairDisposition { Pending = 0, Completed = 1, Quarantined = 2 };

struct PairOperation {
    std::optional<std::string> commandId; // absent for a Core invalidation
    PairDisposition disposition;
    std::uint64_t coreFrontier;
    std::optional<std::uint64_t> historyFrontier;
    std::optional<std::string> diagnostic;
    CoreInvalidation invalidation;
};

}

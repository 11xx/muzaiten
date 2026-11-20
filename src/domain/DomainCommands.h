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

}

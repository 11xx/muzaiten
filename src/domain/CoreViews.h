#pragma once

#include "musicdata/ClaimGraph.h"
#include "musicdata/ViewTime.h"

#include <functional>
#include <optional>
#include <span>
#include <string>
#include <variant>
#include <vector>

namespace muzaiten::domain {

struct AssertionTrust {
    enum class Scope { Installation, All, Selected };
    Scope scope = Scope::Installation;
    std::span<const std::string> origins; // selected origins, empty selects none
};

struct CoreViewOptions {
    AssertionTrust trust;
    std::function<bool()> cancelled;
    std::size_t maxRows = 262144;
    std::size_t maxBytes = 32 * 1024 * 1024;
};

// A page is selected by the caller. Order and repeated IDs are preserved.
inline constexpr std::size_t maxCoreViewPage = 128;

struct AnnotationKey {
    std::string listener, subject, kind;
    auto operator<=>(const AnnotationKey &) const = default;
};

enum class PersonalState { Unobserved, Set, Cleared, Erased, Withheld };

struct AnnotationHead {
    AnnotationKey key;
    std::string id, origin;
    musicdata::ViewTime at;
    std::optional<std::string> edit;
    PersonalState state;
    // Engaged for set revisions, including a carried withholding marker.
    std::optional<musicdata::Value> value;
};

struct LogicalAnnotation {
    std::vector<std::string> heads;
    std::string representative;
};

struct ForeignAnnotation {
    std::string canonicalListener;
    AnnotationHead head;
};

struct AnnotationView {
    std::string canonicalListener, canonicalSubject;
    std::vector<AnnotationHead> heads;
    std::vector<LogicalAnnotation> logical;
    std::vector<std::string> logicallyRetired, incoherentEdits;
    std::optional<std::string> current;
    std::vector<ForeignAnnotation> foreign;

    bool conflict() const { return logical.size() > 1; }
};

struct ActiveRatingPolicy {
    // rating-active/1. Trust and origin preference are separate inputs.
    std::span<const std::string> origins;
    std::optional<musicdata::ViewTime> minAt, maxAt;
    std::uint64_t toleranceMs = 0;
};

enum class RatingReason { None, Causal, OriginPreference, Time, AllCleared, NumberOverClear, Highest, Id };

struct ActiveRating {
    PersonalState state = PersonalState::Unobserved;
    std::optional<unsigned> score;
    std::optional<std::string> revision;
    RatingReason reason = RatingReason::None;
    std::uint64_t at = 0;
};

enum class Preference { Like, Dislike };

struct ActivePreference {
    PersonalState state = PersonalState::Unobserved;
    std::optional<Preference> value;
};

struct PreferenceView {
    AnnotationView group;
    PersonalState state = PersonalState::Unobserved;
    std::optional<Preference> value;
};

struct PersonalView {
    std::string subject;
    AnnotationView ratings;
    ActiveRating active;
    PreferenceView preference;
};

enum class AliasInertReason { Negative, Conflicted, Contradicted, NoCanonical };
enum class BasisStatus { NoDeclaredBasis, Verifiable, Unverifiable };

struct IneffectiveCitation {
    std::string id;
    musicdata::LinkState state;
    std::optional<AliasInertReason> inert;
};

struct CitationBasis {
    BasisStatus status;
    std::vector<std::string> missing;
    std::vector<IneffectiveCitation> ineffective;
};

struct IdentifierKey {
    std::string nameSpace, key;
    std::vector<std::string> ids;
};

struct SubjectIdentifiers {
    std::string canonical;
    std::vector<IdentifierKey> accepted, candidates, stated;
};

struct IdentifierMatch {
    std::string canonical;
    std::vector<std::string> subjects, links;
    bool verified; // the canonical member's own qualifying authority key
};

struct IdentifierCandidate {
    std::string subject;
    musicdata::LinkState state;
    std::vector<std::string> links;
};

enum class IdentifierLookupState { Unmatched, Unique, Ambiguous };
struct IdentifierLookup {
    std::string identifier;
    IdentifierLookupState state;
    std::vector<IdentifierMatch> matches;
    std::vector<IdentifierCandidate> candidates;
    std::vector<std::string> resolutions, stated;
};

enum class PreferredIdentifierState { Assigned, Preferred, Ambiguous };
struct PreferredIdentifier {
    std::string canonical;
    PreferredIdentifierState state;
    std::optional<std::string> identifier;
    std::string handle;
    std::vector<std::string> candidates, links, resolutions;
    bool verified = false;
};

struct CatalogueMetadataSource {
    std::string service, item, key; // empty item means an unqualified source
    auto operator<=>(const CatalogueMetadataSource &) const = default;
};
struct FileMetadataSource {
    std::string id;
    auto operator<=>(const FileMetadataSource &) const = default;
};
struct ListingMetadataSource {
    std::string id;
    auto operator<=>(const ListingMetadataSource &) const = default;
};
struct PrivateMetadataSource {
    std::string key;
    auto operator<=>(const PrivateMetadataSource &) const = default;
};
using MetadataSource = std::variant<CatalogueMetadataSource, FileMetadataSource, ListingMetadataSource,
    PrivateMetadataSource>;

struct ObservedMetadataField {
    std::string name;
    musicdata::Value value;
};

struct MetadataObservation {
    std::string id, subject;
    std::optional<std::string> origin, supplier;
    musicdata::ViewTime at;
    MetadataSource source;
    std::vector<ObservedMetadataField> fields;
};

enum class MetadataBasis { Observation, Entity };
struct MetadataField {
    std::string name;
    musicdata::Value value;
    MetadataBasis basis;
    std::string id;
    std::vector<std::string> conflicts;
};

struct MetadataView {
    std::string canonical;
    std::vector<MetadataField> fields;
    std::vector<MetadataObservation> observations;
};

struct ListingObservationOwner {
    std::string extension, account;
    bool operator==(const ListingObservationOwner &) const = default;
};

enum class RecordingSourceKind { File, Listing };

struct SourceBinding {
    std::string target; // concrete recording or track of this source link
    std::vector<std::string> links, playsRecording;
    std::optional<std::string> release; // owning edition of a concrete held track
    bool operator==(const SourceBinding &) const = default;
};

struct RecordingSource {
    std::string id;
    RecordingSourceKind kind;
    bool privateSource;
    std::vector<SourceBinding> bindings;
    bool operator==(const RecordingSource &) const = default;
};

struct CatalogueView {
    std::string subject;
    SubjectIdentifiers identifiers;
    MetadataView metadata;
    std::vector<RecordingSource> sources; // populated for recordings
};

}

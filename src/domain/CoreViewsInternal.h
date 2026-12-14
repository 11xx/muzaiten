#pragma once

#include "domain/CoreGraph.h"

#include <map>
#include <memory>

namespace muzaiten::domain::detail {

struct ViewLinkKey {
    RowId key, from;
    std::optional<RowId> to;
    std::string term;
    LinkState state;
};

enum class LinkDirection { From, To };

class CoreView {
public:
    CoreView(const Database &database, const CoreViewOptions &options);

    AnnotationView annotations(std::string_view listener, std::string_view subject, std::string_view kind);
    PreferenceView preference(std::string_view listener, std::string_view subject);
    ActiveRating activeRating(std::string_view listener, std::string_view subject, const ActiveRatingPolicy &policy);
    PersonalView personal(std::string_view listener, std::string_view subject, const ActiveRatingPolicy &policy);
    CitationBasis citations(std::string_view revision);
    void prioritizeMetadata(std::span<const MetadataSource> priorities);
    CatalogueView catalogue(std::string_view subject);
    IdentifierLookup identifier(std::string_view key);
    SubjectIdentifiers subjectIdentifiers(std::string_view subject);
    MetadataView metadataView(std::string_view subject);
    MetadataView exactCatalogueMetadata(std::string_view subject,
        const musicdata::Value *preloadedEntity = nullptr);
    PublicCatalogueDisplay publicListingCatalogueDisplay(std::string_view listingId,
        std::string_view fallbackRecordingId = {});
    std::vector<RecordingSource> recordingSources(std::string_view recording);
    std::vector<RecordingSource> ratingFiles(std::string_view recording);
    PreferredIdentifier preferred(std::string_view subject, std::span<const std::string> namespaces,
        std::span<const std::string> keys);
    std::vector<std::string> covers(std::string_view subject);
    std::vector<std::string> depictedArtworks(std::string_view subject);
    binding::RecordingPreview recordingBinding(const binding::RecordingBucket &bucket, std::uint64_t frontier);


    const AliasGroup &sourceGroup(std::string_view recording);
    std::optional<musicdata::Value> entity(std::string_view member);
    GraphBudget budget;

private:
    bool admits(std::string_view origin, bool installed) const;
    std::vector<GraphHead> heads(musicdata::RecordKind kind, RowId key);
    const AliasGroup &aliases(AliasRelation relation, std::string_view member);
    std::vector<ViewLinkKey> links(RowId member, std::string_view relation, LinkDirection direction);
    std::vector<std::string> linkIds(RowId key);
    void observations(std::string_view subject, std::span<const std::string_view> kinds,
        const std::function<void(musicdata::Value)> &visit);
    musicdata::Value decode(musicdata::ByteView body) { return budget.decode(body); }

    struct Revision;
    Revision annotation(Query &row);
    bool coherent(RowId edit);
    using TrackBindings = std::map<std::string, std::vector<std::string>>;
    TrackBindings playTracks(const AliasGroup &recording);
    SubjectIdentifiers identifiers(const AliasGroup &group, const TrackBindings &tracks);
    MetadataView metadata(const AliasGroup &group, bool catalogueOnly = false,
        const musicdata::Value *preloadedCanonical = nullptr);
    std::vector<RecordingSource> sources(const AliasGroup &group, const TrackBindings &tracks,
        bool includeUnacceptedFiles = false);
    IdentifierLookup lookupIdentifier(std::string_view normalized, bool observationsAndCandidates);

    const Database &db;
    GraphTrust trust;
    std::map<MetadataSource, std::size_t> metadataRanks;
    std::map<std::pair<AliasRelation, std::string>, std::shared_ptr<const AliasGroup>> aliasCache;
    std::map<RowId, bool> coherentEdits;
};

void checkCoreViewSubject(std::string_view subject);
void checkRatingPolicy(const ActiveRatingPolicy &policy);
void installViewIndexes(const Database &db);
void indexIdentifierLink(const Database &db, RowId key, std::string_view literal);
void indexIdentifierEvidence(const Database &db, RowId evidence, const musicdata::Value &body);
void indexArtworkEvidence(const Database &db, RowId evidence, RowId artworkRid, const musicdata::Value &body);

}

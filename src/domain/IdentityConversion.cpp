#include "domain/IdentityConversion.h"

#include "domain/CoreGraph.h"
#include "domain/CoreSchema.h"
#include "domain/CoreSql.h"
#include "domain/DomainCommands.h"
#include "extensions/CatalogueObservation.h"
#include "musicdata/CodecError.h"
#include "musicdata/ReaderRules.h"
#include "musicdata/TransformRecords.h"
#include "musicdata/TypeId.h"

#include <QDateTime>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdio>
#include <limits>
#include <map>
#include <memory>
#include <set>
#include <sstream>
#include <tuple>
#include <utility>

namespace muzaiten::domain {

bool ExtensionConversionManifest::declaresService(std::string_view service) const
{
    return std::ranges::find(services, service) != services.end();
}

std::optional<ExtensionConversionServiceItem>
ExtensionConversionManifest::serviceItemFor(std::string_view subjectKind) const
{
    for (const auto &entry : serviceItems) {
        if (entry.subjectKind == subjectKind) return entry;
    }
    return std::nullopt;
}

std::optional<ExtensionConversionServiceItem> ExtensionConversionManifest::playableServiceItem() const
{
    const auto rec = serviceItemFor("recording");
    const auto trk = serviceItemFor("track");
    if (rec && trk) {
        if (rec->playable.value_or(false)) return rec;
        if (trk->playable.value_or(false)) return trk;
        return std::nullopt;
    }
    if (rec && rec->playable.value_or(true)) return rec;
    if (trk && trk->playable.value_or(true)) return trk;
    return std::nullopt;
}

bool isValidConversionDigest(std::string_view digest)
{
    if (digest.size() != 64) return false;
    for (const char ch : digest) {
        const bool ok = (ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f');
        if (!ok) return false;
    }
    return true;
}

namespace {

using namespace detail;
using namespace musicdata;

constexpr std::size_t kChunkMaxRecords = 4096;
constexpr std::size_t kChunkMaxBytes = 16 * 1024 * 1024;
constexpr std::string_view kMintListingPrefix = "$mint:listing:";
constexpr std::string_view kOlakPrefix = "OLAK5uy_";
constexpr std::string_view kNameHashPrefix = "name-";
constexpr std::string_view kMediaAccount = "media";
constexpr std::string_view kExtensionOwnerAccount = ExtensionCatalogue::extensionOwnerAccountTokenUtf8;

void checkCancelled(const std::function<bool()> &cancelled)
{
    if (cancelled && cancelled()) fail(CoreErrorCode::Cancelled, "Identity conversion cancelled");
}

GraphBudget unlimitedBudget(const std::function<bool()> &cancelled)
{
    return GraphBudget(cancelled, std::numeric_limits<std::size_t>::max(), std::numeric_limits<std::size_t>::max());
}

Value signedInteger(std::int64_t n)
{
    return n >= 0 ? Value{static_cast<std::uint64_t>(n)} : Value{Negative{static_cast<std::uint64_t>(-(n + 1))}};
}

Value stringArray(const std::vector<std::string> &values)
{
    Value::Array arr;
    arr.reserve(values.size());
    for (const auto &v : values) arr.push_back(stringValue(v));
    return Value{std::move(arr)};
}

std::string hexDigest(const Digest &digest)
{
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out;
    out.reserve(digest.size() * 2);
    for (const std::uint8_t byte : digest) {
        out.push_back(kHex[byte >> 4]);
        out.push_back(kHex[byte & 0x0f]);
    }
    return out;
}

bool isFabricatedNameHashKey(std::string_view key)
{
    if (!key.starts_with(kNameHashPrefix)) return false;
    const auto rest = key.substr(kNameHashPrefix.size());
    if (rest.size() < 16 || rest.size() > 64) return false;
    return std::ranges::all_of(rest, [](char ch) {
        return (ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f');
    });
}

bool isPlayableSubjectKind(RowId subjectKind)
{
    // ExtensionCatalogue::SubjectKind: Track = 0, Recording = 1.
    return subjectKind == 0 || subjectKind == 1;
}

bool isNonPlayableSubjectKind(RowId subjectKind)
{
    // Release = 2, ReleaseGroup = 3, Artist = 4, Work = 5, Playlist = 6, Genre = 7, Link = 8.
    return subjectKind >= 2 && subjectKind <= 8;
}

bool isMintSymbol(std::string_view id)
{
    return id.starts_with(kMintListingPrefix);
}

std::string mintListingSymbol(std::string_view service, std::string_view key)
{
    std::string sym;
    sym.reserve(kMintListingPrefix.size() + service.size() + 1 + key.size());
    sym.append(kMintListingPrefix);
    sym.append(service);
    sym.push_back(':');
    sym.append(key);
    return sym;
}

struct ObsCoordRow {
    int scope = 1;
    std::string extension;
    std::string account;
    std::string service;
    std::string item;
    std::string opaqueKey;
    std::string recordKind;
    std::string publicId;

    auto coordTuple() const
    {
        return std::tie(scope, extension, account, service, item, opaqueKey, recordKind);
    }
    bool operator<(const ObsCoordRow &other) const
    {
        return std::tie(scope, extension, account, service, item, opaqueKey, recordKind, publicId)
            < std::tie(other.scope, other.extension, other.account, other.service, other.item,
                       other.opaqueKey, other.recordKind, other.publicId);
    }
};

struct V29Row {
    std::string extension;
    std::string account;
    std::string service;
    std::string item;
    std::string opaqueKey;
    RowId subjectKind = -1;
    std::string recordKind;
    std::string publicId;

    auto groupKey() const
    {
        return std::tie(extension, account, service, item, opaqueKey, recordKind);
    }
    bool operator<(const V29Row &other) const
    {
        return std::tie(extension, account, service, item, opaqueKey, recordKind, subjectKind, publicId)
            < std::tie(other.extension, other.account, other.service, other.item, other.opaqueKey,
                       other.recordKind, other.subjectKind, other.publicId);
    }
};

struct V29GroupKey {
    std::string extension;
    std::string account;
    std::string service;
    std::string item;
    std::string opaqueKey;
    std::string recordKind;

    auto operator<=>(const V29GroupKey &) const = default;
};

struct LogicalAccountRow {
    V29GroupKey key;
    std::string publicId;
    bool inActiveScope1 = false;
    std::vector<std::pair<RowId, std::string>> v29Rows; // sorted unique (subject_kind, public_id) pairs in ops_observation_identity_v29
};

struct PlannedMintListing {
    std::string symbol;
    std::string service;
    std::string key;

    auto operator<=>(const PlannedMintListing &) const = default;
};

struct PlannedLink {
    std::string from; // real ID or mint symbol; for same-as sorted canonically at apply
    std::string relation;
    std::string to;   // real ID, mint symbol, or literal identifier
    std::string state;
    std::string rule;
    std::vector<std::string> supersedes;
    std::string privateDerived; // empty unless sensitivity="private-derived"

    auto operator<=>(const PlannedLink &) const = default;
};

struct PlannedChromaprint {
    std::string targetListing; // real ID or mint symbol
    std::uint32_t algorithm = 2;
    std::uint64_t durationMs = 0;
    Bytes fingerprint;

    auto operator<=>(const PlannedChromaprint &) const = default;
};

struct PlannedCoordUpsert {
    int scope = 0;
    std::string extension;
    std::string account;
    std::string service;
    std::string item;
    std::string opaqueKey;
    std::string recordKind;
    std::string targetId; // real ID or mint symbol
    std::string previousId; // non-empty when replacing a different pre-existing active coordinate

    auto operator<=>(const PlannedCoordUpsert &) const = default;
};

struct ConversionPlan {
    ExtensionConversionReport report;
    std::vector<PlannedMintListing> mintListings;
    std::vector<PlannedLink> links;
    std::vector<PlannedChromaprint> chromaprints;
    std::vector<PlannedCoordUpsert> coordUpserts;
    std::vector<CoordMappingEntry> coordDeletes;
    std::vector<V29MappingEntry> v29Retirements;
};

struct ChromaprintTuple {
    std::uint32_t algorithm = 0;
    std::uint64_t durationMs = 0;
    Bytes fingerprint;

    auto operator<=>(const ChromaprintTuple &) const = default;
};

struct HeldListingInfo {
    std::string id;
    RowId rid = 0;
    std::string service;
    std::string key;
    std::string scope;
    std::string instance;
};

struct StoreState {
    CoreInstallation meta;
    int schemaVersion = 0;
    std::map<std::string, std::string, std::less<>> entityKindById;
    std::map<std::string, RowId, std::less<>> entityRidById;
    std::map<std::tuple<std::string, std::string, std::string, std::string>, std::string> scope0ByKey;
    std::vector<ObsCoordRow> scope1Rows;
    std::vector<V29Row> v29Rows;
    std::set<std::string> obsOwnedListingIds;
    std::map<std::string, HeldListingInfo, std::less<>> heldListings;
    std::map<std::pair<std::string, std::string>, std::vector<std::string>> publicListingsByServiceKey;
    std::map<std::tuple<std::string, std::string, std::string>, std::vector<std::string>> publicListingsByVerifiedId;
    std::map<std::tuple<std::string, std::string, std::string, std::string>, std::set<std::string>> publicMetaSubjects;
    std::map<std::tuple<std::string, std::string, std::string, std::string>, std::set<std::string>> publicIdLinkSubjects;
    std::map<std::string, std::vector<std::string>, std::less<>> listingOfRecordings; // listingId -> sorted unique recording IDs
    std::set<std::string> listenedRecordings;
    std::set<std::string> playlistBoundListings;
    std::map<std::string, std::vector<ChromaprintTuple>, std::less<>> chromaprintsByListing;
    std::map<std::string, std::set<std::string>, std::less<>> annotationKindsBySubject; // subjectId -> personal annotation kinds
    struct StandingNegativeSameAs {
        std::string from;
        std::string to;
        std::string reason;
    };
    std::vector<StandingNegativeSameAs> negativeSameAsEdges;
    std::set<std::string, std::less<>> existingPrivateDerivedIds;
    std::map<std::string, AliasGroup, std::less<>> sameAsCache;
    std::vector<std::string> appliedSentinels;
    std::uint64_t privateMetadataCount = 0;
    std::uint64_t flaggedPrivateImageCount = 0;
    std::uint64_t queueUrisChecked = 0;
};

const AliasGroup &cachedSameAs(const Database &db, StoreState &state, std::string_view id,
    const std::function<bool()> &cancelled)
{
    if (const auto it = state.sameAsCache.find(id); it != state.sameAsCache.end())
        return it->second;
    auto budget = unlimitedBudget(cancelled);
    auto group = readCanonical(db, AliasRelation::SameAs, id, GraphTrust{}, budget);
    auto [it, _] = state.sameAsCache.emplace(std::string(id), std::move(group));
    return it->second;
}

bool areUnified(const Database &db, StoreState &state, std::string_view a, std::string_view b,
    const std::function<bool()> &cancelled)
{
    if (a == b) return true;
    if (isMintSymbol(a) || isMintSymbol(b)) return false;
    const auto &group = cachedSameAs(db, state, a, cancelled);
    return group.inert.empty() && std::ranges::binary_search(group.members, b);
}

enum class EdgeCheck { Clear, AlreadyAccepted, Blocked };

struct SameAsCheckResult {
    EdgeCheck status = EdgeCheck::Clear;
    std::vector<std::string> candidateSupersedes;
    std::string detail;
};

SameAsCheckResult checkSameAsPair(const Database &db, StoreState &state, std::string_view a, std::string_view b,
    const std::function<bool()> &cancelled)
{
    if (a == b) return {EdgeCheck::AlreadyAccepted, {}, {}};
    if (isMintSymbol(a) || isMintSymbol(b)) return {EdgeCheck::Clear, {}, {}};
    if (prefix(a) != prefix(b)) {
        return {EdgeCheck::Blocked, {}, "Incompatible entity kinds for same-as"};
    }
    const auto &groupA = cachedSameAs(db, state, a, cancelled);
    const auto &groupB = cachedSameAs(db, state, b, cancelled);
    if (!groupA.inert.empty() || !groupB.inert.empty()) {
        return {EdgeCheck::Blocked, {}, "Standing inert or contradicted same-as alias component"};
    }
    if (std::ranges::binary_search(groupA.members, b)) {
        return {EdgeCheck::AlreadyAccepted, {}, {}};
    }
    auto budget = unlimitedBudget(cancelled);
    // Check every pair across both components for any standing negative or conflicted same-as head.
    for (const auto &u : groupA.members) {
        for (const auto &v : groupB.members) {
            checkCancelled(cancelled);
            const std::string_view lo = u < v ? std::string_view(u) : std::string_view(v);
            const std::string_view hi = u < v ? std::string_view(v) : std::string_view(u);
            const auto keyRow = exactLinkKey(db, {std::string(lo), "same-as", EntityTarget{std::string(hi)}});
            if (!keyRow) continue;
            const auto heads = storedHeads(db, {RecordKind::Link, *keyRow}, budget);
            if (heads.size() > 1) {
                return {EdgeCheck::Blocked, {}, "Conflicting standing same-as heads between components"};
            }
            for (const auto &head : heads) {
                if (head.state == "rejected" || head.state == "retracted" || head.state == "disputed") {
                    return {EdgeCheck::Blocked, {}, "Standing " + head.state + " same-as head"};
                }
            }
        }
    }
    const std::string_view lo = a < b ? a : b;
    const std::string_view hi = a < b ? b : a;
    SameAsCheckResult result{EdgeCheck::Clear, {}, {}};
    if (const auto keyRow = exactLinkKey(db, {std::string(lo), "same-as", EntityTarget{std::string(hi)}})) {
        const auto heads = storedHeads(db, {RecordKind::Link, *keyRow}, budget);
        for (const auto &head : heads) {
            if (head.state == "accepted") {
                result.status = EdgeCheck::AlreadyAccepted;
                return result;
            }
            if (head.state == "candidate") result.candidateSupersedes.push_back(head.id);
        }
        std::ranges::sort(result.candidateSupersedes);
    }
    return result;
}

EdgeCheck checkListingOfLink(const Database &db, std::string_view listingId, std::string_view recordingId,
    std::vector<std::string> &candidateSupersedes, const std::function<bool()> &cancelled)
{
    candidateSupersedes.clear();
    if (isMintSymbol(listingId)) return EdgeCheck::Clear;
    const auto keyRow = exactLinkKey(db, {std::string(listingId), "listing-of", EntityTarget{std::string(recordingId)}});
    if (!keyRow) return EdgeCheck::Clear;
    auto budget = unlimitedBudget(cancelled);
    const auto heads = storedHeads(db, {RecordKind::Link, *keyRow}, budget);
    if (heads.size() > 1) return EdgeCheck::Blocked;
    for (const auto &head : heads) {
        if (head.state == "accepted") return EdgeCheck::AlreadyAccepted;
        if (head.state == "rejected" || head.state == "retracted" || head.state == "disputed")
            return EdgeCheck::Blocked;
        if (head.state == "candidate") candidateSupersedes.push_back(head.id);
    }
    std::ranges::sort(candidateSupersedes);
    return EdgeCheck::Clear;
}

bool hasAnyIdentifiedByHead(const Database &db, std::string_view entityId, std::string_view term,
    const std::function<bool()> &cancelled)
{
    if (isMintSymbol(entityId)) return false;
    const auto keyRow = exactLinkKey(db, {std::string(entityId), "identified-by", LiteralTarget{std::string(term)}});
    if (!keyRow) return false;
    auto budget = unlimitedBudget(cancelled);
    return !storedHeads(db, {RecordKind::Link, *keyRow}, budget).empty();
}

std::set<std::string> personalSignalsForComponent(const Database &db, StoreState &state, std::string_view id,
    const std::function<bool()> &cancelled)
{
    std::set<std::string> personalSignals;
    const auto &group = cachedSameAs(db, state, id, cancelled);
    for (const auto &member : group.members) {
        if (const auto it = state.annotationKindsBySubject.find(member); it != state.annotationKindsBySubject.end()) {
            personalSignals.insert(it->second.begin(), it->second.end());
        }
        if (state.listenedRecordings.contains(member)) {
            personalSignals.insert("history_listen");
        }
    }
    return personalSignals;
}

void loadPairedHistoryListens(const std::filesystem::path &coreFilePath, const CoreInstallation &core,
    std::set<std::string> &out, const std::function<bool()> &cancelled)
{
    // Listen evidence influences the survivor of a collision. Both the
    // preview and the writer must read the same installation's History.
    const auto historyPath = coreFilePath.parent_path() / "history.sqlite";
    if (coreFilePath.empty() || !privateFileExists(historyPath)
        || privateFileExists(historyPath.native() + "-journal"))
        fail(CoreErrorCode::RecoveryRequired, "A readable paired History is required for conversion");
    for (const auto *suffix : {"-wal", "-shm"})
        (void)privateFileExists(historyPath.native() + suffix);
    Database history(historyPath, false, true, CacheProfile::TransientReader);
    history.exec("BEGIN");
    Query pair(history, R"(SELECT 1 FROM history_meta WHERE singleton=1 AND local_generation=?1
        AND listener_id=?2 AND core_writer_origin=?3 AND writer_origin<>core_writer_origin)",
        core.localGeneration, core.listener, core.writerOrigin);
    if (!pair.next()) fail(CoreErrorCode::UnknownSchema, "History belongs to a different installation");
    Query direct(history, "SELECT DISTINCT recording_id FROM history_listen WHERE recording_id IS NOT NULL AND recording_id<>''");
    while (direct.next()) {
        checkCancelled(cancelled);
        out.emplace(direct.text(0));
    }
    Query linked(history, R"(SELECT DISTINCT k.third FROM history_assertion_key k
        JOIN history_head h USING(k) JOIN history_revision v ON v.rid=h.rid
        WHERE k.kind='link' AND k.second='listen-of' AND v.state='accepted'
          AND k.third IS NOT NULL AND k.third<>'')");
    while (linked.next()) {
        checkCancelled(cancelled);
        out.emplace(linked.text(0));
    }
    history.exec("ROLLBACK");
}

StoreState loadStoreState(const Database &db, const std::filesystem::path &coreFilePath,
    const std::function<bool()> &cancelled)
{
    StoreState state;
    const auto version = pragma(db, "PRAGMA user_version");
    if (version < observationRetirementSchemaVersion) {
        fail(CoreErrorCode::MigrationRequired,
            "Extension observation conversion requires Core schema v"
            + std::to_string(observationRetirementSchemaVersion) + " (found v" + std::to_string(version) + ")");
    }
    if (version > observationRetirementSchemaVersion) {
        fail(CoreErrorCode::UnknownSchema,
            "Unsupported Core schema v" + std::to_string(version) + " for extension observation conversion");
    }
    state.schemaVersion = static_cast<int>(version);
    state.meta = readInstallation(db);

    {
        Query sentinels(db, R"(SELECT sentinel_id FROM ops_observation_identity_conversion
            ORDER BY sentinel_id ASC)");
        while (sentinels.next()) {
            checkCancelled(cancelled);
            state.appliedSentinels.emplace_back(sentinels.text(0));
        }
    }

    {
        Query entities(db, R"(SELECT i.public_id, e.kind, e.rid FROM entity e
            JOIN identity i ON i.rid=e.rid ORDER BY i.public_id ASC)");
        while (entities.next()) {
            checkCancelled(cancelled);
            std::string id(entities.text(0));
            state.entityKindById.emplace(id, std::string(entities.text(1)));
            state.entityRidById.emplace(std::move(id), entities.integer(2));
        }
    }

    {
        Query obs(db, R"(SELECT scope,extension,account,service,item,opaque_key,record_kind,public_id
            FROM ops_observation_identity
            ORDER BY scope ASC, extension ASC, account ASC, service ASC, item ASC, opaque_key ASC, record_kind ASC)");
        while (obs.next()) {
            checkCancelled(cancelled);
            ObsCoordRow row{
                static_cast<int>(obs.integer(0)),
                std::string(obs.text(1)),
                std::string(obs.text(2)),
                std::string(obs.text(3)),
                std::string(obs.text(4)),
                std::string(obs.text(5)),
                std::string(obs.text(6)),
                std::string(obs.text(7)),
            };
            if (row.scope == 0) {
                state.scope0ByKey.emplace(
                    std::tuple{row.service, row.item, row.opaqueKey, row.recordKind},
                    row.publicId);
            } else {
                if (row.recordKind == "listing") state.obsOwnedListingIds.insert(row.publicId);
                state.scope1Rows.push_back(std::move(row));
            }
        }
    }

    {
        Query ownedV29(db, "SELECT DISTINCT public_id FROM ops_observation_identity_v29 WHERE record_kind='listing'");
        while (ownedV29.next()) {
            checkCancelled(cancelled);
            state.obsOwnedListingIds.emplace(ownedV29.text(0));
        }
        Query v29(db, R"(SELECT v.extension,v.account,v.service,v.item,v.opaque_key,v.subject_kind,v.record_kind,v.public_id
            FROM ops_observation_identity_v29 v
            WHERE NOT EXISTS (
                SELECT 1 FROM ops_observation_identity_v29_retired r
                WHERE r.extension=v.extension AND r.account=v.account
                  AND r.service=v.service AND r.item=v.item
                  AND r.opaque_key=v.opaque_key AND r.subject_kind=v.subject_kind
                  AND r.record_kind=v.record_kind
            )
            ORDER BY v.extension ASC, v.account ASC, v.service ASC, v.item ASC, v.opaque_key ASC, v.record_kind ASC, v.subject_kind ASC)");
        while (v29.next()) {
            checkCancelled(cancelled);
            state.v29Rows.push_back(V29Row{
                std::string(v29.text(0)),
                std::string(v29.text(1)),
                std::string(v29.text(2)),
                std::string(v29.text(3)),
                std::string(v29.text(4)),
                v29.integer(5),
                std::string(v29.text(6)),
                std::string(v29.text(7)),
            });
        }
    }

    // Load all held listings and index public listings.
    {
        Query listings(db, R"(SELECT i.public_id, e.rid, r.body
            FROM entity e JOIN identity i ON i.rid=e.rid JOIN record r ON r.rid=e.rid
            WHERE e.kind='listing' ORDER BY i.public_id ASC)");
        while (listings.next()) {
            checkCancelled(cancelled);
            try {
                const auto body = decodeRecord(listings.bytes(2), CatalogueBatch::maxRecordBytes);
                HeldListingInfo info{
                    std::string(listings.text(0)),
                    listings.integer(1),
                    std::string(textMember(body, "service")),
                    std::string(textMember(body, "key")),
                    std::string(textMember(body, "scope")),
                    std::string(textMember(body, "instance")),
                };
                if (info.scope == "public" && !info.service.empty() && !info.key.empty()) {
                    state.publicListingsByServiceKey[{info.service, info.key}].push_back(info.id);
                }
                state.heldListings.emplace(info.id, std::move(info));
            } catch (const CodecError &) {
            }
        }
    }

    // Accepted listing-of links (direct recording or track -> plays-recording).
    {
        Query links(db, R"(SELECT f.public_id, t.public_id, k.to_rid
            FROM link_key k
            JOIN identity f ON f.rid=k.from_rid
            JOIN entity fe ON fe.rid=k.from_rid AND fe.kind='listing'
            JOIN identity t ON t.rid=k.to_rid
            WHERE k.relation='listing-of' AND k.state=3 AND k.to_rid IS NOT NULL
            ORDER BY f.public_id ASC, t.public_id ASC)");
        while (links.next()) {
            checkCancelled(cancelled);
            const std::string listingId(links.text(0));
            const std::string targetId(links.text(1));
            const auto kind = prefix(targetId);
            auto &recs = state.listingOfRecordings[listingId];
            if (kind == "recording") {
                recs.push_back(targetId);
            } else if (kind == "track") {
                Query plays(db, R"(SELECT r.public_id FROM link_key k JOIN identity r ON r.rid=k.to_rid
                    WHERE k.from_rid=?1 AND k.relation='plays-recording' AND k.state=3 AND k.to_rid IS NOT NULL
                    ORDER BY r.public_id ASC)", links.integer(2));
                while (plays.next()) {
                    checkCancelled(cancelled);
                    recs.emplace_back(plays.text(0));
                }
            }
        }
        for (auto &[_, recs] : state.listingOfRecordings) {
            std::ranges::sort(recs);
            recs.erase(std::ranges::unique(recs).begin(), recs.end());
        }
    }

    // Accepted identified-by links for public proof (listings + non-listing entities).
    {
        Query idLinks(db, R"(SELECT i.public_id, e.kind, k.to_term
            FROM link_key k
            JOIN identity i ON i.rid=k.from_rid
            JOIN entity e ON e.rid=k.from_rid
            WHERE k.relation='identified-by' AND k.state=3
            ORDER BY i.public_id ASC, k.to_term ASC)");
        while (idLinks.next()) {
            checkCancelled(cancelled);
            const std::string id(idLinks.text(0));
            const std::string kind(idLinks.text(1));
            std::string_view keyPart;
            const auto profile = matchRegisteredServiceIdentifier(idLinks.text(2), &keyPart);
            if (!profile || keyPart.empty()) continue;
            if (kind == "listing") {
                if (profile->subject == "listing") {
                    const auto it = state.heldListings.find(id);
                    if (it != state.heldListings.end() && it->second.scope == "public") {
                        state.publicListingsByVerifiedId[{
                            std::string(profile->service), std::string(profile->item), std::string(keyPart)
                        }].push_back(id);
                    }
                }
            } else if (profile->subject == kind) {
                state.publicIdLinkSubjects[{
                    std::string(profile->service), std::string(profile->item), std::string(keyPart), kind
                }].insert(id);
            }
        }
        for (auto &[_, ids] : state.publicListingsByVerifiedId) {
            std::ranges::sort(ids);
            ids.erase(std::ranges::unique(ids).begin(), ids.end());
        }
    }

    // Load every standing negative (rejected/retracted/disputed) or multi-head conflicted same-as edge.
    {
        Query negLinks(db, R"(SELECT f.public_id, t.public_id,
                COUNT(h.rid) AS head_count,
                MAX(CASE WHEN l.state='rejected' THEN 1 ELSE 0 END) AS has_rejected,
                MAX(CASE WHEN l.state='retracted' THEN 1 ELSE 0 END) AS has_retracted,
                MAX(CASE WHEN l.state='disputed' THEN 1 ELSE 0 END) AS has_disputed
            FROM link_key k
            JOIN link_head h ON h.k=k.k
            JOIN link l ON l.rid=h.rid
            JOIN identity f ON f.rid=k.from_rid
            JOIN identity t ON t.rid=k.to_rid
            WHERE k.relation='same-as' AND k.to_rid IS NOT NULL
            GROUP BY k.k
            HAVING COUNT(h.rid) > 1
                OR MAX(CASE WHEN l.state IN ('rejected','retracted','disputed') THEN 1 ELSE 0 END) > 0
            ORDER BY f.public_id ASC, t.public_id ASC)");
        while (negLinks.next()) {
            checkCancelled(cancelled);
            std::string from(negLinks.text(0));
            std::string to(negLinks.text(1));
            std::string reason;
            if (negLinks.integer(2) > 1) reason = "Conflicting standing same-as heads";
            else if (negLinks.integer(3) > 0) reason = "Standing rejected same-as head";
            else if (negLinks.integer(4) > 0) reason = "Standing retracted same-as head";
            else reason = "Standing disputed same-as head";
            state.negativeSameAsEdges.push_back({std::move(from), std::move(to), std::move(reason)});
        }
    }

    // Track pre-existing private_derived entities so transitive listing components never lose every canonical member.
    {
        Query privDerived(db, R"(SELECT DISTINCT i.public_id FROM link l
            JOIN identity i ON i.rid=l.private_rid
            WHERE l.private_derived=1 AND l.private_rid IS NOT NULL)");
        while (privDerived.next()) {
            checkCancelled(cancelled);
            state.existingPrivateDerivedIds.emplace(privDerived.text(0));
        }
    }

    // Public catalogue-metadata/1 evidence for non-listing public proof, plus legacy private-metadata/1,
    // private-image/1, and chromaprint/1 inventory.
    {
        Query ev(db, R"(SELECT i.public_id, e.kind, ev.kind, r.body
            FROM evidence ev
            JOIN identity i ON i.rid=ev.subject_rid
            LEFT JOIN entity e ON e.rid=ev.subject_rid
            JOIN record r ON r.rid=ev.rid
            WHERE ev.kind IN ('catalogue-metadata/1','private-metadata/1','private-image/1','chromaprint/1')
            ORDER BY ev.rid ASC)");
        while (ev.next()) {
            checkCancelled(cancelled);
            const std::string subjectId(ev.text(0));
            const std::string subjectKind = ev.null(1) ? std::string{} : std::string(ev.text(1));
            const std::string_view evKind = ev.text(2);
            if (evKind == "private-metadata/1") {
                ++state.privateMetadataCount;
                continue;
            }
            try {
                const auto body = decodeRecord(ev.bytes(3), CatalogueBatch::maxRecordBytes);
                const auto *val = member(body, "value");
                if (!val) continue;
                if (evKind == "catalogue-metadata/1") {
                    if (subjectKind.empty()) continue;
                    const auto *attr = member(body, "attribution");
                    if (textMember(body, "class") == "private" || text(member(attr, "scope")) != "public")
                        continue;
                    const auto svc = textMember(*val, "service");
                    const auto item = textMember(*val, "item");
                    const auto key = textMember(*val, "key");
                    const auto profile = registeredServiceItem(svc, item);
                    if (profile && profile->subject == subjectKind
                        && !svc.empty() && !item.empty() && !key.empty()
                        && matchesRegisteredServiceKey(svc, item, key)) {
                        state.publicMetaSubjects[{
                            std::string(svc), std::string(item), std::string(key), subjectKind
                        }].insert(subjectId);
                    }
                } else if (evKind == "private-image/1") {
                    const bool isRgba = textMember(*val, "format") == "rgba";
                    bool unregisteredService = false;
                    if (const auto *account = member(member(*val, "source"), "account")) {
                        const auto svc = textMember(*account, "service");
                        if (!svc.empty() && !isRegisteredService(svc)) unregisteredService = true;
                    }
                    if (isRgba || unregisteredService) ++state.flaggedPrivateImageCount;
                } else if (evKind == "chromaprint/1" && subjectKind == "listing") {
                    const auto *alg = get<std::uint64_t>(member(val, "algorithm"));
                    const auto *dur = get<std::uint64_t>(member(val, "duration_ms"));
                    const auto *fp = get<Bytes>(member(val, "fingerprint"));
                    if (alg && dur && fp && *dur > 0 && fp->size() >= 4 && fp->size() % 4 == 0) {
                        state.chromaprintsByListing[subjectId].push_back(ChromaprintTuple{
                            static_cast<std::uint32_t>(*alg), *dur, *fp
                        });
                    }
                }
            } catch (const CodecError &) {
            }
        }
    }

    // Personal annotations on recordings/releases (matching ObservationLookup.cpp:23-49).
    {
        auto budget = unlimitedBudget(cancelled);
        const auto listenerGroup = readCanonical(db, AliasRelation::SameListener, state.meta.listener, GraphTrust{}, budget);
        std::set<std::string, std::less<>> listeners(listenerGroup.members.begin(), listenerGroup.members.end());
        Query anns(db, R"(SELECT s.public_id, l.public_id, k.kind
            FROM annotation_key k
            JOIN identity s ON s.rid=k.subject_rid
            JOIN identity l ON l.rid=k.listener_rid
            WHERE EXISTS (SELECT 1 FROM annotation_head h WHERE h.k=k.k)
              AND k.kind IN ('rating/1','preference/1','org.muzaiten.never-radio/1',
                             'org.muzaiten.no-learn/1','org.muzaiten.content-pin/1')
            ORDER BY s.public_id ASC, k.kind ASC)");
        while (anns.next()) {
            checkCancelled(cancelled);
            if (!listeners.contains(anns.text(1))) continue;
            state.annotationKindsBySubject[std::string(anns.text(0))].emplace(anns.text(2));
        }
    }

    loadPairedHistoryListens(coreFilePath, state.meta, state.listenedRecordings, cancelled);

    // Track listings bound by active playlist occurrences and audit queue URIs.
    {
        Query bound(db, R"(SELECT DISTINCT b.public_id FROM occurrence o
            JOIN playlist p ON p.playlist_rid=o.playlist_rid AND p.retired=0
            JOIN identity b ON b.rid=o.bound_to_rid
            WHERE o.current=1 AND o.bound_to_rid IS NOT NULL)");
        while (bound.next()) {
            checkCancelled(cancelled);
            state.playlistBoundListings.emplace(bound.text(0));
        }
    }

    {
        Query queueHints(db, R"(SELECT h.body FROM ops_queue_doc q
            JOIN occurrence o ON o.playlist_rid=q.playlist_rid
            JOIN ops_queue_occurrence_hint h ON h.occurrence_rid=o.occurrence_rid
            WHERE q.retired=0 AND o.current=1
            ORDER BY o.occurrence_rid ASC)");
        while (queueHints.next()) {
            checkCancelled(cancelled);
            try {
                const auto hints = decodeRecord(queueHints.bytes(0), CatalogueBatch::maxRecordBytes);
                if (textMember(hints, "media_uri").starts_with("muzaiten-ext:"))
                    ++state.queueUrisChecked;
            } catch (const CodecError &) {
            }
        }
    }

    return state;
}

bool isSyntheticNonPlayableListing(const LogicalAccountRow &row,
    const std::set<std::tuple<std::string, std::string, std::string, std::string, std::string>> &nonPlayableSubjectCoords,
    const std::set<std::tuple<std::string, std::string, std::string, std::string, std::string>> &playableSubjectCoords,
    const ExtensionConversionManifest *manifest)
{
    if (row.key.recordKind != "listing") return false;
    bool hasPlayableV29 = false;
    bool hasNonPlayableV29 = false;
    for (const auto &[sk, _] : row.v29Rows) {
        if (isPlayableSubjectKind(sk)) hasPlayableV29 = true;
        else if (isNonPlayableSubjectKind(sk)) hasNonPlayableV29 = true;
    }
    if (hasNonPlayableV29 && !hasPlayableV29) return true;
    if (hasPlayableV29) return false;
    const auto coord = std::tuple{row.key.extension, row.key.account, row.key.service, row.key.item, row.key.opaqueKey};
    if (nonPlayableSubjectCoords.contains(coord) && !playableSubjectCoords.contains(coord))
        return true;
    if (manifest && manifest->hasServiceMap()) {
        const auto playable = manifest->playableServiceItem();
        if (playable && row.key.item == playable->item) return false;
        if (row.key.item == "recording" || row.key.item == "track") return false;
        for (const auto &si : manifest->serviceItems) {
            if (si.subjectKind != "recording" && si.subjectKind != "track" && si.item == row.key.item)
                return true;
        }
    }
    return false;
}

std::string computePlanDigest(const CoreInstallation &meta, int schemaVersion,
    const std::vector<ExtensionConversionManifest> &sortedManifests,
    const ConversionPlan &plan)
{
    auto doc = object();
    setMember(doc, "schema", stringValue(identityConversionSchema));
    setMember(doc, "local_generation", stringValue(meta.localGeneration));
    setMember(doc, "writer_origin", stringValue(meta.writerOrigin));
    setMember(doc, "schema_version", Value{static_cast<std::uint64_t>(schemaVersion)});
    setMember(doc, "frontier_before", Value{meta.frontier});

    {
        Value::Array arr;
        for (const auto &m : sortedManifests) {
            auto entry = object();
            setMember(entry, "id", stringValue(m.id));
            setMember(entry, "services", stringArray(m.services));
            Value::Array items;
            auto sortedItems = m.serviceItems;
            std::ranges::sort(sortedItems, [](const auto &a, const auto &b) {
                return std::tie(a.subjectKind, a.service, a.item) < std::tie(b.subjectKind, b.service, b.item);
            });
            for (const auto &si : sortedItems) {
                auto obj = object();
                setMember(obj, "subject_kind", stringValue(si.subjectKind));
                setMember(obj, "service", stringValue(si.service));
                setMember(obj, "item", stringValue(si.item));
                if (si.playable.has_value()) setMember(obj, "playable", Value{*si.playable});
                items.push_back(std::move(obj));
            }
            setMember(entry, "service_items", Value{std::move(items)});
            arr.push_back(std::move(entry));
        }
        setMember(doc, "manifests", Value{std::move(arr)});
    }
    {
        Value::Array arr;
        for (const auto &m : plan.mintListings) {
            auto entry = object();
            setMember(entry, "symbol", stringValue(m.symbol));
            setMember(entry, "service", stringValue(m.service));
            setMember(entry, "key", stringValue(m.key));
            arr.push_back(std::move(entry));
        }
        setMember(doc, "mint_listings", Value{std::move(arr)});
    }
    {
        Value::Array arr;
        for (const auto &l : plan.links) {
            auto entry = object();
            setMember(entry, "from", stringValue(l.from));
            setMember(entry, "relation", stringValue(l.relation));
            setMember(entry, "to", stringValue(l.to));
            setMember(entry, "state", stringValue(l.state));
            setMember(entry, "rule", stringValue(l.rule));
            if (!l.supersedes.empty()) setMember(entry, "supersedes", stringArray(l.supersedes));
            if (!l.privateDerived.empty()) setMember(entry, "private_derived", stringValue(l.privateDerived));
            arr.push_back(std::move(entry));
        }
        setMember(doc, "links", Value{std::move(arr)});
    }
    {
        Value::Array arr;
        for (const auto &c : plan.chromaprints) {
            auto entry = object();
            setMember(entry, "target", stringValue(c.targetListing));
            setMember(entry, "algorithm", Value{static_cast<std::uint64_t>(c.algorithm)});
            setMember(entry, "duration_ms", Value{c.durationMs});
            setMember(entry, "fingerprint", Value{c.fingerprint});
            arr.push_back(std::move(entry));
        }
        setMember(doc, "chromaprints", Value{std::move(arr)});
    }
    {
        Value::Array arr;
        for (const auto &u : plan.coordUpserts) {
            auto entry = object();
            setMember(entry, "scope", Value{static_cast<std::uint64_t>(u.scope)});
            setMember(entry, "extension", stringValue(u.extension));
            setMember(entry, "account", stringValue(u.account));
            setMember(entry, "service", stringValue(u.service));
            setMember(entry, "item", stringValue(u.item));
            setMember(entry, "opaque_key", stringValue(u.opaqueKey));
            setMember(entry, "record_kind", stringValue(u.recordKind));
            setMember(entry, "target_id", stringValue(u.targetId));
            if (!u.previousId.empty()) setMember(entry, "previous_id", stringValue(u.previousId));
            arr.push_back(std::move(entry));
        }
        setMember(doc, "coord_upserts", Value{std::move(arr)});
    }
    {
        Value::Array arr;
        for (const auto &d : plan.coordDeletes) {
            auto entry = object();
            setMember(entry, "scope", Value{static_cast<std::uint64_t>(d.scope)});
            setMember(entry, "extension", stringValue(d.extension));
            setMember(entry, "account", stringValue(d.account));
            setMember(entry, "service", stringValue(d.service));
            setMember(entry, "item", stringValue(d.item));
            setMember(entry, "opaque_key", stringValue(d.opaqueKey));
            setMember(entry, "record_kind", stringValue(d.recordKind));
            setMember(entry, "public_id", stringValue(d.publicId));
            arr.push_back(std::move(entry));
        }
        setMember(doc, "coord_deletes", Value{std::move(arr)});
    }
    {
        Value::Array arr;
        for (const auto &d : plan.v29Retirements) {
            auto entry = object();
            setMember(entry, "extension", stringValue(d.extension));
            setMember(entry, "account", stringValue(d.account));
            setMember(entry, "service", stringValue(d.service));
            setMember(entry, "item", stringValue(d.item));
            setMember(entry, "opaque_key", stringValue(d.opaqueKey));
            setMember(entry, "subject_kind", signedInteger(d.subjectKind));
            setMember(entry, "record_kind", stringValue(d.recordKind));
            setMember(entry, "public_id", stringValue(d.publicId));
            arr.push_back(std::move(entry));
        }
        setMember(doc, "v29_retirements", Value{std::move(arr)});
    }
    {
        Value::Array arr;
        for (const auto &pc : plan.report.pairConflicts) {
            auto entry = object();
            setMember(entry, "key", stringValue(pc.key));
            setMember(entry, "kept", stringValue(pc.kept));
            setMember(entry, "conflicting", stringArray(pc.conflicting));
            setMember(entry, "annotations", stringArray(pc.annotations));
            arr.push_back(std::move(entry));
        }
        setMember(doc, "pair_conflicts", Value{std::move(arr)});
    }
    {
        Value::Array arr;
        for (const auto &rc : plan.report.resolvedCollisions) {
            auto entry = object();
            setMember(entry, "extension", stringValue(rc.extension));
            setMember(entry, "account", stringValue(rc.account));
            setMember(entry, "service", stringValue(rc.service));
            setMember(entry, "item", stringValue(rc.item));
            setMember(entry, "opaque_key", stringValue(rc.opaqueKey));
            setMember(entry, "record_kind", stringValue(rc.recordKind));
            setMember(entry, "winner", stringValue(rc.winner));
            setMember(entry, "retired_ids", stringArray(rc.retiredIds));
            Value::Array assigns;
            for (const auto &sa : rc.sourceAssignments) {
                auto obj = object();
                if (sa.subjectKind.has_value()) setMember(obj, "subject_kind", signedInteger(*sa.subjectKind));
                setMember(obj, "public_id", stringValue(sa.publicId));
                assigns.push_back(std::move(obj));
            }
            setMember(entry, "source_assignments", Value{std::move(assigns)});
            arr.push_back(std::move(entry));
        }
        setMember(doc, "resolved_collisions", Value{std::move(arr)});
    }
    {
        Value::Array arr;
        for (const auto &qr : plan.report.quarantinedReleases) {
            auto entry = object();
            setMember(entry, "id", stringValue(qr.id));
            setMember(entry, "extension", stringValue(qr.extension));
            setMember(entry, "account", stringValue(qr.account));
            setMember(entry, "opaque_key", stringValue(qr.opaqueKey));
            setMember(entry, "reason", stringValue(qr.reason));
            arr.push_back(std::move(entry));
        }
        setMember(doc, "quarantined_releases", Value{std::move(arr)});
    }
    {
        Value::Array arr;
        for (const auto &ra : plan.report.retiredArtistLookups) {
            auto entry = object();
            setMember(entry, "extension", stringValue(ra.extension));
            setMember(entry, "account", stringValue(ra.account));
            setMember(entry, "service", stringValue(ra.service));
            setMember(entry, "item", stringValue(ra.item));
            setMember(entry, "opaque_key", stringValue(ra.opaqueKey));
            setMember(entry, "artist_id", stringValue(ra.artistId));
            setMember(entry, "reason", stringValue(ra.reason));
            arr.push_back(std::move(entry));
        }
        setMember(doc, "retired_artist_lookups", Value{std::move(arr)});
    }
    {
        Value::Array arr;
        for (const auto &ur : plan.report.unprovedRows) {
            auto entry = object();
            setMember(entry, "id", stringValue(ur.id));
            setMember(entry, "extension", stringValue(ur.extension));
            setMember(entry, "account", stringValue(ur.account));
            setMember(entry, "service", stringValue(ur.service));
            setMember(entry, "item", stringValue(ur.item));
            setMember(entry, "opaque_key", stringValue(ur.opaqueKey));
            setMember(entry, "record_kind", stringValue(ur.recordKind));
            setMember(entry, "reason", stringValue(ur.reason));
            arr.push_back(std::move(entry));
        }
        setMember(doc, "unproved_rows", Value{std::move(arr)});
    }
    {
        Value::Array arr;
        for (const auto &sk : plan.report.skipped) {
            auto entry = object();
            setMember(entry, "extension", stringValue(sk.extension));
            setMember(entry, "service", stringValue(sk.service));
            setMember(entry, "item", stringValue(sk.item));
            setMember(entry, "opaque_key", stringValue(sk.opaqueKey));
            setMember(entry, "record_kind", stringValue(sk.recordKind));
            setMember(entry, "reason", stringValue(sk.reason));
            arr.push_back(std::move(entry));
        }
        setMember(doc, "skipped", Value{std::move(arr)});
    }
    {
        Value::Array arr;
        for (const auto &an : plan.report.anomalies) {
            auto entry = object();
            setMember(entry, "code", stringValue(an.code));
            setMember(entry, "detail", stringValue(an.detail));
            setMember(entry, "ids", stringArray(an.ids));
            arr.push_back(std::move(entry));
        }
        setMember(doc, "anomalies", Value{std::move(arr)});
    }
    return hexDigest(valueDigest(doc));
}

ConversionPlan buildConversionPlan(const Database &db, const std::filesystem::path &coreFilePath,
    const std::vector<ExtensionConversionManifest> &inputManifests, bool liveInstanceDetected,
    const std::function<bool()> &cancelled)
{
    ConversionPlan plan;
    auto state = loadStoreState(db, coreFilePath, cancelled);

    // Canonicalize and index manifests.
    std::vector<ExtensionConversionManifest> sortedManifests;
    sortedManifests.reserve(inputManifests.size());
    std::map<std::string, std::size_t, std::less<>> manifestIndex;
    for (const auto &m : inputManifests) {
        if (m.id.empty()) continue;
        sortedManifests.push_back(m);
    }
    std::ranges::sort(sortedManifests, {}, &ExtensionConversionManifest::id);
    sortedManifests.erase(
        std::ranges::unique(sortedManifests, {}, &ExtensionConversionManifest::id).begin(),
        sortedManifests.end());

    std::set<std::string, std::less<>> knownExtensionIds;
    for (std::size_t i = 0; i < sortedManifests.size(); ++i) {
        manifestIndex.emplace(sortedManifests[i].id, i);
        knownExtensionIds.insert(sortedManifests[i].id);
        if (!sortedManifests[i].services.empty()) {
            plan.report.manifestsLoaded.push_back({sortedManifests[i].id, sortedManifests[i].services});
        }
    }
    const auto findManifest = [&](std::string_view extId) -> const ExtensionConversionManifest * {
        const auto it = manifestIndex.find(extId);
        return it == manifestIndex.end() ? nullptr : &sortedManifests[it->second];
    };

    plan.report.schema = std::string(identityConversionSchema);
    plan.report.mode = "dry-run";
    plan.report.corePath = coreFilePath.string();
    plan.report.schemaVersion = state.schemaVersion;
    plan.report.frontierBefore = state.meta.frontier;
    plan.report.frontierAfter = state.meta.frontier;
    plan.report.liveInstanceDetected = liveInstanceDetected;
    plan.report.appliedSentinels = state.appliedSentinels;
    plan.report.counts.legacyPrivateMetadataRetained = state.privateMetadataCount;
    plan.report.counts.legacyPrivateImagesFlagged = state.flaggedPrivateImageCount;
    plan.report.counts.queueUrisCheckedUnchanged = state.queueUrisChecked;

    const auto addAnomaly = [&](std::string code, std::string detailText, std::vector<std::string> ids) {
        std::ranges::sort(ids);
        ids.erase(std::ranges::unique(ids).begin(), ids.end());
        plan.report.anomalies.push_back({std::move(code), std::move(detailText), std::move(ids)});
    };
    const auto addSkipped = [&](std::string ext, std::string svc, std::string item, std::string key,
                                std::string kind, std::string reason, bool invalidKey) {
        if (invalidKey) ++plan.report.counts.skippedInvalidKey;
        else ++plan.report.counts.skippedUnmapped;
        plan.report.skipped.push_back({
            std::move(ext), std::move(svc), std::move(item), std::move(key), std::move(kind), std::move(reason)
        });
    };
    const auto addUnproved = [&](std::string id, std::string ext, std::string acct, std::string svc,
                                 std::string item, std::string key, std::string kind, std::string reason) {
        ++plan.report.counts.unprovedAccountRows;
        plan.report.unprovedRows.push_back({
            std::move(id), std::move(ext), std::move(acct), std::move(svc),
            std::move(item), std::move(key), std::move(kind), std::move(reason)
        });
    };

    // Index active scope=1 rows and v29 groups.
    std::map<V29GroupKey, ObsCoordRow> activeScope1Map;
    for (const auto &row : state.scope1Rows) {
        knownExtensionIds.insert(row.extension);
        activeScope1Map.emplace(
            V29GroupKey{row.extension, row.account, row.service, row.item, row.opaqueKey, row.recordKind}, row);
    }

    std::map<V29GroupKey, std::vector<V29Row>> v29Groups;
    for (const auto &row : state.v29Rows) {
        if (!row.extension.empty()) knownExtensionIds.insert(row.extension);
        v29Groups[V29GroupKey{row.extension, row.account, row.service, row.item, row.opaqueKey, row.recordKind}]
            .push_back(row);
    }

    // Helper: shared key space service for playable proof (only when distinct from primaryService,
    // declared in the manifest, registered, and defined as a listing key space in the registry).
    const auto allowedSharedPlayableProofService = [](std::string_view primarySvc,
                                                      std::string_view targetSvc,
                                                      std::string_view targetItem,
                                                      bool targetDeclared) -> std::optional<std::string> {
        if (!targetDeclared || primarySvc.empty() || targetSvc.empty() || targetSvc == primarySvc)
            return std::nullopt;
        if (!isRegisteredService(targetSvc)) return std::nullopt;
        const auto profile = registeredServiceItem(targetSvc, targetItem);
        if (!profile || profile->subject != "listing") return std::nullopt;
        return std::string(targetSvc);
    };
    const auto rowServiceMatchesPlayableTarget = [](std::string_view rowSvc,
                                                    std::string_view primarySvc,
                                                    const std::optional<std::string> &sharedSvc) -> bool {
        if (!isRegisteredService(rowSvc)) return true;
        return rowSvc == primarySvc || (sharedSvc && rowSvc == *sharedSvc);
    };
    const auto rowServiceMatchesNonListingTarget = [](std::string_view rowSvc,
                                                      std::string_view targetSvc) -> bool {
        if (!isRegisteredService(rowSvc)) return true;
        return rowSvc == targetSvc;
    };

    // Helper: check whether a playable key already has public proof held in the store
    // for the exact delivering coordinate or its registry-declared shared listing key space.
    struct PlayableProof {
        bool hasProof = false;
        std::optional<std::string> scope0Rec;
        std::optional<std::string> scope0Lst;
        std::vector<std::string> primaryPublicListings;
        std::vector<std::string> secondaryPublicListings;
    };
    const auto inspectPlayableProof = [&](std::string_view primarySvc,
                                          std::string_view targetSvc,
                                          std::string_view targetItem,
                                          bool targetDeclared,
                                          std::string_view key) -> PlayableProof {
        PlayableProof proof;
        if (!targetDeclared || !isRegisteredService(primarySvc) || !isRegisteredService(targetSvc))
            return proof;
        const auto sharedSvc = allowedSharedPlayableProofService(primarySvc, targetSvc, targetItem, targetDeclared);
        if (targetSvc != primarySvc && !sharedSvc) return proof;
        if (!matchesRegisteredServiceKey(targetSvc, targetItem, key)) return proof;

        if (const auto it = state.scope0ByKey.find({std::string(targetSvc), std::string(targetItem), std::string(key), "recording"});
            it != state.scope0ByKey.end()) {
            proof.scope0Rec = it->second;
        }
        if (const auto it = state.scope0ByKey.find({std::string(primarySvc), std::string(targetItem), std::string(key), "listing"});
            it != state.scope0ByKey.end()) {
            proof.scope0Lst = it->second;
        }
        std::set<std::string> primarySet;
        std::set<std::string> secondarySet;
        if (const auto it = state.publicListingsByServiceKey.find({std::string(primarySvc), std::string(key)});
            it != state.publicListingsByServiceKey.end()) {
            primarySet.insert(it->second.begin(), it->second.end());
        }
        if (sharedSvc) {
            if (const auto it = state.publicListingsByServiceKey.find({*sharedSvc, std::string(key)});
                it != state.publicListingsByServiceKey.end()) {
                secondarySet.insert(it->second.begin(), it->second.end());
            }
        }
        if (const auto it = state.publicListingsByVerifiedId.find({std::string(targetSvc), std::string(targetItem), std::string(key)});
            it != state.publicListingsByVerifiedId.end()) {
            for (const auto &lstId : it->second) {
                const auto lit = state.heldListings.find(lstId);
                if (lit == state.heldListings.end() || lit->second.scope != "public" || lit->second.key != key)
                    continue;
                if (lit->second.service == primarySvc) primarySet.insert(lstId);
                else if (sharedSvc && lit->second.service == *sharedSvc) secondarySet.insert(lstId);
            }
        }
        proof.primaryPublicListings.assign(primarySet.begin(), primarySet.end());
        proof.secondaryPublicListings.assign(secondarySet.begin(), secondarySet.end());
        proof.hasProof = proof.scope0Rec.has_value() || proof.scope0Lst.has_value()
            || !proof.primaryPublicListings.empty() || !proof.secondaryPublicListings.empty();
        return proof;
    };

    // Playable convergence groups keyed by (primaryService, targetSvc, targetItem, opaqueKey).
    struct PlayableGroupKey {
        std::string primaryService;
        std::string targetService;
        std::string targetItem;
        std::string key;
        auto operator<=>(const PlayableGroupKey &) const = default;
    };
    struct AccountRecordingSource {
        std::string publicId;
        std::string extension;
        std::string account;
        std::string service;
        std::string item;
        std::string recordKind;
        bool inActiveScope1 = false;
        std::string activeScope1Id;
        std::vector<std::pair<RowId, std::string>> v29Rows;
        bool fromCollision = false;
    };
    struct AccountListingSource {
        std::string publicId;
        std::string extension;
        std::string account;
        std::string service;
        std::string item;
        bool inActiveScope1 = false;
        std::string activeScope1Id;
        std::vector<std::pair<RowId, std::string>> v29Rows;
        bool isMahafAccount = false;
        bool fromCollision = false;
    };
    struct CollisionTracker {
        V29GroupKey key;
        std::vector<std::string> allIds;
        std::vector<CollisionSourceAssignment> sourceAssignments;
    };
    struct PlayableConvergenceGroup {
        std::vector<AccountRecordingSource> accountRecordings;
        std::vector<AccountListingSource> accountListings;
        std::vector<CollisionTracker> provedCollisions;
        std::vector<V29MappingEntry> deferredV29Retirements;
    };
    std::map<PlayableGroupKey, PlayableConvergenceGroup> playableGroups;

    // Non-listing convergence groups (release, artist, release_group, work).
    struct NonListingGroupKey {
        std::string targetService;
        std::string targetItem;
        std::string key;
        std::string recordKind;
        auto operator<=>(const NonListingGroupKey &) const = default;
    };
    struct NonListingAccountSource {
        LogicalAccountRow row;
        std::vector<LogicalAccountRow> pairedSyntheticListings;
    };
    std::map<NonListingGroupKey, std::vector<NonListingAccountSource>> nonListingGroups;

    // Step 1: Partition v29 groups vs active scope=1 rows; stage unproved v29 collision groups
    // so all proposed same-as joins participate in the global transitive-closure check.
    struct StagedUnprovedRecCollision {
        V29GroupKey gkey;
        std::vector<V29Row> rows;
        bool hasActive = false;
        std::string activePublicId;
        std::vector<CollisionSourceAssignment> sourceAssignments;
        std::vector<std::string> uniqueIds;
        bool keyValidForPublic = false;
        bool blocked = false;
    };
    struct StagedUnprovedLstCollision {
        V29GroupKey gkey;
        std::vector<V29Row> rows;
        std::vector<V29Row> nonPlayableRows;
        bool hasActive = false;
        std::string activePublicId;
        std::vector<CollisionSourceAssignment> sourceAssignments;
        std::vector<std::string> playableIds;
        std::string winner;
        bool keyValidForPublic = false;
        bool blocked = false;
    };
    std::vector<StagedUnprovedRecCollision> stagedUnprovedRecCols;
    std::vector<StagedUnprovedLstCollision> stagedUnprovedLstCols;

    std::vector<LogicalAccountRow> singleAccountRows;
    std::set<V29GroupKey> consumedActiveKeys;

    for (const auto &[gkey, rows] : v29Groups) {
        checkCancelled(cancelled);
        const auto activeIt = activeScope1Map.find(gkey);
        const bool hasActive = activeIt != activeScope1Map.end();

        if (gkey.extension.empty() || gkey.account.empty() || gkey.service.empty()
            || gkey.item.empty() || gkey.opaqueKey.empty() || gkey.recordKind.empty()) {
            std::vector<std::string> ids;
            for (const auto &r : rows) ids.push_back(r.publicId);
            addAnomaly("missing_owner_column", "Legacy v29 observation row has an empty key or owner column", std::move(ids));
            if (hasActive) consumedActiveKeys.insert(gkey);
            continue;
        }

        const bool mismatchActive = hasActive && rows.size() == 1 && activeIt->second.publicId != rows.front().publicId;
        const bool isCollision = rows.size() > 1 || mismatchActive;
        if (!isCollision) {
            LogicalAccountRow logical;
            logical.key = gkey;
            logical.publicId = rows.front().publicId;
            logical.inActiveScope1 = hasActive;
            logical.v29Rows.emplace_back(rows.front().subjectKind, rows.front().publicId);
            if (hasActive) consumedActiveKeys.insert(gkey);
            singleAccountRows.push_back(std::move(logical));
            continue;
        }

        if (hasActive) consumedActiveKeys.insert(gkey);

        // Validate every colliding public_id is held with matching entity kind.
        bool invalidEntity = false;
        std::vector<std::string> allIds;
        std::vector<CollisionSourceAssignment> sourceAssignments;
        for (const auto &r : rows) {
            allIds.push_back(r.publicId);
            sourceAssignments.push_back({r.subjectKind, r.publicId});
            const auto kit = state.entityKindById.find(r.publicId);
            if (kit == state.entityKindById.end() || kit->second != gkey.recordKind) invalidEntity = true;
        }
        if (mismatchActive) {
            allIds.push_back(activeIt->second.publicId);
            sourceAssignments.push_back({std::nullopt, activeIt->second.publicId});
            const auto kit = state.entityKindById.find(activeIt->second.publicId);
            if (kit == state.entityKindById.end() || kit->second != gkey.recordKind) invalidEntity = true;
        }
        std::ranges::sort(sourceAssignments);
        if (invalidEntity) {
            addAnomaly("incompatible_collision_entity_kind",
                "v29 collision group references a missing entity or mismatched entity kind", std::move(allIds));
            continue;
        }

        const auto *manifest = findManifest(gkey.extension);
        const auto playableItem = (manifest && manifest->hasServiceMap()) ? manifest->playableServiceItem() : std::nullopt;
        const bool targetDeclared = manifest && playableItem && manifest->declaresService(playableItem->service);
        const auto sharedSvc = (manifest && playableItem)
            ? allowedSharedPlayableProofService(manifest->primaryService(), playableItem->service, playableItem->item, targetDeclared)
            : std::nullopt;
        const bool keyValidForPublic = manifest && manifest->hasServiceMap() && playableItem && targetDeclared
            && isRegisteredService(manifest->primaryService())
            && isRegisteredService(playableItem->service)
            && (playableItem->service == manifest->primaryService() || sharedSvc.has_value())
            && rowServiceMatchesPlayableTarget(gkey.service, manifest->primaryService(), sharedSvc)
            && matchesRegisteredServiceKey(playableItem->service, playableItem->item, gkey.opaqueKey);
        const bool provedPublic = keyValidForPublic
            && inspectPlayableProof(manifest->primaryService(), playableItem->service, playableItem->item, true, gkey.opaqueKey).hasProof;

        if (gkey.recordKind == "recording") {
            const bool allPlayable = std::ranges::all_of(rows, [](const V29Row &r) {
                return isPlayableSubjectKind(r.subjectKind);
            });
            if (!allPlayable) {
                addAnomaly("incompatible_collision_subject_kind",
                    "v29 recording collision includes non-playable subject_kind", std::move(allIds));
                continue;
            }
            if (provedPublic) {
                auto &group = playableGroups[PlayableGroupKey{
                    std::string(manifest->primaryService()), playableItem->service, playableItem->item, gkey.opaqueKey
                }];
                for (const auto &r : rows) {
                    const bool matchesActive = hasActive && activeIt->second.publicId == r.publicId;
                    group.accountRecordings.push_back(AccountRecordingSource{
                        r.publicId, gkey.extension, gkey.account, gkey.service, gkey.item, gkey.recordKind,
                        matchesActive, matchesActive ? activeIt->second.publicId : std::string{},
                        {{r.subjectKind, r.publicId}}, true
                    });
                }
                if (mismatchActive) {
                    group.accountRecordings.push_back(AccountRecordingSource{
                        activeIt->second.publicId, gkey.extension, gkey.account, gkey.service, gkey.item, gkey.recordKind,
                        true, activeIt->second.publicId, {}, true
                    });
                }
                group.provedCollisions.push_back({gkey, allIds, std::move(sourceAssignments)});
                continue;
            }

            // Unproved or unregistered playable recording collision: stage for global same-as closure.
            std::vector<std::string> uniqueIds = allIds;
            std::ranges::sort(uniqueIds);
            uniqueIds.erase(std::ranges::unique(uniqueIds).begin(), uniqueIds.end());
            stagedUnprovedRecCols.push_back(StagedUnprovedRecCollision{
                gkey, rows, hasActive, hasActive ? activeIt->second.publicId : std::string{},
                std::move(sourceAssignments), std::move(uniqueIds), keyValidForPublic, false
            });
            continue;
        }

        if (gkey.recordKind == "listing") {
            std::vector<V29Row> playableRows;
            std::vector<V29Row> nonPlayableRows;
            bool unknownSubject = false;
            for (const auto &r : rows) {
                if (isPlayableSubjectKind(r.subjectKind)) playableRows.push_back(r);
                else if (isNonPlayableSubjectKind(r.subjectKind)) nonPlayableRows.push_back(r);
                else unknownSubject = true;
            }
            if (unknownSubject) {
                addAnomaly("incompatible_collision_subject_kind",
                    "v29 listing collision includes unknown subject_kind", std::move(allIds));
                continue;
            }
            if (playableRows.empty()) {
                // Only non-playable synthetic listings collided: retire them from v29 lookup while retaining rows.
                std::vector<std::string> retired;
                for (const auto &r : nonPlayableRows) {
                    retired.push_back(r.publicId);
                    plan.v29Retirements.push_back({gkey.extension, gkey.account, gkey.service, gkey.item, gkey.opaqueKey,
                        r.subjectKind, "listing", r.publicId});
                }
                if (hasActive) {
                    plan.coordDeletes.push_back({1, gkey.extension, gkey.account, gkey.service, gkey.item, gkey.opaqueKey,
                        "listing", activeIt->second.publicId});
                }
                std::ranges::sort(retired);
                ++plan.report.counts.collisionGroupsResolved;
                plan.report.resolvedCollisions.push_back({
                    gkey.extension, gkey.account, gkey.service, gkey.item, gkey.opaqueKey, "listing",
                    {}, std::move(retired), std::move(sourceAssignments)
                });
                continue;
            }
            if (provedPublic) {
                auto &group = playableGroups[PlayableGroupKey{
                    std::string(manifest->primaryService()), playableItem->service, playableItem->item, gkey.opaqueKey
                }];
                for (const auto &r : playableRows) {
                    const bool matchesActive = hasActive && activeIt->second.publicId == r.publicId;
                    group.accountListings.push_back(AccountListingSource{
                        r.publicId, gkey.extension, gkey.account, gkey.service, gkey.item,
                        matchesActive, matchesActive ? activeIt->second.publicId : std::string{},
                        {{r.subjectKind, r.publicId}}, false, true
                    });
                }
                if (mismatchActive) {
                    group.accountListings.push_back(AccountListingSource{
                        activeIt->second.publicId, gkey.extension, gkey.account, gkey.service, gkey.item,
                        true, activeIt->second.publicId, {}, false, true
                    });
                }
                // Defer retiring non-playable colliding synthetic rows until the group passes anomaly checks.
                for (const auto &r : nonPlayableRows) {
                    group.deferredV29Retirements.push_back({gkey.extension, gkey.account, gkey.service, gkey.item,
                        gkey.opaqueKey, r.subjectKind, "listing", r.publicId});
                }
                group.provedCollisions.push_back({gkey, allIds, std::move(sourceAssignments)});
                continue;
            }

            // Unproved/unregistered listing collision: pick deterministic winner and stage for global same-as closure.
            std::vector<std::string> playableIds;
            for (const auto &r : playableRows) playableIds.push_back(r.publicId);
            if (mismatchActive) playableIds.push_back(activeIt->second.publicId);
            std::ranges::sort(playableIds);
            playableIds.erase(std::ranges::unique(playableIds).begin(), playableIds.end());

            // Never mark an already-public listing as private_derived inside an unproved account collision.
            bool containsPublicListing = false;
            for (const auto &id : playableIds) {
                const auto lit = state.heldListings.find(id);
                if (lit == state.heldListings.end() || lit->second.scope == "public") {
                    containsPublicListing = true;
                    break;
                }
            }
            if (containsPublicListing) {
                addAnomaly("public_listing_in_unproved_collision",
                    "Unproved v29 listing collision references a public or unreadable listing", std::move(allIds));
                continue;
            }

            const auto lstScore = [&](const std::string &id) {
                const bool hasFp = state.chromaprintsByListing.contains(id) && !state.chromaprintsByListing[id].empty();
                const bool isBound = state.playlistBoundListings.contains(id);
                const bool hasRec = state.listingOfRecordings.contains(id) && !state.listingOfRecordings[id].empty();
                return std::tuple{hasFp, isBound, hasRec};
            };
            std::string winner = playableIds.front();
            for (const auto &id : playableIds) {
                const auto sCand = lstScore(id);
                const auto sWin = lstScore(winner);
                if (sCand > sWin || (sCand == sWin && id < winner)) winner = id;
            }
            stagedUnprovedLstCols.push_back(StagedUnprovedLstCollision{
                gkey, rows, std::move(nonPlayableRows), hasActive,
                hasActive ? activeIt->second.publicId : std::string{},
                std::move(sourceAssignments), std::move(playableIds), std::move(winner),
                keyValidForPublic, false
            });
            continue;
        }

        // Any other record_kind collision is incompatible.
        addAnomaly("incompatible_collision_kind",
            "v29 collision group on non-playable record_kind " + gkey.recordKind, std::move(allIds));
    }

    // Add remaining active scope=1 rows that had no v29 counterpart.
    for (const auto &[gkey, row] : activeScope1Map) {
        if (consumedActiveKeys.contains(gkey)) continue;
        LogicalAccountRow logical;
        logical.key = gkey;
        logical.publicId = row.publicId;
        logical.inActiveScope1 = true;
        singleAccountRows.push_back(std::move(logical));
    }

    // Build subject-coord index to detect non-playable synthetic listings paired with non-playable subjects.
    using SubjectCoord = std::tuple<std::string, std::string, std::string, std::string, std::string>;
    std::set<SubjectCoord> nonPlayableSubjectCoords;
    std::set<SubjectCoord> playableSubjectCoords;
    for (const auto &row : singleAccountRows) {
        const SubjectCoord sc{row.key.extension, row.key.account, row.key.service, row.key.item, row.key.opaqueKey};
        if (row.key.recordKind == "recording" || row.key.recordKind == "track") {
            playableSubjectCoords.insert(sc);
        } else if (row.key.recordKind != "listing") {
            nonPlayableSubjectCoords.insert(sc);
        }
    }

    // Separate paired non-playable synthetic listings so they follow their subject's disposition.
    std::map<SubjectCoord, std::vector<LogicalAccountRow>> syntheticListingsByCoord;
    std::vector<LogicalAccountRow> primaryAccountRows;
    for (auto &row : singleAccountRows) {
        const auto *manifest = findManifest(row.key.extension);
        if (isSyntheticNonPlayableListing(row, nonPlayableSubjectCoords, playableSubjectCoords, manifest)) {
            const SubjectCoord sc{row.key.extension, row.key.account, row.key.service, row.key.item, row.key.opaqueKey};
            syntheticListingsByCoord[sc].push_back(std::move(row));
        } else {
            primaryAccountRows.push_back(std::move(row));
        }
    }

    const auto retireRow = [&](const LogicalAccountRow &row) {
        if (row.inActiveScope1) {
            plan.coordDeletes.push_back({1, row.key.extension, row.key.account, row.key.service,
                                         row.key.item, row.key.opaqueKey, row.key.recordKind, row.publicId});
        }
        for (const auto &[sk, pid] : row.v29Rows) {
            plan.v29Retirements.push_back({row.key.extension, row.key.account, row.key.service,
                                           row.key.item, row.key.opaqueKey, sk, row.key.recordKind, pid});
        }
    };

    // Step 2: Classify every non-colliding logical account row.
    for (const auto &row : primaryAccountRows) {
        checkCancelled(cancelled);
        const auto *manifest = findManifest(row.key.extension);
        if (!manifest) {
            addSkipped(row.key.extension, row.key.service, row.key.item, row.key.opaqueKey,
                row.key.recordKind, "manifest_not_found", false);
            continue;
        }
        if (!manifest->hasServiceMap()) {
            addSkipped(row.key.extension, row.key.service, row.key.item, row.key.opaqueKey,
                row.key.recordKind, "manifest_missing_services", false);
            continue;
        }

        // Validate held entity kind for this row.
        const auto expectedEntityKind = row.key.recordKind == "track" ? std::string_view("recording")
            : std::string_view(row.key.recordKind);
        const auto kindIt = state.entityKindById.find(row.publicId);
        if (kindIt == state.entityKindById.end() || kindIt->second != expectedEntityKind) {
            addAnomaly("missing_or_wrong_entity_kind",
                "Observation row points to missing entity or unexpected entity kind", {row.publicId});
            continue;
        }

        const SubjectCoord sc{row.key.extension, row.key.account, row.key.service, row.key.item, row.key.opaqueKey};

        // Rule 5: Fabricated artist lookup rows (retired regardless of public proof).
        if (row.key.recordKind == "artist") {
            const auto artistItem = manifest->serviceItemFor("artist");
            const bool validArtistKey = artistItem && manifest->declaresService(artistItem->service)
                && isRegisteredService(artistItem->service)
                && matchesRegisteredServiceKey(artistItem->service, artistItem->item, row.key.opaqueKey);
            const bool legacyMediaArtist = row.key.account == kMediaAccount && row.key.service == row.key.extension;
            const bool fabricatedHashArtist = isFabricatedNameHashKey(row.key.opaqueKey) && !validArtistKey;
            if (legacyMediaArtist || fabricatedHashArtist) {
                retireRow(row);
                if (const auto synIt = syntheticListingsByCoord.find(sc); synIt != syntheticListingsByCoord.end()) {
                    for (const auto &syn : synIt->second) retireRow(syn);
                }
                ++plan.report.counts.artistsRetiredFabricated;
                plan.report.retiredArtistLookups.push_back({
                    row.key.extension, row.key.account, row.key.service, row.key.item, row.key.opaqueKey,
                    row.publicId, legacyMediaArtist ? "legacy_media_artist_key" : "fabricated_name_hash"
                });
                continue;
            }
            if (!artistItem) {
                addSkipped(row.key.extension, row.key.service, row.key.item, row.key.opaqueKey,
                    row.key.recordKind, "manifest_missing_subject_item", false);
                continue;
            }
            if (!manifest->declaresService(artistItem->service) || !isRegisteredService(artistItem->service)) {
                addSkipped(row.key.extension, row.key.service, row.key.item, row.key.opaqueKey,
                    row.key.recordKind, "unregistered_service", false);
                continue;
            }
            if (!rowServiceMatchesNonListingTarget(row.key.service, artistItem->service)) {
                addSkipped(row.key.extension, row.key.service, row.key.item, row.key.opaqueKey,
                    row.key.recordKind, "service_mismatch", false);
                continue;
            }
            if (!validArtistKey) {
                addSkipped(row.key.extension, row.key.service, row.key.item, row.key.opaqueKey,
                    row.key.recordKind, "invalid_artist_key", true);
                continue;
            }
            NonListingAccountSource src{row, {}};
            if (const auto synIt = syntheticListingsByCoord.find(sc); synIt != syntheticListingsByCoord.end()) {
                src.pairedSyntheticListings = synIt->second;
            }
            nonListingGroups[{artistItem->service, artistItem->item, row.key.opaqueKey, "artist"}]
                .push_back(std::move(src));
            continue;
        }

        // Rule 4: Release rows (OLAK5uy_ quarantine + valid release key gating).
        if (row.key.recordKind == "release") {
            const auto releaseItem = manifest->serviceItemFor("release");
            if (!releaseItem) {
                addSkipped(row.key.extension, row.key.service, row.key.item, row.key.opaqueKey,
                    row.key.recordKind, "manifest_missing_subject_item", false);
                continue;
            }
            if (!manifest->declaresService(releaseItem->service) || !isRegisteredService(releaseItem->service)) {
                addSkipped(row.key.extension, row.key.service, row.key.item, row.key.opaqueKey,
                    row.key.recordKind, "unregistered_service", false);
                continue;
            }
            if (!rowServiceMatchesNonListingTarget(row.key.service, releaseItem->service)) {
                addSkipped(row.key.extension, row.key.service, row.key.item, row.key.opaqueKey,
                    row.key.recordKind, "service_mismatch", false);
                continue;
            }
            if (!matchesRegisteredServiceKey(releaseItem->service, releaseItem->item, row.key.opaqueKey)) {
                if (row.key.opaqueKey.starts_with(kOlakPrefix)) {
                    ++plan.report.counts.releasesQuarantinedOlak;
                    plan.report.quarantinedReleases.push_back({
                        row.publicId, row.key.extension, row.key.account, row.key.opaqueKey, "olak_playlist_as_release"
                    });
                } else {
                    addSkipped(row.key.extension, row.key.service, row.key.item, row.key.opaqueKey,
                        row.key.recordKind, "invalid_release_key", true);
                }
                continue;
            }
            NonListingAccountSource src{row, {}};
            if (const auto synIt = syntheticListingsByCoord.find(sc); synIt != syntheticListingsByCoord.end()) {
                src.pairedSyntheticListings = synIt->second;
            }
            nonListingGroups[{releaseItem->service, releaseItem->item, row.key.opaqueKey, "release"}]
                .push_back(std::move(src));
            continue;
        }

        // Other non-listing subjects (release_group, work).
        if (row.key.recordKind == "release_group" || row.key.recordKind == "work") {
            const auto itemMap = manifest->serviceItemFor(row.key.recordKind);
            if (!itemMap) {
                addSkipped(row.key.extension, row.key.service, row.key.item, row.key.opaqueKey,
                    row.key.recordKind, "manifest_missing_subject_item", false);
                continue;
            }
            if (!manifest->declaresService(itemMap->service) || !isRegisteredService(itemMap->service)) {
                addSkipped(row.key.extension, row.key.service, row.key.item, row.key.opaqueKey,
                    row.key.recordKind, "unregistered_service", false);
                continue;
            }
            if (!rowServiceMatchesNonListingTarget(row.key.service, itemMap->service)) {
                addSkipped(row.key.extension, row.key.service, row.key.item, row.key.opaqueKey,
                    row.key.recordKind, "service_mismatch", false);
                continue;
            }
            if (!matchesRegisteredServiceKey(itemMap->service, itemMap->item, row.key.opaqueKey)) {
                addSkipped(row.key.extension, row.key.service, row.key.item, row.key.opaqueKey,
                    row.key.recordKind, "invalid_key_grammar", true);
                continue;
            }
            NonListingAccountSource src{row, {}};
            if (const auto synIt = syntheticListingsByCoord.find(sc); synIt != syntheticListingsByCoord.end()) {
                src.pairedSyntheticListings = synIt->second;
            }
            nonListingGroups[{itemMap->service, itemMap->item, row.key.opaqueKey, row.key.recordKind}]
                .push_back(std::move(src));
            continue;
        }

        // Playable recording / track / playable listing.
        if (row.key.recordKind == "recording" || row.key.recordKind == "track" || row.key.recordKind == "listing") {
            const auto playableItem = manifest->playableServiceItem();
            if (!playableItem) {
                addSkipped(row.key.extension, row.key.service, row.key.item, row.key.opaqueKey,
                    row.key.recordKind, "manifest_missing_playable_item", false);
                continue;
            }
            const std::string primarySvc(manifest->primaryService());
            const bool targetDeclared = manifest->declaresService(playableItem->service);
            if (!targetDeclared
                || !isRegisteredService(primarySvc) || !isRegisteredService(playableItem->service)) {
                addSkipped(row.key.extension, row.key.service, row.key.item, row.key.opaqueKey,
                    row.key.recordKind, "unregistered_service", false);
                continue;
            }
            const auto sharedSvc = allowedSharedPlayableProofService(
                primarySvc, playableItem->service, playableItem->item, targetDeclared);
            if (playableItem->service != primarySvc && !sharedSvc) {
                addSkipped(row.key.extension, row.key.service, row.key.item, row.key.opaqueKey,
                    row.key.recordKind, "unshared_playable_service", false);
                continue;
            }
            if (!rowServiceMatchesPlayableTarget(row.key.service, primarySvc, sharedSvc)) {
                addSkipped(row.key.extension, row.key.service, row.key.item, row.key.opaqueKey,
                    row.key.recordKind, "service_mismatch", false);
                continue;
            }
            if (!matchesRegisteredServiceKey(playableItem->service, playableItem->item, row.key.opaqueKey)) {
                addSkipped(row.key.extension, row.key.service, row.key.item, row.key.opaqueKey,
                    row.key.recordKind, "invalid_key_grammar", true);
                continue;
            }
            auto &group = playableGroups[PlayableGroupKey{
                primarySvc, playableItem->service, playableItem->item, row.key.opaqueKey
            }];
            if (row.key.recordKind == "listing") {
                group.accountListings.push_back(AccountListingSource{
                    row.publicId, row.key.extension, row.key.account, row.key.service, row.key.item,
                    row.inActiveScope1, row.inActiveScope1 ? row.publicId : std::string{}, row.v29Rows, false, false
                });
            } else {
                group.accountRecordings.push_back(AccountRecordingSource{
                    row.publicId, row.key.extension, row.key.account, row.key.service, row.key.item,
                    row.key.recordKind, row.inActiveScope1, row.inActiveScope1 ? row.publicId : std::string{},
                    row.v29Rows, false
                });
            }
            continue;
        }

        addSkipped(row.key.extension, row.key.service, row.key.item, row.key.opaqueKey,
            row.key.recordKind, "unsupported_record_kind", false);
    }

    // Step 3: Attach pre-existing account-scoped imported listings to matching playable groups.
    const auto isOwnedByKnownExtensionInstance = [&](std::string_view instance) -> bool {
        const auto slash = instance.find('/');
        if (slash == std::string_view::npos || slash == 0) return false;
        return knownExtensionIds.contains(instance.substr(0, slash));
    };
    for (const auto &[lstId, info] : state.heldListings) {
        checkCancelled(cancelled);
        if (info.scope != "account" || info.service.empty() || info.key.empty()) continue;
        if (state.obsOwnedListingIds.contains(lstId)) continue;
        if (isOwnedByKnownExtensionInstance(info.instance)) continue;

        for (const auto &manifest : sortedManifests) {
            if (!manifest.hasServiceMap()) continue;
            const auto playableItem = manifest.playableServiceItem();
            if (!playableItem) continue;
            const std::string primarySvc(manifest.primaryService());
            const bool targetDeclared = manifest.declaresService(playableItem->service);
            if (!targetDeclared || !isRegisteredService(primarySvc) || !isRegisteredService(playableItem->service))
                continue;
            const auto sharedSvc = allowedSharedPlayableProofService(
                primarySvc, playableItem->service, playableItem->item, targetDeclared);
            if (playableItem->service != primarySvc && !sharedSvc) continue;
            if (info.service != primarySvc && (!sharedSvc || info.service != *sharedSvc)) continue;
            if (!matchesRegisteredServiceKey(playableItem->service, playableItem->item, info.key)) continue;

            const auto proof = inspectPlayableProof(primarySvc, playableItem->service, playableItem->item, true, info.key);
            if (!proof.hasProof) {
                addUnproved(lstId, {}, {}, info.service, playableItem->item, info.key,
                    "listing", "no_public_proof_in_store");
                break;
            }
            // Check whether this Mahaf account listing is already fully converged to avoid churn on re-run.
            const bool alreadyHasPrimaryPub = !proof.primaryPublicListings.empty();
            if (alreadyHasPrimaryPub && proof.primaryPublicListings.size() == 1) {
                const auto &pubLst = proof.primaryPublicListings.front();
                const bool lstUnified = areUnified(db, state, lstId, pubLst, cancelled);
                bool recUnified = true;
                if (const auto rIt = state.listingOfRecordings.find(lstId);
                    rIt != state.listingOfRecordings.end() && rIt->second.size() == 1) {
                    const auto &mRec = rIt->second.front();
                    if (proof.scope0Rec && !areUnified(db, state, mRec, *proof.scope0Rec, cancelled))
                        recUnified = false;
                    else if (const auto pIt = state.listingOfRecordings.find(pubLst);
                             pIt != state.listingOfRecordings.end() && pIt->second.size() == 1
                             && !areUnified(db, state, mRec, pIt->second.front(), cancelled))
                        recUnified = false;
                }
                bool fpMissing = false;
                if (const auto mFp = state.chromaprintsByListing.find(lstId);
                    mFp != state.chromaprintsByListing.end() && !mFp->second.empty()) {
                    std::set<ChromaprintTuple> pubFps;
                    if (const auto pFp = state.chromaprintsByListing.find(pubLst); pFp != state.chromaprintsByListing.end())
                        pubFps.insert(pFp->second.begin(), pFp->second.end());
                    for (const auto &fp : mFp->second) {
                        if (!pubFps.contains(fp)) { fpMissing = true; break; }
                    }
                }
                const bool hasExtensionRows = playableGroups.contains(PlayableGroupKey{
                    primarySvc, playableItem->service, playableItem->item, info.key
                });
                if (lstUnified && recUnified && !fpMissing && !hasExtensionRows) break;
            }

            auto &group = playableGroups[PlayableGroupKey{
                primarySvc, playableItem->service, playableItem->item, info.key
            }];
            group.accountListings.push_back(AccountListingSource{
                lstId, {}, {}, info.service, playableItem->item, false, {}, {}, true, false
            });
            break;
        }
    }

    // Step 4: Stage proved playable convergence groups (local structural checks first,
    // deferring same-as convergence until global transitive closure is verified).
    struct StagedPlayableGroup {
        PlayableGroupKey gkey;
        const PlayableConvergenceGroup *group = nullptr;
        PlayableProof proof;
        std::string targetPublicListing;
        bool reusingPrimaryPublicListing = false;
        bool mintingPublicListing = false;
        std::vector<std::string> recIds;
        std::map<std::string, std::set<std::string>> compSignals;
        std::map<std::string, std::vector<std::string>> compMembers;
        std::string keptRec;
        std::vector<std::string> uniqueAcctListings;
        std::set<std::string> mahafAcctListings;
        bool needListingOf = false;
        std::vector<std::string> listingOfSupersedes;
        bool blocked = false;
    };
    std::vector<StagedPlayableGroup> stagedPlayableGroups;

    for (const auto &[gkey, group] : playableGroups) {
        checkCancelled(cancelled);

        const auto proof = inspectPlayableProof(gkey.primaryService, gkey.targetService, gkey.targetItem, true, gkey.key);

        if (!proof.hasProof) {
            // Never promote on key grammar alone; leave unproved rows account-scoped and report them.
            for (const auto &rec : group.accountRecordings) {
                addUnproved(rec.publicId, rec.extension, rec.account, rec.service, rec.item,
                    gkey.key, "recording", "no_public_proof_in_store");
            }
            for (const auto &lst : group.accountListings) {
                addUnproved(lst.publicId, lst.extension, lst.account, lst.service, lst.item,
                    gkey.key, "listing", "no_public_proof_in_store");
            }
            continue;
        }

        // Anomaly check 1: multiple held public listings on primaryService; skip group without mutating it.
        if (proof.primaryPublicListings.size() > 1) {
            addAnomaly("duplicate_public_listing",
                "Multiple held public listings exist for " + gkey.primaryService + "/" + gkey.key,
                proof.primaryPublicListings);
            continue;
        }

        // Validate scope0Rec and scope0Lst if present.
        if (proof.scope0Rec) {
            const auto kit = state.entityKindById.find(*proof.scope0Rec);
            if (kit == state.entityKindById.end() || kit->second != "recording") {
                addAnomaly("invalid_scope0_recording",
                    "Existing scope=0 recording coordinate does not refer to a held recording", {*proof.scope0Rec});
                continue;
            }
        }
        if (proof.scope0Lst) {
            const auto lit = state.heldListings.find(*proof.scope0Lst);
            if (lit == state.heldListings.end() || lit->second.scope != "public"
                || lit->second.service != gkey.primaryService) {
                addAnomaly("inconsistent_scope0_listing",
                    "Existing scope=0 listing coordinate is not a held public listing on the primary service",
                    {*proof.scope0Lst});
                continue;
            }
        }

        // Determine target public listing: reuse unique existing primary public listing, else mint beside legacy.
        std::string targetPublicListing;
        bool reusingPrimaryPublicListing = false;
        bool mintingPublicListing = false;
        if (proof.primaryPublicListings.size() == 1) {
            targetPublicListing = proof.primaryPublicListings.front();
            reusingPrimaryPublicListing = true;
        } else if (proof.scope0Lst) {
            targetPublicListing = *proof.scope0Lst;
            reusingPrimaryPublicListing = true;
        } else {
            targetPublicListing = mintListingSymbol(gkey.primaryService, gkey.key);
            mintingPublicListing = true;
        }

        // Gather all candidate recordings with origin tags.
        struct RecCandidate {
            std::string id;
            bool isLegacyMedia = false;
            bool isScope0 = false;
            bool isMahaf = false;
        };
        std::map<std::string, RecCandidate> recCandidates;
        const auto addRecCandidate = [&](const std::string &id, bool legacyMedia, bool scope0, bool mahaf) -> bool {
            const auto kit = state.entityKindById.find(id);
            if (kit == state.entityKindById.end() || kit->second != "recording") return false;
            auto &c = recCandidates[id];
            c.id = id;
            c.isLegacyMedia |= legacyMedia;
            c.isScope0 |= scope0;
            c.isMahaf |= mahaf;
            return true;
        };

        bool ambiguousListingOf = false;
        std::vector<std::string> ambiguousIds;
        const auto adoptListingRecording = [&](const std::string &lstId, bool isMahafPublic) {
            const auto it = state.listingOfRecordings.find(lstId);
            if (it == state.listingOfRecordings.end() || it->second.empty()) return;
            std::set<std::string> distinctCanons;
            for (const auto &r : it->second) {
                distinctCanons.insert(cachedSameAs(db, state, r, cancelled).canonical);
            }
            if (distinctCanons.size() > 1) {
                ambiguousListingOf = true;
                ambiguousIds.push_back(lstId);
                for (const auto &r : it->second) ambiguousIds.push_back(r);
                return;
            }
            (void)addRecCandidate(it->second.front(), false, false, isMahafPublic);
        };

        if (proof.scope0Rec) (void)addRecCandidate(*proof.scope0Rec, false, true, false);
        for (const auto &pubLst : proof.primaryPublicListings) adoptListingRecording(pubLst, !proof.scope0Rec.has_value());
        for (const auto &secLst : proof.secondaryPublicListings) adoptListingRecording(secLst, true);
        for (const auto &rec : group.accountRecordings) {
            (void)addRecCandidate(rec.publicId, rec.account == kMediaAccount, false, false);
        }
        for (const auto &lst : group.accountListings) {
            adoptListingRecording(lst.publicId, lst.isMahafAccount);
        }
        if (ambiguousListingOf) {
            addAnomaly("ambiguous_public_listing_of",
                "Listing has multiple conflicting accepted listing-of recordings", std::move(ambiguousIds));
            continue;
        }
        if (recCandidates.empty()) {
            std::vector<std::string> ids;
            for (const auto &lst : group.accountListings) ids.push_back(lst.publicId);
            addAnomaly("missing_target_recording",
                "Proved playable group has no held recording to bind", std::move(ids));
            continue;
        }

        std::vector<std::string> recIds;
        recIds.reserve(recCandidates.size());
        for (const auto &[id, _] : recCandidates) recIds.push_back(id);

        std::vector<std::string> uniqueAcctListings;
        std::set<std::string> mahafAcctListings;
        bool invalidAccountListing = false;
        std::vector<std::string> invalidAccountListingIds;
        for (const auto &lst : group.accountListings) {
            if (lst.publicId == targetPublicListing) continue;
            const auto lit = state.heldListings.find(lst.publicId);
            if (lit == state.heldListings.end()) {
                invalidAccountListing = true;
                invalidAccountListingIds.push_back(lst.publicId);
                continue;
            }
            if (lit->second.scope == "public") {
                // Never mark a distinct held public listing as private_derived.
                invalidAccountListing = true;
                invalidAccountListingIds.push_back(targetPublicListing);
                invalidAccountListingIds.push_back(lst.publicId);
                continue;
            }
            uniqueAcctListings.push_back(lst.publicId);
            if (lst.isMahafAccount) mahafAcctListings.insert(lst.publicId);
        }
        if (invalidAccountListing) {
            addAnomaly("conflicting_public_listing_in_account_coord",
                "Account listing coordinate references a distinct public or unreadable listing",
                std::move(invalidAccountListingIds));
            continue;
        }
        std::ranges::sort(uniqueAcctListings);
        uniqueAcctListings.erase(std::ranges::unique(uniqueAcctListings).begin(), uniqueAcctListings.end());

        // Pair-conflict evaluation and kept-recording selection:
        // Annotated legacy media wins first; else existing scope=0; else most personal signals
        // (tie-break media > scope0 > Mahaf > other); else Mahaf; else legacy media; else smallest ID.
        std::map<std::string, std::set<std::string>> compSignals;
        std::map<std::string, std::vector<std::string>> compMembers;
        for (const auto &id : recIds) {
            const auto &canon = cachedSameAs(db, state, id, cancelled).canonical;
            compMembers[canon].push_back(id);
            if (!compSignals.contains(canon)) {
                compSignals.emplace(canon, personalSignalsForComponent(db, state, id, cancelled));
            }
        }

        const auto rankCandidate = [&](const RecCandidate &cand) {
            const auto &canon = cachedSameAs(db, state, cand.id, cancelled).canonical;
            const auto &sigs = compSignals[canon];
            const bool annotated = !sigs.empty();
            const int originOrder = cand.isLegacyMedia ? 3 : cand.isScope0 ? 2 : cand.isMahaf ? 1 : 0;
            return std::tuple{
                annotated && cand.isLegacyMedia,
                cand.isScope0,
                annotated,
                sigs.size(),
                annotated ? originOrder : 0,
                cand.isMahaf,
                cand.isLegacyMedia
            };
        };

        std::string keptRec = recIds.front();
        for (const auto &id : recIds) {
            const auto rCand = rankCandidate(recCandidates.at(id));
            const auto rKept = rankCandidate(recCandidates.at(keptRec));
            if (rCand > rKept || (rCand == rKept && id < keptRec)) keptRec = id;
        }

        // Check listing-of conflict before staging this group into global same-as closure.
        bool needListingOf = false;
        std::vector<std::string> listingOfSupersedes;
        if (mintingPublicListing) {
            needListingOf = true;
        } else {
            // If targetPublicListing already has an accepted listing-of to any candidate recording
            // in this group (all of which unify with keptRec), no duplicate listing-of is needed.
            bool alreadyLinkedToGroup = false;
            if (const auto it = state.listingOfRecordings.find(targetPublicListing);
                it != state.listingOfRecordings.end()) {
                for (const auto &r : it->second) {
                    if (recCandidates.contains(r) || areUnified(db, state, r, keptRec, cancelled)) {
                        alreadyLinkedToGroup = true;
                        break;
                    }
                }
            }
            if (!alreadyLinkedToGroup) {
                const auto loChk = checkListingOfLink(db, targetPublicListing, keptRec, listingOfSupersedes, cancelled);
                if (loChk == EdgeCheck::Blocked) {
                    addAnomaly("standing_negative_listing_of",
                        "Standing negative or conflicted listing-of head on target public listing",
                        {targetPublicListing, keptRec});
                    continue;
                }
                needListingOf = (loChk == EdgeCheck::Clear);
            }
        }

        stagedPlayableGroups.push_back(StagedPlayableGroup{
            gkey, &group, proof, std::move(targetPublicListing),
            reusingPrimaryPublicListing, mintingPublicListing,
            std::move(recIds), std::move(compSignals), std::move(compMembers), std::move(keptRec),
            std::move(uniqueAcctListings), std::move(mahafAcctListings),
            needListingOf, std::move(listingOfSupersedes), false
        });
    }

    // Step 5: Stage non-listing convergence groups (release, artist, release_group, work) where public proof exists.
    struct StagedNonListingGroup {
        NonListingGroupKey gkey;
        const std::vector<NonListingAccountSource> *sources = nullptr;
        std::optional<std::string> scope0Id;
        std::set<std::string> proofIds;
        std::vector<std::string> candIds;
        std::string kept;
        bool blocked = false;
    };
    std::vector<StagedNonListingGroup> stagedNonListingGroups;

    for (const auto &[gkey, sources] : nonListingGroups) {
        checkCancelled(cancelled);

        std::optional<std::string> scope0Id;
        if (const auto it = state.scope0ByKey.find({gkey.targetService, gkey.targetItem, gkey.key, gkey.recordKind});
            it != state.scope0ByKey.end()) {
            scope0Id = it->second;
        }
        std::set<std::string> proofIds;
        if (scope0Id) proofIds.insert(*scope0Id);
        if (const auto it = state.publicMetaSubjects.find({gkey.targetService, gkey.targetItem, gkey.key, gkey.recordKind});
            it != state.publicMetaSubjects.end()) {
            proofIds.insert(it->second.begin(), it->second.end());
        }
        if (const auto it = state.publicIdLinkSubjects.find({gkey.targetService, gkey.targetItem, gkey.key, gkey.recordKind});
            it != state.publicIdLinkSubjects.end()) {
            proofIds.insert(it->second.begin(), it->second.end());
        }

        if (proofIds.empty()) {
            // Never promote on key grammar alone.
            for (const auto &src : sources) {
                addUnproved(src.row.publicId, src.row.key.extension, src.row.key.account,
                    src.row.key.service, src.row.key.item, src.row.key.opaqueKey,
                    src.row.key.recordKind, "no_public_proof_in_store");
            }
            continue;
        }

        std::set<std::string> candidateSet = proofIds;
        for (const auto &src : sources) candidateSet.insert(src.row.publicId);
        std::vector<std::string> candIds(candidateSet.begin(), candidateSet.end());

        bool invalidEntity = false;
        for (const auto &id : candIds) {
            const auto kit = state.entityKindById.find(id);
            if (kit == state.entityKindById.end() || kit->second != gkey.recordKind) invalidEntity = true;
        }
        if (invalidEntity) {
            addAnomaly("missing_or_wrong_entity_kind",
                "Non-listing conversion group contains a missing or mismatched entity kind", std::move(candIds));
            continue;
        }

        // Deterministic kept selection: scope=0 > annotated > public proof entity > smallest ID.
        std::string kept = candIds.front();
        const auto rankEntity = [&](const std::string &id) {
            const bool isS0 = scope0Id && *scope0Id == id;
            const auto sigs = personalSignalsForComponent(db, state, id, cancelled);
            const bool isProof = proofIds.contains(id);
            return std::tuple{isS0, !sigs.empty(), sigs.size(), isProof};
        };
        for (const auto &id : candIds) {
            const auto rCand = rankEntity(id);
            const auto rKept = rankEntity(kept);
            if (rCand > rKept || (rCand == rKept && id < kept)) kept = id;
        }

        stagedNonListingGroups.push_back(StagedNonListingGroup{
            gkey, &sources, std::move(scope0Id), std::move(proofIds), std::move(candIds), std::move(kept), false
        });
    }

    // Step 6: Global transitive-closure check over the union of every staged group's proposed
    // same-as joins against every standing rejected, retracted, disputed, or conflicted same-as head.
    {
        struct StringDsu {
            std::map<std::string, std::string> parent;

            const std::string &find(const std::string &x)
            {
                auto it = parent.find(x);
                if (it == parent.end()) {
                    it = parent.emplace(x, x).first;
                    return it->second;
                }
                if (it->second == x) return it->second;
                return it->second = find(it->second);
            }

            void unite(const std::string &a, const std::string &b)
            {
                const std::string ra = find(a);
                const std::string rb = find(b);
                if (ra == rb) return;
                if (ra < rb) parent[rb] = ra;
                else parent[ra] = rb;
            }

            bool contains(const std::string &x) const { return parent.contains(x); }
        };

        enum class StagedKind { UnprovedRecCol, UnprovedLstCol, ProvedPlayable, NonListing };
        struct GroupParticipation {
            StagedKind kind;
            std::size_t index = 0;
            std::vector<std::string> reps;     // one representative per active join set
            std::vector<std::string> groupIds; // real IDs for anomaly reporting
        };
        struct ComponentConflict {
            std::string reason;
            std::vector<std::string> conflictIds;
        };

        StringDsu dsu;
        std::vector<GroupParticipation> participations;
        std::vector<std::string> touchedRealIds;
        std::vector<std::pair<std::string, std::vector<std::string>>> kindMismatches;
        std::set<std::string> proposedPrivateDerivedListings;
        std::set<std::string> proposedCanonicalListings;

        const auto registerJoinSet = [&](GroupParticipation &part, const std::vector<std::string> &joinIds) {
            if (joinIds.size() < 2) return;
            std::set<std::string> distinctCanons;
            std::set<std::string> kinds;
            bool anyInert = false;
            std::vector<std::string> realIds;
            for (const auto &id : joinIds) {
                if (isMintSymbol(id)) continue;
                realIds.push_back(id);
                kinds.insert(std::string(prefix(id)));
                const auto &ag = cachedSameAs(db, state, id, cancelled);
                distinctCanons.insert(ag.canonical);
                if (!ag.inert.empty()) anyInert = true;
            }
            if (!anyInert && distinctCanons.size() < 2 && kinds.size() <= 1) return;

            for (const auto &id : realIds) {
                touchedRealIds.push_back(id);
                part.groupIds.push_back(id);
                const auto &ag = cachedSameAs(db, state, id, cancelled);
                for (const auto &m : ag.members) dsu.unite(id, m);
            }
            for (std::size_t i = 1; i < joinIds.size(); ++i) {
                dsu.unite(joinIds[0], joinIds[i]);
            }
            part.reps.push_back(joinIds[0]);
            if (kinds.size() > 1) {
                kindMismatches.emplace_back(joinIds[0], std::move(realIds));
            }
        };

        for (std::size_t i = 0; i < stagedUnprovedRecCols.size(); ++i) {
            GroupParticipation part{StagedKind::UnprovedRecCol, i, {}, {}};
            registerJoinSet(part, stagedUnprovedRecCols[i].uniqueIds);
            if (!part.reps.empty()) participations.push_back(std::move(part));
        }
        for (std::size_t i = 0; i < stagedUnprovedLstCols.size(); ++i) {
            const auto &col = stagedUnprovedLstCols[i];
            GroupParticipation part{StagedKind::UnprovedLstCol, i, {}, {}};
            registerJoinSet(part, col.playableIds);
            if (!part.reps.empty()) {
                for (const auto &id : col.playableIds) {
                    if (id != col.winner) proposedPrivateDerivedListings.insert(id);
                }
                participations.push_back(std::move(part));
            }
        }
        for (std::size_t i = 0; i < stagedPlayableGroups.size(); ++i) {
            const auto &sg = stagedPlayableGroups[i];
            GroupParticipation part{StagedKind::ProvedPlayable, i, {}, {}};
            registerJoinSet(part, sg.recIds);
            if (!sg.uniqueAcctListings.empty()) {
                std::vector<std::string> lstJoin;
                lstJoin.reserve(sg.uniqueAcctListings.size() + 1);
                lstJoin.push_back(sg.targetPublicListing);
                lstJoin.insert(lstJoin.end(), sg.uniqueAcctListings.begin(), sg.uniqueAcctListings.end());
                const std::size_t repsBefore = part.reps.size();
                registerJoinSet(part, lstJoin);
                if (part.reps.size() > repsBefore) {
                    proposedCanonicalListings.insert(sg.targetPublicListing);
                    for (const auto &oldLst : sg.uniqueAcctListings) {
                        proposedPrivateDerivedListings.insert(oldLst);
                    }
                }
            }
            if (!part.reps.empty()) participations.push_back(std::move(part));
        }
        for (std::size_t i = 0; i < stagedNonListingGroups.size(); ++i) {
            GroupParticipation part{StagedKind::NonListing, i, {}, {}};
            registerJoinSet(part, stagedNonListingGroups[i].candIds);
            if (!part.reps.empty()) participations.push_back(std::move(part));
        }

        // Count how many distinct staged groups participate in each transitive component.
        std::map<std::string, std::size_t> compGroupCount;
        for (const auto &part : participations) {
            std::set<std::string> seenRoots;
            for (const auto &rep : part.reps) seenRoots.insert(dsu.find(rep));
            for (const auto &root : seenRoots) ++compGroupCount[root];
        }

        std::map<std::string, ComponentConflict> blockedComponents;
        const auto markBlocked = [&](const std::string &root, std::string reason, std::vector<std::string> ids) {
            if (auto it = blockedComponents.find(root); it != blockedComponents.end()) {
                it->second.conflictIds.insert(
                    it->second.conflictIds.end(),
                    std::make_move_iterator(ids.begin()),
                    std::make_move_iterator(ids.end()));
                return;
            }
            blockedComponents.emplace(root, ComponentConflict{std::move(reason), std::move(ids)});
        };

        for (const auto &[rep, ids] : kindMismatches) {
            markBlocked(dsu.find(rep), "Incompatible entity kinds for same-as", ids);
        }
        for (const auto &id : touchedRealIds) {
            if (!cachedSameAs(db, state, id, cancelled).inert.empty()) {
                markBlocked(dsu.find(id), "Standing inert or contradicted same-as alias component", {id});
            }
        }
        for (const auto &neg : state.negativeSameAsEdges) {
            if (!dsu.contains(neg.from) || !dsu.contains(neg.to)) continue;
            const std::string rf = dsu.find(neg.from);
            const std::string rt = dsu.find(neg.to);
            if (rf == rt) {
                markBlocked(rf, neg.reason, {neg.from, neg.to});
            }
        }

        // Verify no transitive listing component marks every member as private_derived (NoCanonical).
        if (!proposedPrivateDerivedListings.empty()) {
            std::map<std::string, std::vector<std::string>> listingCompMembers;
            for (const auto &[node, _] : dsu.parent) {
                if (!isMintSymbol(node) && prefix(node) == "listing") {
                    listingCompMembers[dsu.find(node)].push_back(node);
                }
            }
            for (const auto &[root, members] : listingCompMembers) {
                if (members.size() < 2) continue;
                bool hasCanonical = false;
                for (const auto &can : proposedCanonicalListings) {
                    if (dsu.contains(can) && dsu.find(can) == root) {
                        hasCanonical = true;
                        break;
                    }
                }
                if (!hasCanonical) {
                    for (const auto &m : members) {
                        if (!proposedPrivateDerivedListings.contains(m) && !state.existingPrivateDerivedIds.contains(m)) {
                            hasCanonical = true;
                            break;
                        }
                    }
                }
                if (!hasCanonical) {
                    markBlocked(root, "Proposed listing same-as component leaves no canonical member", members);
                }
            }
        }

        for (const auto &part : participations) {
            std::optional<std::string> hitRoot;
            for (const auto &rep : part.reps) {
                const std::string root = dsu.find(rep);
                if (blockedComponents.contains(root)) {
                    hitRoot = root;
                    break;
                }
            }
            if (!hitRoot) continue;
            const auto &conflict = blockedComponents.at(*hitRoot);
            const bool crossGroup = compGroupCount[*hitRoot] > 1;
            std::string detail = crossGroup
                ? conflict.reason + " across overlapping conversion groups"
                : conflict.reason;
            std::vector<std::string> anomIds = conflict.conflictIds;
            if (crossGroup) {
                anomIds.insert(anomIds.end(), part.groupIds.begin(), part.groupIds.end());
            }
            addAnomaly("standing_negative_same_as", std::move(detail), std::move(anomIds));
            switch (part.kind) {
            case StagedKind::UnprovedRecCol:
                stagedUnprovedRecCols[part.index].blocked = true;
                break;
            case StagedKind::UnprovedLstCol:
                stagedUnprovedLstCols[part.index].blocked = true;
                break;
            case StagedKind::ProvedPlayable:
                stagedPlayableGroups[part.index].blocked = true;
                break;
            case StagedKind::NonListing:
                stagedNonListingGroups[part.index].blocked = true;
                break;
            }
        }
    }

    // Step 7: Emit planned actions for all surviving (unblocked) staged groups.
    for (auto &col : stagedUnprovedRecCols) {
        if (col.blocked) continue;
        checkCancelled(cancelled);

        std::map<std::string, std::vector<std::string>> comps;
        for (const auto &id : col.uniqueIds) {
            comps[cachedSameAs(db, state, id, cancelled).canonical].push_back(id);
        }
        std::set<std::string> conflictAnns;
        std::vector<std::string> annotatedReps;
        for (const auto &[canon, members] : comps) {
            const auto sigs = personalSignalsForComponent(db, state, members.front(), cancelled);
            if (!sigs.empty()) {
                annotatedReps.push_back(members.front());
                conflictAnns.insert(sigs.begin(), sigs.end());
            }
        }
        const auto recScore = [&](const std::string &id) {
            const auto sigs = personalSignalsForComponent(db, state, id, cancelled);
            return std::tuple{!sigs.empty(), sigs.size()};
        };
        std::string winner = col.uniqueIds.front();
        for (const auto &id : col.uniqueIds) {
            const auto sCand = recScore(id);
            const auto sWin = recScore(winner);
            if (sCand > sWin || (sCand == sWin && id < winner)) winner = id;
        }
        if (annotatedReps.size() >= 2) {
            ++plan.report.counts.observationPairConflict;
            std::vector<std::string> conflicting;
            for (const auto &id : annotatedReps) {
                if (!areUnified(db, state, id, winner, cancelled)) conflicting.push_back(id);
            }
            std::ranges::sort(conflicting);
            plan.report.pairConflicts.push_back({
                col.gkey.service + "/" + col.gkey.item + ":" + col.gkey.opaqueKey,
                winner, std::move(conflicting),
                std::vector<std::string>(conflictAnns.begin(), conflictAnns.end())
            });
        }
        std::set<std::string> linkedComps;
        linkedComps.insert(cachedSameAs(db, state, winner, cancelled).canonical);
        std::vector<std::string> retired;
        for (const auto &id : col.uniqueIds) {
            if (id == winner) continue;
            retired.push_back(id);
            const auto &compCanon = cachedSameAs(db, state, id, cancelled).canonical;
            if (!linkedComps.insert(compCanon).second) continue;
            const auto chk = checkSameAsPair(db, state, winner, id, cancelled);
            if (chk.status == EdgeCheck::Clear) {
                const std::string lo = std::min(winner, id);
                const std::string hi = std::max(winner, id);
                plan.links.push_back({lo, "same-as", hi, "accepted", std::string(identityConversionRule),
                                      chk.candidateSupersedes, {}});
                ++plan.report.counts.recordingsMergedSameAs;
                plan.report.mergedRecordings.push_back({winner, id, col.gkey.service + "/" + col.gkey.item + ":" + col.gkey.opaqueKey});
            }
        }
        plan.coordUpserts.push_back({1, col.gkey.extension, col.gkey.account, col.gkey.service, col.gkey.item,
            col.gkey.opaqueKey, "recording", winner, col.hasActive ? col.activePublicId : std::string{}});
        for (const auto &r : col.rows) {
            plan.v29Retirements.push_back({col.gkey.extension, col.gkey.account, col.gkey.service, col.gkey.item,
                col.gkey.opaqueKey, r.subjectKind, "recording", r.publicId});
        }
        ++plan.report.counts.collisionGroupsResolved;
        plan.report.resolvedCollisions.push_back({
            col.gkey.extension, col.gkey.account, col.gkey.service, col.gkey.item, col.gkey.opaqueKey, "recording",
            winner, std::move(retired), std::move(col.sourceAssignments)
        });
        if (col.keyValidForPublic) {
            addUnproved(winner, col.gkey.extension, col.gkey.account, col.gkey.service, col.gkey.item,
                col.gkey.opaqueKey, "recording", "no_public_proof_in_store");
        }
    }

    for (auto &col : stagedUnprovedLstCols) {
        if (col.blocked) continue;
        checkCancelled(cancelled);

        std::set<ChromaprintTuple> winnerFps;
        if (const auto it = state.chromaprintsByListing.find(col.winner); it != state.chromaprintsByListing.end()) {
            winnerFps.insert(it->second.begin(), it->second.end());
        }
        std::vector<std::string> retired;
        for (const auto &r : col.nonPlayableRows) retired.push_back(r.publicId);
        for (const auto &id : col.playableIds) {
            if (id == col.winner) continue;
            retired.push_back(id);
            const auto chk = checkSameAsPair(db, state, col.winner, id, cancelled);
            if (chk.status == EdgeCheck::Clear) {
                const std::string lo = std::min(col.winner, id);
                const std::string hi = std::max(col.winner, id);
                plan.links.push_back({lo, "same-as", hi, "accepted", std::string(identityConversionRule),
                                      chk.candidateSupersedes, id});
                ++plan.report.counts.listingsLinkedSameAs;
            }
            if (const auto fpIt = state.chromaprintsByListing.find(id); fpIt != state.chromaprintsByListing.end()) {
                for (const auto &fp : fpIt->second) {
                    if (winnerFps.insert(fp).second) {
                        plan.chromaprints.push_back({col.winner, fp.algorithm, fp.durationMs, fp.fingerprint});
                        ++plan.report.counts.chromaprintsCopied;
                    }
                }
            }
        }
        plan.coordUpserts.push_back({1, col.gkey.extension, col.gkey.account, col.gkey.service, col.gkey.item,
            col.gkey.opaqueKey, "listing", col.winner, col.hasActive ? col.activePublicId : std::string{}});
        for (const auto &r : col.rows) {
            plan.v29Retirements.push_back({col.gkey.extension, col.gkey.account, col.gkey.service, col.gkey.item,
                col.gkey.opaqueKey, r.subjectKind, "listing", r.publicId});
        }
        std::ranges::sort(retired);
        ++plan.report.counts.collisionGroupsResolved;
        plan.report.resolvedCollisions.push_back({
            col.gkey.extension, col.gkey.account, col.gkey.service, col.gkey.item, col.gkey.opaqueKey, "listing",
            col.winner, std::move(retired), std::move(col.sourceAssignments)
        });
        if (col.keyValidForPublic) {
            addUnproved(col.winner, col.gkey.extension, col.gkey.account, col.gkey.service, col.gkey.item,
                col.gkey.opaqueKey, "listing", "no_public_proof_in_store");
        }
    }

    for (auto &sg : stagedPlayableGroups) {
        if (sg.blocked) continue;
        checkCancelled(cancelled);

        const auto &gkey = sg.gkey;
        const auto &group = *sg.group;
        const auto &proof = sg.proof;
        const std::string keyLabel = gkey.targetService + "/" + gkey.targetItem + ":" + gkey.key;

        {
            std::vector<std::string> annotatedComps;
            std::set<std::string> allConflictAnns;
            for (const auto &[canon, sigs] : sg.compSignals) {
                if (!sigs.empty()) {
                    annotatedComps.push_back(canon);
                    allConflictAnns.insert(sigs.begin(), sigs.end());
                }
            }
            if (annotatedComps.size() >= 2) {
                ++plan.report.counts.observationPairConflict;
                const auto &keptCanon = cachedSameAs(db, state, sg.keptRec, cancelled).canonical;
                std::vector<std::string> conflicting;
                for (const auto &canon : annotatedComps) {
                    if (canon == keptCanon) continue;
                    conflicting.push_back(sg.compMembers[canon].front());
                }
                std::ranges::sort(conflicting);
                plan.report.pairConflicts.push_back({
                    keyLabel, sg.keptRec, std::move(conflicting),
                    std::vector<std::string>(allConflictAnns.begin(), allConflictAnns.end())
                });
            }
        }

        if (sg.mintingPublicListing) {
            plan.mintListings.push_back({sg.targetPublicListing, gkey.primaryService, gkey.key});
            ++plan.report.counts.listingsMintedPublic;
        }
        if (sg.reusingPrimaryPublicListing) {
            ++plan.report.counts.listingsKeptPublic;
        }
        plan.report.counts.listingsKeptPublic += proof.secondaryPublicListings.size();

        // Emit recording same-as links (NO private_derived!).
        const auto &keptCanon = cachedSameAs(db, state, sg.keptRec, cancelled).canonical;
        for (const auto &[canon, members] : sg.compMembers) {
            if (canon == keptCanon) continue;
            const std::string &other = members.front();
            const auto chk = checkSameAsPair(db, state, sg.keptRec, other, cancelled);
            if (chk.status == EdgeCheck::Clear) {
                const std::string lo = std::min(sg.keptRec, other);
                const std::string hi = std::max(sg.keptRec, other);
                plan.links.push_back({lo, "same-as", hi, "accepted", std::string(identityConversionRule),
                                      chk.candidateSupersedes, {}});
                ++plan.report.counts.recordingsMergedSameAs;
                plan.report.mergedRecordings.push_back({sg.keptRec, other, keyLabel});
            }
        }
        ++plan.report.counts.recordingsPreserved;

        if (sg.needListingOf) {
            plan.links.push_back({sg.targetPublicListing, "listing-of", sg.keptRec, "accepted",
                                  std::string(identityConversionRule), std::move(sg.listingOfSupersedes), {}});
            ++plan.report.counts.listingOfLinksEmitted;
        }

        // Emit candidate identified-by on targetPublicListing iff registered subject == "listing".
        if (const auto profile = registeredServiceItem(gkey.targetService, gkey.targetItem);
            profile && profile->subject == "listing") {
            if (!hasAnyIdentifiedByHead(db, sg.targetPublicListing, keyLabel, cancelled)) {
                plan.links.push_back({sg.targetPublicListing, "identified-by", keyLabel, "candidate",
                                      std::string(identityConversionRule), {}, {}});
                ++plan.report.counts.identifiedByLinksEmitted;
            }
        }

        // Emit listing same-as(private_derived=lst_OLD) and copy chromaprint/1 onto targetPublicListing.
        std::set<ChromaprintTuple> targetFps;
        if (!sg.mintingPublicListing) {
            if (const auto it = state.chromaprintsByListing.find(sg.targetPublicListing);
                it != state.chromaprintsByListing.end()) {
                targetFps.insert(it->second.begin(), it->second.end());
            }
        }
        for (const auto &oldLst : sg.uniqueAcctListings) {
            const auto chk = checkSameAsPair(db, state, sg.targetPublicListing, oldLst, cancelled);
            if (chk.status == EdgeCheck::Clear) {
                const std::string lo = (!sg.mintingPublicListing && sg.targetPublicListing > oldLst)
                    ? oldLst : sg.targetPublicListing;
                const std::string hi = (lo == sg.targetPublicListing) ? oldLst : sg.targetPublicListing;
                plan.links.push_back({lo, "same-as", hi, "accepted", std::string(identityConversionRule),
                                      chk.candidateSupersedes, oldLst});
                ++plan.report.counts.listingsLinkedSameAs;
                if (sg.mahafAcctListings.contains(oldLst)) ++plan.report.counts.mahafAccountListingsLinked;
            }
            if (const auto fpIt = state.chromaprintsByListing.find(oldLst); fpIt != state.chromaprintsByListing.end()) {
                for (const auto &fp : fpIt->second) {
                    if (targetFps.insert(fp).second) {
                        plan.chromaprints.push_back({sg.targetPublicListing, fp.algorithm, fp.durationMs, fp.fingerprint});
                        ++plan.report.counts.chromaprintsCopied;
                    }
                }
            }
        }

        if (!proof.scope0Rec || *proof.scope0Rec != sg.keptRec) {
            plan.coordUpserts.push_back({0, {}, {}, gkey.targetService, gkey.targetItem, gkey.key, "recording", sg.keptRec,
                proof.scope0Rec.value_or(std::string{})});
        }
        if (!proof.scope0Lst || *proof.scope0Lst != sg.targetPublicListing) {
            plan.coordUpserts.push_back({0, {}, {}, gkey.primaryService, gkey.targetItem, gkey.key, "listing", sg.targetPublicListing,
                proof.scope0Lst.value_or(std::string{})});
        }

        for (const auto &ret : group.deferredV29Retirements) {
            plan.v29Retirements.push_back(ret);
        }
        for (const auto &rec : group.accountRecordings) {
            if (rec.account == kExtensionOwnerAccount) ++plan.report.counts.extensionOwnerRowsPromoted;
            if (rec.inActiveScope1) {
                plan.coordDeletes.push_back({1, rec.extension, rec.account, rec.service, rec.item, gkey.key,
                    rec.recordKind, rec.activeScope1Id.empty() ? rec.publicId : rec.activeScope1Id});
            }
            for (const auto &[sk, pid] : rec.v29Rows) {
                plan.v29Retirements.push_back({rec.extension, rec.account, rec.service, rec.item, gkey.key,
                    sk, rec.recordKind, pid});
            }
        }
        for (const auto &lst : group.accountListings) {
            if (lst.isMahafAccount) continue;
            if (lst.account == kExtensionOwnerAccount) ++plan.report.counts.extensionOwnerRowsPromoted;
            if (lst.inActiveScope1) {
                plan.coordDeletes.push_back({1, lst.extension, lst.account, lst.service, lst.item, gkey.key,
                    "listing", lst.activeScope1Id.empty() ? lst.publicId : lst.activeScope1Id});
            }
            for (const auto &[sk, pid] : lst.v29Rows) {
                plan.v29Retirements.push_back({lst.extension, lst.account, lst.service, lst.item, gkey.key,
                    sk, "listing", pid});
            }
        }

        for (const auto &col : group.provedCollisions) {
            const std::string &winner = col.key.recordKind == "recording" ? sg.keptRec : sg.targetPublicListing;
            std::vector<std::string> retired;
            for (const auto &id : col.allIds) {
                if (id != winner) retired.push_back(id);
            }
            std::ranges::sort(retired);
            retired.erase(std::ranges::unique(retired).begin(), retired.end());
            ++plan.report.counts.collisionGroupsResolved;
            plan.report.resolvedCollisions.push_back({
                col.key.extension, col.key.account, col.key.service, col.key.item,
                col.key.opaqueKey, col.key.recordKind, winner, std::move(retired), col.sourceAssignments
            });
        }
    }

    for (auto &ng : stagedNonListingGroups) {
        if (ng.blocked) continue;
        checkCancelled(cancelled);

        const auto &gkey = ng.gkey;
        const auto &sources = *ng.sources;

        std::map<std::string, std::string> compRep;
        for (const auto &id : ng.candIds) {
            const auto &canon = cachedSameAs(db, state, id, cancelled).canonical;
            compRep.try_emplace(canon, id);
        }
        const auto &keptCanon = cachedSameAs(db, state, ng.kept, cancelled).canonical;
        for (const auto &[canon, other] : compRep) {
            if (canon == keptCanon) continue;
            const auto chk = checkSameAsPair(db, state, ng.kept, other, cancelled);
            if (chk.status == EdgeCheck::Clear) {
                const std::string lo = std::min(ng.kept, other);
                const std::string hi = std::max(ng.kept, other);
                plan.links.push_back({lo, "same-as", hi, "accepted", std::string(identityConversionRule),
                                      chk.candidateSupersedes, {}});
            }
        }

        const std::string idTerm = gkey.targetService + "/" + gkey.targetItem + ":" + gkey.key;
        if (const auto profile = registeredServiceItem(gkey.targetService, gkey.targetItem);
            profile && profile->subject == gkey.recordKind) {
            if (!hasAnyIdentifiedByHead(db, ng.kept, idTerm, cancelled)) {
                plan.links.push_back({ng.kept, "identified-by", idTerm, "candidate",
                                      std::string(identityConversionRule), {}, {}});
                ++plan.report.counts.identifiedByLinksEmitted;
            }
        }

        if (!ng.scope0Id || *ng.scope0Id != ng.kept) {
            plan.coordUpserts.push_back({0, {}, {}, gkey.targetService, gkey.targetItem, gkey.key, gkey.recordKind, ng.kept,
                ng.scope0Id.value_or(std::string{})});
        }
        for (const auto &src : sources) {
            if (src.row.key.account == kExtensionOwnerAccount) ++plan.report.counts.extensionOwnerRowsPromoted;
            retireRow(src.row);
            for (const auto &syn : src.pairedSyntheticListings) retireRow(syn);
        }
        if (gkey.recordKind == "release") ++plan.report.counts.releasesRemapped;
        else if (gkey.recordKind == "artist") ++plan.report.counts.artistsRemappedPublic;
    }

    // Audit routable active playlist occurrences (non-queue playlists).
    {
        Query occs(db, R"(SELECT o.status, r.public_id, b.public_id
            FROM occurrence o
            JOIN playlist p ON p.playlist_rid=o.playlist_rid AND p.retired=0
            LEFT JOIN ops_queue_doc q ON q.playlist_rid=p.playlist_rid
            LEFT JOIN identity r ON r.rid=o.recording_rid
            LEFT JOIN identity b ON b.rid=o.bound_to_rid
            WHERE q.playlist_rid IS NULL AND o.current=1
            ORDER BY o.occurrence_rid ASC)");
        while (occs.next()) {
            checkCancelled(cancelled);
            if (occs.text(0) != "resolved") continue;
            const bool hasBound = !occs.null(2) && state.entityKindById.contains(occs.text(2));
            const bool hasRec = !occs.null(1) && state.entityKindById.contains(occs.text(1));
            if (hasBound || hasRec) ++plan.report.counts.playlistOccurrencesRoutable;
        }
    }

    // Deterministically sort and deduplicate all planned mutations and report arrays.
    std::ranges::sort(plan.mintListings);
    plan.mintListings.erase(std::ranges::unique(plan.mintListings).begin(), plan.mintListings.end());
    std::ranges::sort(plan.links);
    plan.links.erase(std::ranges::unique(plan.links).begin(), plan.links.end());
    std::ranges::sort(plan.chromaprints);
    plan.chromaprints.erase(std::ranges::unique(plan.chromaprints).begin(), plan.chromaprints.end());
    std::ranges::sort(plan.coordUpserts);
    plan.coordUpserts.erase(std::ranges::unique(plan.coordUpserts).begin(), plan.coordUpserts.end());
    std::ranges::sort(plan.coordDeletes);
    plan.coordDeletes.erase(std::ranges::unique(plan.coordDeletes).begin(), plan.coordDeletes.end());
    std::ranges::sort(plan.v29Retirements);
    plan.v29Retirements.erase(std::ranges::unique(plan.v29Retirements).begin(), plan.v29Retirements.end());

    plan.report.retiredV29Mappings = plan.v29Retirements;
    plan.report.retiredCoordMappings = plan.coordDeletes;
    for (const auto &up : plan.coordUpserts) {
        if (!up.previousId.empty() && up.previousId != up.targetId) {
            plan.report.retiredCoordMappings.push_back({
                up.scope, up.extension, up.account, up.service, up.item, up.opaqueKey, up.recordKind, up.previousId
            });
        }
    }
    std::ranges::sort(plan.report.retiredCoordMappings);
    plan.report.retiredCoordMappings.erase(
        std::ranges::unique(plan.report.retiredCoordMappings).begin(),
        plan.report.retiredCoordMappings.end());

    std::ranges::sort(plan.report.mergedRecordings, [](const auto &a, const auto &b) {
        return std::tie(a.key, a.kept, a.aliased) < std::tie(b.key, b.kept, b.aliased);
    });
    std::ranges::sort(plan.report.pairConflicts, [](const auto &a, const auto &b) {
        return std::tie(a.key, a.kept, a.conflicting) < std::tie(b.key, b.kept, b.conflicting);
    });
    std::ranges::sort(plan.report.resolvedCollisions, [](const auto &a, const auto &b) {
        return std::tie(a.extension, a.account, a.service, a.item, a.opaqueKey, a.recordKind, a.winner, a.sourceAssignments)
            < std::tie(b.extension, b.account, b.service, b.item, b.opaqueKey, b.recordKind, b.winner, b.sourceAssignments);
    });
    std::ranges::sort(plan.report.quarantinedReleases, [](const auto &a, const auto &b) {
        return std::tie(a.extension, a.account, a.opaqueKey, a.id) < std::tie(b.extension, b.account, b.opaqueKey, b.id);
    });
    std::ranges::sort(plan.report.retiredArtistLookups, [](const auto &a, const auto &b) {
        return std::tie(a.extension, a.account, a.service, a.item, a.opaqueKey, a.artistId)
            < std::tie(b.extension, b.account, b.service, b.item, b.opaqueKey, b.artistId);
    });
    std::ranges::sort(plan.report.unprovedRows, [](const auto &a, const auto &b) {
        return std::tie(a.extension, a.account, a.service, a.item, a.opaqueKey, a.recordKind, a.id)
            < std::tie(b.extension, b.account, b.service, b.item, b.opaqueKey, b.recordKind, b.id);
    });
    std::ranges::sort(plan.report.skipped, [](const auto &a, const auto &b) {
        return std::tie(a.extension, a.service, a.item, a.opaqueKey, a.recordKind, a.reason)
            < std::tie(b.extension, b.service, b.item, b.opaqueKey, b.recordKind, b.reason);
    });
    std::ranges::sort(plan.report.anomalies, [](const auto &a, const auto &b) {
        return std::tie(a.code, a.detail, a.ids) < std::tie(b.code, b.detail, b.ids);
    });
    plan.report.counts.anomalies = plan.report.anomalies.size();

    plan.report.plannedActions = static_cast<std::uint64_t>(
        plan.mintListings.size() + plan.links.size() + plan.chromaprints.size()
        + plan.coordUpserts.size() + plan.coordDeletes.size() + plan.v29Retirements.size());
    plan.report.alreadyConverted = (plan.report.plannedActions == 0 && !plan.report.appliedSentinels.empty());
    plan.report.planDigest = computePlanDigest(state.meta, state.schemaVersion, sortedManifests, plan);
    return plan;
}

std::string mintUnusedId(const Database &db, std::string_view kind, std::set<std::string> &mintedInRun)
{
    for (;;) {
        auto id = TypeId::mint(kind).format();
        if (!identityRow(db, id) && mintedInRun.insert(id).second) return id;
    }
}

void mergeInvalidation(CoreInvalidation &dst, const CoreInvalidation &src)
{
    dst.links.insert(dst.links.end(), src.links.begin(), src.links.end());
    dst.annotations.insert(dst.annotations.end(), src.annotations.begin(), src.annotations.end());
    dst.aliases.insert(dst.aliases.end(), src.aliases.begin(), src.aliases.end());
    dst.holdings.insert(dst.holdings.end(), src.holdings.begin(), src.holdings.end());
    if (src.trust) dst.trust = src.trust;
}

void dedupInvalidation(CoreInvalidation &inv)
{
    std::ranges::sort(inv.links);
    inv.links.erase(std::ranges::unique(inv.links).begin(), inv.links.end());
    std::ranges::sort(inv.annotations);
    inv.annotations.erase(std::ranges::unique(inv.annotations).begin(), inv.annotations.end());
    std::ranges::sort(inv.aliases);
    inv.aliases.erase(std::ranges::unique(inv.aliases).begin(), inv.aliases.end());
    std::ranges::sort(inv.holdings);
    inv.holdings.erase(std::ranges::unique(inv.holdings).begin(), inv.holdings.end());
}

QJsonArray toJsonArray(const std::vector<std::string> &values)
{
    QJsonArray arr;
    for (const auto &v : values) arr.append(QString::fromStdString(v));
    return arr;
}

} // namespace

QJsonObject extensionConversionReportJson(const ExtensionConversionReport &report)
{
    QJsonArray manifestsArr;
    for (const auto &m : report.manifestsLoaded) {
        manifestsArr.append(QJsonObject{
            {QStringLiteral("id"), QString::fromStdString(m.id)},
            {QStringLiteral("services"), toJsonArray(m.services)},
        });
    }

    const auto &c = report.counts;
    const QJsonObject countsObj{
        {QStringLiteral("recordings_preserved"), static_cast<qint64>(c.recordingsPreserved)},
        {QStringLiteral("recordings_merged_same_as"), static_cast<qint64>(c.recordingsMergedSameAs)},
        {QStringLiteral("observation_pair_conflict"), static_cast<qint64>(c.observationPairConflict)},
        {QStringLiteral("collision_groups_resolved"), static_cast<qint64>(c.collisionGroupsResolved)},
        {QStringLiteral("extension_owner_rows_promoted"), static_cast<qint64>(c.extensionOwnerRowsPromoted)},
        {QStringLiteral("unproved_account_rows"), static_cast<qint64>(c.unprovedAccountRows)},
        {QStringLiteral("listings_kept_public"), static_cast<qint64>(c.listingsKeptPublic)},
        {QStringLiteral("listings_minted_public"), static_cast<qint64>(c.listingsMintedPublic)},
        {QStringLiteral("listings_linked_same_as"), static_cast<qint64>(c.listingsLinkedSameAs)},
        {QStringLiteral("mahaf_account_listings_linked"), static_cast<qint64>(c.mahafAccountListingsLinked)},
        {QStringLiteral("releases_remapped"), static_cast<qint64>(c.releasesRemapped)},
        {QStringLiteral("releases_quarantined_olak"), static_cast<qint64>(c.releasesQuarantinedOlak)},
        {QStringLiteral("artists_remapped_public"), static_cast<qint64>(c.artistsRemappedPublic)},
        {QStringLiteral("artists_retired_fabricated"), static_cast<qint64>(c.artistsRetiredFabricated)},
        {QStringLiteral("artists_minted_local_credit"), static_cast<qint64>(c.artistsMintedLocalCredit)},
        {QStringLiteral("catalogue_metadata_emitted"), static_cast<qint64>(c.catalogueMetadataEmitted)},
        {QStringLiteral("listing_of_links_emitted"), static_cast<qint64>(c.listingOfLinksEmitted)},
        {QStringLiteral("identified_by_links_emitted"), static_cast<qint64>(c.identifiedByLinksEmitted)},
        {QStringLiteral("chromaprints_copied"), static_cast<qint64>(c.chromaprintsCopied)},
        {QStringLiteral("legacy_private_metadata_retained"), static_cast<qint64>(c.legacyPrivateMetadataRetained)},
        {QStringLiteral("legacy_private_images_flagged"), static_cast<qint64>(c.legacyPrivateImagesFlagged)},
        {QStringLiteral("queue_uris_checked_unchanged"), static_cast<qint64>(c.queueUrisCheckedUnchanged)},
        {QStringLiteral("playlist_occurrences_routable"), static_cast<qint64>(c.playlistOccurrencesRoutable)},
        {QStringLiteral("skipped_unmapped"), static_cast<qint64>(c.skippedUnmapped)},
        {QStringLiteral("skipped_invalid_key"), static_cast<qint64>(c.skippedInvalidKey)},
        {QStringLiteral("anomalies"), static_cast<qint64>(c.anomalies)},
    };

    QJsonArray mergedArr;
    for (const auto &m : report.mergedRecordings) {
        mergedArr.append(QJsonObject{
            {QStringLiteral("kept"), QString::fromStdString(m.kept)},
            {QStringLiteral("aliased"), QString::fromStdString(m.aliased)},
            {QStringLiteral("key"), QString::fromStdString(m.key)},
        });
    }
    QJsonArray conflictsArr;
    for (const auto &pc : report.pairConflicts) {
        conflictsArr.append(QJsonObject{
            {QStringLiteral("key"), QString::fromStdString(pc.key)},
            {QStringLiteral("kept"), QString::fromStdString(pc.kept)},
            {QStringLiteral("conflicting"), toJsonArray(pc.conflicting)},
            {QStringLiteral("annotations"), toJsonArray(pc.annotations)},
        });
    }
    QJsonArray collisionsArr;
    for (const auto &rc : report.resolvedCollisions) {
        QJsonArray assignsArr;
        for (const auto &sa : rc.sourceAssignments) {
            QJsonObject entry{
                {QStringLiteral("public_id"), QString::fromStdString(sa.publicId)},
            };
            if (sa.subjectKind.has_value()) {
                entry.insert(QStringLiteral("subject_kind"), static_cast<qint64>(*sa.subjectKind));
            }
            assignsArr.append(std::move(entry));
        }
        collisionsArr.append(QJsonObject{
            {QStringLiteral("extension"), QString::fromStdString(rc.extension)},
            {QStringLiteral("account"), QString::fromStdString(rc.account)},
            {QStringLiteral("service"), QString::fromStdString(rc.service)},
            {QStringLiteral("item"), QString::fromStdString(rc.item)},
            {QStringLiteral("opaque_key"), QString::fromStdString(rc.opaqueKey)},
            {QStringLiteral("record_kind"), QString::fromStdString(rc.recordKind)},
            {QStringLiteral("winner"), QString::fromStdString(rc.winner)},
            {QStringLiteral("retired_ids"), toJsonArray(rc.retiredIds)},
            {QStringLiteral("source_assignments"), assignsArr},
        });
    }
    QJsonArray retiredV29Arr;
    for (const auto &r : report.retiredV29Mappings) {
        retiredV29Arr.append(QJsonObject{
            {QStringLiteral("extension"), QString::fromStdString(r.extension)},
            {QStringLiteral("account"), QString::fromStdString(r.account)},
            {QStringLiteral("service"), QString::fromStdString(r.service)},
            {QStringLiteral("item"), QString::fromStdString(r.item)},
            {QStringLiteral("opaque_key"), QString::fromStdString(r.opaqueKey)},
            {QStringLiteral("subject_kind"), static_cast<qint64>(r.subjectKind)},
            {QStringLiteral("record_kind"), QString::fromStdString(r.recordKind)},
            {QStringLiteral("public_id"), QString::fromStdString(r.publicId)},
        });
    }
    QJsonArray retiredCoordsArr;
    for (const auto &r : report.retiredCoordMappings) {
        retiredCoordsArr.append(QJsonObject{
            {QStringLiteral("scope"), r.scope},
            {QStringLiteral("extension"), QString::fromStdString(r.extension)},
            {QStringLiteral("account"), QString::fromStdString(r.account)},
            {QStringLiteral("service"), QString::fromStdString(r.service)},
            {QStringLiteral("item"), QString::fromStdString(r.item)},
            {QStringLiteral("opaque_key"), QString::fromStdString(r.opaqueKey)},
            {QStringLiteral("record_kind"), QString::fromStdString(r.recordKind)},
            {QStringLiteral("public_id"), QString::fromStdString(r.publicId)},
        });
    }
    QJsonArray quarantinedArr;
    for (const auto &qr : report.quarantinedReleases) {
        quarantinedArr.append(QJsonObject{
            {QStringLiteral("id"), QString::fromStdString(qr.id)},
            {QStringLiteral("extension"), QString::fromStdString(qr.extension)},
            {QStringLiteral("account"), QString::fromStdString(qr.account)},
            {QStringLiteral("opaque_key"), QString::fromStdString(qr.opaqueKey)},
            {QStringLiteral("reason"), QString::fromStdString(qr.reason)},
        });
    }
    QJsonArray retiredArtistsArr;
    for (const auto &ra : report.retiredArtistLookups) {
        retiredArtistsArr.append(QJsonObject{
            {QStringLiteral("extension"), QString::fromStdString(ra.extension)},
            {QStringLiteral("account"), QString::fromStdString(ra.account)},
            {QStringLiteral("service"), QString::fromStdString(ra.service)},
            {QStringLiteral("item"), QString::fromStdString(ra.item)},
            {QStringLiteral("opaque_key"), QString::fromStdString(ra.opaqueKey)},
            {QStringLiteral("artist_id"), QString::fromStdString(ra.artistId)},
            {QStringLiteral("reason"), QString::fromStdString(ra.reason)},
        });
    }
    QJsonArray unprovedArr;
    for (const auto &ur : report.unprovedRows) {
        unprovedArr.append(QJsonObject{
            {QStringLiteral("id"), QString::fromStdString(ur.id)},
            {QStringLiteral("extension"), QString::fromStdString(ur.extension)},
            {QStringLiteral("account"), QString::fromStdString(ur.account)},
            {QStringLiteral("service"), QString::fromStdString(ur.service)},
            {QStringLiteral("item"), QString::fromStdString(ur.item)},
            {QStringLiteral("opaque_key"), QString::fromStdString(ur.opaqueKey)},
            {QStringLiteral("record_kind"), QString::fromStdString(ur.recordKind)},
            {QStringLiteral("reason"), QString::fromStdString(ur.reason)},
        });
    }
    QJsonArray skippedArr;
    for (const auto &sk : report.skipped) {
        skippedArr.append(QJsonObject{
            {QStringLiteral("extension"), QString::fromStdString(sk.extension)},
            {QStringLiteral("service"), QString::fromStdString(sk.service)},
            {QStringLiteral("item"), QString::fromStdString(sk.item)},
            {QStringLiteral("opaque_key"), QString::fromStdString(sk.opaqueKey)},
            {QStringLiteral("record_kind"), QString::fromStdString(sk.recordKind)},
            {QStringLiteral("reason"), QString::fromStdString(sk.reason)},
        });
    }
    QJsonArray anomaliesArr;
    for (const auto &an : report.anomalies) {
        anomaliesArr.append(QJsonObject{
            {QStringLiteral("code"), QString::fromStdString(an.code)},
            {QStringLiteral("detail"), QString::fromStdString(an.detail)},
            {QStringLiteral("ids"), toJsonArray(an.ids)},
        });
    }

    return QJsonObject{
        {QStringLiteral("ok"), true},
        {QStringLiteral("schema"), QString::fromStdString(report.schema)},
        {QStringLiteral("mode"), QString::fromStdString(report.mode)},
        {QStringLiteral("core_path"), QString::fromStdString(report.corePath)},
        {QStringLiteral("schema_version"), report.schemaVersion},
        {QStringLiteral("frontier_before"), static_cast<qint64>(report.frontierBefore)},
        {QStringLiteral("frontier_after"), static_cast<qint64>(report.frontierAfter)},
        {QStringLiteral("plan_digest"), QString::fromStdString(report.planDigest)},
        {QStringLiteral("planned_actions"), static_cast<qint64>(report.plannedActions)},
        {QStringLiteral("already_converted"), report.alreadyConverted},
        {QStringLiteral("changed"), report.changed},
        {QStringLiteral("replayed"), report.replayed},
        {QStringLiteral("live_instance_detected"), report.liveInstanceDetected},
        {QStringLiteral("report_truncated"), report.reportTruncated},
        {QStringLiteral("applied_sentinels"), toJsonArray(report.appliedSentinels)},
        {QStringLiteral("manifests_loaded"), manifestsArr},
        {QStringLiteral("counts"), countsObj},
        {QStringLiteral("merged_recordings"), mergedArr},
        {QStringLiteral("pair_conflicts"), conflictsArr},
        {QStringLiteral("resolved_collisions"), collisionsArr},
        {QStringLiteral("retired_v29_mappings"), retiredV29Arr},
        {QStringLiteral("retired_coord_mappings"), retiredCoordsArr},
        {QStringLiteral("quarantined_releases"), quarantinedArr},
        {QStringLiteral("retired_artist_lookups"), retiredArtistsArr},
        {QStringLiteral("unproved_rows"), unprovedArr},
        {QStringLiteral("skipped"), skippedArr},
        {QStringLiteral("anomalies"), anomaliesArr},
    };
}

std::string formatExtensionConversionTable(const ExtensionConversionReport &report)
{
    std::ostringstream out;
    out << "identity convert-extension-observations (" << report.mode << ")\n";
    out << "  core_path: " << report.corePath << "\n";
    out << "  schema_version: " << report.schemaVersion << "\n";
    out << "  frontier: " << report.frontierBefore << " -> " << report.frontierAfter << "\n";
    out << "  plan_digest: " << report.planDigest << "\n";
    out << "  planned_actions: " << report.plannedActions << "\n";
    if (report.mode == "apply") {
        out << "  changed: " << (report.changed ? "true" : "false")
            << " replayed: " << (report.replayed ? "true" : "false") << "\n";
    } else if (report.alreadyConverted) {
        out << "  status: already converted\n";
    }
    if (report.liveInstanceDetected) {
        out << "  warning: live instance detected; plan_digest may become stale before apply\n";
    }
    if (report.reportTruncated) {
        out << "  report_truncated: true (detail arrays bounded; counts and plan_digest remain exact)\n";
    }
    const auto &c = report.counts;
    out << "  recordings: preserved=" << c.recordingsPreserved
        << " merged_same_as=" << c.recordingsMergedSameAs
        << " pair_conflicts=" << c.observationPairConflict << "\n";
    out << "  listings: kept_public=" << c.listingsKeptPublic
        << " minted_public=" << c.listingsMintedPublic
        << " linked_same_as=" << c.listingsLinkedSameAs
        << " mahaf_account_linked=" << c.mahafAccountListingsLinked << "\n";
    out << "  collisions_resolved: " << c.collisionGroupsResolved
        << " extension_owner_promoted: " << c.extensionOwnerRowsPromoted
        << " unproved_account_rows: " << c.unprovedAccountRows << "\n";
    out << "  releases: remapped=" << c.releasesRemapped
        << " quarantined_olak=" << c.releasesQuarantinedOlak << "\n";
    out << "  artists: remapped_public=" << c.artistsRemappedPublic
        << " retired_fabricated=" << c.artistsRetiredFabricated << "\n";
    out << "  links: listing_of=" << c.listingOfLinksEmitted
        << " identified_by=" << c.identifiedByLinksEmitted
        << " chromaprints_copied=" << c.chromaprintsCopied << "\n";
    out << "  retained: private_metadata=" << c.legacyPrivateMetadataRetained
        << " private_images_flagged=" << c.legacyPrivateImagesFlagged
        << " queue_uris=" << c.queueUrisCheckedUnchanged
        << " playlist_occurrences=" << c.playlistOccurrencesRoutable << "\n";
    out << "  skipped: unmapped=" << c.skippedUnmapped
        << " invalid_key=" << c.skippedInvalidKey
        << " anomalies=" << c.anomalies << "\n";
    return out.str();
}

std::string serializeBoundedConversionReportJson(const ExtensionConversionReport &report, std::size_t maxBytes)
{
    const auto encode = [](const ExtensionConversionReport &candidate) -> std::string {
        return QJsonDocument(extensionConversionReportJson(candidate))
            .toJson(QJsonDocument::Compact)
            .toStdString();
    };
    std::string full = encode(report);
    if (full.size() <= maxBytes) return full;

    const auto makeBounded = [&](std::size_t limit) -> ExtensionConversionReport {
        ExtensionConversionReport bounded = report;
        bounded.reportTruncated = true;
        const auto cap = [limit](auto &vec) {
            if (vec.size() > limit) vec.resize(limit);
        };
        cap(bounded.mergedRecordings);
        cap(bounded.pairConflicts);
        cap(bounded.resolvedCollisions);
        cap(bounded.retiredV29Mappings);
        cap(bounded.retiredCoordMappings);
        cap(bounded.quarantinedReleases);
        cap(bounded.retiredArtistLookups);
        cap(bounded.unprovedRows);
        cap(bounded.skipped);
        cap(bounded.anomalies);
        return bounded;
    };

    const std::size_t maxLen = std::max({
        report.mergedRecordings.size(),
        report.pairConflicts.size(),
        report.resolvedCollisions.size(),
        report.retiredV29Mappings.size(),
        report.retiredCoordMappings.size(),
        report.quarantinedReleases.size(),
        report.retiredArtistLookups.size(),
        report.unprovedRows.size(),
        report.skipped.size(),
        report.anomalies.size(),
    });

    std::string zeroJson = encode(makeBounded(0));
    if (zeroJson.size() > maxBytes) {
        auto minimal = makeBounded(0);
        while (!minimal.appliedSentinels.empty() && zeroJson.size() > maxBytes) {
            minimal.appliedSentinels.erase(minimal.appliedSentinels.begin());
            zeroJson = encode(minimal);
        }
        if (zeroJson.size() > maxBytes) {
            detail::fail(CoreErrorCode::ResourceRefused, "Conversion report summary exceeds maximum receipt size budget");
        }
        return zeroJson;
    }

    std::size_t lo = 0;
    std::size_t hi = maxLen;
    std::string best = std::move(zeroJson);
    while (lo < hi) {
        const std::size_t mid = lo + (hi - lo + 1) / 2;
        std::string candidate = encode(makeBounded(mid));
        if (candidate.size() <= maxBytes) {
            lo = mid;
            best = std::move(candidate);
        } else {
            hi = mid - 1;
        }
    }
    return best;
}

namespace detail {

ExtensionConversionReport planExtensionObservationConversion(
    const Database &db,
    const std::filesystem::path &coreFilePath,
    const std::vector<ExtensionConversionManifest> &manifests,
    bool liveInstanceDetected,
    const std::function<bool()> &cancelled)
{
    return buildConversionPlan(db, coreFilePath, manifests, liveInstanceDetected, cancelled).report;
}

CoreCommandOutcome executeExtensionObservationConversion(
    const Database &db,
    const std::filesystem::path &coreFilePath,
    const ConvertExtensionObservations &command,
    const std::function<bool()> &cancelled,
    CatalogueCommit &commit)
{
    if (!isValidConversionDigest(command.confirmDigest)) {
        fail(CoreErrorCode::Rejected, "Invalid conversion confirm digest");
    }

    auto plan = buildConversionPlan(db, coreFilePath, command.manifests, false, cancelled);
    if (plan.report.planDigest != command.confirmDigest) {
        fail(CoreErrorCode::StaleRevision,
            "Conversion plan digest mismatch: store state or manifests changed since dry-run");
    }

    const auto installation = readInstallation(db);
    const std::int64_t atMs = command.at > 0
        ? command.at
        : std::max<std::int64_t>(0, QDateTime::currentMSecsSinceEpoch());

    // Resolve symbolic minted listing targets to fresh unused TypeIDs.
    std::set<std::string> mintedInRun;
    std::map<std::string, std::string, std::less<>> symbolToRealId;
    for (const auto &mint : plan.mintListings) {
        checkCancelled(cancelled);
        symbolToRealId.emplace(mint.symbol, mintUnusedId(db, "listing", mintedInRun));
    }
    const auto resolveTarget = [&](const std::string &id) -> std::string {
        if (const auto it = symbolToRealId.find(id); it != symbolToRealId.end()) return it->second;
        return id;
    };

    // Build all MDM records in strict dependency order: entities -> evidence -> links.
    struct EncodedRecord {
        RecordKind kind;
        Bytes body;
    };
    struct PendingChromaprintIndex {
        std::string listingId;
        std::string evidenceId;
        std::uint32_t algorithm = 2;
        std::uint64_t durationMs = 0;
        Bytes fingerprint;
    };

    std::vector<EncodedRecord> orderedRecords;
    orderedRecords.reserve(plan.mintListings.size() + plan.chromaprints.size() + plan.links.size());

    // 1. Minted public listings.
    for (const auto &mint : plan.mintListings) {
        checkCancelled(cancelled);
        auto body = object();
        setMember(body, "id", stringValue(resolveTarget(mint.symbol)));
        setMember(body, "service", stringValue(mint.service));
        setMember(body, "key", stringValue(mint.key));
        setMember(body, "scope", stringValue("public"));
        checkRecordShape(RecordKind::Listing, body, Carrier::Mlb, ValueProfile::Muzaiten);
        checkSemanticRecord(RecordKind::Listing, body);
        orderedRecords.push_back({RecordKind::Listing, encodeRecord(body)});
    }

    // 2. Copied chromaprint/1 evidence records.
    std::vector<PendingChromaprintIndex> pendingChromaprintIndexes;
    pendingChromaprintIndexes.reserve(plan.chromaprints.size());
    for (const auto &fp : plan.chromaprints) {
        checkCancelled(cancelled);
        const std::string listingId = resolveTarget(fp.targetListing);
        const std::string evId = mintUnusedId(db, "evidence", mintedInRun);
        auto val = object();
        setMember(val, "algorithm", Value{static_cast<std::uint64_t>(fp.algorithm)});
        setMember(val, "duration_ms", Value{fp.durationMs});
        setMember(val, "fingerprint", Value{fp.fingerprint});

        auto body = object();
        setMember(body, "id", stringValue(evId));
        setMember(body, "subject", stringValue(listingId));
        setMember(body, "kind", stringValue("chromaprint/1"));
        setMember(body, "method", stringValue("derived"));
        setMember(body, "at", signedInteger(atMs));
        setMember(body, "origin", stringValue(installation.writerOrigin));
        setMember(body, "attribution", object());
        setMember(body, "value", std::move(val));
        checkRecordShape(RecordKind::Evidence, body, Carrier::Mlb, ValueProfile::Muzaiten);
        checkSemanticRecord(RecordKind::Evidence, body);
        orderedRecords.push_back({RecordKind::Evidence, encodeRecord(body)});
        pendingChromaprintIndexes.push_back({listingId, evId, fp.algorithm, fp.durationMs, fp.fingerprint});
    }

    // 3. Links (listing-of, same-as, identified-by).
    for (const auto &lnk : plan.links) {
        checkCancelled(cancelled);
        std::string from = resolveTarget(lnk.from);
        std::string to = lnk.relation == "identified-by" ? lnk.to : resolveTarget(lnk.to);
        if (lnk.relation == "same-as" && from > to) std::swap(from, to);

        const std::string linkId = mintUnusedId(db, "link", mintedInRun);
        auto body = object();
        setMember(body, "id", stringValue(linkId));
        setMember(body, "origin", stringValue(installation.writerOrigin));
        setMember(body, "at", signedInteger(atMs));
        setMember(body, "supersedes", stringArray(lnk.supersedes));
        setMember(body, "from", stringValue(from));
        setMember(body, "relation", stringValue(lnk.relation));
        setMember(body, "to", stringValue(to));
        setMember(body, "state", stringValue(lnk.state));
        setMember(body, "rule", stringValue(lnk.rule));
        if (!lnk.privateDerived.empty()) {
            setMember(body, "sensitivity", stringValue("private-derived"));
            setMember(body, "private_derived", stringValue(resolveTarget(lnk.privateDerived)));
        }
        checkRecordShape(RecordKind::Link, body, Carrier::Mlb, ValueProfile::Muzaiten);
        checkSemanticRecord(RecordKind::Link, body);
        orderedRecords.push_back({RecordKind::Link, encodeRecord(body)});
    }

    // Admit ordered records in dependency-closed chunks inside the caller's single Transaction.
    commit = {installation.frontier, false, {}, {}};
    std::size_t idx = 0;
    while (idx < orderedRecords.size()) {
        checkCancelled(cancelled);
        std::vector<CatalogueRecord> chunk;
        std::size_t chunkBytes = 0;
        while (idx < orderedRecords.size()) {
            const auto &rec = orderedRecords[idx];
            if (!chunk.empty() && (chunk.size() >= kChunkMaxRecords || chunkBytes + rec.body.size() > kChunkMaxBytes))
                break;
            chunk.push_back({rec.kind, rec.body});
            chunkBytes += rec.body.size();
            ++idx;
        }
        const auto chunkCommit = acceptCatalogue(
            db, {{Carrier::Mlb, installation.writerOrigin, {}, {}}, chunk}, cancelled);
        commit.frontier = chunkCommit.frontier;
        commit.changed |= chunkCommit.changed;
        mergeInvalidation(commit.invalidation, chunkCommit.invalidation);
        commit.changedListingInstances.insert(commit.changedListingInstances.end(),
            chunkCommit.changedListingInstances.begin(), chunkCommit.changedListingInstances.end());
    }
    dedupInvalidation(commit.invalidation);

    // Update operational chromaprint index for copied fingerprints.
    for (const auto &entry : pendingChromaprintIndexes) {
        checkCancelled(cancelled);
        const auto listingRid = identityRow(db, entry.listingId);
        const auto evRid = identityRow(db, entry.evidenceId);
        if (listingRid && evRid) {
            upsertChromaprintIndex(db, *listingRid, *evRid, entry.algorithm, entry.durationMs,
                ByteView(entry.fingerprint));
        }
    }

    // Apply operational lookup updates atomically inside the same Transaction.
    // ops_observation_identity_v29 remains immutable; retirements are recorded in ops_observation_identity_v29_retired.
    bool opsChanged = false;
    for (const auto &ret : plan.v29Retirements) {
        checkCancelled(cancelled);
        Query stmt(db, R"(INSERT INTO ops_observation_identity_v29_retired(
                extension,account,service,item,opaque_key,subject_kind,record_kind)
            VALUES(?1,?2,?3,?4,?5,?6,?7)
            ON CONFLICT DO NOTHING)",
            ret.extension, ret.account, ret.service, ret.item,
            ret.opaqueKey, static_cast<RowId>(ret.subjectKind), ret.recordKind);
        stmt.next();
        if (stmt.changes() > 0) opsChanged = true;
    }
    for (const auto &del : plan.coordDeletes) {
        checkCancelled(cancelled);
        // A bound occurrence still needs the original owner after conversion.
        // Keep only the owner proof, never a second active lookup coordinate.
        if (del.scope == 1 && del.recordKind == "listing") {
            write(db, R"(INSERT OR IGNORE INTO ops_retired_listing_owner
                SELECT public_id,extension,account FROM ops_observation_identity
                WHERE scope=1 AND extension=?1 AND account=?2 AND service=?3 AND item=?4
                  AND opaque_key=?5 AND record_kind='listing' AND public_id=?6)",
                del.extension, del.account, del.service, del.item, del.opaqueKey, del.publicId);
        }
        Query stmt(db, R"(DELETE FROM ops_observation_identity
            WHERE scope=?1 AND extension=?2 AND account=?3 AND service=?4 AND item=?5
              AND opaque_key=?6 AND record_kind=?7)",
            static_cast<RowId>(del.scope), del.extension, del.account, del.service,
            del.item, del.opaqueKey, del.recordKind);
        stmt.next();
        if (stmt.changes() > 0) opsChanged = true;
    }
    for (const auto &up : plan.coordUpserts) {
        checkCancelled(cancelled);
        const std::string realTarget = resolveTarget(up.targetId);
        Query stmt(db, R"(INSERT INTO ops_observation_identity(
                scope,extension,account,service,item,opaque_key,record_kind,public_id)
            VALUES(?1,?2,?3,?4,?5,?6,?7,?8)
            ON CONFLICT(scope,extension,account,service,item,opaque_key,record_kind)
            DO UPDATE SET public_id=excluded.public_id)",
            static_cast<RowId>(up.scope), up.extension, up.account, up.service,
            up.item, up.opaqueKey, up.recordKind, realTarget);
        stmt.next();
        if (stmt.changes() > 0) opsChanged = true;
    }

    // Resolve any symbolic IDs in report fields before serializing receipt.
    for (auto &rc : plan.report.resolvedCollisions) {
        rc.winner = resolveTarget(rc.winner);
        for (auto &rid : rc.retiredIds) rid = resolveTarget(rid);
    }

    const bool totalChanged = commit.changed || opsChanged;
    const std::uint64_t frontierAfter = readInstallation(db).frontier;
    const std::string sentinel = std::string(identityConversionSentinelPrefix) + plan.report.planDigest;
    write(db, R"(INSERT INTO ops_observation_identity_conversion(
            plan_digest,sentinel_id,applied_at,frontier_after)
        VALUES(?1,?2,?3,?4)
        ON CONFLICT(plan_digest) DO NOTHING)",
        plan.report.planDigest, sentinel, static_cast<RowId>(atMs), static_cast<RowId>(frontierAfter));
    plan.report.mode = "apply";
    plan.report.frontierAfter = frontierAfter;
    plan.report.changed = totalChanged;
    plan.report.replayed = false;
    if (std::ranges::find(plan.report.appliedSentinels, sentinel) == plan.report.appliedSentinels.end()) {
        plan.report.appliedSentinels.push_back(sentinel);
        std::ranges::sort(plan.report.appliedSentinels);
    }

    const std::string reportJson = serializeBoundedConversionReportJson(
        plan.report, conversionReceiptMaxTotalReportBytes);

    CoreCommandOutcome outcome{frontierAfter, totalChanged, false, {}};
    outcome.conversion = ConversionReceipt{
        plan.report.planDigest,
        plan.report.frontierBefore,
        frontierAfter,
        plan.report.plannedActions,
        reportJson,
    };
    return outcome;
}

std::optional<std::string> lookupActiveV29Observation(
    const Database &db,
    const ExtensionCatalogue::ObservationIdentity &key,
    const char *context,
    bool hasRetirementTable,
    std::string_view extension,
    std::string_view account,
    std::string_view service,
    std::string_view item,
    std::string_view opaqueKey,
    std::string_view recordKind)
{
    std::vector<std::pair<RowId, std::string>> rows;
    if (hasRetirementTable) {
        Query legacy(db, R"(SELECT v.subject_kind, v.public_id FROM ops_observation_identity_v29 v
            WHERE v.extension=?1 AND v.account=?2 AND v.service=?3 AND v.item=?4 AND v.opaque_key=?5
                AND v.record_kind=?6
                AND NOT EXISTS (
                    SELECT 1 FROM ops_observation_identity_v29_retired r
                    WHERE r.extension=v.extension AND r.account=v.account
                      AND r.service=v.service AND r.item=v.item
                      AND r.opaque_key=v.opaque_key AND r.subject_kind=v.subject_kind
                      AND r.record_kind=v.record_kind
                )
            ORDER BY v.subject_kind ASC)",
            extension, account, service, item, opaqueKey, recordKind);
        while (legacy.next()) {
            rows.emplace_back(legacy.integer(0), std::string(legacy.text(1)));
        }
    } else {
        Query legacy(db, R"(SELECT subject_kind, public_id FROM ops_observation_identity_v29
            WHERE extension=?1 AND account=?2 AND service=?3 AND item=?4 AND opaque_key=?5
                AND record_kind=?6
            ORDER BY subject_kind ASC)",
            extension, account, service, item, opaqueKey, recordKind);
        while (legacy.next()) {
            rows.emplace_back(legacy.integer(0), std::string(legacy.text(1)));
        }
    }
    if (rows.empty()) return std::nullopt;
    if (rows.size() > 1) {
        recordObservationCollisionRefusal(context, key);
        fail(CoreErrorCode::Rejected, "observation_identity_collision");
    }
    return rows.front().second;
}

} // namespace detail
} // namespace muzaiten::domain

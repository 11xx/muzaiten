#include "domain/CoreViewsInternal.h"
#include "domain/DomainCommands.h"

#include "musicdata/RecordMerge.h"
#include "musicdata/RecordReferences.h"
#include "musicdata/TypeId.h"
#include "native/Fs.h"

#include <algorithm>
#include <format>
#include <set>

namespace muzaiten::domain::detail {

bool coreCatalogueOwnerKind(std::string_view kind)
{
    return musicdata::oneOf(kind, "artist|work|release_group|release|recording|listing|connection|file|artwork|mark|collection|member|track");
}

void indexPortableListingKey(const Database &db, RowId listing, const musicdata::Value &body)
{
    using namespace musicdata;
    const auto scope = textMember(body, "scope");
    const auto service = textMember(body, "service");
    const auto key = textMember(body, "key");
    if (service.empty() || key.empty()) return;
    if (scope == "account") {
        const auto instance = textMember(body, "instance");
        if (instance.empty()) return;
        write(db, R"(INSERT INTO ops_portable_listing_key VALUES(?1,?2,?3,?4)
            ON CONFLICT(rid) DO UPDATE SET service=excluded.service,instance=excluded.instance,opaque_key=excluded.opaque_key)",
            listing, service, instance, key);
    } else if (scope == "public") {
        write(db, R"(INSERT INTO ops_portable_listing_key VALUES(?1,?2,'',?3)
            ON CONFLICT(rid) DO UPDATE SET service=excluded.service,instance='',opaque_key=excluded.opaque_key)",
            listing, service, key);
    }
}

void indexFileLocator(const Database &db, RowId fileRid, const musicdata::Value &body)
{
    using namespace musicdata;
    const auto locator = textMember(body, "locator");
    if (locator.empty()) {
        write(db, "DELETE FROM ops_file_locator WHERE file_rid=?1", fileRid);
        return;
    }
    const auto native = native::localPathFromFileUrl(locator);
    if (!native || native->empty()) {
        write(db, "DELETE FROM ops_file_locator WHERE file_rid=?1", fileRid);
        return;
    }
    write(db, R"(INSERT INTO ops_file_locator VALUES(?1,?2)
        ON CONFLICT(file_rid) DO UPDATE SET native_path=excluded.native_path)",
        fileRid, *native);
}

namespace {

using namespace musicdata;
using enum RecordKind;
constexpr std::size_t valueBudget = 16 * 1024 * 1024;

bool entityKind(RecordKind kind)
{
    return kind >= Artist && kind <= Member && kind != Mark;
}

void requireCatalogue(bool condition, const char *detail)
{
    if (!condition) fail(CoreErrorCode::Rejected, detail);
}

void validateSource(const CatalogueSource &source)
{
    requireCatalogue(source.carrier == Carrier::Mlb || source.carrier == Carrier::Mhm || source.carrier == Carrier::Mzt,
        "Unknown catalogue source carrier");
    requireCatalogue(source.profile == ValueProfile::Core || source.profile == ValueProfile::Muzaiten,
        "Unknown catalogue value profile");
    const auto coordinate = [](std::string_view value, std::string_view kind) {
        return value.empty() || TypeId::parse(value).prefix == kind;
    };
    requireCatalogue(coordinate(source.origin, "origin") && coordinate(source.exportGeneration, "generation")
            && coordinate(source.playlist, "playlist") && (source.playlist.empty() || source.carrier == Carrier::Mzt),
        "Invalid catalogue source coordinates");
}

std::string_view heldKind(const Query &row)
{
    if (!row.null(1)) return row.text(1);
    return row.null(2) ? std::string_view{} : "track";
}

class Admission {
public:
    Admission(const Database &database, const CatalogueSource &provenance, const std::function<bool()> &stop)
        : db(database), source(provenance), cancelled(stop), budget(stop)
    {
        Query last(db, "SELECT COALESCE(max(rid),0) FROM identity");
        if (last.next()) lastHeld = last.integer(0);
    }

    void add(const CatalogueRecord &record);
    bool changed() const { return dirty; }
    std::vector<std::string> changedListingInstances;

    std::optional<std::vector<std::string>> changedReleases() const
    {
        if (unlistedChange) return std::nullopt;
        return std::vector<std::string>(releases.begin(), releases.end());
    }

    CoreInvalidation project()
    {
        auto scope = reprojectGraph(db, changes, budget);
        scope.holdings.assign(witnesses.begin(), witnesses.end());
        return scope;
    }

private:
    RowId intern(std::string_view id, std::string_view expected);
    RowId identify(std::string_view id, std::string_view kind);
    RowId anchor(std::string_view id) const;
    bool heldOwner(RowId rid) const;
    void references(RecordKind kind, const Value &body);
    void save(RowId rid, std::string_view kind, ByteView raw);
    void entity(RecordKind kind, Value &body, std::string_view id, ByteView raw);
    void trackOwners(RowId release, const Value &body);
    void indexTracks(RowId release, const Value &body);
    void checkMember(const Value &body) const;
    void revisitListing(RowId listing);
    void assertion(RecordKind kind, Value &body, std::string_view id, ByteView raw);
    void indexRevision(RecordKind kind, RowId rid, const Value &body, bool inserted);
    void indexEvidence(RowId rid, const Value &body);
    void checkCollectionReading(const Value &body) const;
    void indexExtension(RowId rid, const Value &body, std::optional<Digest> anonymous);
    void claim(RowId subject, std::string_view id, std::string_view field, const Value &value);

    const Database &db;
    const CatalogueSource &source;
    const std::function<bool()> &cancelled;
    GraphBudget budget;
    GraphChanges changes;
    std::set<std::string> witnesses;
    // No file can depend on a release admitted with this batch.
    std::set<std::string> releases;
    RowId lastHeld = 0;
    bool unlistedChange = false;
    bool dirty = false;
};

// Internal references can be unheld. A later holding at their ID must
// satisfy the recorded kind. Principal IDs remain assertions, never trust.
RowId Admission::intern(std::string_view id, std::string_view expected)
{
    Query row(db, R"(SELECT i.rid,r.kind,t.track_rid,i.required_kind
        FROM identity i LEFT JOIN record r USING(rid) LEFT JOIN track_owner t ON t.track_rid=i.rid
        WHERE i.public_id=?1)", id);
    if (row.next()) {
        requireCatalogue((heldKind(row).empty() || heldKind(row) == expected)
            && (row.null(3) || row.text(3) == expected), "ID-KIND");
        if (row.null(3))
            write(db, "UPDATE identity SET required_kind=?1 WHERE rid=?2", expected, row.integer(0));
        return row.integer(0);
    }
    write(db, "INSERT INTO identity(public_id,required_kind) VALUES(?1,?2)", id, expected);
    return db.inserted();
}

RowId Admission::identify(std::string_view id, std::string_view kind)
{
    Query row(db, R"(SELECT i.rid,r.kind,t.track_rid,i.required_kind
        FROM identity i LEFT JOIN record r USING(rid) LEFT JOIN track_owner t ON t.track_rid=i.rid
        WHERE i.public_id=?1)", id);
    if (!row.next()) {
        write(db, "INSERT INTO identity(public_id) VALUES(?1)", id);
        return db.inserted();
    }
    requireCatalogue((heldKind(row).empty() || heldKind(row) == kind)
        && (row.null(3) || row.text(3) == kind), "ID-KIND");
    return row.integer(0);
}

RowId Admission::anchor(std::string_view id) const
{
    const auto kind = prefix(id);
    requireCatalogue(coreCatalogueOwnerKind(kind), "Unsupported Core owner kind");
    Query row(db, R"(SELECT i.rid,COALESCE(e.kind, CASE WHEN r.kind='mark' THEN 'mark' END),t.track_rid
        FROM identity i LEFT JOIN entity e USING(rid) LEFT JOIN record r USING(rid) LEFT JOIN track t ON t.track_rid=i.rid
        WHERE i.public_id=?1)", id);
    requireCatalogue(row.next() && heldKind(row) == kind, "Core owner is unheld");
    return row.integer(0);
}

bool Admission::heldOwner(RowId rid) const
{
    return Query(db, R"(SELECT 1 FROM entity WHERE rid=?1 UNION ALL
        SELECT 1 FROM track WHERE track_rid=?1 UNION ALL
        SELECT 1 FROM record WHERE rid=?1 AND kind='mark' LIMIT 1)", rid).next();
}

void Admission::references(RecordKind kind, const Value &body)
{
    recordReferences(source.carrier, kind, body, [&](std::string_view id, ReferenceSlot) {
        const auto expected = prefix(id);
        requireCatalogue(source.verifiedDocument || !oneOf(expected, "history|listen|occurrence|playlist|queue|version|revision|proposal|episode"),
            "Reference belongs to another store or document");
        intern(id, expected);
    });
}

void Admission::save(RowId rid, std::string_view kind, ByteView raw)
{
    requireCatalogue(raw.size() <= CatalogueBatch::maxRecordBytes, "Core joined record exceeds the record limit");
    write(db, R"(INSERT INTO record VALUES(?1,?2,?3)
        ON CONFLICT(rid) DO UPDATE SET body=excluded.body)", rid, kind, raw);
    dirty = true;
}

void Admission::trackOwners(RowId release, const Value &body)
{
    std::set<std::string_view> seen;
    releaseTracks(body, [&](const Value &track) {
        const auto id = textMember(track, "id");
        requireCatalogue(seen.insert(id).second, "Duplicate track ID within a release");
        const auto rid = identify(id, "track");
        Query owner(db, "SELECT release_rid FROM track_owner WHERE track_rid=?1", rid);
        if (owner.next()) {
            requireCatalogue(owner.integer(0) == release, "Track owner differs from its first release");
        } else {
            write(db, "INSERT INTO track_owner VALUES(?1,?2)", rid, release);
            dirty = true;
        }
    });
}

void Admission::indexTracks(RowId release, const Value &body)
{
    releaseTracks(body, [&](const Value &track) {
        const auto rid = identify(textMember(track, "id"), "track");
        write(db, "INSERT INTO track VALUES(?1,?2,?3) ON CONFLICT(track_rid) DO NOTHING",
            rid, release, encodeRecord(track));
    });
}

void Admission::checkMember(const Value &body) const
{
    const auto owner = anchor(textMember(body, "collection"));
    const auto subject = textMember(body, "subject");
    if (subject.empty()) return;
    Query collection(db, "SELECT body FROM record WHERE rid=?1", owner);
    if (!collection.next()) fail(CoreErrorCode::Storage, "Collection body unavailable");
    const auto saved = decodeRecord(collection.bytes(0), valueBudget);
    const auto &admitted = items(member(saved, "admits"));
    requireCatalogue(std::ranges::find(admitted, prefix(subject), asText) != admitted.end(), "COLLECTION-ADMITS");
}

// Public listings that are the same are published under their canonical member
// once Core holds it. Its bindings can be older than that holding.
void Admission::revisitListing(RowId listing)
{
    Query rows(db, R"(SELECT k.k FROM alias own CROSS JOIN alias peer CROSS JOIN link_key k
        WHERE own.relation='same-as' AND own.member_rid=?1
            AND peer.relation='same-as' AND peer.canon_rid=own.canon_rid
            AND k.from_rid=peer.member_rid AND k.relation='listing-of' AND k.state=?2)",
        listing, static_cast<RowId>(LinkState::Accepted));
    while (rows.next()) {
        budget.step();
        changes.keys.insert({Link, rows.integer(0)});
    }
}

void Admission::entity(RecordKind kind, Value &body, std::string_view id, ByteView raw)
{
    const auto markWitness = [&] {
        if (kind == Recording || kind == File || kind == Listing || kind == Connection)
            witnesses.emplace(id);
    };
    if (kind == Member) checkMember(body);
    const auto name = recordName(kind);
    const auto rid = identify(id, name);
    Query row(db, "SELECT body FROM record WHERE rid=?1", rid);
    if (!row.next()) {
        markWitness();
        if (rid <= lastHeld) {
            if (kind == Release) releases.emplace(id);
            // Credits without a name of their own show the held artist name.
            unlistedChange |= kind == Artist;
        }
        save(rid, name, raw);
        write(db, "INSERT INTO entity VALUES(?1,?2)", rid, name);
        if (kind == Listing) {
            indexPortableListingKey(db, rid, body);
            revisitListing(rid);
        }
        if (kind == File) indexFileLocator(db, rid, body);
        if (kind == Release) {
            trackOwners(rid, body);
            indexTracks(rid, body);
        }
        return;
    }
    if (std::ranges::equal(row.bytes(0), raw)) return;

    if (kind == Release) trackOwners(rid, body);
    auto held = decodeRecord(row.bytes(0), valueBudget);
    const bool hadInstance = kind == Listing && get<std::string>(member(held, "instance"));
    const bool hadName = kind == Artist && !textMember(held, "name").empty();
    const bool joined = joinEntityFields(held, body, [&](std::string_view field, const Value &value) {
        claim(rid, id, field, value);
    }, {});
    if (joined) {
        markWitness();
        if (kind == Listing && !hadInstance && get<std::string>(member(held, "instance")))
            changedListingInstances.emplace_back(id);
        if (kind == Member) checkMember(held);
        if (kind == Release) releases.emplace(id);
        unlistedChange |= kind == Artist && !hadName && !textMember(held, "name").empty();
        save(rid, name, encodeRecord(held));
        if (kind == Listing) indexPortableListingKey(db, rid, held);
        if (kind == File) indexFileLocator(db, rid, held);
        if (kind == Release) indexTracks(rid, held);
    }
}

void Admission::checkCollectionReading(const Value &body) const
{
    const auto collection = textMember(body, "subject");
    const auto &entries = items(member(member(body, "value"), "members"));
    for (const auto &entry : entries) {
        const auto rid = anchor(asText(entry));
        Query row(db, "SELECT body FROM record WHERE rid=?1", rid);
        if (!row.next()) fail(CoreErrorCode::Storage, "Collection member body unavailable");
        const auto member = decodeRecord(row.bytes(0), valueBudget);
        requireCatalogue(textMember(member, "collection") == collection, "COLLECTION-READING");
    }
}

void Admission::indexEvidence(RowId rid, const Value &body)
{
    const auto owner = textMember(body, "subject");
    const auto kind = textMember(body, "kind");
    const auto subject = [&] {
        if (source.verifiedDocument && !coreCatalogueOwnerKind(prefix(owner)))
            return intern(owner, prefix(owner));
        if (kind != "rating-context/1") return anchor(owner);
        Query row(db, R"(SELECT i.rid FROM identity i JOIN annotation a USING(rid) WHERE i.public_id=?1)", owner);
        requireCatalogue(row.next(), "Rating context requires a held Core annotation");
        return row.integer(0);
    }();
    if (kind == "collection-reading/1") checkCollectionReading(body);
    if (subject <= lastHeld && prefix(owner) == "release") releases.emplace(owner);
    const auto origin = textMember(body, "origin");
    const auto originRid = origin.empty() ? std::optional<RowId>{} : intern(origin, "origin");
    write(db, "INSERT INTO evidence VALUES(?1,?2,?3,?4)", rid, subject, kind, originRid);
    indexIdentifierEvidence(db, rid, body);
    indexArtworkEvidence(db, rid, subject, body);
}

void Admission::indexExtension(RowId rid, const Value &body, std::optional<Digest> anonymous)
{
    if (anonymous)
        write(db, "INSERT INTO ext VALUES(?1,?2,?3)", rid, textMember(body, "kind"), *anonymous);
    else
        write(db, "INSERT INTO ext VALUES(?1,?2,NULL)", rid, textMember(body, "kind"));
    const auto &about = items(member(body, "about"));
    requireCatalogue(!about.empty(), "Extension requires a Core owner");
    for (const auto &target : about) {
        const auto id = asText(target);
        const auto kind = prefix(id);
        const bool externalVerifiedTarget = source.verifiedDocument
            && (!coreCatalogueOwnerKind(kind) || (source.carrier == Carrier::Mhm && !historyRecordKind(kind)));
        const auto owner = externalVerifiedTarget ? intern(id, kind) : anchor(id);
        write(db, "INSERT INTO ext_about VALUES(?1,?2) ON CONFLICT DO NOTHING", rid, owner);
    }
}

void Admission::assertion(RecordKind kind, Value &body, std::string_view id, ByteView raw)
{
    const auto name = recordName(kind);
    if (id.empty()) {
        Sha256 hash;
        hash.add(raw);
        const auto digest = hash.finish();
        Query previous(db, "SELECT r.body FROM ext x JOIN record r USING(rid) WHERE x.anonymous_digest=?1", digest);
        if (previous.next()) {
            requireCatalogue(std::ranges::equal(previous.bytes(0), raw), "Anonymous extension digest collision");
            return;
        }
        write(db, "INSERT INTO identity DEFAULT VALUES");
        const auto rid = db.inserted();
        save(rid, name, raw);
        indexExtension(rid, body, digest);
        return;
    }

    const auto rid = identify(id, name);
    Query previous(db, "SELECT body FROM record WHERE rid=?1", rid);
    if (!previous.next()) {
        save(rid, name, raw);
        if (kind == Mark) return;
        if (kind == Evidence) indexEvidence(rid, body);
        else if (kind == Ext) indexExtension(rid, body, std::nullopt);
        else indexRevision(kind, rid, body, true);
        return;
    }
    if (std::ranges::equal(previous.bytes(0), raw)) return;
    auto held = decodeRecord(previous.bytes(0), valueBudget);
    joinImmutableRecord(kind, held, body);
    const auto merged = encodeRecord(held);
    if (!std::ranges::equal(previous.bytes(0), merged)) {
        checkRecordShape(kind, held, source.carrier, source.profile);
        checkSemanticRecord(kind, held);
        unlistedChange |= kind == Evidence;
        save(rid, name, merged);
        if (kind == Link || kind == Annotation) indexRevision(kind, rid, held, false);
    }
}

void Admission::indexRevision(RecordKind kind, RowId rid, const Value &body, bool inserted)
{
    const auto state = textMember(body, "state");
    const auto principal = [&](std::string_view field) -> std::optional<RowId> {
        const auto id = textMember(body, field);
        return id.empty() ? std::nullopt : std::optional(intern(id, field));
    };
    const auto participant = [&](std::string_view id, bool listener, bool mustHold) {
        const auto type = prefix(id);
        if (listener ? type != "listener" : !coreCatalogueOwnerKind(type))
            fail(CoreErrorCode::WrongOwner, "Assertion endpoint belongs outside Core");
        const auto row = intern(id, type);
        if (mustHold && !heldOwner(row)) fail(CoreErrorCode::Unheld, "Core assertion owner is unheld");
        return row;
    };

    const auto origin = principal("origin");
    RowId key = 0;
    if (kind == Link) {
        const auto relation = textMember(body, "relation");
        const auto term = textMember(body, "to");
        const auto listeners = relation == "same-listener";
        if (relation == "same-listen") fail(CoreErrorCode::WrongOwner, "Same-listen belongs to History");
        const auto from = participant(textMember(body, "from"), listeners, !aliasRelation(relation));
        const auto to = referenceRelation(relation)
            ? std::optional(participant(term, listeners, !aliasRelation(relation))) : std::nullopt;
        if (relation == "same-as" && source.carrier == Carrier::Mzt && !heldOwner(from) && !heldOwner(*to))
            fail(CoreErrorCode::Unheld, "MZT same-as requires a held endpoint");
        principal("run");
        const auto privateId = textMember(body, "private_derived");
        std::optional<RowId> privateRow;
        if (!privateId.empty()) {
            if (privateId == textMember(body, "from"))
                privateRow = from;
            else if (to && privateId == term)
                privateRow = *to;
            else
                privateRow = intern(privateId, prefix(privateId));
        }
        write(db, R"(INSERT INTO link_key(from_rid,relation,to_term,to_rid) VALUES(?1,?2,?3,?4)
            ON CONFLICT(from_rid,relation,to_term) DO NOTHING)", from, relation, term, to);
        Query row(db, "SELECT k FROM link_key WHERE from_rid=?1 AND relation=?2 AND to_term=?3",
            from, relation, term);
        if (!row.next()) fail(CoreErrorCode::Storage, "Missing retained Core link key");
        key = row.integer(0);
        if (inserted && relation == "identified-by") indexIdentifierLink(db, key, term);
        if (inserted) {
            write(db, "INSERT INTO link VALUES(?1,?2,?3,?4,?5,?6)", rid, key, origin, state, privateRow,
                static_cast<RowId>(privateDerived(body)));
        } else {
            write(db, "UPDATE link SET private_rid=?1,private_derived=?2 WHERE rid=?3",
                privateRow, static_cast<RowId>(privateDerived(body)), rid);
        }
    } else {
        const auto subjectId = textMember(body, "subject");
        const auto subjectType = prefix(subjectId);
        const auto subject = !coreCatalogueOwnerKind(subjectType) && source.verifiedDocument
            && !oneOf(subjectType, "history|listen")
            ? intern(subjectId, subjectType)
            : participant(subjectId, false, true);
        const auto listener = principal("listener");
        const auto annotationKind = textMember(body, "kind");
        references(kind, body);
        write(db, R"(INSERT INTO annotation_key(listener_rid,subject_rid,kind) VALUES(?1,?2,?3)
            ON CONFLICT(listener_rid,subject_rid,kind) DO NOTHING)", listener, subject, annotationKind);
        Query row(db, "SELECT k FROM annotation_key WHERE listener_rid=?1 AND subject_rid=?2 AND kind=?3",
            listener, subject, annotationKind);
        if (!row.next()) fail(CoreErrorCode::Storage, "Missing retained Core annotation key");
        key = row.integer(0);
        if (inserted) {
            write(db, "INSERT INTO annotation VALUES(?1,?2,?3,?4,?5)", rid, key, origin, state,
                principal("edit"));
        }
    }
    const RevisionKey revisionKey{kind, key};
    budget.step();
    changes.keys.insert(revisionKey);
    if (!inserted) return;

    changes.causal.insert(revisionKey);
    const auto tables = revisionTables(kind);
    const auto addParent = std::format(R"(INSERT INTO {}(child,parent,k) VALUES(?1,?2,?3)
        ON CONFLICT(child,parent) DO NOTHING)", tables.parent);
    for (const auto &value : items(member(body, "supersedes"))) {
        budget.step();
        const auto parent = intern(asText(value), recordName(kind));
        write(db, addParent, rid, parent, key);
    }
    Query children(db, std::format("SELECT k FROM {} WHERE parent=?1", tables.parent), rid);
    while (children.next()) {
        budget.step();
        const RevisionKey dependent{kind, children.integer(0)};
        changes.keys.insert(dependent);
        changes.causal.insert(dependent);
    }
    for (const auto &value : items(member(body, "cites"))) {
        budget.step();
        const auto id = asText(value);
        requireCatalogue(oneOf(prefix(id), "link|annotation|evidence"), "ID-KIND");
        write(db, "INSERT INTO cites VALUES(?1,?2) ON CONFLICT DO NOTHING", rid, intern(id, prefix(id)));
    }
}

void Admission::claim(RowId subject, std::string_view id, std::string_view field, const Value &value)
{
    const auto encoded = encodeRecord(value);
    const MemberClaimSource context{source.carrier, source.origin, source.exportGeneration, source.playlist};
    const auto lineage = context.lineage();
    const auto signature = memberClaimSignature(id, field, value, context);
    Query previous(db, "SELECT subject_rid,field,value,lineage,carrier FROM claim WHERE signature=?1", signature);
    if (previous.next()) {
        requireCatalogue(previous.integer(0) == subject && previous.text(1) == field
            && std::ranges::equal(previous.bytes(2), encoded) && previous.text(3) == lineage
            && previous.integer(4) == static_cast<RowId>(source.carrier), "Claim digest collision");
        return;
    }

    const auto claimId = TypeId::mint("evidence").format();
    const auto rid = identify(claimId, "evidence");
    const auto evidence = makeMemberClaim(claimId, id, field, value, context, valueBudget);
    save(rid, "evidence", encodeRecord(evidence));
    indexEvidence(rid, evidence);
    const auto sourceOrigin = source.origin.empty() ? std::optional<RowId>{} : intern(source.origin, "origin");
    // A playlist coordinate identifies the passage, not a held playlist.
    const auto sourcePlaylist = source.playlist.empty() ? std::optional<RowId>{} : intern(source.playlist, "playlist");
    write(db, "INSERT INTO claim VALUES(?1,?2,?3,?4,?5,?6,?7,?8,?9,?10)",
        signature, rid, subject, field, encoded, sourceOrigin, source.exportGeneration, sourcePlaylist, lineage,
        static_cast<RowId>(source.carrier));
    if (oneOf(prefix(id), "recording|file|listing|connection")) witnesses.emplace(id);
}

void Admission::add(const CatalogueRecord &record)
{
    if (cancelled && cancelled()) fail(CoreErrorCode::Cancelled, "Catalogue batch cancelled");
    auto body = decodeRecord(record.body, valueBudget);
    const auto kind = record.kind;
    checkRecordShape(kind, body, source.carrier, source.profile);
    checkSemanticRecord(kind, body);
    requireCatalogue(kind != Evidence || textMember(body, "kind") != "collection-reading/1"
        || source.carrier == Carrier::Mlb, "Collection readings require bundle provenance");
    const auto id = textMember(body, "id");
    if (kind != Link && kind != Annotation) references(kind, body);
    if (entityKind(kind)) entity(kind, body, id, record.body);
    else assertion(kind, body, id, record.body);
}

}

CatalogueCommit acceptBatch(const Database &db, const AdmitCatalogue &batch, const std::function<bool()> &cancelled)
{
    std::vector<CatalogueRecord> records;
    records.reserve(batch.records.size());
    for (const auto &record : batch.records) records.push_back({record.kind, record.body});
    return acceptCatalogue(db, {{batch.carrier, batch.origin, batch.exportGeneration,
        batch.playlist, batch.profile}, records}, cancelled);
}

CatalogueCommit acceptCatalogue(const Database &db, const CatalogueBatch &batch,
    const std::function<bool()> &cancelled)
{
    validateSource(batch.source);
    requireCatalogue(batch.records.size() <= CatalogueBatch::maxRecords, "Core batch exceeds the record count limit");
    std::size_t bytes = 0;
    for (const auto &record : batch.records) {
        requireCatalogue((entityKind(record.kind) || record.kind == Mark || record.kind == Evidence
            || record.kind == Ext || record.kind == Link || record.kind == Annotation),
            "Record is outside catalogue admission");
        requireCatalogue((record.kind != Collection && record.kind != Member) || batch.source.carrier == Carrier::Mlb,
            "Collection records require bundle provenance");
        requireCatalogue(record.body.size() <= CatalogueBatch::maxRecordBytes, "Core record exceeds the byte limit");
        bytes += record.body.size();
        requireCatalogue(bytes <= CatalogueBatch::maxBytes, "Core batch exceeds the byte limit");
    }
    Admission admission(db, batch.source, cancelled);
    // Holds are resolved within this transaction, including forward owner
    // references. The original order breaks ties within each admission pass.
    for (const auto &record : batch.records)
        if (entityKind(record.kind) && record.kind != Member) admission.add(record);
    for (const auto &record : batch.records)
        if (record.kind == Member) admission.add(record);
    for (const auto &record : batch.records)
        if (record.kind == Mark) admission.add(record);
    for (const auto &record : batch.records)
        if (record.kind == Evidence || record.kind == Ext) admission.add(record);
    for (const auto &record : batch.records)
        if (record.kind == Link || record.kind == Annotation) admission.add(record);

    auto scope = admission.project();
    const auto frontier = commitFrontier(db, admission.changed());
    if (cancelled && cancelled()) fail(CoreErrorCode::Cancelled, "Catalogue batch cancelled");
    return {frontier, admission.changed(), std::move(scope), std::move(admission.changedListingInstances),
        {}, {}, admission.changedReleases()};
}

}

#include "domain/CoreSql.h"

#include "musicdata/RecordMerge.h"
#include "musicdata/RecordReferences.h"
#include "musicdata/TypeId.h"

#include <algorithm>
#include <limits>
#include <set>

namespace muzaiten::domain::detail {
namespace {

using namespace musicdata;
using enum RecordKind;
constexpr auto entityKinds = "artist|work|release_group|release|recording|listing|connection|file|artwork|collection|member";
constexpr std::size_t valueBudget = 16 * 1024 * 1024;

bool entityKind(RecordKind kind)
{
    return kind >= Artist && kind <= Member;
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
        : db(database), source(provenance), cancelled(stop) {}

    void add(const CatalogueRecord &record);
    bool changed() const { return dirty; }

private:
    RowId intern(std::string_view id, std::string_view expected);
    RowId identify(std::string_view id, std::string_view kind);
    RowId anchor(std::string_view id) const;
    void references(RecordKind kind, const Value &body);
    void save(RowId rid, std::string_view kind, ByteView raw);
    void entity(RecordKind kind, Value &body, std::string_view id, ByteView raw);
    void trackOwners(RowId release, const Value &body);
    void indexTracks(RowId release, const Value &body);
    void checkMember(const Value &body) const;
    void assertion(RecordKind kind, Value &body, std::string_view id, ByteView raw);
    void indexEvidence(RowId rid, const Value &body);
    void checkCollectionReading(const Value &body) const;
    void indexExtension(RowId rid, const Value &body, std::optional<Digest> anonymous);
    void claim(RowId subject, std::string_view id, std::string_view field, const Value &value);

    const Database &db;
    const CatalogueSource &source;
    const std::function<bool()> &cancelled;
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
    requireCatalogue(kind == "track" || oneOf(kind, entityKinds), "Unsupported Core owner kind");
    Query row(db, R"(SELECT i.rid,e.kind,t.track_rid
        FROM identity i LEFT JOIN entity e USING(rid) LEFT JOIN track t ON t.track_rid=i.rid
        WHERE i.public_id=?1)", id);
    requireCatalogue(row.next() && heldKind(row) == kind, "Core owner is unheld");
    return row.integer(0);
}

void Admission::references(RecordKind kind, const Value &body)
{
    recordReferences(source.carrier, kind, body, [&](std::string_view id, ReferenceSlot) {
        const auto expected = prefix(id);
        requireCatalogue(!oneOf(expected, "history|listen|occurrence|playlist|queue|version|revision|proposal|episode"),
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

void Admission::entity(RecordKind kind, Value &body, std::string_view id, ByteView raw)
{
    if (kind == Member) checkMember(body);
    const auto name = recordName(kind);
    const auto rid = identify(id, name);
    Query row(db, "SELECT body FROM record WHERE rid=?1", rid);
    if (!row.next()) {
        save(rid, name, raw);
        write(db, "INSERT INTO entity VALUES(?1,?2)", rid, name);
        if (kind == Release) {
            trackOwners(rid, body);
            indexTracks(rid, body);
        }
        return;
    }
    if (std::ranges::equal(row.bytes(0), raw)) return;

    if (kind == Release) trackOwners(rid, body);
    auto held = decodeRecord(row.bytes(0), valueBudget);
    const bool joined = joinEntityFields(held, body, [&](std::string_view field, const Value &value) {
        claim(rid, id, field, value);
    }, {});
    if (joined) {
        if (kind == Member) checkMember(held);
        save(rid, name, encodeRecord(held));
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
    const auto subject = anchor(textMember(body, "subject"));
    if (textMember(body, "kind") == "collection-reading/1") checkCollectionReading(body);
    const auto origin = textMember(body, "origin");
    const auto originRid = origin.empty() ? std::optional<RowId>{} : intern(origin, "origin");
    write(db, "INSERT INTO evidence VALUES(?1,?2,?3,?4)", rid, subject, textMember(body, "kind"), originRid);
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
        write(db, "INSERT INTO ext_about VALUES(?1,?2) ON CONFLICT DO NOTHING", rid, anchor(asText(target)));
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
        if (kind == Evidence) indexEvidence(rid, body);
        else indexExtension(rid, body, std::nullopt);
        return;
    }
    if (std::ranges::equal(previous.bytes(0), raw)) return;
    auto held = decodeRecord(previous.bytes(0), valueBudget);
    joinImmutableRecord(kind, held, body);
    const auto merged = encodeRecord(held);
    if (!std::ranges::equal(previous.bytes(0), merged)) save(rid, name, merged);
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
    references(kind, body);
    if (entityKind(kind)) entity(kind, body, id, record.body);
    else assertion(kind, body, id, record.body);
}

}

CatalogueCommit acceptCatalogue(const Database &db, const CatalogueBatch &batch,
    const std::function<bool()> &cancelled)
{
    validateSource(batch.source);
    requireCatalogue(batch.records.size() <= CatalogueBatch::maxRecords, "Core batch exceeds the record count limit");
    std::size_t bytes = 0;
    for (const auto &record : batch.records) {
        requireCatalogue((entityKind(record.kind) || record.kind == Evidence || record.kind == Ext),
            "Record is outside catalogue admission");
        requireCatalogue((record.kind != Collection && record.kind != Member) || batch.source.carrier == Carrier::Mlb,
            "Collection records require bundle provenance");
        requireCatalogue(record.body.size() <= CatalogueBatch::maxRecordBytes, "Core record exceeds the byte limit");
        bytes += record.body.size();
        requireCatalogue(bytes <= CatalogueBatch::maxBytes, "Core batch exceeds the byte limit");
    }
    Transaction tx(db);
    Admission admission(db, batch.source, cancelled);
    // Holds are resolved within this transaction, including forward owner
    // references. The original order breaks ties within each admission pass.
    for (const auto &record : batch.records)
        if (entityKind(record.kind) && record.kind != Member) admission.add(record);
    for (const auto &record : batch.records)
        if (record.kind == Member) admission.add(record);
    for (const auto &record : batch.records)
        if (!entityKind(record.kind)) admission.add(record);

    auto frontier = readInstallation(db).frontier;
    if (admission.changed()) {
        if (frontier >= static_cast<std::uint64_t>(std::numeric_limits<RowId>::max()))
            fail(CoreErrorCode::Storage, "Core mutation frontier exhausted");
        write(db, "UPDATE core_meta SET frontier=frontier+1 WHERE singleton=1");
        ++frontier;
    }
    if (cancelled && cancelled()) fail(CoreErrorCode::Cancelled, "Catalogue batch cancelled");
    tx.commit();
    return {frontier, admission.changed()};
}

}

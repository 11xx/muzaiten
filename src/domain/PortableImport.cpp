#include "domain/PortableImport.h"

#include "domain/CheckpointRestoreRecords.h"
#include "domain/CheckpointGenreSettings.h"
#include "domain/CoreGraph.h"
#include "domain/CorePlaylists.h"
#include "domain/HistoryRecords.h"
#include "domain/LegacyConstants.h"
#include "domain/PairProtocol.h"
#include "domain/PublicListingIdentity.h"
#include "domain/binding/BindingWriter.h"
#include "musicdata/ReaderRules.h"
#include "musicdata/RecordMerge.h"
#include "musicdata/TransformRecords.h"
#include "musicdata/TypeId.h"

#include <algorithm>
#include <chrono>
#include <map>
#include <set>

namespace muzaiten::domain::detail {
namespace {

using namespace musicdata;
using enum RecordKind;

template<class T>
void append(std::vector<T> &existing, std::vector<T> &&more)
{
    existing.insert(existing.end(), std::make_move_iterator(more.begin()), std::make_move_iterator(more.end()));
}

bool isHistoryOwner(const PortableStage &stage, std::string owner, GraphBudget &budget)
{
    std::set<std::string> seen;
    while (oneOf(prefix(owner), "link|annotation|evidence")) {
        budget.step();
        if (!seen.insert(owner).second)
            fail(CoreErrorCode::Unrouted, "Cyclic portable assertion ownership");
        Query row(stage.rows(), "SELECT owner FROM incoming WHERE id=?1 ORDER BY position DESC LIMIT 1", owner);
        if (!row.next()) return false;
        owner = row.text(0);
    }
    return oneOf(prefix(owner), "listen|history");
}

void recordMeanings(const Database &db, const PortableStage &stage, const PortableStop &stop)
{
    Query meanings(stage.rows(), "SELECT id,digest FROM meanings ORDER BY id");
    while (meanings.next()) {
        checkCancelled(stop);
        Query held(db, "SELECT digest FROM ops_portable_meaning WHERE id=?1", meanings.text(0));
        if (held.next()) {
            if (!std::ranges::equal(held.bytes(0), meanings.bytes(1)))
                fail(CoreErrorCode::Rejected, "HISTORY-IDENTITY");
        } else {
            write(db, "INSERT INTO ops_portable_meaning VALUES(?1,?2)", meanings.text(0), meanings.bytes(1));
        }
    }
}

void recordOccurrenceOwners(const Database &db, const PortableStage &stage, const PortableStop &stop)
{
    Query records(stage.rows(), R"(SELECT o.id,s.owner FROM incoming o JOIN incoming s ON s.position=o.section
        WHERE o.kind IN (?1,?2))", RowId(Occurrence), RowId(Former));
    while (records.next()) {
        checkCancelled(stop);
        Query previous(db, R"(SELECT owner FROM ops_portable_occurrence_owner WHERE id=?1
            UNION ALL SELECT p.public_id FROM identity i JOIN occurrence o ON o.occurrence_rid=i.rid
            JOIN identity p ON p.rid=o.playlist_rid WHERE i.public_id=?1)", records.text(0));
        while (previous.next()) {
            if (previous.text(0) != records.text(1))
                fail(CoreErrorCode::WrongOwner, "Occurrence already belongs to another playlist");
        }
        write(db, "INSERT INTO ops_portable_occurrence_owner VALUES(?1,?2) ON CONFLICT DO NOTHING",
            records.text(0), records.text(1));
    }
}

void validateLocalAuthorship(const Database &db, const PortableStage &stage, const std::string &coreOrigin,
    std::string_view historyOrigin, bool attached, const PortableStop &stop)
{
    Query rows(stage.rows(), "SELECT id,body FROM incoming WHERE kind IN (?1,?2,?3,?4,?5)",
        RowId(Link), RowId(Annotation), RowId(Evidence), RowId(History), RowId(Listen));
    while (rows.next()) {
        checkCancelled(stop);
        const auto body = decodeRecord(rows.bytes(1));
        const auto origin = textMember(body, "origin");
        if (origin.empty() || (origin != coreOrigin && origin != historyOrigin)) continue;
        Query held(db, "SELECT r.body FROM identity i JOIN record r USING(rid) WHERE i.public_id=?1", rows.text(0));
        if (held.next() && std::ranges::equal(held.bytes(0), rows.bytes(1))) continue;
        if (attached) {
            Query history(db, R"(SELECT r.body FROM history_identity i JOIN history_record r USING(rid)
                WHERE i.public_id=?1)", rows.text(0));
            if (history.next() && std::ranges::equal(history.bytes(0), rows.bytes(1))) continue;
        }
        fail(CoreErrorCode::WrongOwner, "Portable record claims a local writer origin");
    }
}

bool portableConfiguration(const Value &body)
{
    const auto name = textMember(body, "kind");
    return items(member(body, "about")).empty() || name.starts_with("org.muzaiten.recovery-")
        || name == "org.muzaiten.delivery-obligation/1";
}

void recordExtensionScope(const Database &db, ByteView digest, Carrier carrier, const Value &header)
{
    auto scope = object();
    for (const auto field : {"playlist", "selection", "generation", "origin"})
        if (const auto *value = member(header, field))
            setMember(scope, field, decodeRecord(encodeRecord(*value)));
    const auto format = carrier == Carrier::Mzt ? "mzt" : carrier == Carrier::Mhm ? "mhm" : "mlb";
    write(db, "INSERT OR IGNORE INTO ops_portable_scope VALUES(?1,?2,?3)", digest, format, encodeRecord(scope));
}

bool recordExtensionSource(const Database &db, ByteView digest, RowId seq, const Value &body, ByteView raw)
{
    const auto id = textMember(body, "id");
    Query held = id.empty()
        ? Query(db, "SELECT rid FROM ext WHERE anonymous_digest=?1", valueDigest(body))
        : Query(db, "SELECT e.rid FROM identity i JOIN ext e USING(rid) WHERE i.public_id=?1", id);
    if (!held.next()) fail(CoreErrorCode::Storage, "Portable extension holding is missing");
    write(db, "INSERT OR IGNORE INTO ops_portable_extension_source VALUES(?1,?2,?3,?4)",
        digest, seq, held.integer(0), raw);
    return sqlite3_changes(db.get()) != 0;
}

void recordExtensionSources(const Database &db, const PortableStage &stage, const PortableStop &stop,
    CatalogueCommit &catalogue)
{
    Query rows(stage.rows(), R"(SELECT d.digest,i.position,i.body,h.body,i.segment
        FROM incoming i JOIN segments d USING(segment)
        JOIN incoming h ON h.segment=i.segment AND h.kind=?1
        WHERE i.kind=?2 ORDER BY i.position)", RowId(Header), RowId(Ext));
    RowId segment = 0;
    bool changed = false;
    while (rows.next()) {
        checkCancelled(stop);
        const auto raw = rows.bytes(2);
        const auto body = decodeRecord(raw);
        if (portableConfiguration(body)) continue;
        const auto digest = rows.bytes(0);
        if (segment != rows.integer(4)) {
            segment = rows.integer(4);
            recordExtensionScope(db, digest, stage.carrier(), decodeRecord(rows.bytes(3)));
        }
        changed |= recordExtensionSource(db, digest, rows.integer(1), body, raw);
    }
    if (changed) {
        catalogue.changed = true;
        catalogue.frontier = commitFrontier(db, true);
    }
}

void admitRows(const Database &db, const PortableStage &stage, const PortableStop &stop,
    CatalogueCommit &catalogue, PortableImportOutcome &result, bool ownRestore)
{
    GraphBudget graph(stop, 4'000'000);
    std::set<std::string> listenIds;
    const auto total = stage.onAdmitted
        ? static_cast<std::uint64_t>(pragma(stage.rows(), "SELECT count(*) FROM incoming")) : 0;
    std::uint64_t admitted = 0;
    for (const auto kind : {Artist, Work, ReleaseGroup, Release, Recording, Listing, Connection, File, Artwork, Mark,
            Collection, Member, History, Listen, Link, Annotation, Evidence, Ext}) {
        Query rows(stage.rows(), R"(SELECT s.segment,s.owner,s.body,h.body,s.position,d.digest FROM incoming s
            JOIN incoming h ON h.segment=s.segment AND h.kind=?1 JOIN segments d ON d.segment=s.segment
            WHERE s.kind=?2 ORDER BY s.position)",
            RowId(Header), RowId(kind));
        std::vector<Bytes> coreBodies, historyBodies;
        std::size_t bytes = 0;
        RowId segment = 0;
        Value header;
        const auto flush = [&] {
            if (!coreBodies.empty()) {
                std::vector<CatalogueRecord> batch;
                for (const auto &body : coreBodies) batch.push_back({kind, body});
                const auto carrier = stage.carrier();
                auto commit = acceptCatalogue(db, {{carrier, textMember(header, "origin"),
                    textMember(header, "generation"), carrier == Carrier::Mzt ? textMember(header, "playlist")
                        : std::string_view{}, ValueProfile::Muzaiten, true}, batch}, stop);
                if (commit.changed) {
                    catalogue.frontier = commit.frontier;
                    catalogue.changed = true;
                    queueBindingChanges(db, commit.invalidation);
                    recordInvalidation(db, commit);
                    append(catalogue.invalidation.links, std::move(commit.invalidation.links));
                    append(catalogue.invalidation.aliases, std::move(commit.invalidation.aliases));
                    append(catalogue.changedListingInstances, std::move(commit.changedListingInstances));
                }
            }
            if (!historyBodies.empty()) {
                std::vector<HistoryRecord> batch;
                for (const auto &body : historyBodies) batch.push_back({kind, body});
                result.historyFrontier = admitHistory(db, {stage.carrier(), batch, ValueProfile::Muzaiten, true}, stop).frontier;
            }
            bytes = 0;
            coreBodies.clear();
            historyBodies.clear();
        };
        while (rows.next()) {
            checkCancelled(stop);
            if (stage.onAdmitted && ++admitted % 1024 == 0) stage.onAdmitted(admitted, total);
            const auto raw = rows.bytes(2);
            if (rows.integer(0) != segment || coreBodies.size() + historyBodies.size() == CatalogueBatch::maxRecords
                || raw.size() > CatalogueBatch::maxBytes - bytes) flush();
            if (segment != rows.integer(0)) {
                segment = rows.integer(0);
                header = decodeRecord(rows.bytes(3));
            }
            const bool history = kind == History || kind == Listen ||
                ((kind == Link || kind == Annotation || kind == Evidence) && isHistoryOwner(stage, std::string(rows.text(1)), graph));
            if (kind == Listen && !ownRestore) {
                const auto body = decodeRecord(raw);
                listenIds.emplace(textMember(body, "id"));
            }
            if (kind == Evidence && !ownRestore) {
                const auto body = decodeRecord(raw);
                const auto name = textMember(body, "kind");
                if (name == legacyAlbumRatingKind || name == legacyPlaycountKind) continue;
            }
            if (kind == Ext && portableConfiguration(decodeRecord(raw))) {
                write(db, "INSERT INTO ops_portable_inert VALUES(?1,?2,?3,?4,?5) ON CONFLICT DO NOTHING",
                    rows.bytes(5), rows.integer(4), RowId(stage.carrier()), recordName(kind), raw);
                continue;
            }
            auto &batch = history ? historyBodies : coreBodies;
            batch.emplace_back(raw.begin(), raw.end());
            bytes += raw.size();
        }
        flush();
    }
    result.listens = listenIds.size();
}

void retainSections(const Database &db, const PortableStage &stage, const PortableStop &stop)
{
    Query rows(stage.rows(), R"(SELECT d.digest,i.position,i.kind,i.body FROM incoming i JOIN segments d USING(segment)
        WHERE i.section<>0 AND (i.kind=?1 OR i.kind BETWEEN ?2 AND ?3))",
        RowId(Header), RowId(Section), RowId(Binding));
    while (rows.next()) {
        checkCancelled(stop);
        write(db, "INSERT INTO ops_portable_inert VALUES(?1,?2,?3,?4,?5) ON CONFLICT DO NOTHING",
            rows.bytes(0), rows.integer(1), RowId(stage.carrier()),
            recordName(static_cast<RecordKind>(rows.integer(2))), rows.bytes(3));
    }
}

void admitSections(const Database &db, const PortableStage &stage, const PortableStop &stop,
    CatalogueCommit &catalogue, PortableImportOutcome &result, bool ownRestore)
{
    const auto carrier = stage.carrier();
    Query sections(stage.rows(), R"(SELECT i.position,i.segment,i.body,s.digest,h.body FROM incoming i
        JOIN segments s USING(segment) JOIN incoming h ON h.segment=i.segment AND h.kind=?1
        WHERE i.kind=?2 AND i.owner<>'' AND NOT EXISTS(
            SELECT 1 FROM incoming n WHERE n.kind=i.kind AND n.owner=i.owner AND n.position>i.position)
        ORDER BY i.position)", RowId(Header), RowId(carrier == Carrier::Mzt ? Header : Section));
    bool changed = false;
    while (sections.next()) {
        checkCancelled(stop);
        auto header = decodeRecord(sections.bytes(2));
        if (carrier == Carrier::Mlb) {
            const auto bundle = decodeRecord(sections.bytes(4));
            for (const auto field : {"version", "draft", "profile", "origin", "projection", "requires"})
                if (const auto *value = member(bundle, field))
                    setMember(header, field, decodeRecord(encodeRecord(*value)));
            setMember(header, "format", stringValue("mzt"));
        }
        const bool restoreQueue = ownRestore && member(member(header, "extensions"), "org.muzaiten.recovery-queue.v1");
        const auto outcome = admitPortableOrder(db, stage.rows(), carrier, header, sections.integer(0),
            sections.bytes(3), stage.digest(), stop, restoreQueue, ownRestore);
        if (outcome.current) ++result.playlists;
        if (outcome.proposal) ++result.proposals;
        changed |= outcome.changed();
    }
    if (changed) {
        catalogue.changed = true;
        catalogue.frontier = commitFrontier(db, true);
    }
}

struct PendingPublicConvergence {
    std::string service;
    std::string key;
    std::string incomingListingId;
    PublicListingPair held;
};

std::vector<PendingPublicConvergence> collectPendingPublicConvergences(const Database &db,
    const PortableStage &stage, const PortableStop &stop)
{
    std::vector<PendingPublicConvergence> pending;
    if (stage.carrier() != Carrier::Mzt) return pending;

    std::map<std::pair<std::string, std::string>, std::set<std::string>> incomingByCoord;
    Query rows(stage.rows(), "SELECT body FROM incoming WHERE kind=?1 ORDER BY position", RowId(Listing));
    while (rows.next()) {
        checkCancelled(stop);
        const auto body = decodeRecord(rows.bytes(0));
        if (textMember(body, "scope") != "public") continue;
        if (!textMember(body, "instance").empty()) continue;
        const auto service = textMember(body, "service");
        const auto key = textMember(body, "key");
        const auto id = textMember(body, "id");
        if (id.empty() || service.empty() || key.empty() || !isRegisteredService(service)) continue;
        incomingByCoord[{std::string(service), std::string(key)}].emplace(id);
    }
    if (incomingByCoord.empty()) return pending;

    GraphBudget budget(stop);
    for (const auto &[coord, incomingIds] : incomingByCoord) {
        checkCancelled(stop);
        if (incomingIds.size() != 1) continue;
        const auto existing = findUniquePublicListingPair(db, coord.first, coord.second, budget);
        if (existing.status == PublicPairLookupStatus::Unique && existing.pair) {
            pending.push_back({coord.first, coord.second, *incomingIds.begin(), *existing.pair});
        }
    }
    return pending;
}

void convergeImportedPublicListings(const Database &db, const std::vector<PendingPublicConvergence> &pending,
    std::string_view writerOrigin, CatalogueCommit &catalogue, const PortableStop &stop)
{
    if (pending.empty()) return;
    GraphBudget budget(stop);
    std::set<std::string> mintedIds;
    const auto mintLinkId = [&] {
        for (;;) {
            auto id = TypeId::mint("link").format();
            if (!identityRow(db, id) && mintedIds.insert(id).second) return id;
        }
    };
    const auto stringArray = [](const std::set<std::string> &items) {
        Value::Array array;
        array.reserve(items.size());
        for (const auto &item : items) array.push_back(stringValue(item));
        return Value{std::move(array)};
    };
    const auto at = static_cast<std::uint64_t>(std::max<std::int64_t>(0,
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count()));

    std::vector<Bytes> encodedLinks;
    std::set<std::string> pendingGroups;
    const auto flush = [&] {
        if (encodedLinks.empty()) return;
        std::vector<CatalogueRecord> batch;
        batch.reserve(encodedLinks.size());
        for (const auto &raw : encodedLinks) batch.push_back({Link, raw});
        auto commit = acceptCatalogue(db, {{Carrier::Mlb, writerOrigin, {}, {}, ValueProfile::Muzaiten, false}, batch}, stop);
        if (commit.changed) {
            catalogue.frontier = commit.frontier;
            catalogue.changed = true;
            queueBindingChanges(db, commit.invalidation);
            recordInvalidation(db, commit);
            append(catalogue.invalidation.links, std::move(commit.invalidation.links));
            append(catalogue.invalidation.aliases, std::move(commit.invalidation.aliases));
            append(catalogue.changedListingInstances, std::move(commit.changedListingInstances));
        }
        pendingGroups.clear();
        encodedLinks.clear();
    };

    const auto makeSameAs = [&](std::string_view a, std::string_view b, const std::set<std::string> &cites) {
        const auto first = std::min(a, b);
        const auto second = std::max(a, b);
        auto body = object();
        setMember(body, "id", stringValue(mintLinkId()));
        setMember(body, "origin", stringValue(writerOrigin));
        setMember(body, "at", Value{at});
        setMember(body, "from", stringValue(first));
        setMember(body, "to", stringValue(second));
        setMember(body, "relation", stringValue("same-as"));
        setMember(body, "state", stringValue("accepted"));
        setMember(body, "rule", stringValue(publicListingIdentityRule));
        setMember(body, "supersedes", Value{Value::Array{}});
        setMember(body, "cites", stringArray(cites));
        return encodeRecord(body);
    };

    for (const auto &entry : pending) {
        checkCancelled(stop);
        if (entry.incomingListingId == entry.held.listingId) continue;

        const auto inspect = [&](std::string_view id) {
            return inspectHeldPublicListing(db, id, entry.service, entry.key, budget);
        };
        auto incoming = inspect(entry.incomingListingId);
        auto held = inspect(entry.held.listingId);
        if (!incoming.pair || !held.pair || held.pair->canonicalRecording != entry.held.canonicalRecording)
            continue;

        // A+B and B+C can be individually valid while A+C is rejected.
        // Materialize overlapping groups inside this transaction before
        // checking the next pair against the installation's standing heads.
        const auto overlaps = [&](const PublicListingPair &pair) {
            return pendingGroups.contains(pair.canonicalListing)
                || pendingGroups.contains(pair.canonicalRecording);
        };
        if (overlaps(*held.pair) || overlaps(*incoming.pair)) {
            flush();
            incoming = inspect(entry.incomingListingId);
            held = inspect(entry.held.listingId);
            if (!incoming.pair || !held.pair) continue;
        }

        Query allAtCoord(db, R"(SELECT i.public_id FROM ops_portable_listing_key s
            JOIN identity i ON i.rid=s.rid
            WHERE s.service=?1 AND s.instance='' AND s.opaque_key=?2
            ORDER BY i.public_id)", entry.service, entry.key);
        bool coordAmbiguous = false;
        while (allAtCoord.next()) {
            budget.step();
            const std::string candidateId(allAtCoord.text(0));
            const auto checked = inspectHeldPublicListing(db, candidateId, entry.service, entry.key, budget);
            if (checked.status == PublicPairLookupStatus::Ambiguous) {
                coordAmbiguous = true;
                break;
            }
            if (checked.status == PublicPairLookupStatus::Unique && checked.pair) {
                if (checked.pair->canonicalListing != held.pair->canonicalListing
                    && checked.pair->canonicalListing != incoming.pair->canonicalListing) {
                    coordAmbiguous = true;
                    break;
                }
            }
        }
        if (coordAmbiguous) continue;

        const bool listingsSame = held.pair->canonicalListing == incoming.pair->canonicalListing;
        const bool recordingsSame = held.pair->canonicalRecording == incoming.pair->canonicalRecording;
        if (listingsSame && recordingsSame) continue;

        if (sameAsPairBlockedByStandingState(db, held.pair->listingId, incoming.pair->listingId, budget)
            || sameAsPairBlockedByStandingState(db, held.pair->recordingId, incoming.pair->recordingId, budget))
            continue;

        std::set<std::string> cites;
        cites.insert(held.pair->listingOfLinks.begin(), held.pair->listingOfLinks.end());
        cites.insert(incoming.pair->listingOfLinks.begin(), incoming.pair->listingOfLinks.end());
        if (cites.empty()) continue;

        const std::size_t needed = (listingsSame ? 0U : 1U) + (recordingsSame ? 0U : 1U);
        if (encodedLinks.size() + needed > CatalogueBatch::maxRecords) flush();
        pendingGroups.insert({held.pair->canonicalListing, incoming.pair->canonicalListing,
                              held.pair->canonicalRecording, incoming.pair->canonicalRecording});
        if (!listingsSame)
            encodedLinks.push_back(makeSameAs(held.pair->listingId, incoming.pair->listingId, cites));
        if (!recordingsSame)
            encodedLinks.push_back(makeSameAs(held.pair->recordingId, incoming.pair->recordingId, cites));
    }
    flush();
}

}

void recoverLegacyPortableExtensions(const Database &db, const PortableStop &stop)
{
    Query rows(db, R"(SELECT e.digest,e.seq,e.carrier,e.body,h.body
        FROM ops_portable_inert e LEFT JOIN ops_portable_import d ON d.digest=e.digest
        LEFT JOIN ops_portable_inert h ON h.digest=e.digest AND h.kind='header' AND h.carrier=e.carrier
        WHERE e.kind='ext' ORDER BY d.core_frontier,e.digest,e.seq)");
    while (rows.next()) {
        checkCancelled(stop);
        const auto raw = rows.bytes(3);
        auto body = decodeRecord(raw);
        if (portableConfiguration(body)) continue;
        if (const auto id = textMember(body, "id"); !id.empty()) {
            Query previous(db, R"(SELECT r.body FROM identity i JOIN record r USING(rid)
                WHERE i.public_id=?1 AND r.kind='ext')", id);
            if (previous.next()) {
                auto existing = decodeRecord(previous.bytes(0));
                try {
                    joinImmutableRecord(Ext, existing, body);
                } catch (const CodecError &) {
                    // The original inert row remains available when a
                    // legacy receipt conflicts with an assigned holding.
                    continue;
                }
                body = decodeRecord(raw);
            }
        }
        const auto carrier = static_cast<Carrier>(rows.integer(2));
        const auto header = rows.null(4) ? object() : decodeRecord(rows.bytes(4));
        const CatalogueRecord record{Ext, raw};
        (void)acceptCatalogue(db, {{carrier, textMember(header, "origin"), textMember(header, "generation"),
            textMember(header, "playlist"), ValueProfile::Muzaiten, true}, std::span(&record, 1)}, stop);
        recordExtensionScope(db, rows.bytes(0), carrier, header);
        (void)recordExtensionSource(db, rows.bytes(0), rows.integer(1), body, raw);
    }
}

std::optional<PortableImportOutcome> portableReceipt(const Database &core, const PortableStage &stage)
{
    Query row(core, R"(SELECT carrier,playlists,proposals,listens,core_frontier,history_frontier
        FROM ops_portable_import WHERE digest=?1)", ByteView(stage.digest()));
    if (!row.next()) return std::nullopt;
    return PortableImportOutcome{static_cast<Carrier>(row.integer(0)), static_cast<std::size_t>(row.integer(1)),
        static_cast<std::size_t>(row.integer(2)), static_cast<std::size_t>(row.integer(3)),
        static_cast<std::uint64_t>(row.integer(4)), static_cast<std::uint64_t>(row.integer(5)), true};
}

bool portableReceiptNeedsRepair(const Database &core, const PortableStage &stage, const PortableStop &stop)
{
    if (stage.carrier() != Carrier::Mlb) return false;
    Query sections(stage.rows(), R"(SELECT i.position,i.owner,i.body,s.digest FROM incoming i
        JOIN segments s USING(segment)
        WHERE i.kind=?1 AND i.owner<>'' AND NOT EXISTS(
            SELECT 1 FROM incoming n WHERE n.kind=i.kind AND n.owner=i.owner AND n.position>i.position)
        ORDER BY i.position)", RowId(Section));
    while (sections.next()) {
        checkCancelled(stop);
        const auto header = decodeRecord(sections.bytes(2));
        const auto *retired = get<bool>(member(header, "retired"));
        if (!retired || !*retired) continue;
        if (rowlessRetiredOrderNeedsRepair(core, stage.rows(), sections.text(1),
                sections.integer(0), sections.bytes(3), stop))
            return true;
    }
    return false;
}

PortableImportOutcome repairPortableReceipt(const Database &core, const PortableStage &stage,
    const PortableImportOutcome &receipt, CatalogueCommit &catalogue, const PortableStop &stop)
{
    std::size_t repaired = 0;
    Query sections(stage.rows(), R"(SELECT i.position,i.segment,i.body,s.digest,h.body FROM incoming i
        JOIN segments s USING(segment) JOIN incoming h ON h.segment=i.segment AND h.kind=?1
        WHERE i.kind=?2 AND i.owner<>'' AND NOT EXISTS(
            SELECT 1 FROM incoming n WHERE n.kind=i.kind AND n.owner=i.owner AND n.position>i.position)
        ORDER BY i.position)", RowId(Header), RowId(Section));
    while (sections.next()) {
        checkCancelled(stop);
        auto header = decodeRecord(sections.bytes(2));
        const auto bundle = decodeRecord(sections.bytes(4));
        for (const auto field : {"version", "draft", "profile", "origin", "projection", "requires"})
            if (const auto *value = member(bundle, field))
                setMember(header, field, decodeRecord(encodeRecord(*value)));
        setMember(header, "format", stringValue("mzt"));
        if (repairRowlessRetiredOrder(core, stage.rows(), header, sections.integer(0), sections.bytes(3), stop))
            ++repaired;
    }
    if (!repaired) return receipt;
    catalogue.changed = true;
    catalogue.frontier = commitFrontier(core, true);
    write(core, "UPDATE ops_portable_import SET core_frontier=?2 WHERE digest=?1",
        ByteView(stage.digest()), RowId(catalogue.frontier));
    return PortableImportOutcome{receipt.carrier, repaired, 0, 0, catalogue.frontier, receipt.historyFrontier, false};
}

bool portableHasHistory(const PortableStage &stage)
{
    return stage.carrier() != Carrier::Mzt;
}

PortableImportOutcome admitPortable(const Database &core, const PortableStage &stage,
    std::string_view historyOrigin, std::uint64_t historyPosition, bool attached,
    CatalogueCommit &catalogue, const PortableStop &stop, const OwnCheckpoint *restore)
{
    const auto installation = readInstallation(core);
    PortableImportOutcome result{stage.carrier(), 0, 0, 0, installation.frontier, historyPosition};
    catalogue.frontier = installation.frontier;
    validateLocalAuthorship(core, stage, installation.writerOrigin, historyOrigin, attached, stop);
    if (restore) {
        if (!attached || stage.carrier() != Carrier::Mlb || installation.frontier != 0 || historyPosition != 0)
            fail(CoreErrorCode::WrongOwner, "Own-library restore requires a fresh pair");
        restoreCheckpointIdentity(core, stage, *restore, stop);
    }
    recordMeanings(core, stage, stop);
    recordOccurrenceOwners(core, stage, stop);
    retainSections(core, stage, stop);
    const auto pendingPublicConvergences = !restore
        ? collectPendingPublicConvergences(core, stage, stop)
        : std::vector<PendingPublicConvergence>{};
    admitRows(core, stage, stop, catalogue, result, restore != nullptr);
    if (!restore) {
        convergeImportedPublicListings(core, pendingPublicConvergences, installation.writerOrigin, catalogue, stop);
        recordExtensionSources(core, stage, stop, catalogue);
    }
    admitSections(core, stage, stop, catalogue, result, restore != nullptr);
    if (restore) {
        const auto curation = selectCheckpointGenreSettings(stage, restore->prior ? restore->prior->core : nullptr, stop);
        installCheckpointGenreSettings(core, curation);
        restoreCheckpointRecords(core, stage, *restore, catalogue, result, stop);
        if (restore->prior) {
            mergePriorGeneration(core, *restore, catalogue, result, stop);
            reconcileListener(core, *restore, catalogue, stop);
        }
    }
    result.coreFrontier = catalogue.frontier;
    if (!restore) write(core, "INSERT INTO ops_portable_import VALUES(?1,?2,?3,?4,?5,?6,?7)", ByteView(stage.digest()),
        RowId(result.carrier), RowId(result.playlists), RowId(result.proposals), RowId(result.listens),
        RowId(result.coreFrontier), RowId(result.historyFrontier));
    return result;
}

}

namespace muzaiten::domain {
using namespace detail;

CoreResult<std::vector<PortableOrderProposal>> portableOrderProposals(const CorePath &path, std::string_view playlist)
{
    return storeResult([&] {
        checkIdentity(playlist, "playlist");
        const auto core = checkedResult(CoreStore::open(path));
        Query rows(PairProtocol::sql(core), R"(SELECT lower(hex(p.digest)),p.header,p.retired,
            (SELECT count(*) FROM ops_portable_proposal_record r WHERE (r.playlist_rid,r.digest)=(p.playlist_rid,p.digest)
                AND r.kind='occurrence') FROM ops_portable_proposal p JOIN identity i ON i.rid=p.playlist_rid
            WHERE i.public_id=?1 ORDER BY p.digest LIMIT 129)", playlist);
        std::vector<PortableOrderProposal> result;
        while (rows.next()) {
            if (result.size() == 128) fail(CoreErrorCode::ResourceRefused, "Too many portable order proposals");
            const auto header = musicdata::decodeRecord(rows.bytes(1));
            result.push_back({std::string(rows.text(0)), std::string(musicdata::textMember(header, "revision")),
                std::size_t(rows.integer(3)), rows.integer(2) != 0});
        }
        return result;
    });
}

CoreResult<std::vector<CorePlaylistOccurrence>> portableProposalOrder(const CorePath &path,
    std::string_view playlist, std::string_view digest, std::size_t first)
{
    return storeResult([&] {
        checkIdentity(playlist, "playlist");
        if (digest.size() != 64 || first > 1'000'000)
            fail(CoreErrorCode::Rejected, "Invalid portable proposal selection");
        const auto core = checkedResult(CoreStore::open(path));
        Query rows(PairProtocol::sql(core), R"(SELECT r.seq,r.body FROM ops_portable_proposal_record r
            JOIN identity i ON i.rid=r.playlist_rid WHERE i.public_id=?1 AND r.digest=unhex(?2)
            AND r.kind='occurrence' AND r.seq>=?3 ORDER BY r.seq LIMIT 128)", playlist, digest, RowId(first));
        std::vector<CorePlaylistOccurrence> result;
        while (rows.next()) result.push_back({0, rows.integer(0), musicdata::decodeRecord(rows.bytes(1))});
        return result;
    });
}

}

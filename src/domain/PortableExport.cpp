#include "domain/PortableExport.h"

#include "domain/CorePlaylists.h"

#include "domain/DomainCoordinator.h"
#include "domain/CoreGraph.h"
#include "domain/CoreStore.h"
#include "domain/CoreViewsInternal.h"
#include "domain/LegacyConstants.h"
#include "domain/PairProtocol.h"
#include "musicdata/ReaderRules.h"
#include "musicdata/RecordReferences.h"
#include "musicdata/SharingProjection.h"
#include "musicdata/TypeId.h"

#include <algorithm>
#include <map>
#include <set>

namespace muzaiten::domain::detail {
namespace {

using namespace musicdata;
using enum RecordKind;

Value number(std::uint64_t value) { return {value}; }

Value privateHeader(Carrier carrier, std::string_view origin)
{
    auto header = object();
    setMember(header, "format", stringValue(carrier == Carrier::Mhm ? "mhm" : "mlb"));
    setMember(header, "version", number(1));
    setMember(header, "draft", number(6));
    setMember(header, "profile", stringValue("private"));
    setMember(header, "generation", stringValue(TypeId::mint("generation").format()));
    setMember(header, "origin", stringValue(origin));
    return header;
}

void add(TransformRecords &records, RecordKind kind, Value body, TransformContext &context)
{
    context.checkpoint();
    records.emplace_back(kind, encodeNamed(kind, body), &context.memory);
}

void addPassage(const Database &core, const Database &history, Carrier carrier,
    TransformRecords &records, TransformContext &context)
{
    for (const auto kind : {Artist, Work, ReleaseGroup, Release, Recording, Listing, Connection, File,
            Artwork, Mark, Collection, Member, History, Listen, Evidence, Link, Annotation, Ext}) {
        const bool playlist = carrier == Carrier::Mzt, bundle = carrier == Carrier::Mlb;
        if ((!bundle && (kind == Collection || kind == Member)) || (playlist && (kind == History || kind == Listen)))
            continue;
        const auto name = recordName(kind);
        const bool both = !playlist && (kind == History || kind == Listen || kind == Evidence || kind == Link || kind == Annotation);
        if (!both) {
            Query rows(core, "SELECT r.body FROM identity i JOIN record r USING(rid) WHERE r.kind=?1 ORDER BY i.public_id", name);
            while (rows.next()) add(records, kind, decodeRecord(rows.bytes(0)), context);
        } else {
            // The coordinator has pinned the two snapshots. Merge sorted
            // owner streams without opening an independently advancing cut.
            Query first(core, "SELECT i.public_id,r.body FROM identity i JOIN record r USING(rid) WHERE r.kind=?1 ORDER BY i.public_id", name);
            Query other(history, R"(SELECT i.public_id,r.body FROM history_identity i
                JOIN history_record r USING(rid) WHERE r.kind=?1 ORDER BY i.public_id)", name);
            auto a = first.next(), b = other.next();
            while (a || b) {
                if (a && b && first.text(0) == other.text(0))
                    fail(CoreErrorCode::WrongOwner, "Portable ID is held by both stores");
                if (a && (!b || first.text(0) < other.text(0))) {
                    add(records, kind, decodeRecord(first.bytes(1)), context);
                    a = first.next();
                } else {
                    add(records, kind, decodeRecord(other.bytes(1)), context);
                    b = other.next();
                }
            }
        }
    }
}

class SelectedPassage {
public:
    SelectedPassage(const Database &coreStore, const Database &historyStore, Carrier format, TransformContext &transform)
        : core(coreStore), history(historyStore), carrier(format), context(transform),
          records(&transform.memory), nodes(&transform.memory), pending(&transform.memory),
          seen(&transform.memory), order(&transform.memory), knownDerived(&transform.memory),
          checkedOrigins(&transform.memory), historyOnlyOrigins(&transform.memory),
          playlistParts(&transform.memory), annotatedMarks(&transform.memory) {}

    void playlist(const Value &header, TransformRecords &places, TransformRecords &out, bool sharing);
    void histories(const ExportNames &listeners, const ExportNames &lineages, TransformRecords &out);
    ExportNames takePrivateOrigins() { return std::move(knownDerived); }

private:
    enum class Tier { None, Support, Context, Selected };
    struct Node { Tier tier{}, visited{}; std::optional<std::size_t> record; };

    void reach(std::string_view id, Tier tier, std::optional<std::size_t> record = {});
    void collect(Query rows, bool inHistory, Tier tier);
    void expand();
    void expandRecord(std::string_view id, const TransformRecord &record, Tier tier, Tier previous);
    void dependents(std::string_view id, Tier tier);
    void audio(std::string_view id);
    void origins(std::string_view id, bool include);
    void scanOrigins(const TransformRecord &record, bool include);
    void finish(TransformRecords &out, TransformRecords *places = nullptr);

    const Database &core;
    const Database &history;
    const Carrier carrier;
    TransformContext &context;
    TransformRecords records;
    std::pmr::map<std::pmr::string, Node, std::less<>> nodes;
    std::pmr::vector<std::string_view> pending;
    std::pmr::set<std::pair<bool, RowId>> seen;
    std::pmr::vector<std::pair<std::pmr::string, std::size_t>> order;
    ExportNames knownDerived;
    ExportNames checkedOrigins;
    ExportNames historyOnlyOrigins;
    ExportNames playlistParts;
    struct AnnotatedMark { RowId rid; std::pmr::string id; Bytes body; };
    std::pmr::multimap<std::pmr::string, AnnotatedMark, std::less<>> annotatedMarks;
};

void SelectedPassage::reach(std::string_view id, Tier tier, std::optional<std::size_t> record)
{
    if (id.empty() || (carrier == Carrier::Mhm && !historyRecordKind(prefix(id)))) return;
    const auto it = nodes.try_emplace(std::pmr::string(id, &context.memory)).first;
    auto &node = it->second;
    if (record && !node.record) node.record = record;
    if (tier <= node.tier) return;
    node.tier = tier;
    pending.push_back(it->first);
}

void SelectedPassage::collect(Query rows, bool inHistory, Tier tier)
{
    while (rows.next()) {
        context.checkpoint();
        const auto id = rows.text(1);
        const auto kind = recordKind(rows.text(2));
        if (carrier == Carrier::Mzt && (kind == Collection || kind == Member || kind == History || kind == Listen))
            continue;
        if (carrier == Carrier::Mhm && (kind == Collection || kind == Member)) continue;
        if (!seen.emplace(inHistory, rows.integer(0)).second) {
            reach(id, tier);
            continue;
        }
        auto body = decodeRecord(rows.bytes(3));
        if (carrier == Carrier::Mzt && kind == Ext
            && std::ranges::any_of(items(member(body, "about")), [&](const Value &target) {
                const auto owner = asText(target);
                const auto type = prefix(owner);
                return oneOf(type, "history|listen|collection|member")
                    || (oneOf(type, "playlist|occurrence|revision|version|proposal|episode") && !playlistParts.contains(owner));
            })) continue;
        const auto index = records.size();
        add(records, kind, std::move(body), context);
        order.emplace_back(std::pmr::string(id, &context.memory), index);
        if (id.empty()) {
            expandRecord(id, records.back(), tier, Tier::None);
        } else {
            const auto previous = nodes.find(id);
            if (previous != nodes.end() && previous->second.record)
                fail(CoreErrorCode::WrongOwner, "Portable ID is held by both stores");
            reach(id, tier, index);
        }
    }
}

void SelectedPassage::origins(std::string_view id, bool include)
{
    if (id.empty() || !checkedOrigins.emplace(id).second) return;
    bool foundInCore = false;
    Query flag(core, R"(SELECT 1 FROM identity i CROSS JOIN link l ON l.private_rid=i.rid
        WHERE i.public_id=?1 AND l.private_derived=1 AND l.private_rid IS NOT NULL LIMIT 1)", id);
    if (flag.next()) {
        foundInCore = true;
        knownDerived.emplace(id);
        if (include) {
            collect(Query(core, R"(SELECT r.rid,j.public_id,r.kind,r.body FROM identity i
                CROSS JOIN link l ON l.private_rid=i.rid CROSS JOIN record r ON r.rid=l.rid
                CROSS JOIN identity j ON j.rid=r.rid
                WHERE i.public_id=?1 AND l.private_derived=1 AND l.private_rid IS NOT NULL)", id), false, Tier::Selected);
        }
    }
    Query historyFlag(history, R"(SELECT r.body FROM history_assertion_key k
        CROSS JOIN history_revision v USING(k) CROSS JOIN history_record r ON r.rid=v.rid
        WHERE k.kind='link' AND k.first=?1
        UNION ALL
        SELECT r.body FROM history_assertion_key k
        CROSS JOIN history_revision v USING(k) CROSS JOIN history_record r ON r.rid=v.rid
        WHERE k.kind='link' AND k.second IN ('listen-of','same-listen') AND k.third=?1)", id);
    while (historyFlag.next()) {
        context.checkpoint();
        const auto body = decodeRecord(historyFlag.bytes(0));
        if (privateDerived(body) && textMember(body, "private_derived") == id) {
            knownDerived.emplace(id);
            if (!foundInCore) historyOnlyOrigins.emplace(id);
            break;
        }
    }
}

void SelectedPassage::scanOrigins(const TransformRecord &record, bool include)
{
    const auto [kind, body] = decodeNamed(record.bytes, context);
    origins(textMember(body, "id"), include);
    if (kind == Release)
        releaseTracks(body, [&](const Value &track) { origins(textMember(track, "id"), include); });
    recordReferences(carrier, kind, body, [&](std::string_view target, ReferenceSlot) {
        origins(target, include);
    });
}

void SelectedPassage::audio(std::string_view id)
{
    if (id.empty()) return;
    collect(Query(core, R"(SELECT r.rid,j.public_id,r.kind,r.body FROM identity i
        CROSS JOIN evidence e ON e.subject_rid=i.rid CROSS JOIN record r ON r.rid=e.rid
        CROSS JOIN identity j ON j.rid=r.rid WHERE i.public_id=?1 AND e.kind IN ('chromaprint/1','audio-match/1'))", id),
        false, Tier::Context);
}

void SelectedPassage::dependents(std::string_view id, Tier tier)
{
    const bool playlist = carrier == Carrier::Mzt;
    const auto type = prefix(id);
    if (playlist || tier >= Tier::Context) {
        collect(Query(core, R"(SELECT r.rid,j.public_id,r.kind,r.body FROM identity i
            CROSS JOIN ext_about a ON a.target_rid=i.rid CROSS JOIN record r ON r.rid=a.ext_rid
            CROSS JOIN identity j ON j.rid=r.rid WHERE i.public_id=?1)", id), false, Tier::Selected);
    }
    if (playlist || tier == Tier::Selected || (tier == Tier::Context && catalogueEntity(type))) {
        collect(Query(core, R"(SELECT r.rid,j.public_id,r.kind,r.body FROM identity i
            CROSS JOIN evidence e ON e.subject_rid=i.rid CROSS JOIN record r ON r.rid=e.rid
            CROSS JOIN identity j ON j.rid=r.rid WHERE i.public_id=?1
            AND (?2 OR e.kind IN ('claim/1','catalogue-metadata/1','private-metadata/1','chromaprint/1','audio-match/1')))",
            id, RowId(playlist || tier == Tier::Selected)), false, tier);
        collect(Query(core, R"(SELECT r.rid,j.public_id,r.kind,r.body FROM identity i
            CROSS JOIN link_key k ON k.from_rid=i.rid CROSS JOIN link l USING(k) CROSS JOIN record r ON r.rid=l.rid
            CROSS JOIN identity j ON j.rid=r.rid WHERE i.public_id=?1
            AND (?2 OR k.relation IN ('same-as','identified-by')))", id, RowId(playlist || tier == Tier::Selected)), false, tier);
    }
    if (playlist || (tier >= Tier::Context && catalogueEntity(type))) {
        collect(Query(core, R"(SELECT r.rid,j.public_id,r.kind,r.body FROM identity i
            CROSS JOIN link_key k ON k.to_rid=i.rid CROSS JOIN link l USING(k) CROSS JOIN record r ON r.rid=l.rid
            CROSS JOIN identity j ON j.rid=r.rid WHERE i.public_id=?1 AND (k.relation='same-as' OR
                (?2 AND k.relation IN ('listing-of','file-of','plays-recording') AND k.state=3)))",
            id, RowId(playlist && (type == "recording" || type == "track"))), false, tier);
    }
    if (playlist) {
        collect(Query(core, R"(SELECT r.rid,j.public_id,r.kind,r.body FROM identity i
            CROSS JOIN annotation_key k ON k.subject_rid=i.rid CROSS JOIN annotation a USING(k)
            CROSS JOIN record r ON r.rid=a.rid CROSS JOIN identity j ON j.rid=r.rid WHERE i.public_id=?1)", id), false, tier);
        const auto [firstMark, lastMark] = annotatedMarks.equal_range(id);
        for (auto it = firstMark; it != lastMark; ++it) {
            context.checkpoint();
            const auto &m = it->second;
            if (!seen.emplace(false, m.rid).second) {
                reach(m.id, tier);
                continue;
            }
            const auto index = records.size();
            add(records, Mark, decodeRecord(m.body), context);
            order.emplace_back(m.id, index);
            reach(m.id, tier, index);
        }
    } else if (tier == Tier::Selected) {
        collect(Query(history, R"(SELECT r.rid,j.public_id,r.kind,r.body FROM history_identity i
            CROSS JOIN history_evidence e ON e.subject_rid=i.rid CROSS JOIN history_record r ON r.rid=e.rid
            CROSS JOIN history_identity j ON j.rid=r.rid WHERE i.public_id=?1)", id), true, tier);
        collect(Query(history, R"(SELECT r.rid,j.public_id,r.kind,r.body FROM history_assertion_key k
            CROSS JOIN history_revision v USING(k) CROSS JOIN history_record r ON r.rid=v.rid
            CROSS JOIN history_identity j ON j.rid=r.rid WHERE k.kind='link' AND k.first=?1
            UNION ALL
            SELECT r.rid,j.public_id,r.kind,r.body FROM history_assertion_key k
            CROSS JOIN history_revision v USING(k) CROSS JOIN history_record r ON r.rid=v.rid
            CROSS JOIN history_identity j ON j.rid=r.rid
            WHERE k.kind='link' AND k.second='same-listen' AND k.third=?1)", id), true, tier);
    }
}

void SelectedPassage::expandRecord(std::string_view id, const TransformRecord &record, Tier tier, Tier previous)
{
    const auto [kind, body] = decodeNamed(record.bytes, context);
    if (previous == Tier::None) {
        recordReferences(carrier, kind, body, [&](std::string_view target, ReferenceSlot slot) {
            if (slot != ReferenceSlot::Alias)
                reach(target, carrier == Carrier::Mzt ? Tier::Selected : Tier::Support);
        });
        if (kind == Link || kind == Annotation) {
            for (const auto &cite : items(member(body, "cites")))
                if (carrier == Carrier::Mzt || oneOf(prefix(asText(cite)), "link|evidence"))
                    reach(asText(cite), carrier == Carrier::Mzt ? Tier::Selected : Tier::Support);
        }
        if (carrier == Carrier::Mhm && kind == Link) {
            const auto from = textMember(body, "from"), relation = textMember(body, "relation"), to = textMember(body, "to");
            collect(Query(core, R"(SELECT r.rid,j.public_id,r.kind,r.body FROM identity i
                CROSS JOIN link_key k ON k.from_rid=i.rid CROSS JOIN link l USING(k) CROSS JOIN record r ON r.rid=l.rid
                CROSS JOIN identity j ON j.rid=r.rid WHERE i.public_id=?1 AND k.relation=?2 AND k.to_term=?3)",
                from, relation, to), false, Tier::Support);
            collect(Query(history, R"(SELECT r.rid,j.public_id,r.kind,r.body FROM history_assertion_key k
                CROSS JOIN history_revision v USING(k) CROSS JOIN history_record r ON r.rid=v.rid
                CROSS JOIN history_identity j ON j.rid=r.rid WHERE k.kind='link' AND k.first=?1 AND k.second=?2 AND k.third=?3)",
                from, relation, to), true, Tier::Support);
        }
    }
    if (carrier == Carrier::Mzt || tier >= Tier::Context) {
        if (kind == Release) {
            releaseTracks(body, [&](const Value &track) { reach(textMember(track, "id"), tier); });
            recordReferences(carrier, kind, body, [&](std::string_view target, ReferenceSlot) { reach(target, tier); });
        }
        if (carrier == Carrier::Mhm && kind == Listing) audio(id);
    }
    if (carrier != Carrier::Mhm || tier != Tier::Selected) return;
    if (kind == Listen) {
        reach(textMember(body, "recording"), Tier::Context);
        const auto *source = member(body, "source");
        for (const auto field : {"file", "listing"}) audio(text(member(source, field)));
    } else if (kind == Annotation) {
        const auto subject = textMember(body, "subject");
        if (prefix(subject) == "mark")
            reach(subject, Tier::Selected);
        else if (catalogueEntity(prefix(subject)))
            reach(subject, Tier::Context);
    } else if (kind == Mark) {
        const auto subject = textMember(body, "subject");
        if (catalogueEntity(prefix(subject)))
            reach(subject, Tier::Context);
    } else if (kind == Link && textMember(body, "relation") == "listen-of") {
        reach(textMember(body, "to"), Tier::Context);
    }
}

void SelectedPassage::expand()
{
    while (!pending.empty()) {
        context.checkpoint();
        const auto id = pending.back();
        pending.pop_back();
        auto &node = nodes.find(id)->second;
        const auto tier = node.tier;
        if (node.visited == tier) continue;
        const auto previous = std::exchange(node.visited, tier);
        if (prefix(id) == "track") {
            Query release(core, R"(SELECT j.public_id FROM identity i CROSS JOIN track_owner t ON t.track_rid=i.rid
                CROSS JOIN identity j ON j.rid=t.release_rid WHERE i.public_id=?1)", id);
            if (release.next()) reach(release.text(0), tier);
        } else if (!node.record) {
            collect(Query(core, R"(SELECT r.rid,i.public_id,r.kind,r.body FROM identity i JOIN record r USING(rid)
                WHERE i.public_id=?1)", id), false, tier);
            if (carrier == Carrier::Mhm)
                collect(Query(history, R"(SELECT r.rid,i.public_id,r.kind,r.body FROM history_identity i
                    JOIN history_record r USING(rid) WHERE i.public_id=?1)", id), true, tier);
        }
        if (node.record) expandRecord(id, records[*node.record], tier, previous);
        if (carrier == Carrier::Mzt || tier >= Tier::Context) dependents(id, tier);
    }
}

void SelectedPassage::finish(TransformRecords &out, TransformRecords *places)
{
    expand();
    std::ranges::sort(order, {}, [&](const auto &item) { return std::pair{records[item.second].kind, std::string_view(item.first)}; });
    for (const auto &[id, index] : order) {
        context.checkpoint();
        if (places && records[index].kind == Ext && !places->empty()) {
            out.insert(out.end(), std::make_move_iterator(places->begin()), std::make_move_iterator(places->end()));
            places->clear();
        }
        out.push_back(std::move(records[index]));
    }
    if (places) out.insert(out.end(), std::make_move_iterator(places->begin()), std::make_move_iterator(places->end()));
}

void SelectedPassage::playlist(const Value &header, TransformRecords &places, TransformRecords &out, bool sharing)
{
    const auto own = [&](std::string_view id) {
        if (!id.empty()) {
            playlistParts.emplace(id);
            reach(id, Tier::Selected);
        }
    };
    own(textMember(header, "playlist"));
    {
        Query marks(core, R"(SELECT r.rid,i.public_id,r.body FROM record r JOIN identity i USING(rid)
            WHERE r.kind='mark' AND EXISTS(SELECT 1 FROM annotation_key k WHERE k.subject_rid=r.rid))");
        while (marks.next()) {
            context.checkpoint();
            const auto raw = marks.bytes(2);
            const auto body = decodeRecord(raw);
            const auto subject = textMember(body, "subject");
            if (subject.empty()) continue;
            annotatedMarks.emplace(std::pmr::string(subject, &context.memory),
                AnnotatedMark{marks.integer(0), std::pmr::string(marks.text(1), &context.memory),
                    Bytes(raw.begin(), raw.end())});
        }
    }
    ExportNames placeRecordings(&context.memory);
    for (const auto &row : places) {
        const auto [kind, body] = decodeNamed(row.bytes, context);
        own(textMember(body, "id"));
        if (kind == Trace)
            for (const auto &episode : items(member(body, "episodes")))
                own(textMember(episode, "id"));
        recordReferences(carrier, kind, body, [&](std::string_view id, ReferenceSlot) { reach(id, Tier::Selected); });
        if (const auto id = textMember(body, "recording"); !id.empty() && (kind == Occurrence || kind == Former))
            placeRecordings.emplace(id);
    }
    expand();
    for (const auto &id : placeRecordings) origins(id, !sharing);
    for (std::size_t scan = 0; scan < records.size() || !pending.empty();) {
        while (scan < records.size()) scanOrigins(records[scan++], !sharing);
        if (!pending.empty()) expand();
    }
    if (!sharing) {
        for (const auto &id : placeRecordings)
            requireRule(!historyOnlyOrigins.contains(id), "ADAPTER-PLAYLIST-CLOSURE");
    }
    finish(out, &places);
}

void SelectedPassage::histories(const ExportNames &listeners, const ExportNames &lineages, TransformRecords &out)
{
    for (const auto &listener : listeners) {
        collect(Query(core, R"(SELECT r.rid,j.public_id,r.kind,r.body FROM identity i
            CROSS JOIN annotation_key k ON k.listener_rid=i.rid CROSS JOIN annotation a USING(k)
            CROSS JOIN record r ON r.rid=a.rid CROSS JOIN identity j ON j.rid=r.rid WHERE i.public_id=?1)", listener),
            false, Tier::Selected);
        collect(Query(core, R"(SELECT r.rid,j.public_id,r.kind,r.body FROM identity i
            CROSS JOIN link_key k ON k.from_rid=i.rid CROSS JOIN link l USING(k) CROSS JOIN record r ON r.rid=l.rid
            CROSS JOIN identity j ON j.rid=r.rid WHERE i.public_id=?1 AND k.relation='same-listener'
            UNION ALL
            SELECT r.rid,j.public_id,r.kind,r.body FROM identity i
            CROSS JOIN link_key k ON k.to_rid=i.rid CROSS JOIN link l USING(k) CROSS JOIN record r ON r.rid=l.rid
            CROSS JOIN identity j ON j.rid=r.rid WHERE i.public_id=?1 AND k.relation='same-listener')", listener),
            false, Tier::Selected);
        collect(Query(history, R"(SELECT r.rid,j.public_id,r.kind,r.body FROM history_assertion_key k
            CROSS JOIN history_revision v USING(k) CROSS JOIN history_record r ON r.rid=v.rid
            CROSS JOIN history_identity j ON j.rid=r.rid WHERE k.kind='annotation' AND k.first=?1)", listener),
            true, Tier::Selected);
    }
    for (const auto &lineage : lineages) {
        reach(lineage, Tier::Selected);
        collect(Query(history, R"(SELECT r.rid,j.public_id,r.kind,r.body FROM history_identity i
            CROSS JOIN history_listen l ON l.history_rid=i.rid CROSS JOIN history_record r ON r.rid=l.rid
            CROSS JOIN history_identity j ON j.rid=r.rid WHERE i.public_id=?1)", lineage), true, Tier::Selected);
    }
    finish(out);
    for (const auto &record : out) scanOrigins(record, false);
}

void addOrder(const Database &core, RowId playlist, const Value &header, TransformRecords &records, TransformContext &context)
{
    const auto part = partitionActiveSectionRows(core, playlist, header, [&] { context.checkpoint(); });
    for (const auto &placeRow : part.wirePlaces)
        add(records, placeRow.kind, decodeRecord(placeRow.body), context);
    for (const auto &ctrlRow : part.wireControls)
        add(records, ctrlRow.kind, decodeRecord(ctrlRow.body), context);
}

Value playlistHeader(const Database &core, std::string_view id, RowId &row)
{
    checkIdentity(id, "playlist");
    Query current(core, R"(SELECT p.playlist_rid,p.header FROM identity i JOIN playlist p ON p.playlist_rid=i.rid
        WHERE i.public_id=?1 AND p.retired=0)", id);
    if (!current.next()) fail(CoreErrorCode::Unheld, "Portable playlist is unavailable");
    row = current.integer(0);
    auto header = decodeRecord(current.bytes(1));
    setMember(header, "draft", number(6));
    setMember(header, "profile", stringValue("private"));
    eraseMember(header, "projection");
    return header;
}

void bundleInventory(Value &header, const TransformRecords &records, bool sharing, TransformContext &context)
{
    ExportNames listeners(&context.memory), histories(&context.memory), playlists(&context.memory), collections(&context.memory);
    for (const auto &record : records) {
        context.checkpoint();
        const auto [kind, body] = decodeNamed(record.bytes, context);
        if (kind == History) histories.emplace(textMember(body, "id"));
        if (kind == Collection) collections.emplace(textMember(body, "id"));
        if (kind == Section) playlists.emplace(textMember(body, "playlist"));
        if (kind == Annotation || kind == History) listeners.emplace(textMember(body, "listener"));
        if (kind == Link && textMember(body, "relation") == "same-listener") {
            listeners.emplace(textMember(body, "from"));
            listeners.emplace(textMember(body, "to"));
        }
    }
    const auto names = [](const ExportNames &set) {
        Value::Array values;
        for (const auto &id : set) values.push_back(stringValue(id));
        return Value{std::move(values)};
    };
    auto inventory = historyScope(listeners, histories);
    setMember(inventory, "playlists", names(playlists));
    setMember(inventory, "collections", names(collections));
    setMember(header, "inventory", std::move(inventory));
    auto coverage = object();
    setMember(coverage, "current_state", stringValue(sharing ? "partial" : "complete"));
    setMember(coverage, "causal_history", stringValue("partial"));
    setMember(header, "coverage", std::move(coverage));
}

void rehashBundleSections(TransformRecords &records, TransformContext &context)
{
    for (auto section = records.begin(); section != records.end();) {
        context.checkpoint();
        section = std::find_if(section, records.end(), [](const auto &record) { return record.kind == Section; });
        if (section == records.end()) return;
        auto header = decodeNamed(section->bytes, context).second;
        auto next = std::find_if(std::next(section), records.end(), [](const auto &record) { return record.kind == Section; });
        Sha256 hash;
        for (auto row = std::next(section); row != next; ++row) {
            context.checkpoint();
            hash.add(row->bytes);
        }
        const auto digest = hash.finish();
        setMember(header, "revision", Value{Bytes(digest.begin(), digest.end())});
        section->replace(encodeNamed(Section, header));
        section = next;
    }
}

void addSections(const Database &core, TransformRecords &records, TransformContext &context)
{
    Query playlists(core, R"(SELECT p.playlist_rid,p.retired,p.header FROM playlist p JOIN identity i ON i.rid=p.playlist_rid
        WHERE NOT EXISTS (SELECT 1 FROM ops_queue_doc q WHERE q.playlist_rid=p.playlist_rid AND q.role IN ('auto','radio'))
        ORDER BY i.public_id)");
    while (playlists.next()) {
        context.checkpoint();
        auto header = portableBundleSection(decodeRecord(playlists.bytes(2)), playlists.integer(1) != 0);
        const bool retired = playlists.integer(1) != 0;
        if (retired) {
            add(records, Section, std::move(header), context);
        } else {
            const auto part = partitionActiveSectionRows(core, playlists.integer(0), header, [&] { context.checkpoint(); });
            add(records, Section, std::move(header), context);
            for (const auto &placeRow : part.wirePlaces)
                add(records, placeRow.kind, decodeRecord(placeRow.body), context);
            for (const auto &ctrlRow : part.wireControls)
                add(records, ctrlRow.kind, decodeRecord(ctrlRow.body), context);
        }
    }
}

void pruneUnemittedSectionAssertions(TransformRecords &records, TransformContext &context)
{
    ExportNames sectionIds(&context.memory);
    for (const auto &record : records) {
        context.checkpoint();
        if (record.kind == Section) {
            const auto [kind, body] = decodeNamed(record.bytes, context);
            if (const auto id = textMember(body, "playlist"); !id.empty()) sectionIds.emplace(id);
        } else if (record.kind == Occurrence || record.kind == Former || record.kind == Version
                   || record.kind == Revision || record.kind == Proposal) {
            const auto [kind, body] = decodeNamed(record.bytes, context);
            if (const auto id = textMember(body, "id"); !id.empty()) sectionIds.emplace(id);
        } else if (record.kind == Trace) {
            const auto [kind, body] = decodeNamed(record.bytes, context);
            for (const auto &episode : items(member(body, "episodes"))) {
                if (const auto id = textMember(episode, "id"); !id.empty()) sectionIds.emplace(id);
            }
        }
    }
    std::erase_if(records, [&](const TransformRecord &record) {
        context.checkpoint();
        if (record.kind != Evidence && record.kind != Annotation) return false;
        const auto [kind, body] = decodeNamed(record.bytes, context);
        const auto subject = textMember(body, "subject");
        if (!oneOf(prefix(subject), "playlist|occurrence|version|revision|proposal|episode")) return false;
        return !sectionIds.contains(subject);
    });
}

void projectSharedExtensionDisplay(const Database &core, const Value &header,
    TransformRecords &records, TransformContext &context)
{
    CoreViewOptions viewOptions;
    viewOptions.cancelled = context.options.cancelled;
    CoreView view(core, viewOptions);
    const bool hasQueueHints = Query(core,
        "SELECT 1 FROM sqlite_master WHERE type='table' AND name='ops_queue_occurrence_hint'").next();
    const auto isExtensionUri = [](std::string_view value) -> bool {
        if (value.starts_with("muzaiten-ext:") && value.size() > std::string_view("muzaiten-ext:").size())
            return true;
        if (value.starts_with("ext:")) {
            const auto rest = value.substr(4);
            const auto slash = rest.find('/');
            return slash != std::string_view::npos && slash > 0 && slash + 1 < rest.size();
        }
        return false;
    };
    const auto valueIndicatesExtensionRef = [&](const auto &self, const Value &value, int depth) -> bool {
        if (depth > 4) return false;
        if (const auto *s = get<std::string>(&value))
            return isExtensionUri(*s);
        if (const auto *arr = get<Value::Array>(&value)) {
            for (const auto &el : *arr)
                if (self(self, el, depth + 1)) return true;
            return false;
        }
        if (const auto *map = get<Value::Map>(&value)) {
            for (const auto &[k, v] : *map) {
                const auto key = asText(k);
                if (key == "account_display_mask") return true;
                if (oneOf(key, "extension|extension_id|extension_listing|extension_connection"
                               "|service|service_id|service_key|provider|listing|media_uri")) {
                    if (const auto *s = get<std::string>(&v); s && !s->empty()) return true;
                    if (marked(&v)) return true;
                }
                if (self(self, v, depth + 1)) return true;
            }
        }
        return false;
    };
    const auto occurrenceBodyIndicatesExtension = [&](const Value &body, const Value *sources) -> bool {
        if (!textMember(body, "connection").empty() || marked(member(body, "connection")))
            return true;
        if (isExtensionUri(textMember(body, "text")))
            return true;
        if (const auto *src = member(body, "source"); src && get<Value::Map>(src)) {
            if (valueIndicatesExtensionRef(valueIndicatesExtensionRef, *src, 0))
                return true;
            if (const auto *idx = get<std::uint64_t>(member(*src, "source"))) {
                if (const auto *arr = get<Value::Array>(sources); arr && *idx < arr->size()) {
                    if (valueIndicatesExtensionRef(valueIndicatesExtensionRef, (*arr)[*idx], 0))
                        return true;
                }
            }
        }
        if (const auto *flds = get<Value::Array>(member(body, "fields"))) {
            for (const auto &entry : *flds) {
                const auto *tuple = get<Value::Array>(&entry);
                if (!tuple || tuple->size() != 2) continue;
                const auto key = asText((*tuple)[0]);
                const auto &val = (*tuple)[1];
                if (key == "account_display_mask") return true;
                if (oneOf(key, "extension|extension_id|extension_listing|extension_connection"
                               "|service|service_id|service_key|provider|listing|media_uri")) {
                    if (const auto *s = get<std::string>(&val); s && !s->empty()) return true;
                }
                if (valueIndicatesExtensionRef(valueIndicatesExtensionRef, val, 0))
                    return true;
            }
        }
        if (const auto *exts = member(body, "extensions"); exts && get<Value::Map>(exts)) {
            if (valueIndicatesExtensionRef(valueIndicatesExtensionRef, *exts, 0))
                return true;
        }
        return false;
    };
    const auto isExtensionOnlyRecording = [&](std::string_view recordingId) {
        if (recordingId.empty() || prefix(recordingId) != "recording" || !identityRow(core, recordingId))
            return false;
        const auto srcs = view.recordingSources(recordingId);
        bool hasListing = false;
        for (const auto &src : srcs) {
            if (src.kind == RecordingSourceKind::File) return false;
            if (src.kind == RecordingSourceKind::Listing) hasListing = true;
        }
        return hasListing;
    };
    struct ExtensionOrigin {
        bool matched = false;
        std::string listingId;
    };
    const auto occurrenceQueueHintOrigin = [&](std::string_view occId) -> ExtensionOrigin {
        ExtensionOrigin origin;
        if (!hasQueueHints || occId.empty()) return origin;
        Query row(core, R"(SELECT h.body FROM ops_queue_occurrence_hint h
            JOIN identity i ON i.rid=h.occurrence_rid WHERE i.public_id=?1)", occId);
        if (!row.next()) return origin;
        try {
            const auto decoded = decodeRecord(row.bytes(0));
            if (!get<Value::Map>(&decoded)) return origin;
            const auto hintListing = textMember(decoded, "extension_listing");
            if (prefix(hintListing) == "listing") {
                origin.matched = true;
                origin.listingId = std::string(hintListing);
                return origin;
            }
            if (!textMember(decoded, "extension").empty()
                || !textMember(decoded, "service").empty()
                || !textMember(decoded, "service_key").empty()
                || !textMember(decoded, "extension_connection").empty()
                || !textMember(decoded, "media_uri").empty()
                || member(decoded, "account_display_mask") != nullptr) {
                origin.matched = true;
            }
        } catch (const CodecError &) {
        }
        return origin;
    };
    const auto occurrenceEvidenceExtensionOrigin = [&](std::string_view occId) -> ExtensionOrigin {
        ExtensionOrigin origin;
        if (occId.empty()) return origin;
        Query rows(core, R"(SELECT e.kind, r.body FROM identity i
            JOIN evidence e ON e.subject_rid=i.rid
            JOIN record r ON r.rid=e.rid
            WHERE i.public_id=?1
              AND e.kind IN (?2, ?3, 'org.muzaiten.library-row/1', 'provider-row/1')
            ORDER BY e.rid DESC)",
            occId, playlistItemMetadataKind, legacyPlaylistMatchKind);
        bool checkedPlaylistItem = false;
        while (rows.next()) {
            const auto kind = rows.text(0);
            if (kind == "provider-row/1") {
                origin.matched = true;
                continue;
            }
            if (kind == playlistItemMetadataKind) {
                if (checkedPlaylistItem) continue;
                checkedPlaylistItem = true;
            }
            try {
                const auto ev = decodeRecord(rows.bytes(1));
                const auto *val = member(ev, "value");
                if (!val || !get<Value::Map>(val)) continue;
                if (kind == playlistItemMetadataKind) {
                    const auto extListing = textMember(*val, "extension_listing");
                    if (prefix(extListing) == "listing") {
                        origin.matched = true;
                        if (origin.listingId.empty()) origin.listingId = std::string(extListing);
                    }
                    if (!textMember(*val, "extension").empty()
                        || !textMember(*val, "service").empty()
                        || !textMember(*val, "service_key").empty()
                        || !textMember(*val, "media_uri").empty()
                        || isExtensionUri(textMember(*val, "external_id"))
                        || isExtensionUri(textMember(*val, "path"))) {
                        origin.matched = true;
                    }
                } else if (kind == legacyPlaylistMatchKind) {
                    if (!textMember(*val, "extension").empty()
                        || !textMember(*val, "service").empty()
                        || isExtensionUri(textMember(*val, "media_uri"))
                        || isExtensionUri(textMember(*val, "path"))) {
                        origin.matched = true;
                    }
                } else if (kind == "org.muzaiten.library-row/1") {
                    const auto *cols = member(*val, "columns");
                    if (!cols || !get<Value::Map>(cols)) continue;
                    for (const auto key : {"extension_listing", "extensionListingId"}) {
                        const auto l = textMember(*cols, key);
                        if (prefix(l) == "listing") {
                            origin.matched = true;
                            if (origin.listingId.empty()) origin.listingId = std::string(l);
                        }
                    }
                    if (!textMember(*cols, "extension").empty()
                        || !textMember(*cols, "service").empty()
                        || !textMember(*cols, "media_uri").empty()
                        || isExtensionUri(textMember(*cols, "path"))
                        || isExtensionUri(textMember(*cols, "track_path"))) {
                        origin.matched = true;
                    }
                }
            } catch (const CodecError &) {
            }
        }
        return origin;
    };
    const auto rewriteDisplay = [](Value &body, const PublicCatalogueDisplay &pub) {
        auto *display = editMember(body, "display");
        if (!display || !get<Value::Map>(display)) return;
        if (!pub.title.empty()) setMember(*display, "title", stringValue(pub.title));
        else eraseMember(*display, "title");
        if (pub.durationMs > 0) setMember(*display, "duration_ms", Value{pub.durationMs});
        else eraseMember(*display, "duration_ms");
    };
    std::optional<Value> sectionSources;
    const Value *headerSources = member(header, "sources");
    for (auto &record : records) {
        context.checkpoint();
        if (record.kind == Section) {
            const auto [kind, body] = decodeNamed(record.bytes, context);
            if (const auto *srcs = member(body, "sources"); srcs && get<Value::Array>(srcs))
                sectionSources = decodeRecord(encodeRecord(*srcs));
            else
                sectionSources.reset();
            continue;
        }
        if (record.kind != Occurrence && record.kind != Member) continue;
        auto [kind, body] = decodeNamed(record.bytes, context);
        if (kind == Occurrence) {
            const auto boundTo = textMember(body, "bound_to");
            const auto recording = textMember(body, "recording");
            if (prefix(boundTo) == "file") continue;
            std::optional<PublicCatalogueDisplay> pub;
            if (prefix(boundTo) == "listing") {
                pub = view.publicListingCatalogueDisplay(boundTo, recording);
            } else {
                const auto occId = textMember(body, "id");
                const auto hintOrigin = occurrenceQueueHintOrigin(occId);
                const auto evOrigin = occurrenceEvidenceExtensionOrigin(occId);
                const Value *activeSources = sectionSources ? &*sectionSources : headerSources;
                const bool bodyExt = occurrenceBodyIndicatesExtension(body, activeSources);
                const std::string_view listingId = !hintOrigin.listingId.empty()
                    ? std::string_view(hintOrigin.listingId)
                    : std::string_view(evOrigin.listingId);
                if (!listingId.empty()) {
                    pub = view.publicListingCatalogueDisplay(listingId, recording);
                } else if (hintOrigin.matched || evOrigin.matched || bodyExt
                           || isExtensionOnlyRecording(recording)) {
                    pub = !recording.empty()
                        ? view.publicListingCatalogueDisplay({}, recording)
                        : PublicCatalogueDisplay{};
                }
            }
            if (!pub) continue;
            rewriteDisplay(body, *pub);
        } else {
            const auto subject = textMember(body, "subject");
            std::optional<PublicCatalogueDisplay> pub;
            if (prefix(subject) == "listing") {
                pub = view.publicListingCatalogueDisplay(subject);
            } else if (isExtensionOnlyRecording(subject)) {
                pub = view.publicListingCatalogueDisplay({}, subject);
            } else if (const auto *exts = member(body, "extensions");
                       exts && get<Value::Map>(exts)
                       && valueIndicatesExtensionRef(valueIndicatesExtensionRef, *exts, 0)) {
                pub = !subject.empty() && prefix(subject) == "recording"
                    ? view.publicListingCatalogueDisplay({}, subject)
                    : PublicCatalogueDisplay{};
            }
            if (!pub) continue;
            rewriteDisplay(body, *pub);
        }
        auto encoded = encodeNamed(kind, body);
        if (!std::ranges::equal(encoded, record.bytes))
            record.replace(std::move(encoded));
    }
}

}

void exportPortable(const PairedRead &read, const ExportPortable &command, const std::function<bool()> &stop)
try {
    const auto &core = PairProtocol::sql(read.core);
    const auto &history = PairProtocol::sql(read.history);
    const auto installation = readInstallation(core);
    TransformOptions options;
    options.reader.structure.profile = ValueProfile::Muzaiten;
    options.reader.structure.decodedBudget = 256ULL << 20;
    options.cancelled = [&] { return stop() || (command.cancelled && command.cancelled->load()); };
    TransformContext context(options);
    TransformRecords records(&context.memory);
    ExportNames knownDerived(&context.memory);
    ExportNames selectedHistories(&context.memory);
    Value header;
    if (command.carrier == Carrier::Mzt) {
        RowId row = 0;
        header = playlistHeader(core, command.selection, row);
        TransformRecords places(&context.memory);
        addOrder(core, row, header, places, context);
        SelectedPassage selected(core, history, command.carrier, context);
        selected.playlist(header, places, records, command.sharing);
        knownDerived = selected.takePrivateOrigins();
        selectPrivatePlaylist(header, records, context);
    } else if (command.carrier == Carrier::Mhm) {
        checkIdentity(command.selection, "listener");
        ExportNames listeners(&context.memory), histories(&context.memory);
        listeners.emplace(command.selection);
        if (command.histories.empty()) {
            Query owned(history, R"(SELECT i.public_id FROM history_lineage h
                JOIN history_identity i ON h.rid=i.rid WHERE h.listener_id=?1)", command.selection);
            while (owned.next()) {
                context.checkpoint();
                histories.emplace(owned.text(0));
            }
        } else for (const auto &id : command.histories) {
            checkIdentity(id, "history");
            Query owned(history, R"(SELECT 1 FROM history_lineage h JOIN history_identity i ON h.rid=i.rid
                WHERE i.public_id=?1 AND h.listener_id=?2)", id, command.selection);
            if (!owned.next()) fail(CoreErrorCode::Unheld, "History does not belong to the selected listener");
            histories.emplace(id);
        }
        selectedHistories = histories;
        header = privateHeader(Carrier::Mhm, installation.writerOrigin);
        setMember(header, "selection", historyScope(listeners, histories));
        SelectedPassage selected(core, history, command.carrier, context);
        selected.histories(listeners, histories, records);
        knownDerived = selected.takePrivateOrigins();
        describePrivateHistory(header, records, context);
    } else {
        header = privateHeader(Carrier::Mlb, installation.writerOrigin);
        addPassage(core, history, command.carrier, records, context);
        sortExtensions(records, context);
        addSections(core, records, context);
        pruneUnemittedSectionAssertions(records, context);
        prunePrivateBundleExtensions(header, records, context);
        bundleInventory(header, records, command.sharing, context);
    }

    if (command.sharing) {
        if (!command.includePersonal)
            projectSharedExtensionDisplay(core, header, records, context);
        if (command.carrier == Carrier::Mhm) {
            for (const auto &record : records) {
                context.checkpoint();
                if (record.kind != Listen) continue;
                const auto [kind, body] = decodeNamed(record.bytes, context);
                if (selectedHistories.contains(textMember(body, "history"))
                    && knownDerived.contains(textMember(body, "recording")))
                    throw CodecError("PRIV-SHARING-PRIVATE-DERIVED");
            }
        }
        SharingOptions sharingOptions{};
        sharingOptions.includePersonal = command.includePersonal;
        sharingOptions.includeUnclassified = command.includeUnclassified;
        projectSharingRecords(command.carrier, header, records, sharingOptions, knownDerived, context);
        if (command.carrier == Carrier::Mlb) {
            rehashBundleSections(records, context);
            bundleInventory(header, records, true, context);
        }
    } else if (command.carrier != Carrier::Mlb)
        sortExtensions(records, context);
    writeCheckedDocument(command.carrier, header, records, command.file, context, command.sharing);
} catch (const OutputError &error) {
    fail(std::string_view(error.what()) == "RESOURCE-REFUSED" ? CoreErrorCode::ResourceRefused : CoreErrorCode::Storage,
        error.message);
} catch (const CodecError &error) {
    const std::string_view rule = error.what();
    if (rule == "RESOURCE-REFUSED") fail(CoreErrorCode::ResourceRefused, error.what());
    if (rule == "CANCELLED") fail(CoreErrorCode::Cancelled, error.what());
    if (rule == "TRANSFORM-IO" || rule == "OUTPUT-EXISTS") fail(CoreErrorCode::Storage, error.what());
    throw;
} catch (const std::bad_alloc &) {
    fail(CoreErrorCode::ResourceRefused, "Portable export exceeds its retained memory limit");
}

}

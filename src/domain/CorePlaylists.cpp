#include "domain/CorePlaylists.h"

#include "domain/CoreGraph.h"
#include "musicdata/ReaderRules.h"
#include "musicdata/RecordMerge.h"
#include "musicdata/TransformRecords.h"
#include "musicdata/TypeId.h"

#include <QDateTime>

#include <algorithm>
#include <map>
#include <set>

namespace muzaiten::domain::detail {
namespace {

using namespace musicdata;
using Order = std::vector<std::string>;

std::uint64_t uintValue(const Value &value)
{
    const auto *number = get<std::uint64_t>(&value);
    if (!number) fail(CoreErrorCode::Storage, "Invalid saved playlist order index");
    return *number;
}

Value number(std::size_t value) { return {static_cast<std::uint64_t>(value)}; }

Value orderArray(const Order &ids)
{
    Value::Array values;
    for (const auto &id : ids) values.push_back(stringValue(id));
    return {std::move(values)};
}

RowId holdIdentity(const Database &db, std::string_view id)
{
    write(db, "INSERT OR IGNORE INTO identity(public_id,required_kind) VALUES(?1,?2)", id, prefix(id));
    return *identityRow(db, id);
}

Value checkedOccurrence(const PlaylistOccurrenceInput &input, std::string_view id)
{
    auto value = decodeRecord(input.body);
    if (!get<Value::Map>(&value) || member(value, "id"))
        fail(CoreErrorCode::Rejected, "Invalid playlist occurrence input");
    setMember(value, "id", stringValue(id));
    checkRecordShape(RecordKind::Occurrence, value, Carrier::Mzt, ValueProfile::Muzaiten);
    checkSemanticRecord(RecordKind::Occurrence, value);
    return value;
}

Bytes saveOccurrence(const Database &db, RowId playlist, RowId occurrence, const Value &value)
{
    const auto reference = [&](std::string_view field) -> std::optional<RowId> {
        const auto id = textMember(value, field);
        if (id.empty()) return std::nullopt;
        return holdIdentity(db, id);
    };
    auto bytes = encodeRecord(value);
    write(db, R"(INSERT INTO occurrence VALUES(?1,?2,0,NULL,?3,?4,?5,?6)
        ON CONFLICT(occurrence_rid) DO UPDATE SET recording_rid=excluded.recording_rid,
        bound_to_rid=excluded.bound_to_rid,status=excluded.status,body=excluded.body)",
        occurrence, playlist, reference("recording"), reference("bound_to"), textMember(value, "status"), ByteView(bytes));
    return bytes;
}

struct SavedRevision {
    Value body;
    Order order;
};

Order decodeOrder(const Value &body, const Order &previous, const Order &places)
{
    Order order;
    for (const auto &segment : items(member(body, "order"))) {
        if (const auto *run = get<Value::Array>(&segment)) {
            const auto start = uintValue(run->at(0));
            const auto length = uintValue(run->at(1));
            if (start > previous.size() || length > previous.size() - start)
                fail(CoreErrorCode::Storage, "Invalid saved playlist order span");
            order.insert(order.end(), previous.begin() + start, previous.begin() + start + length);
        } else {
            const auto index = uintValue(segment);
            if (index >= places.size()) fail(CoreErrorCode::Storage, "Invalid saved playlist occurrence index");
            order.push_back(places[index]);
        }
    }
    return order;
}

Value encodeOrder(const Order &order, const Order &previous, const std::map<std::string, std::size_t> &places)
{
    std::map<std::string, std::size_t> previousPlaces;
    for (std::size_t i = 0; i < previous.size(); ++i) previousPlaces.emplace(previous[i], i);
    Value::Array segments;
    for (std::size_t i = 0; i < order.size();) {
        const auto found = previousPlaces.find(order[i]);
        if (found == previousPlaces.end()) {
            segments.push_back(number(places.at(order[i++])));
            continue;
        }
        std::size_t length = 1;
        while (length < order.size() - i && length < previous.size() - found->second
            && order[i + length] == previous[found->second + length]) ++length;
        Value::Array run;
        run.push_back(number(found->second));
        run.push_back(number(length));
        segments.push_back(Value{std::move(run)});
        i += length;
    }
    return {std::move(segments)};
}

void publishRevision(const Database &db, RowId row, Value &header, std::string_view revision,
    std::string_view history, std::uint64_t now, bool retire)
{
    setMember(header, "history", stringValue(history));
    setMember(header, "profile", stringValue("private"));
    eraseMember(header, "projection");
    eraseMember(header, "base_revision");
    setMember(header, "revision", stringValue(revision));
    setMember(header, "updated_at", number(now));
    checkRecordShape(RecordKind::Header, header, Carrier::Mzt, ValueProfile::Muzaiten);
    const auto bytes = encodeRecord(header);
    write(db, "UPDATE playlist SET retired=?2,current_revision=?3,updated_at=?4,header=?5 WHERE playlist_rid=?1",
        row, RowId(retire), revision, RowId(now), ByteView(bytes));
}

void remapHistoryPlaces(RecordKind kind, Value &body, const std::vector<std::size_t> &positions)
{
    remapPlaylistHistoryPlaces(kind, body, positions);
}

void saveFullOrderChange(const Database &db, RowId row, Value &header, const Order &order,
    const Order &previous, const Order &oldPlaces, bool undo, const std::function<bool()> &cancelled)
{
    std::map<std::string, std::size_t> places;
    for (std::size_t i = 0; i < order.size(); ++i) places.emplace(order[i], i);
    for (std::size_t i = order.size(); i < oldPlaces.size(); ++i) places.emplace(oldPlaces[i], i);
    std::vector<std::size_t> positions;
    positions.reserve(oldPlaces.size());
    for (const auto &id : oldPlaces) positions.push_back(places.at(id));

    // Reserve the new sequence before rewriting. Trace rows follow place order.
    write(db, "UPDATE playlist_history SET seq=-1-seq WHERE playlist_rid=?1", row);
    RowId revisionEnd = 0;
    std::size_t revisionCount = 0;
    std::optional<std::size_t> restored;
    Order historicalOrder;
    for (RowId seq = 0;; ++seq) {
        if (cancelled && cancelled()) fail(CoreErrorCode::Cancelled, "Playlist command cancelled");
        const auto oldSeq = -1 - seq;
        RecordKind kind;
        Value body;
        {
            Query saved(db, "SELECT kind,body FROM playlist_history WHERE playlist_rid=?1 AND seq=?2", row, oldSeq);
            if (!saved.next()) break;
            kind = recordKind(saved.text(0));
            body = decodeRecord(saved.bytes(1));
        }
        if (kind == RecordKind::Revision) {
            if (undo) {
                historicalOrder = decodeOrder(body, historicalOrder, oldPlaces);
                if (historicalOrder == order) restored = revisionCount;
            }
            ++revisionCount;
            revisionEnd = seq + 1;
        }
        remapHistoryPlaces(kind, body, positions);
        RowId target = seq;
        if (kind == RecordKind::Trace)
            target = revisionEnd + 1 + static_cast<RowId>(uintValue(*member(body, "occurrence")));
        else if (kind > RecordKind::Trace)
            ++target;
        write(db, "UPDATE playlist_history SET seq=?3,body=?4 WHERE playlist_rid=?1 AND seq=?2",
            row, oldSeq, target, encodeRecord(body));
    }
    if (!revisionEnd || Query(db, "SELECT 1 FROM playlist_history WHERE playlist_rid=?1 AND seq<0", row).next())
        fail(CoreErrorCode::Storage, "Invalid saved playlist history sequence");

    const auto now = static_cast<std::uint64_t>(QDateTime::currentSecsSinceEpoch());
    const auto revision = TypeId::mint("revision").format();
    auto body = object();
    setMember(body, "id", stringValue(revision));
    if (undo) {
        if (!restored) fail(CoreErrorCode::Rejected, "Order is not a saved playlist revision");
        setMember(body, "cause", stringValue("undo"));
        setMember(body, "restored", number(*restored));
    } else {
        setMember(body, "cause", stringValue("reorder"));
        setMember(body, "sort", stringValue("org.muzaiten.manual"));
    }
    setMember(body, "at", number(now));
    setMember(body, "order", encodeOrder(order, previous, places));
    checkRecordShape(RecordKind::Revision, body, Carrier::Mzt, ValueProfile::Muzaiten);
    write(db, "INSERT INTO playlist_history VALUES(?1,?2,'revision',?3,?4)", row, revisionEnd,
        revision, encodeRecord(body));
    publishRevision(db, row, header, revision, "full", now, false);
}

void saveRevision(const Database &db, RowId row, Value &header, Order order, const Order &oldPlaces,
    const std::set<std::string> &all, bool retire, bool undo, const std::function<bool()> &cancelled)
{
    const auto checkCancellation = [&] {
        if (cancelled && cancelled()) fail(CoreErrorCode::Cancelled, "Playlist command cancelled");
    };
    const auto now = static_cast<std::uint64_t>(QDateTime::currentSecsSinceEpoch());
    const auto revision = TypeId::mint("revision").format();
    std::vector<SavedRevision> revisions;
    Query rows(db, "SELECT seq,kind,body FROM playlist_history WHERE playlist_rid=?1 ORDER BY seq", row);
    const Order empty;
    while (rows.next()) {
        checkCancellation();
        if (rows.text(1) != "revision" || rows.integer(0) != static_cast<RowId>(revisions.size()))
            fail(CoreErrorCode::Rejected, "Playlist does not have local order history");
        auto body = decodeRecord(rows.bytes(2));
        auto saved = decodeOrder(body, revisions.empty() ? empty : revisions.back().order, oldPlaces);
        revisions.push_back({std::move(body), std::move(saved)});
    }

    auto body = object();
    setMember(body, "id", stringValue(revision));
    setMember(body, "at", number(now));
    if (revisions.empty()) {
        setMember(body, "cause", stringValue("snapshot"));
    } else if (undo) {
        const auto previous = std::find_if(revisions.rbegin(), revisions.rend(),
            [&](const auto &saved) { return saved.order == order; });
        if (previous == revisions.rend()) fail(CoreErrorCode::Rejected, "Order is not a saved playlist revision");
        setMember(body, "cause", stringValue("undo"));
        setMember(body, "restored", number(revisions.size() - 1 - (previous - revisions.rbegin())));
    } else {
        setMember(body, "cause", stringValue("reorder"));
        setMember(body, "sort", stringValue("org.muzaiten.manual"));
    }
    revisions.push_back({std::move(body), order});

    // MZT literals address current rows first and then former rows by TypeID.
    // A new current order changes those coordinates without changing revision IDs.
    std::map<std::string, std::size_t> places;
    for (const auto &id : order) places.emplace(id, places.size());
    for (const auto &id : all) places.emplace(id, places.size());
    const Order *previous = &empty;
    for (std::size_t seq = 0; seq < revisions.size(); ++seq) {
        checkCancellation();
        auto &saved = revisions[seq];
        setMember(saved.body, "order", encodeOrder(saved.order, *previous, places));
        checkRecordShape(RecordKind::Revision, saved.body, Carrier::Mzt, ValueProfile::Muzaiten);
        const auto bytes = encodeRecord(saved.body);
        write(db, R"(INSERT INTO playlist_history VALUES(?1,?2,'revision',?3,?4)
            ON CONFLICT(playlist_rid,seq) DO UPDATE SET body=excluded.body WHERE body IS NOT excluded.body)",
            row, static_cast<RowId>(seq), textMember(saved.body, "id"), ByteView(bytes));
        previous = &saved.order;
    }

    publishRevision(db, row, header, revision, "orders", now, retire);
}

Value newPlaylistHeader(std::string_view id, std::string_view kind, const CreatePlaylist &create)
{
    auto header = object();
    setMember(header, "format", stringValue("mzt"));
    setMember(header, "version", number(1));
    setMember(header, "draft", number(4));
    setMember(header, "profile", stringValue("private"));
    setMember(header, "playlist", stringValue(id));
    setMember(header, "kind", stringValue(kind));
    setMember(header, "name", stringValue(create.name));
    setMember(header, "description", stringValue(create.description));
    setMember(header, "ordering", stringValue(create.ordering));
    setMember(header, "visibility", stringValue(create.visibility));
    setMember(header, "collaborative", Value{create.collaborative});
    setMember(header, "voting", Value{create.voting});
    setMember(header, "created_at", number(QDateTime::currentSecsSinceEpoch()));
    setMember(header, "history", stringValue("orders"));
    setMember(header, "extensions", object());
    return header;
}

template<class... Visitors>
struct Visit : Visitors... { using Visitors::operator()...; };

} // namespace

Bytes playlistFingerprint(const PlaylistCommand &command, std::optional<std::uint64_t> frontier)
{
    auto value = object();
    setMember(value, "operation", number(command.body.index()));
    if (frontier) setMember(value, "frontier", number(*frontier));
    std::visit([&](const auto &edit) {
        if constexpr (requires { edit.playlist; }) setMember(value, "playlist", stringValue(edit.playlist));
        if constexpr (requires { edit.order; }) setMember(value, "order", orderArray(edit.order));
        using T = std::decay_t<decltype(edit)>;
        if constexpr (std::is_same_v<T, CreatePlaylist>) {
            setMember(value, "name", stringValue(edit.name));
            setMember(value, "description", stringValue(edit.description));
            setMember(value, "ordering", stringValue(edit.ordering));
            setMember(value, "visibility", stringValue(edit.visibility));
            setMember(value, "collaborative", Value{edit.collaborative});
            setMember(value, "voting", Value{edit.voting});
        } else if constexpr (std::is_same_v<T, UpdatePlaylist>) {
            if (edit.name) setMember(value, "name", stringValue(*edit.name));
            if (edit.description) setMember(value, "description", stringValue(*edit.description));
            setMember(value, "retire", Value{edit.retire});
        }
        if constexpr (requires { edit.occurrences; } && !std::is_same_v<T, RemovePlaylistOccurrences>) {
            Value::Array inputs;
            if (edit.occurrences.size() > CatalogueBatch::maxRecords)
                fail(CoreErrorCode::ResourceRefused, "Too many playlist occurrences");
            for (const auto &input : edit.occurrences) inputs.push_back(Value{input.body});
            setMember(value, "occurrences", Value{std::move(inputs)});
        } else if constexpr (std::is_same_v<T, UpdatePlaylistOccurrence>) {
            setMember(value, "occurrence", stringValue(edit.occurrence));
            setMember(value, "value", Value{edit.value.body});
        } else if constexpr (std::is_same_v<T, RemovePlaylistOccurrences>) {
            setMember(value, "occurrences", orderArray(edit.occurrences));
        }
    }, command.body);
    auto bytes = encodeRecord(value);
    if (bytes.size() > CatalogueBatch::maxBytes)
        fail(CoreErrorCode::ResourceRefused, "Playlist command is too large");
    return bytes;
}

namespace {

bool concrete(const Value *value)
{
    return value && !marked(value) && !std::holds_alternative<std::monostate>(value->data);
}

bool sameValue(const Value *left, const Value *right)
{
    return left && right ? encodeRecord(*left) == encodeRecord(*right) : left == right;
}

int historyDepth(const Value &header)
{
    const auto mode = textMember(header, "history");
    return mode == "full" ? 2 : mode == "orders" ? 1 : 0;
}

bool sameOrder(const Database &db, const Database &stage, RowId playlist, RowId start,
    const std::function<void()> &checkStop)
{
    Query held(db, R"(SELECT i.public_id FROM occurrence o JOIN identity i ON i.rid=o.occurrence_rid
        WHERE o.playlist_rid=?1 AND o.current=1 ORDER BY o.place)", playlist);
    Query incoming(stage, "SELECT id FROM incoming WHERE section=?1 AND kind=?2 ORDER BY position",
        start, RowId(RecordKind::Occurrence));
    while (incoming.next()) {
        checkStop();
        if (!held.next() || held.text(0) != incoming.text(0)) return false;
    }
    return !held.next();
}

bool retainsOrderHistory(const Database &db, const Database &stage, RowId playlist, RowId start,
    const std::function<void()> &checkStop)
{
    const auto retained = [&](Query held, Query incoming) {
        if (!held.next()) return true;
        while (incoming.next()) {
            checkStop();
            if (held.text(0) == incoming.text(0) && !held.next()) return true;
        }
        return false;
    };
    return retained(Query(db, "SELECT record_id FROM playlist_history WHERE playlist_rid=?1 AND kind='revision' ORDER BY seq", playlist),
                    Query(stage, "SELECT id FROM incoming WHERE section=?1 AND kind=?2 ORDER BY position", start, RowId(RecordKind::Revision)))
        && retained(Query(db, R"(SELECT i.public_id FROM occurrence o JOIN identity i ON i.rid=o.occurrence_rid
                        WHERE o.playlist_rid=?1 AND o.current=0 ORDER BY i.public_id)", playlist),
                    Query(stage, "SELECT id FROM incoming WHERE section=?1 AND kind=?2 ORDER BY id", start, RowId(RecordKind::Former)));
}

bool refinePortableOrder(const Database &db, const Database &stage, RowId playlist, RowId start,
    Value &held, Value &incoming, const std::function<void()> &checkStop)
{
    using enum RecordKind;
    const auto ignoredConflict = [](std::string_view, const Value &) {};
    const auto *ordering = member(held, "ordering");
    const bool compatibleOrdering = !concrete(ordering) || sameValue(ordering, member(incoming, "ordering"));
    bool changed = joinEntityFields(held, incoming, ignoredConflict,
        "format|version|draft|playlist|kind|revision|base_revision|profile|projection|history|sources|partial|losses|origin|requires");
    const bool sameSources = sameValue(member(held, "sources"), member(incoming, "sources"));
    if (!concrete(member(held, "sources")) && !sameSources) {
        if (const auto *source = member(incoming, "sources"); concrete(source)) {
            setMember(held, "sources", decodeRecord(encodeRecord(*source)));
            changed = true;
        }
    }
    const bool sourceCompatible = sameValue(member(held, "sources"), member(incoming, "sources"));
    Query places(stage, R"(SELECT id,body FROM incoming WHERE section=?1 AND kind=?2 ORDER BY position)",
        start, RowId(Occurrence));
    while (places.next()) {
        checkStop();
        const auto id = places.text(0);
        Query current(db, R"(SELECT o.occurrence_rid,o.body FROM identity i JOIN occurrence o ON o.occurrence_rid=i.rid
            WHERE i.public_id=?1 AND o.playlist_rid=?2 AND o.current=1)", id, playlist);
        if (!current.next()) fail(CoreErrorCode::Storage, "Selected portable occurrence is missing");
        auto place = decodeRecord(current.bytes(1));
        auto observation = decodeRecord(places.bytes(1));
        const auto excluded = sourceCompatible ? "recording|status|display" : "recording|status|display|source";
        if (joinEntityFields(place, observation, ignoredConflict, excluded)) {
            checkRecordShape(Occurrence, place, Carrier::Mzt, ValueProfile::Muzaiten);
            saveOccurrence(db, playlist, current.integer(0), place);
            changed = true;
        }
    }

    // The incoming history's source and occurrence indices belong to the same passage.
    if (historyDepth(incoming) > historyDepth(held) && sourceCompatible && compatibleOrdering) {
        write(db, "DELETE FROM playlist_history WHERE playlist_rid=?1", playlist);
        Query rows(stage, R"(SELECT kind,id,body FROM incoming WHERE section=?1 AND kind>=?2 AND kind<=?3 ORDER BY position)",
            start, RowId(Former), RowId(Binding));
        for (RowId seq = 0; rows.next();) {
            checkStop();
            if (rows.integer(0) == RowId(Former)) {
                saveOccurrence(db, playlist, holdIdentity(db, rows.text(1)), decodeRecord(rows.bytes(2)));
            } else {
                const auto id = rows.text(1);
                if (!id.empty()) holdIdentity(db, id);
                write(db, "INSERT INTO playlist_history VALUES(?1,?2,?3,?4,?5)", playlist, seq++,
                    recordName(static_cast<RecordKind>(rows.integer(0))),
                    id.empty() ? std::nullopt : std::optional(id), rows.bytes(2));
            }
        }
        for (const auto field : {"history", "partial", "losses"}) {
            if (auto *value = editMember(incoming, field))
                setMember(held, field, std::move(*value));
            else
                eraseMember(held, field);
        }
        changed = true;
    }
    if (!changed) return false;
    setMember(held, "profile", stringValue("private"));
    eraseMember(held, "projection");
    checkRecordShape(Header, held, Carrier::Mzt, ValueProfile::Muzaiten);
    const auto timestamp = get<std::uint64_t>(member(held, "updated_at"));
    const auto time = timestamp && *timestamp <= INT64_MAX ? static_cast<RowId>(*timestamp) : 0;
    write(db, "UPDATE playlist SET header=?2,updated_at=?3 WHERE playlist_rid=?1", playlist, encodeRecord(held), time);
    return true;
}

struct AncestorSection {
    RowId position = 0;
    RowId segment = 0;
    Value header;
};

std::optional<AncestorSection> latestActiveAncestor(const Database &stage, std::string_view playlist,
    RowId beforePosition, const std::function<void()> &checkStop)
{
    Query ancestors(stage, R"(SELECT position,segment,body FROM incoming
        WHERE kind=?1 AND owner=?2 AND position<?3 ORDER BY position DESC)",
        RowId(RecordKind::Section), playlist, beforePosition);
    while (ancestors.next()) {
        checkStop();
        auto header = decodeRecord(ancestors.bytes(2));
        const auto *retired = get<bool>(member(header, "retired"));
        if (retired && *retired) continue;
        return AncestorSection{ancestors.integer(0), ancestors.integer(1), std::move(header)};
    }
    return std::nullopt;
}

bool chainPreconditionMatches(const Database &stage, std::string_view playlist, RowId afterSegment,
    RowId upToPosition, const Value &heldRevision, const std::function<void()> &checkStop)
{
    Query sections(stage, R"(SELECT body FROM incoming
        WHERE kind=?1 AND owner=?2 AND segment>?3 AND position<=?4 ORDER BY position)",
        RowId(RecordKind::Section), playlist, afterSegment, upToPosition);
    Value expected = decodeRecord(encodeRecord(heldRevision));
    bool sawAny = false;
    while (sections.next()) {
        checkStop();
        sawAny = true;
        const auto body = decodeRecord(sections.bytes(0));
        const auto *base = member(body, "base_revision");
        if (concrete(base) && !sameValue(base, &expected)) return false;
        const auto *rev = member(body, "revision");
        if (!rev) return false;
        expected = decodeRecord(encodeRecord(*rev));
    }
    return sawAny;
}

void materializeSectionRows(const Database &db, const Database &stage, RowId row, RowId sectionPos,
    const std::function<void()> &checkStop)
{
    using enum RecordKind;
    write(db, "UPDATE occurrence SET current=0,place=NULL WHERE playlist_rid=?1 AND current=1", row);
    write(db, "DELETE FROM playlist_history WHERE playlist_rid=?1", row);
    Query records(stage, "SELECT kind,id,body FROM incoming WHERE section=?1 AND kind>?2 AND kind<?3 ORDER BY position",
        sectionPos, RowId(Section), RowId(Trailer));
    RowId place = 0, seq = 0;
    while (records.next()) {
        checkStop();
        const auto entry = static_cast<RecordKind>(records.integer(0));
        const auto record = records.text(1);
        const auto data = records.bytes(2);
        if (entry == Occurrence || entry == Former) {
            const auto occurrence = holdIdentity(db, record);
            Query owner(db, "SELECT playlist_rid FROM occurrence WHERE occurrence_rid=?1", occurrence);
            if (owner.next() && owner.integer(0) != row)
                fail(CoreErrorCode::WrongOwner, "Occurrence already belongs to another playlist");
            const auto body = decodeRecord(data);
            saveOccurrence(db, row, occurrence, body);
            if (entry == Occurrence)
                write(db, "UPDATE occurrence SET current=1,place=?2 WHERE occurrence_rid=?1", occurrence, place++);
        } else {
            if (!record.empty()) holdIdentity(db, record);
            write(db, "INSERT INTO playlist_history VALUES(?1,?2,?3,?4,?5)", row, seq++, recordName(entry),
                record.empty() ? std::nullopt : std::optional(record), data);
        }
    }
}

} // namespace

bool sourcesPreservePrefix(const Value *existing, const Value *incoming)
{
    if (!concrete(existing)) return true;
    const auto *prior = get<Value::Array>(existing);
    if (!prior || prior->empty()) return true;
    if (!concrete(incoming)) return false;
    const auto *next = get<Value::Array>(incoming);
    if (!next || next->size() < prior->size()) return false;
    for (std::size_t i = 0; i < prior->size(); ++i) {
        if (encodeRecord((*prior)[i]) != encodeRecord((*next)[i])) return false;
    }
    return true;
}

void remapPlaylistHistoryPlaces(RecordKind kind, Value &body, const std::vector<std::size_t> &positions)
{
    const auto remap = [&](Value &place) { place = number(positions.at(uintValue(place))); };
    const auto remapField = [&](Value &record, std::string_view field) {
        if (auto *place = editMember(record, field)) remap(*place);
    };
    const auto array = [&](std::string_view field) -> Value::Array & {
        auto *value = editMember(body, field);
        auto *entries = value ? std::get_if<Value::Array>(&value->data) : nullptr;
        if (!entries) fail(CoreErrorCode::Storage, "Invalid saved playlist history");
        return *entries;
    };
    const auto remapArray = [&](std::string_view field) {
        for (auto &entry : array(field)) {
            // A span addresses the previous revision's sequence.
            if (!get<Value::Array>(&entry)) remap(entry);
        }
    };
    using enum RecordKind;
    switch (kind) {
    case Version: remapArray("observed"); break;
    case Revision:
        remapArray("order");
        remapField(body, "occurrence");
        remapField(body, "below");
        break;
    case Trace: remapField(body, "occurrence"); break;
    case Proposal:
        for (auto &change : array("changes")) {
            remapField(change, "occurrence");
            remapField(change, "below");
        }
        break;
    case Baseline: remapArray("order"); break;
    default: break;
    }
}

Value portableBundleSection(Value header, bool retired)
{
    for (const auto field : {"format", "version", "draft", "profile", "origin", "projection", "requires"})
        eraseMember(header, field);
    if (retired) {
        setMember(header, "retired", Value{true});
        eraseMember(header, "history");
    }
    return header;
}

PortableOrderOutcome admitPortableOrder(const Database &db, const Database &stage,
    Carrier carrier, Value &header, std::int64_t start, ByteView segment, ByteView digest,
    const std::function<bool()> &cancelled, bool restoreQueue, bool ownRestore)
{
    using enum RecordKind;
    const auto checkStop = [&] {
        if (cancelled && cancelled()) fail(CoreErrorCode::Cancelled, "Portable order admission cancelled");
    };
    const auto id = std::string(textMember(header, "playlist"));
    const auto kind = std::string(textMember(header, "kind"));
    const auto *retiredFlag = get<bool>(member(header, "retired"));
    const bool retired = retiredFlag && *retiredFlag;
    eraseMember(header, "retired");
    checkRecordShape(Header, header, Carrier::Mzt, ValueProfile::Muzaiten);
    const auto revision = encodeRecord(*member(header, "revision"));
    const auto revisionName = textMember(header, "revision");
    const auto timestamp = get<std::uint64_t>(member(header, "updated_at"));
    const auto time = timestamp && *timestamp <= INT64_MAX ? static_cast<RowId>(*timestamp) : 0;
    auto bytes = encodeRecord(header);
    const auto row = holdIdentity(db, id);
    Query held(db, "SELECT kind,header,retired FROM playlist WHERE playlist_rid=?1", row);
    const bool exists = held.next();
    bool accept = !exists;
    std::optional<Value> previousHeader;
    std::optional<RowId> heldSegment;
    if (exists) {
        if (held.text(0) != kind) fail(CoreErrorCode::WrongOwner, "Portable order has another document kind");
        if (kind == "queue" && Query(db, R"(SELECT 1 FROM ops_queue_doc WHERE playlist_rid=?1 AND role<>'saved')", row).next())
            fail(CoreErrorCode::WrongOwner, "Portable order refers to a runtime queue");
        auto previous = decodeRecord(held.bytes(1));
        const auto *old = member(previous, "revision");
        const auto oldRevision = encodeRecord(*old);
        const auto *base = member(header, "base_revision");
        const bool precondition = !concrete(base) || sameValue(base, old);
        if (retired == (held.integer(2) != 0) && precondition && oldRevision == revision
            && (retired || sameOrder(db, stage, row, start, checkStop))
            && (retired || historyDepth(previous) != 1 || historyDepth(header) != 2
                || retainsOrderHistory(db, stage, row, start, checkStop))) {
            bool backfilled = false;
            if (retired && !ownRestore && carrier == Carrier::Mlb
                && !Query(db, "SELECT 1 FROM occurrence WHERE playlist_rid=?1 LIMIT 1", row).next()
                && !Query(db, "SELECT 1 FROM playlist_history WHERE playlist_rid=?1 LIMIT 1", row).next()) {
                if (auto ancestor = latestActiveAncestor(stage, id, start, checkStop)) {
                    materializeSectionRows(db, stage, row, ancestor->position, checkStop);
                    if (const auto *priorSources = member(ancestor->header, "sources");
                        concrete(priorSources) && !sourcesPreservePrefix(priorSources, member(previous, "sources"))) {
                        setMember(previous, "sources", decodeRecord(encodeRecord(*priorSources)));
                        checkRecordShape(Header, previous, Carrier::Mzt, ValueProfile::Muzaiten);
                        write(db, "UPDATE playlist SET header=?2 WHERE playlist_rid=?1", row, encodeRecord(previous));
                    }
                    backfilled = true;
                }
            }
            if (!refinePortableOrder(db, stage, row, start, previous, header, checkStop) && !backfilled)
                return PortableOrderOutcome::Unchanged;
            return PortableOrderOutcome::Current;
        }
        if (carrier == Carrier::Mlb) {
            Query source(db, "SELECT revision,segment FROM ops_portable_order WHERE playlist_rid=?1", row);
            if (source.next()) {
                if (std::ranges::equal(source.bytes(1), segment)) return PortableOrderOutcome::Unchanged;
                if (std::ranges::equal(source.bytes(0), oldRevision)) {
                    Query ancestor(stage, "SELECT segment FROM segments WHERE digest=?1", source.bytes(1));
                    if (ancestor.next()) {
                        heldSegment = ancestor.integer(0);
                        accept = chainPreconditionMatches(stage, id, *heldSegment, start, *old, checkStop);
                    }
                }
            }
        }
        previousHeader = std::move(previous);
    }

    if (!accept) {
        write(db, "INSERT INTO ops_portable_proposal VALUES(?1,?2,?3,?4)", row, digest, ByteView(bytes), RowId(retired));
        write(db, "INSERT INTO ops_portable_proposal_carrier VALUES(?1,?2,?3)", row, digest, RowId(carrier));
        write(db, "INSERT INTO ops_portable_proposal_segment VALUES(?1,?2,?3)", row, digest, segment);
        Query records(stage, "SELECT kind,id,body FROM incoming WHERE section=?1 AND kind>?2 AND kind<?3 ORDER BY position",
            start, RowId(Section), RowId(Trailer));
        RowId seq = 0;
        while (records.next()) {
            checkStop();
            const auto entry = static_cast<RecordKind>(records.integer(0));
            if (entry == Occurrence || entry == Former) {
                const auto occurrence = holdIdentity(db, records.text(1));
                Query owner(db, "SELECT playlist_rid FROM occurrence WHERE occurrence_rid=?1", occurrence);
                if (owner.next() && owner.integer(0) != row)
                    fail(CoreErrorCode::WrongOwner, "Occurrence already belongs to another playlist");
            }
            write(db, "INSERT INTO ops_portable_proposal_record VALUES(?1,?2,?3,?4,?5)", row, digest,
                seq++, recordName(entry), records.bytes(2));
        }
        return PortableOrderOutcome::Proposal;
    }

    std::optional<AncestorSection> archivalAncestor;
    if (retired && !ownRestore && carrier == Carrier::Mlb) {
        if (auto ancestor = latestActiveAncestor(stage, id, start, checkStop)) {
            if (!exists || (heldSegment && ancestor->segment > *heldSegment))
                archivalAncestor = std::move(ancestor);
        }
    }

    // Keep the source coordinate table consistent with the retained occurrences
    // and history controls whenever a retirement header would shift or drop indexes.
    const Value *archivalHeader = archivalAncestor ? &archivalAncestor->header
        : previousHeader ? &*previousHeader : nullptr;
    if (retired && archivalHeader) {
        if (const auto *priorSources = member(*archivalHeader, "sources");
            concrete(priorSources) && !sourcesPreservePrefix(priorSources, member(header, "sources"))) {
            setMember(header, "sources", decodeRecord(encodeRecord(*priorSources)));
            checkRecordShape(Header, header, Carrier::Mzt, ValueProfile::Muzaiten);
            bytes = encodeRecord(header);
        }
    }

    write(db, R"(INSERT INTO playlist VALUES(?1,?2,?3,?4,?5,?6)
        ON CONFLICT(playlist_rid) DO UPDATE SET retired=excluded.retired,current_revision=excluded.current_revision,
            updated_at=excluded.updated_at,header=excluded.header)", row, kind, RowId(retired), revisionName, time, ByteView(bytes));
    const std::optional<RowId> rowSection = !retired ? std::optional<RowId>(start)
        : archivalAncestor ? std::optional<RowId>(archivalAncestor->position) : std::nullopt;
    if (rowSection)
        materializeSectionRows(db, stage, row, *rowSection, checkStop);
    if (kind == "queue" && !restoreQueue) {
        // An imported queue is a saved document. The active cursor and
        // playback queue belong to this installation.
        auto name = std::string(textMember(header, "name"));
        if (name.empty() || Query(db, R"(SELECT 1 FROM ops_queue_doc WHERE role='saved' AND retired=0
                AND name=?1 AND playlist_rid<>?2)", name, row).next())
            name = (name.empty() ? std::string("Imported queue") : name) + " (" + id + ")";
        write(db, R"(INSERT INTO ops_queue_doc VALUES(?1,'saved',?2,?3,?4,-1,-1,'queue',NULL,'',?5,0,'')
            ON CONFLICT(playlist_rid) DO UPDATE SET retired=excluded.retired,name=excluded.name,
                saved_at=excluded.saved_at WHERE ops_queue_doc.role='saved')", row, RowId(retired), id, name, time);
    }
    write(db, R"(INSERT INTO ops_portable_order VALUES(?1,?2,?3)
        ON CONFLICT(playlist_rid) DO UPDATE SET revision=excluded.revision,segment=excluded.segment)",
        row, ByteView(revision), segment);
    return PortableOrderOutcome::Current;
}

void restoreArchivedOrderRow(const Database &db, std::string_view playlist, RecordKind kind,
    std::int64_t sequence, ByteView bytes)
{
    using enum RecordKind;
    const auto body = decodeRecord(bytes);
    checkRecordShape(kind, body, Carrier::Mzt, ValueProfile::Muzaiten);
    checkSemanticRecord(kind, body);
    Query owner(db, R"(SELECT p.playlist_rid FROM playlist p JOIN identity i ON i.rid=p.playlist_rid
        WHERE i.public_id=?1 AND p.retired=1)", playlist);
    if (!owner.next()) fail(CoreErrorCode::WrongOwner, "Archived row needs a retired playlist");
    const auto row = owner.integer(0);
    const auto id = textMember(body, "id");
    if (kind == Occurrence || kind == Former) {
        if ((kind == Former && sequence != -1) || (kind == Occurrence && sequence < 0))
            fail(CoreErrorCode::Rejected, "Invalid archived occurrence position");
        const auto occurrence = holdIdentity(db, id);
        Query prior(db, "SELECT playlist_rid,current,place,body FROM occurrence WHERE occurrence_rid=?1", occurrence);
        if (prior.next()) {
            if (prior.integer(0) != row || (prior.integer(1) != 0) != (kind == Occurrence)
                || (kind == Occurrence && prior.integer(2) != sequence) || !std::ranges::equal(prior.bytes(3), bytes))
                fail(CoreErrorCode::WrongOwner, "Contradictory archived occurrence");
            return;
        }
        saveOccurrence(db, row, occurrence, body);
        if (kind == Occurrence)
            write(db, "UPDATE occurrence SET current=1,place=?2 WHERE occurrence_rid=?1", occurrence, RowId(sequence));
        return;
    }
    if (kind < Version || kind > Binding || sequence < 0)
        fail(CoreErrorCode::Rejected, "Invalid archived playlist row");
    Query prior(db, "SELECT kind,body FROM playlist_history WHERE playlist_rid=?1 AND seq=?2", row, RowId(sequence));
    if (prior.next()) {
        if (prior.text(0) != recordName(kind) || !std::ranges::equal(prior.bytes(1), bytes))
            fail(CoreErrorCode::WrongOwner, "Contradictory archived order history");
        return;
    }
    if (!id.empty()) holdIdentity(db, id);
    write(db, "INSERT INTO playlist_history VALUES(?1,?2,?3,?4,?5)", row, RowId(sequence), recordName(kind),
        id.empty() ? std::nullopt : std::optional(id), bytes);
}

CoreCommandOutcome writePlaylist(const Database &db, const PlaylistCommand &command, const std::function<bool()> &cancelled)
{
    CoreCommandOutcome outcome{std::nullopt, true, false, {}};
    const auto append = [&](RowId row, const std::vector<PlaylistOccurrenceInput> &inputs) {
        for (const auto &input : inputs) {
            if (cancelled && cancelled()) fail(CoreErrorCode::Cancelled, "Playlist command cancelled");
            auto occurrence = TypeId::mint("occurrence").format();
            auto value = checkedOccurrence(input, occurrence);
            saveOccurrence(db, row, holdIdentity(db, occurrence), value);
            outcome.occurrenceIds.push_back(std::move(occurrence));
        }
    };
    if (const auto *create = std::get_if<CreatePlaylist>(&command.body)) {
        if (create->name.empty()) fail(CoreErrorCode::Rejected, "Playlist name is required");
        const auto id = TypeId::mint("playlist").format();
        const auto row = holdIdentity(db, id);
        auto header = newPlaylistHeader(id, "playlist", *create);
        write(db, "INSERT INTO playlist VALUES(?1,'playlist',0,'',0,?2)", row, ByteView{});
        append(row, create->occurrences);
        for (std::size_t place = 0; place < outcome.occurrenceIds.size(); ++place)
            write(db, "UPDATE occurrence SET current=1,place=?2 WHERE occurrence_rid=?1",
                *identityRow(db, outcome.occurrenceIds[place]), static_cast<RowId>(place));
        saveRevision(db, row, header, outcome.occurrenceIds, {},
            {outcome.occurrenceIds.begin(), outcome.occurrenceIds.end()}, false, false, cancelled);
        outcome.playlistId = id;
    } else {
        const auto id = std::visit([](const auto &edit) -> std::string_view {
            if constexpr (requires { edit.playlist; }) return edit.playlist;
            return {};
        }, command.body);
        checkIdentity(id, "playlist");
        Query summary(db, R"(SELECT p.playlist_rid,p.header FROM identity i JOIN playlist p ON p.playlist_rid=i.rid
            WHERE i.public_id=?1 AND p.kind='playlist' AND p.retired=0)", id);
        if (!summary.next()) fail(CoreErrorCode::Rejected, "Playlist is unavailable");
        const auto row = summary.integer(0);
        auto header = decodeRecord(summary.bytes(1));
        Query rows(db, R"(SELECT i.public_id,o.current FROM occurrence o JOIN identity i ON i.rid=o.occurrence_rid
            WHERE o.playlist_rid=?1 ORDER BY o.current DESC,o.place,i.public_id)", row);
        Order oldPlaces, order;
        std::set<std::string> all;
        while (rows.next()) {
            oldPlaces.emplace_back(rows.text(0));
            all.insert(oldPlaces.back());
            if (rows.integer(1)) order.push_back(oldPlaces.back());
        }
        const auto original = order;
        const bool fullHistory = textMember(header, "history") == "full";
        const bool undo = std::holds_alternative<RestorePlaylistOccurrences>(command.body);
        bool retire = false;
        const auto checkOrder = [&](const Order &requested, bool exact) {
            const std::set<std::string> distinct(requested.begin(), requested.end());
            const std::set<std::string> current(order.begin(), order.end());
            if (distinct.size() != requested.size() || (exact && distinct != current)
                || !std::ranges::includes(all, distinct))
                fail(CoreErrorCode::Rejected, "Invalid playlist occurrence order");
        };
        std::visit(Visit{
            [](const CreatePlaylist &) {},
            [&](const UpdatePlaylist &edit) {
                if (edit.name) {
                    if (edit.name->empty()) fail(CoreErrorCode::Rejected, "Playlist name is required");
                    setMember(header, "name", stringValue(*edit.name));
                }
                if (edit.description) setMember(header, "description", stringValue(*edit.description));
                retire = edit.retire;
            },
            [&](const AppendPlaylistOccurrences &edit) {
                if (edit.occurrences.empty()) fail(CoreErrorCode::Rejected, "No playlist occurrences supplied");
                append(row, edit.occurrences);
                all.insert(outcome.occurrenceIds.begin(), outcome.occurrenceIds.end());
                order.insert(order.end(), outcome.occurrenceIds.begin(), outcome.occurrenceIds.end());
            },
            [&](const UpdatePlaylistOccurrence &edit) {
                if (std::ranges::find(order, edit.occurrence) == order.end())
                    fail(CoreErrorCode::Rejected, "Playlist occurrence is unavailable");
                saveOccurrence(db, row, *identityRow(db, edit.occurrence), checkedOccurrence(edit.value, edit.occurrence));
            },
            [&](const RemovePlaylistOccurrences &edit) {
                const std::set<std::string> removed(edit.occurrences.begin(), edit.occurrences.end());
                if (removed.empty() || removed.size() != edit.occurrences.size()
                    || std::erase_if(order, [&](const auto &occurrence) { return removed.contains(occurrence); }) != removed.size())
                    fail(CoreErrorCode::Rejected, "Invalid playlist occurrence removal");
            },
            [&](const ReorderPlaylistOccurrences &edit) { checkOrder(edit.order, true); order = edit.order; },
            [&](const RestorePlaylistOccurrences &edit) { checkOrder(edit.order, fullHistory); order = edit.order; },
        }, command.body);
        if (order != original) {
            write(db, "UPDATE occurrence SET current=0,place=NULL WHERE playlist_rid=?1 AND current=1", row);
            for (std::size_t place = 0; place < order.size(); ++place)
                write(db, "UPDATE occurrence SET current=1,place=?2 WHERE occurrence_rid=?1",
                    *identityRow(db, order[place]), static_cast<RowId>(place));
        }
        if (fullHistory && (undo || std::holds_alternative<ReorderPlaylistOccurrences>(command.body)))
            saveFullOrderChange(db, row, header, order, original, oldPlaces, undo, cancelled);
        else
            saveRevision(db, row, header, std::move(order), oldPlaces, all, retire, undo, cancelled);
        outcome.playlistId = std::string(id);
    }
    outcome.playlistChanged = true;
    outcome.acceptedFrontier = commitFrontier(db, true);
    return outcome;
}

namespace {

Value signedNumber(std::int64_t value)
{
    return value < 0 ? Value{Negative{static_cast<std::uint64_t>(-(value + 1))}} : number(value);
}

void queueCursor(std::int64_t index, std::int64_t next, std::int64_t size)
{
    if (index < -1 || index >= size || (index == -1 ? next != -1 : next <= index || next > size))
        fail(CoreErrorCode::Rejected, "Invalid queue cursor");
}

void checkQueueMedia(const Value &value)
{
    if (const auto *text = get<std::string>(&value)) {
        const auto lower = QString::fromStdString(*text).toLower();
        if (lower.contains(QStringLiteral("http://")) || lower.contains(QStringLiteral("https://")))
            fail(CoreErrorCode::Rejected, "Stream URLs cannot be saved in queues");
    } else if (const auto *bytes = get<Bytes>(&value)) {
        const QByteArrayView data(reinterpret_cast<const char *>(bytes->data()), static_cast<qsizetype>(bytes->size()));
        const auto lower = data.toByteArray().toLower();
        if (lower.contains("http://") || lower.contains("https://"))
            fail(CoreErrorCode::Rejected, "Stream URLs cannot be saved in queues");
    } else if (const auto *tag = get<Tag>(&value)) {
        if (tag->item) checkQueueMedia(*tag->item);
    } else if (const auto *map = get<Value::Map>(&value)) {
        for (const auto &[key, entry] : *map) {
            checkQueueMedia(key);
            const auto field = asText(key);
            if (field == "token" || field == "access_token" || field == "refresh_token"
                || field == "credentials" || field == "authorization" || field == "password")
                fail(CoreErrorCode::Rejected, "Credentials cannot be saved in queues");
            checkQueueMedia(entry);
        }
    } else if (const auto *array = get<Value::Array>(&value)) {
        for (const auto &entry : *array) checkQueueMedia(entry);
    }
}

void retireQueue(const Database &db, RowId row)
{
    write(db, "UPDATE ops_queue_doc SET retired=1 WHERE playlist_rid=?1", row);
    write(db, "UPDATE playlist SET retired=1 WHERE playlist_rid=?1", row);
}

void trimQueue(const Database &db, std::string_view role, std::int64_t limit)
{
    if (limit < 0) return;
    Query rows(db, R"(SELECT playlist_rid FROM ops_queue_doc
        WHERE role=?1 AND retired=0 ORDER BY ring_seq DESC LIMIT -1 OFFSET ?2)", role, limit);
    std::vector<RowId> evicted;
    while (rows.next()) evicted.push_back(rows.integer(0));
    for (const auto row : evicted) retireQueue(db, row);
}

void storeQueue(const Database &db, std::string_view role, const QueueMetadata &metadata,
    const std::vector<QueueOccurrenceInput> &inputs, CoreCommandOutcome &outcome,
    const std::function<bool()> &cancelled)
{
    const bool current = role == "current";
    queueCursor(metadata.currentIndex, metadata.playNextIndex, inputs.size());
    if (role == "saved" && metadata.name.empty()) fail(CoreErrorCode::Rejected, "Queue name is required");
    if (metadata.sourceKind != "queue" && metadata.sourceKind != "album" && metadata.sourceKind != "playlist")
        fail(CoreErrorCode::Rejected, "Invalid queue source kind");
    if ((metadata.sourceKind == "playlist") != !metadata.sourcePlaylist.empty())
        fail(CoreErrorCode::Rejected, "Invalid queue source playlist");
    if (!metadata.sourcePlaylist.empty()) {
        checkIdentity(metadata.sourcePlaylist, "playlist");
        Query source(db, R"(SELECT 1 FROM playlist p JOIN identity i ON i.rid=p.playlist_rid
            WHERE i.public_id=?1 AND p.kind='playlist')", metadata.sourcePlaylist);
        if (!source.next())
            fail(CoreErrorCode::Rejected, "Invalid queue source playlist");
    }

    Query existing(db, R"(SELECT p.playlist_rid,i.public_id,p.header FROM ops_queue_doc q
        JOIN playlist p USING(playlist_rid) JOIN identity i ON i.rid=p.playlist_rid
        WHERE q.retired=0 AND role=?1 AND (role='current' OR (role='saved' AND q.name=?2)))",
        role, metadata.name);
    Value header;
    RowId row = 0;
    std::string id;
    if (existing.next()) {
        if (current) {
            row = existing.integer(0);
            id = existing.text(1);
            header = decodeRecord(existing.bytes(2));
        } else {
            retireQueue(db, existing.integer(0));
        }
    }
    if (!row) {
        id = TypeId::mint("playlist").format();
        row = holdIdentity(db, id);
        header = newPlaylistHeader(id, "queue", {.name = metadata.name.empty() ? "Queue" : metadata.name, .description = {}});
        write(db, "INSERT INTO playlist VALUES(?1,'queue',0,'',0,?2)", row, ByteView{});
    }

    Order oldPlaces, order;
    std::set<std::string> all, seen;
    Query old(db, R"(SELECT i.public_id FROM occurrence o JOIN identity i ON i.rid=o.occurrence_rid
        WHERE o.playlist_rid=?1 ORDER BY o.current DESC,o.place,i.public_id)", row);
    while (old.next()) {
        oldPlaces.emplace_back(old.text(0));
        all.insert(oldPlaces.back());
    }
    for (const auto &input : inputs) {
        if (cancelled && cancelled()) fail(CoreErrorCode::Cancelled, "Queue command cancelled");
        auto occurrence = current ? input.id : std::string{};
        if (!occurrence.empty()) checkIdentity(occurrence, "occurrence");
        if (occurrence.empty() || seen.contains(occurrence)
            || (!all.contains(occurrence) && identityRow(db, occurrence))) {
            occurrence = TypeId::mint("occurrence").format();
        }
        const auto value = checkedOccurrence(input.value, occurrence);
        checkQueueMedia(value);
        saveOccurrence(db, row, holdIdentity(db, occurrence), value);
        seen.insert(occurrence);
        all.insert(occurrence);
        order.push_back(std::move(occurrence));
    }
    write(db, "UPDATE occurrence SET current=0,place=NULL WHERE playlist_rid=?1 AND current=1", row);
    for (std::size_t place = 0; place < order.size(); ++place)
        write(db, "UPDATE occurrence SET current=1,place=?2 WHERE occurrence_rid=?1",
            *identityRow(db, order[place]), static_cast<RowId>(place));
    saveRevision(db, row, header, order, oldPlaces, all, false, false, cancelled);

    const auto key = metadata.key.empty() ? id : metadata.key;
    const auto source = metadata.sourcePlaylist.empty() ? std::nullopt : std::optional(metadata.sourcePlaylist);
    RowId ringSeq = 0;
    if (role == "auto" || role == "radio") {
        Query latest(db, "SELECT COALESCE(max(ring_seq),0) FROM ops_queue_doc WHERE role=?1 AND retired=0", role);
        if (!latest.next() || latest.integer(0) == INT64_MAX)
            fail(CoreErrorCode::ResourceRefused, "Queue snapshot sequence is exhausted");
        ringSeq = std::max(RowId(readInstallation(db).frontier + 1), latest.integer(0) + 1);
    }
    write(db, R"(INSERT INTO ops_queue_doc VALUES(?1,?2,0,?3,?4,?5,?6,?7,?8,?9,?10,?11,?12)
        ON CONFLICT(playlist_rid) DO UPDATE SET queue_key=excluded.queue_key,name=excluded.name,
        current_index=excluded.current_index,play_next_index=excluded.play_next_index,
        source_kind=excluded.source_kind,source_playlist=excluded.source_playlist,source_name=excluded.source_name,
        saved_at=excluded.saved_at,radio_session=excluded.radio_session)",
        row, role, key, metadata.name, metadata.currentIndex, metadata.playNextIndex,
        metadata.sourceKind, source, metadata.sourceName, metadata.savedAt,
        ringSeq, metadata.radioSession);
    outcome.playlistId = std::move(id);
    outcome.occurrenceIds = std::move(order);
}

bool listingOwnedBy(const Database &db, std::string_view extension, std::string_view connection,
    std::string_view listing)
{
    if (extension.empty() || prefix(listing) != "listing") return false;
    Query obs(db, R"(SELECT extension,account FROM ops_observation_identity
        WHERE public_id=?1 AND record_kind='listing')", listing);
    if (obs.next()) return obs.text(0) == extension && obs.text(1) == connection;
    Query rec(db, R"(SELECT r.body FROM identity i JOIN entity e USING(rid) JOIN record r USING(rid)
        WHERE i.public_id=?1 AND e.kind='listing')", listing);
    if (!rec.next()) return false;
    const auto body = decodeRecord(rec.bytes(0));
    const auto instance = textMember(body, "instance");
    if (instance.empty() || (connection.empty() && textMember(body, "scope") == "account")) return false;
    std::string expected(extension);
    expected.push_back('/');
    if (!connection.empty()) {
        expected.append(connection);
        expected.push_back('/');
    }
    return instance.starts_with(expected);
}

void appendCurrentQueue(const Database &db, const AppendQueueOccurrences &edit, CoreCommandOutcome &outcome,
    const std::function<bool()> &cancelled)
{
    if (edit.extension.empty() || edit.occurrences.empty() || edit.occurrences.size() > 200)
        fail(CoreErrorCode::Rejected, "Invalid queue append command");
    for (const auto &listing : edit.listingIds) {
        if (!listingOwnedBy(db, edit.extension, edit.connection, listing))
            fail(CoreErrorCode::Rejected, "scope_denied");
    }

    Query existing(db, R"(SELECT p.playlist_rid,i.public_id,p.header,q.queue_key,q.name,
        q.current_index,q.play_next_index,q.source_kind,coalesce(q.source_playlist,''),
        q.source_name,q.saved_at,q.radio_session
        FROM ops_queue_doc q
        JOIN playlist p USING(playlist_rid) JOIN identity i ON i.rid=p.playlist_rid
        WHERE q.retired=0 AND q.role='current')");
    Value header;
    RowId row = 0;
    std::string id;
    QueueMetadata metadata;
    if (existing.next()) {
        row = existing.integer(0);
        id = existing.text(1);
        header = decodeRecord(existing.bytes(2));
        metadata.key = existing.text(3);
        metadata.name = existing.text(4);
        metadata.currentIndex = existing.integer(5);
        metadata.playNextIndex = existing.integer(6);
        metadata.sourceKind = existing.text(7);
        metadata.sourcePlaylist = existing.text(8);
        metadata.sourceName = existing.text(9);
        metadata.savedAt = existing.integer(10);
        metadata.radioSession = existing.text(11);
    } else {
        outcome.createdCurrentQueue = true;
        id = TypeId::mint("playlist").format();
        row = holdIdentity(db, id);
        header = newPlaylistHeader(id, "queue", {.name = "Queue", .description = {}});
        write(db, "INSERT INTO playlist VALUES(?1,'queue',0,'',0,?2)", row, ByteView{});
        metadata.key = id;
        metadata.name = "Queue";
        metadata.currentIndex = -1;
        metadata.playNextIndex = -1;
        metadata.sourceKind = "queue";
        metadata.savedAt = QDateTime::currentSecsSinceEpoch();
    }

    Order oldPlaces, order;
    std::set<std::string> all, seen;
    Query old(db, R"(SELECT i.public_id,o.current FROM occurrence o JOIN identity i ON i.rid=o.occurrence_rid
        WHERE o.playlist_rid=?1 ORDER BY o.current DESC,o.place,i.public_id)", row);
    while (old.next()) {
        oldPlaces.emplace_back(old.text(0));
        all.insert(oldPlaces.back());
        if (old.integer(1)) {
            order.push_back(oldPlaces.back());
            seen.insert(oldPlaces.back());
        }
    }

    std::vector<std::string> minted;
    minted.reserve(edit.occurrences.size());
    for (const auto &input : edit.occurrences) {
        if (cancelled && cancelled()) fail(CoreErrorCode::Cancelled, "Queue command cancelled");
        auto occurrence = input.id;
        if (!occurrence.empty()) checkIdentity(occurrence, "occurrence");
        if (occurrence.empty() || seen.contains(occurrence) || all.contains(occurrence) || identityRow(db, occurrence))
            occurrence = TypeId::mint("occurrence").format();
        const auto value = checkedOccurrence(input.value, occurrence);
        checkQueueMedia(value);
        if (const auto bound = textMember(value, "bound_to"); !bound.empty() && prefix(bound) == "listing") {
            if (!listingOwnedBy(db, edit.extension, edit.connection, bound))
                fail(CoreErrorCode::Rejected, "scope_denied");
        }
        outcome.committedQueueAppend.push_back({saveOccurrence(db, row, holdIdentity(db, occurrence), value)});
        seen.insert(occurrence);
        all.insert(occurrence);
        minted.push_back(std::move(occurrence));
    }

    if (edit.playNext && metadata.currentIndex >= 0 && metadata.currentIndex < static_cast<std::int64_t>(order.size())) {
        std::int64_t insertAt = metadata.playNextIndex;
        if (insertAt <= metadata.currentIndex || insertAt > static_cast<std::int64_t>(order.size()))
            insertAt = metadata.currentIndex + 1;
        order.insert(order.begin() + insertAt, minted.begin(), minted.end());
        metadata.playNextIndex = insertAt + static_cast<std::int64_t>(minted.size());
    } else {
        order.insert(order.end(), minted.begin(), minted.end());
        if (metadata.currentIndex >= 0 && (metadata.playNextIndex <= metadata.currentIndex
                || metadata.playNextIndex > static_cast<std::int64_t>(order.size())))
            metadata.playNextIndex = metadata.currentIndex + 1;
    }

    queueCursor(metadata.currentIndex, metadata.playNextIndex, static_cast<std::int64_t>(order.size()));
    write(db, "UPDATE occurrence SET current=0,place=NULL WHERE playlist_rid=?1 AND current=1", row);
    for (std::size_t place = 0; place < order.size(); ++place)
        write(db, "UPDATE occurrence SET current=1,place=?2 WHERE occurrence_rid=?1",
            *identityRow(db, order[place]), static_cast<RowId>(place));
    saveRevision(db, row, header, order, oldPlaces, all, false, false, cancelled);

    const auto key = metadata.key.empty() ? id : metadata.key;
    const auto source = metadata.sourcePlaylist.empty() ? std::nullopt : std::optional(metadata.sourcePlaylist);
    write(db, R"(INSERT INTO ops_queue_doc VALUES(?1,'current',0,?2,?3,?4,?5,?6,?7,?8,?9,0,?10)
        ON CONFLICT(playlist_rid) DO UPDATE SET queue_key=excluded.queue_key,name=excluded.name,
        current_index=excluded.current_index,play_next_index=excluded.play_next_index,
        source_kind=excluded.source_kind,source_playlist=excluded.source_playlist,source_name=excluded.source_name,
        saved_at=excluded.saved_at,radio_session=excluded.radio_session)",
        row, key, metadata.name, metadata.currentIndex, metadata.playNextIndex,
        metadata.sourceKind, source, metadata.sourceName, metadata.savedAt, metadata.radioSession);
    outcome.committedQueueKey = key;
    outcome.playlistId = std::move(id);
    outcome.occurrenceIds = std::move(minted);
}

} // namespace

void projectReplayedQueueAppend(const Database &db, CoreCommandOutcome &outcome)
{
    if (!outcome.playlistId) return;
    Query current(db, R"(SELECT d.playlist_rid,d.queue_key FROM ops_queue_doc d JOIN identity i ON i.rid=d.playlist_rid
        WHERE d.role='current' AND d.retired=0 AND i.public_id=?1)", *outcome.playlistId);
    if (!current.next()) return;
    outcome.committedQueueKey = current.text(1);
    std::map<RowId, Bytes> byPlace;
    for (const auto &id : outcome.occurrenceIds) {
        Query row(db, R"(SELECT o.place,o.body FROM occurrence o JOIN identity i ON i.rid=o.occurrence_rid
            WHERE i.public_id=?1 AND o.playlist_rid=?2 AND o.current=1)", id, current.integer(0));
        if (row.next()) {
            const auto body = row.bytes(1);
            byPlace.emplace(row.integer(0), Bytes(body.begin(), body.end()));
        }
    }
    for (auto &[place, body] : byPlace) outcome.committedQueueAppend.push_back({std::move(body), place});
}

Bytes queueFingerprint(const QueueCommand &command, std::optional<std::uint64_t> frontier)
{
    auto body = object();
    setMember(body, "operation", number(command.body.index()));
    if (frontier) setMember(body, "frontier", number(*frontier));
    std::visit([&](const auto &edit) {
        if constexpr (requires { edit.metadata; }) {
            const auto &metadata = edit.metadata;
            setMember(body, "metadata", orderArray({metadata.key, metadata.name, metadata.sourceKind,
                metadata.sourcePlaylist, metadata.sourceName, metadata.radioSession}));
            setMember(body, "index", signedNumber(metadata.currentIndex));
            setMember(body, "next", signedNumber(metadata.playNextIndex));
            setMember(body, "at", signedNumber(metadata.savedAt));
            if (edit.occurrences.size() > CatalogueBatch::maxRecords)
                fail(CoreErrorCode::ResourceRefused, "Too many queue occurrences");
            Value::Array values;
            for (const auto &input : edit.occurrences) {
                Value::Array encoded;
                encoded.push_back(stringValue(input.id));
                encoded.push_back(Value{input.value.body});
                values.push_back(Value{std::move(encoded)});
            }
            setMember(body, "occurrences", Value{std::move(values)});
        }
        using T = std::decay_t<decltype(edit)>;
        if constexpr (std::is_same_v<T, UpdateQueueCursor>) {
            setMember(body, "key", stringValue(edit.key));
            setMember(body, "index", signedNumber(edit.index));
            setMember(body, "next", signedNumber(edit.playNextIndex));
        } else if constexpr (std::is_same_v<T, RemoveQueueSnapshots>) {
            setMember(body, "keys", orderArray(edit.keys));
        } else if constexpr (std::is_same_v<T, TrimQueueBacklogs>) {
            setMember(body, "limit", signedNumber(edit.regularLimit));
            setMember(body, "radio_limit", signedNumber(edit.radioLimit));
        } else if constexpr (std::is_same_v<T, PushQueueBacklog>) {
            setMember(body, "limit", signedNumber(edit.limit));
            setMember(body, "radio", Value{edit.radio});
        } else if constexpr (std::is_same_v<T, AppendQueueOccurrences>) {
            setMember(body, "extension", stringValue(edit.extension));
            setMember(body, "connection", stringValue(edit.connection));
            setMember(body, "play_next", Value{edit.playNext});
            setMember(body, "listings", orderArray(edit.listingIds));
            if (edit.occurrences.size() > 200)
                fail(CoreErrorCode::ResourceRefused, "Too many queue occurrences");
            Value::Array values;
            for (const auto &input : edit.occurrences) {
                Value::Array encoded;
                encoded.push_back(stringValue(input.id));
                encoded.push_back(Value{input.value.body});
                values.push_back(Value{std::move(encoded)});
            }
            setMember(body, "occurrences", Value{std::move(values)});
        }
    }, command.body);
    auto bytes = encodeRecord(body);
    if (bytes.size() > CatalogueBatch::maxBytes)
        fail(CoreErrorCode::ResourceRefused, "Queue command is too large");
    return bytes;
}

CoreCommandOutcome writeQueue(const Database &db, const QueueCommand &command,
    const std::function<bool()> &cancelled)
{
    CoreCommandOutcome outcome{std::nullopt, true, false, {}};
    std::visit(Visit{
        [&](const ReplaceCurrentQueue &edit) { storeQueue(db, "current", edit.metadata, edit.occurrences, outcome, cancelled); },
        [&](const SaveNamedQueue &edit) { storeQueue(db, "saved", edit.metadata, edit.occurrences, outcome, cancelled); },
        [&](const PushQueueBacklog &edit) {
            const auto role = edit.radio ? "radio" : "auto";
            storeQueue(db, role, edit.metadata, edit.occurrences, outcome, cancelled);
            trimQueue(db, role, edit.limit);
        },
        [&](const UpdateQueueCursor &edit) {
            Query row(db, R"(SELECT q.playlist_rid,(SELECT coalesce(max(place)+1,0) FROM occurrence o
                WHERE o.playlist_rid=q.playlist_rid AND o.current=1) FROM ops_queue_doc q
                WHERE role='current' AND retired=0 AND queue_key=?1)", edit.key);
            if (!row.next()) fail(CoreErrorCode::StaleRevision, "Current queue changed");
            queueCursor(edit.index, edit.playNextIndex, row.integer(1));
            write(db, "UPDATE ops_queue_doc SET current_index=?2,play_next_index=?3 WHERE playlist_rid=?1",
                row.integer(0), edit.index, edit.playNextIndex);
        },
        [&](const RemoveQueueSnapshots &edit) {
            for (const auto &key : edit.keys) {
                Query row(db, R"(SELECT playlist_rid FROM ops_queue_doc q JOIN identity i ON i.rid=q.playlist_rid
                    WHERE role<>'current' AND retired=0 AND (queue_key=?1 OR i.public_id=?1))", key);
                if (row.next()) retireQueue(db, row.integer(0));
            }
        },
        [&](const TrimQueueBacklogs &edit) {
            trimQueue(db, "auto", edit.regularLimit);
            trimQueue(db, "radio", edit.radioLimit);
        },
        [&](const AppendQueueOccurrences &edit) {
            appendCurrentQueue(db, edit, outcome, cancelled);
        },
    }, command.body);
    outcome.queueChanged = true;
    outcome.queueSnapshotsChanged = !std::holds_alternative<ReplaceCurrentQueue>(command.body)
        && !std::holds_alternative<UpdateQueueCursor>(command.body)
        && !std::holds_alternative<AppendQueueOccurrences>(command.body);
    outcome.acceptedFrontier = commitFrontier(db, true);
    return outcome;
}

std::vector<CoreQueueDocument> readQueues(const Database &db, std::string_view role, std::string_view key)
{
    Query documents(db, R"(SELECT q.playlist_rid,i.public_id,q.role,q.queue_key,q.name,q.current_index,q.play_next_index,
        q.source_kind,coalesce(q.source_playlist,''),q.source_name,q.saved_at,q.radio_session,q.ring_seq
        FROM ops_queue_doc q JOIN identity i ON i.rid=q.playlist_rid WHERE q.retired=0
        AND (CASE WHEN ?1<>'' THEN q.role=?1 WHEN ?2='' THEN q.role<>'current'
                  ELSE q.queue_key=?2 OR i.public_id=?2 END)
        ORDER BY q.saved_at DESC,q.ring_seq DESC,q.playlist_rid DESC)", role, key);
    std::vector<CoreQueueDocument> result;
    while (documents.next()) {
        const auto text = [&](int column) { return std::string(documents.text(column)); };
        QueueMetadata metadata{text(3), text(4), documents.integer(5), documents.integer(6),
            text(7), text(8), text(9), documents.integer(10), text(11)};
        CoreQueueDocument document{text(1), text(2), std::move(metadata), documents.integer(12), {}};
        Query rows(db, "SELECT occurrence_rid,place,body FROM occurrence WHERE playlist_rid=?1 AND current=1 ORDER BY place",
            documents.integer(0));
        while (rows.next()) document.occurrences.push_back({rows.integer(0), rows.integer(1), decodeRecord(rows.bytes(2))});
        result.push_back(std::move(document));
    }
    return result;
}

} // namespace muzaiten::domain::detail

#include "domain/CorePlaylists.h"

#include "domain/CoreGraph.h"
#include "musicdata/PlaylistHistory.h"
#include "musicdata/ReaderRules.h"
#include "musicdata/RecordMerge.h"
#include "musicdata/RecordReferences.h"
#include "musicdata/TransformRecords.h"
#include "musicdata/TypeId.h"
#include "native/Utf8.h"

#include <algorithm>
#include <chrono>
#include <deque>
#include <map>
#include <memory_resource>
#include <set>

namespace muzaiten::domain::detail {
namespace {

using namespace musicdata;
using Order = std::vector<std::string>;

std::int64_t nowEpochSeconds()
{
    return std::chrono::duration_cast<std::chrono::seconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
}

std::int64_t nowEpochMilliseconds()
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
}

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
    setMember(header, "draft", number(6));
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
    const auto checkStop = [&] {
        if (cancelled && cancelled()) fail(CoreErrorCode::Cancelled, "Playlist command cancelled");
    };
    std::map<std::string, std::size_t> places;
    for (std::size_t i = 0; i < order.size(); ++i) places.emplace(order[i], i);
    for (std::size_t i = order.size(); i < oldPlaces.size(); ++i) places.emplace(oldPlaces[i], i);
    std::vector<std::size_t> positions;
    positions.reserve(oldPlaces.size());
    for (const auto &id : oldPlaces) positions.push_back(places.at(id));

    struct SavedControl {
        RecordKind kind;
        std::optional<std::string> recordId;
        Bytes body;
    };
    std::vector<SavedControl> beforeNewRev;
    std::vector<std::pair<std::uint64_t, Bytes>> traces;
    std::vector<SavedControl> afterTraces;
    std::size_t revisionCount = 0;
    std::optional<std::size_t> restored;
    Order historicalOrder;
    {
        Query saved(db, "SELECT kind,record_id,body FROM playlist_history WHERE playlist_rid=?1 ORDER BY seq", row);
        while (saved.next()) {
            checkStop();
            const auto kind = recordKind(saved.text(0));
            const auto recId = saved.null(1) ? std::nullopt : std::optional<std::string>(saved.text(1));
            auto body = decodeRecord(saved.bytes(2));
            if (kind == RecordKind::Revision) {
                if (undo) {
                    historicalOrder = decodeOrder(body, historicalOrder, oldPlaces);
                    if (historicalOrder == order) restored = revisionCount;
                }
                ++revisionCount;
            }
            remapHistoryPlaces(kind, body, positions);
            auto encoded = encodeRecord(body);
            if (kind < RecordKind::Trace) {
                beforeNewRev.push_back({kind, recId, std::move(encoded)});
            } else if (kind == RecordKind::Trace) {
                const auto *occIdx = get<std::uint64_t>(member(body, "occurrence"));
                if (!occIdx) fail(CoreErrorCode::Storage, "Invalid saved playlist trace occurrence index");
                traces.emplace_back(*occIdx, std::move(encoded));
            } else {
                afterTraces.push_back({kind, recId, std::move(encoded)});
            }
        }
    }
    if (!revisionCount)
        fail(CoreErrorCode::Storage, "Invalid saved playlist history sequence");

    const auto now = static_cast<std::uint64_t>(nowEpochSeconds());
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
    const auto newRevBytes = encodeRecord(body);

    std::ranges::sort(traces, {}, &std::pair<std::uint64_t, Bytes>::first);
    write(db, "DELETE FROM playlist_history WHERE playlist_rid=?1", row);
    RowId seq = 0;
    for (const auto &entry : beforeNewRev) {
        write(db, "INSERT INTO playlist_history VALUES(?1,?2,?3,?4,?5)", row, seq++, recordName(entry.kind),
            entry.recordId ? std::optional<std::string_view>(*entry.recordId) : std::nullopt, ByteView(entry.body));
    }
    write(db, "INSERT INTO playlist_history VALUES(?1,?2,'revision',?3,?4)", row, seq++, revision, ByteView(newRevBytes));
    for (const auto &[occIdx, raw] : traces) {
        (void)occIdx;
        write(db, "INSERT INTO playlist_history VALUES(?1,?2,'trace',NULL,?3)", row, seq++, ByteView(raw));
    }
    for (const auto &entry : afterTraces) {
        write(db, "INSERT INTO playlist_history VALUES(?1,?2,?3,?4,?5)", row, seq++, recordName(entry.kind),
            entry.recordId ? std::optional<std::string_view>(*entry.recordId) : std::nullopt, ByteView(entry.body));
    }
    publishRevision(db, row, header, revision, "full", now, false);
    validatePlaylistCoordinates(db, row, header, checkStop);
}

void saveRevision(const Database &db, RowId row, Value &header, Order order, const Order &oldPlaces,
    const std::set<std::string> &all, bool retire, bool undo, const std::function<bool()> &cancelled)
{
    const auto checkCancellation = [&] {
        if (cancelled && cancelled()) fail(CoreErrorCode::Cancelled, "Playlist command cancelled");
    };
    const auto now = static_cast<std::uint64_t>(nowEpochSeconds());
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
    setMember(header, "draft", number(6));
    setMember(header, "profile", stringValue("private"));
    setMember(header, "playlist", stringValue(id));
    setMember(header, "kind", stringValue(kind));
    setMember(header, "name", stringValue(create.name));
    setMember(header, "description", stringValue(create.description));
    setMember(header, "ordering", stringValue(create.ordering));
    setMember(header, "visibility", stringValue(create.visibility));
    setMember(header, "collaborative", Value{create.collaborative});
    setMember(header, "voting", Value{create.voting});
    setMember(header, "created_at", number(nowEpochSeconds()));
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
    const auto encodeInput = [](const PlaylistOccurrenceInput &input) -> Value {
        if (!input.comment && !input.privateMetadata && !input.entryProvenance && !input.commentTruncated)
            return Value{input.body};
        auto entry = object();
        setMember(entry, "body", Value{input.body});
        if (input.comment) setMember(entry, "comment", stringValue(*input.comment));
        if (input.commentTruncated) setMember(entry, "comment_truncated", Value{true});
        if (input.entryProvenance) {
            auto prov = object();
            setMember(prov, "act", stringValue(input.entryProvenance->act));
            if (input.entryProvenance->via) setMember(prov, "via", stringValue(*input.entryProvenance->via));
            if (input.entryProvenance->run) setMember(prov, "run", stringValue(*input.entryProvenance->run));
            setMember(entry, "entry_provenance", std::move(prov));
        }
        if (input.privateMetadata) {
            auto meta = object();
            if (input.privateMetadata->query) setMember(meta, "query", stringValue(*input.privateMetadata->query));
            if (input.privateMetadata->externalId) setMember(meta, "external_id", stringValue(*input.privateMetadata->externalId));
            if (input.privateMetadata->addedAt)
                setMember(meta, "added_at", number(static_cast<std::size_t>(std::max<std::int64_t>(0, *input.privateMetadata->addedAt))));
            if (input.privateMetadata->modifiedAt)
                setMember(meta, "modified_at", number(static_cast<std::size_t>(std::max<std::int64_t>(0, *input.privateMetadata->modifiedAt))));
            if (input.privateMetadata->clearCandidates) setMember(meta, "clear_candidates", Value{true});
            if (input.privateMetadata->candidatePaths)
                setMember(meta, "candidates", orderArray(*input.privateMetadata->candidatePaths));
            if (input.privateMetadata->reviewStatus)
                setMember(meta, "review_status", stringValue(*input.privateMetadata->reviewStatus));
            if (input.privateMetadata->clearExtensionOrigin) setMember(meta, "clear_extension_origin", Value{true});
            if (input.privateMetadata->extensionId) setMember(meta, "extension", stringValue(*input.privateMetadata->extensionId));
            if (input.privateMetadata->service) setMember(meta, "service", stringValue(*input.privateMetadata->service));
            if (input.privateMetadata->serviceKey) setMember(meta, "service_key", stringValue(*input.privateMetadata->serviceKey));
            if (input.privateMetadata->mediaUri) setMember(meta, "media_uri", stringValue(*input.privateMetadata->mediaUri));
            if (input.privateMetadata->suppliedTitle)
                setMember(meta, "supplied_title", stringValue(*input.privateMetadata->suppliedTitle));
            if (input.privateMetadata->suppliedArtist)
                setMember(meta, "supplied_artist", stringValue(*input.privateMetadata->suppliedArtist));
            if (input.privateMetadata->suppliedAlbum)
                setMember(meta, "supplied_album", stringValue(*input.privateMetadata->suppliedAlbum));
            if (input.privateMetadata->suppliedDurationMs)
                setMember(meta, "supplied_duration_ms",
                          number(static_cast<std::size_t>(std::max<std::int64_t>(0, *input.privateMetadata->suppliedDurationMs))));
            setMember(entry, "private_metadata", std::move(meta));
        }
        return entry;
    };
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
            for (const auto &input : edit.occurrences) inputs.push_back(encodeInput(input));
            setMember(value, "occurrences", Value{std::move(inputs)});
        } else if constexpr (std::is_same_v<T, UpdatePlaylistOccurrence>) {
            setMember(value, "occurrence", stringValue(edit.occurrence));
            setMember(value, "value", encodeInput(edit.value));
        } else if constexpr (std::is_same_v<T, UpdatePlaylistOccurrences>) {
            if (edit.updates.size() > CatalogueBatch::maxRecords)
                fail(CoreErrorCode::ResourceRefused, "Too many playlist updates");
            Value::Array inputs;
            for (const auto &update : edit.updates) {
                auto input = object();
                setMember(input, "occurrence", stringValue(update.occurrence));
                setMember(input, "value", encodeInput(update.value));
                inputs.push_back(std::move(input));
            }
            setMember(value, "updates", Value{std::move(inputs)});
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
    const Value &heldHeader, const std::function<void()> &checkStop)
{
    const auto retained = [&](Query held, Query incoming) {
        if (!held.next()) return true;
        while (incoming.next()) {
            checkStop();
            if (held.text(0) == incoming.text(0) && !held.next()) return true;
        }
        return false;
    };
    if (!retained(
            Query(db, "SELECT record_id FROM playlist_history WHERE playlist_rid=?1 AND kind='revision' ORDER BY seq", playlist),
            Query(stage, "SELECT id FROM incoming WHERE section=?1 AND kind=?2 ORDER BY position", start, RowId(RecordKind::Revision))))
        return false;

    const auto part = partitionActiveSectionRows(db, playlist, heldHeader, checkStop);
    std::vector<std::string> heldWireFormers;
    for (const auto &place : part.wirePlaces) {
        if (place.kind == RecordKind::Former) heldWireFormers.push_back(place.id);
    }
    if (heldWireFormers.empty()) return true;
    std::ranges::sort(heldWireFormers);
    std::size_t idx = 0;
    Query incomingFormers(stage, "SELECT id FROM incoming WHERE section=?1 AND kind=?2 ORDER BY id",
        start, RowId(RecordKind::Former));
    while (incomingFormers.next()) {
        checkStop();
        if (heldWireFormers[idx] == incomingFormers.text(0) && ++idx == heldWireFormers.size())
            return true;
    }
    return false;
}

struct StageOccRow {
    RecordKind kind;
    std::string id;
    Value body;
};

std::vector<StageOccRow> loadStageOccurrences(const Database &stage, RowId sectionPos,
    const std::function<void()> &checkStop);
void writeRemappedControls(const Database &db, const Database &stage, RowId row, RowId controlSectionPos,
    const std::vector<StageOccRow> &sourcePlaces, const std::vector<std::size_t> &sourceMap,
    const std::function<void()> &checkStop);

bool refinePortableOrder(const Database &db, const Database &stage, RowId playlist, RowId start,
    Value &held, Value &incoming, const std::function<void()> &checkStop)
{
    using enum RecordKind;
    const auto ignoredConflict = [](std::string_view, const Value &) {};
    const auto *ordering = member(held, "ordering");
    const bool compatibleOrdering = !concrete(ordering) || sameValue(ordering, member(incoming, "ordering"));
    bool changed = joinEntityFields(held, incoming, ignoredConflict,
        "format|version|draft|playlist|kind|revision|base_revision|profile|projection|history|sources|partial|losses|origin|requires");
    const auto *heldSourcesVal = member(held, "sources");
    const auto *incomingSourcesVal = member(incoming, "sources");
    if (!concrete(heldSourcesVal) && concrete(incomingSourcesVal)) {
        setMember(held, "sources", decodeRecord(encodeRecord(*incomingSourcesVal)));
        heldSourcesVal = member(held, "sources");
        changed = true;
    }

    std::optional<std::vector<std::size_t>> sourceMap;
    if (!concrete(incomingSourcesVal)) {
        sourceMap.emplace();
    } else if (concrete(heldSourcesVal)) {
        const auto *heldArr = get<Value::Array>(heldSourcesVal);
        const auto *incArr = get<Value::Array>(incomingSourcesVal);
        if (heldArr && incArr) {
            std::vector<Bytes> heldEncoded, incEncoded;
            heldEncoded.reserve(heldArr->size());
            for (const auto &entry : *heldArr) heldEncoded.push_back(encodeRecord(entry));
            incEncoded.reserve(incArr->size());
            for (const auto &entry : *incArr) incEncoded.push_back(encodeRecord(entry));

            std::vector<std::size_t> map(incEncoded.size());
            std::vector<bool> heldUsed(heldEncoded.size(), false);
            std::vector<bool> matched(incEncoded.size(), false);
            std::size_t prefixLen = 0;
            while (prefixLen < heldEncoded.size() && prefixLen < incEncoded.size()
                && heldEncoded[prefixLen] == incEncoded[prefixLen]) {
                map[prefixLen] = prefixLen;
                heldUsed[prefixLen] = true;
                matched[prefixLen] = true;
                ++prefixLen;
            }
            bool allFound = true;
            for (std::size_t j = prefixLen; j < incEncoded.size(); ++j) {
                std::optional<std::size_t> found;
                for (std::size_t i = 0; i < heldEncoded.size(); ++i) {
                    if (!heldUsed[i] && heldEncoded[i] == incEncoded[j]) {
                        found = i;
                        break;
                    }
                }
                if (found) {
                    heldUsed[*found] = true;
                    map[j] = *found;
                    matched[j] = true;
                } else {
                    allFound = false;
                }
            }
            if (allFound) {
                sourceMap = std::move(map);
            } else {
                bool unmatchedOnlyHigherMultiplicity = true;
                for (std::size_t j = 0; j < incEncoded.size(); ++j) {
                    if (matched[j]) continue;
                    if (std::ranges::find(heldEncoded, incEncoded[j]) == heldEncoded.end()) {
                        unmatchedOnlyHigherMultiplicity = false;
                        break;
                    }
                }
                bool canAppend = (prefixLen == heldEncoded.size()) || unmatchedOnlyHigherMultiplicity;
                if (!canAppend) {
                    // When held sources belong solely to retained private formers,
                    // append incoming source entries while keeping private indices intact.
                    const auto part = partitionActiveSectionRows(db, playlist, held, checkStop);
                    bool wireUsesSource = false;
                    for (const auto &placeRow : part.wirePlaces) {
                        const auto body = decodeRecord(placeRow.body);
                        if (const auto *src = member(member(body, "source"), "source");
                            src && !marked(src) && !std::holds_alternative<std::monostate>(src->data)) {
                            wireUsesSource = true;
                            break;
                        }
                    }
                    if (!wireUsesSource) {
                        for (const auto &ctrlRow : part.wireControls) {
                            if (ctrlRow.kind != Version) continue;
                            const auto body = decodeRecord(ctrlRow.body);
                            if (!items(member(body, "sources")).empty()) {
                                wireUsesSource = true;
                                break;
                            }
                        }
                    }
                    canAppend = !wireUsesSource;
                }
                if (canAppend) {
                    Value::Array mergedSources;
                    mergedSources.reserve(heldArr->size() + incArr->size());
                    for (const auto &encoded : heldEncoded)
                        mergedSources.push_back(decodeRecord(encoded));
                    for (std::size_t j = 0; j < incEncoded.size(); ++j) {
                        if (matched[j]) continue;
                        map[j] = mergedSources.size();
                        mergedSources.push_back(decodeRecord(incEncoded[j]));
                    }
                    setMember(held, "sources", Value{std::move(mergedSources)});
                    sourceMap = std::move(map);
                    changed = true;
                }
            }
        }
    }
    const bool sourceCompatible = sourceMap.has_value();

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
        if (sourceCompatible) remapOccurrenceSource(observation, *sourceMap);
        const auto excluded = sourceCompatible ? "recording|status|display" : "recording|status|display|source";
        if (joinEntityFields(place, observation, ignoredConflict, excluded)) {
            checkRecordShape(Occurrence, place, Carrier::Mzt, ValueProfile::Muzaiten);
            saveOccurrence(db, playlist, current.integer(0), place);
            changed = true;
        }
    }

    // The incoming history's source and occurrence indices belong to the same
    // passage, while extra retained formers may already occupy stored positions
    // and retain private source table suffix entries.
    if (historyDepth(incoming) > historyDepth(held) && sourceCompatible && compatibleOrdering) {
        const auto playlistId = textMember(held, "playlist");
        auto incomingPlaces = loadStageOccurrences(stage, start, checkStop);
        for (auto &occ : incomingPlaces) {
            checkStop();
            if (occ.kind != Former) continue;
            remapOccurrenceSource(occ.body, *sourceMap);
            const auto occRid = holdIdentity(db, occ.id);
            Query owner(db, "SELECT playlist_rid FROM occurrence WHERE occurrence_rid=?1", occRid);
            if (owner.next() && owner.integer(0) != playlist)
                fail(CoreErrorCode::WrongOwner, "Occurrence already belongs to another playlist");
            saveOccurrence(db, playlist, occRid, occ.body);
            write(db, "INSERT OR IGNORE INTO ops_portable_occurrence_owner VALUES(?1,?2)", occ.id, playlistId);
        }
        writeRemappedControls(db, stage, playlist, start, incomingPlaces, *sourceMap, checkStop);
        for (const auto field : {"history", "partial", "losses"}) {
            if (auto *value = editMember(incoming, field))
                setMember(held, field, std::move(*value));
            else
                eraseMember(held, field);
        }
        changed = true;
    }
    if (!changed) return false;
    setMember(held, "draft", number(6));
    setMember(held, "profile", stringValue("private"));
    eraseMember(held, "projection");
    checkRecordShape(Header, held, Carrier::Mzt, ValueProfile::Muzaiten);
    const auto timestamp = get<std::uint64_t>(member(held, "updated_at"));
    const auto time = timestamp && *timestamp <= INT64_MAX ? static_cast<RowId>(*timestamp) : 0;
    write(db, "UPDATE playlist SET header=?2,updated_at=?3 WHERE playlist_rid=?1", playlist, encodeRecord(held), time);
    validatePlaylistCoordinates(db, playlist, held, checkStop);
    return true;
}

struct StageSection {
    RowId position = 0;
    RowId segment = 0;
    Bytes segmentDigest;
    Value header;
    bool retired = false;
};

Value normalizeMlbSectionHeader(const Value &sectionBody, const Value &bundleHeader)
{
    auto header = decodeRecord(encodeRecord(sectionBody));
    for (const auto field : {"version", "draft", "profile", "origin", "projection", "requires"})
        if (const auto *value = member(bundleHeader, field))
            setMember(header, field, decodeRecord(encodeRecord(*value)));
    setMember(header, "format", stringValue("mzt"));
    eraseMember(header, "retired");
    checkRecordShape(RecordKind::Header, header, Carrier::Mzt, ValueProfile::Muzaiten);
    return header;
}

std::vector<StageSection> loadStageSections(const Database &stage, std::string_view playlist,
    RowId upToPosition, const std::function<void()> &checkStop)
{
    std::vector<StageSection> sections;
    Query rows(stage, R"(SELECT i.position,i.segment,s.digest,i.body,h.body FROM incoming i
        JOIN segments s USING(segment) JOIN incoming h ON h.segment=i.segment AND h.kind=?1
        WHERE i.kind=?2 AND i.owner=?3 AND i.position<=?4 ORDER BY i.position)",
        RowId(RecordKind::Header), RowId(RecordKind::Section), playlist, upToPosition);
    while (rows.next()) {
        checkStop();
        const auto rawSection = decodeRecord(rows.bytes(3));
        const auto *retiredFlag = get<bool>(member(rawSection, "retired"));
        const bool retired = retiredFlag && *retiredFlag;
        const auto digestView = rows.bytes(2);
        sections.push_back({
            rows.integer(0),
            rows.integer(1),
            {digestView.begin(), digestView.end()},
            normalizeMlbSectionHeader(rawSection, decodeRecord(rows.bytes(4))),
            retired,
        });
    }
    return sections;
}

std::size_t validPrefixLength(const std::vector<StageSection> &sections)
{
    for (std::size_t i = 1; i < sections.size(); ++i) {
        const auto *base = member(sections[i].header, "base_revision");
        const auto *prevRev = member(sections[i - 1].header, "revision");
        if (concrete(base) && (!prevRev || !sameValue(base, prevRev))) return i;
    }
    return sections.size();
}

bool sectionHasControls(const Database &stage, RowId sectionPos)
{
    return Query(stage, "SELECT 1 FROM incoming WHERE section=?1 AND kind>=?2 AND kind<=?3 LIMIT 1",
        sectionPos, RowId(RecordKind::Version), RowId(RecordKind::Binding)).next();
}

bool sectionHasReferencedControl(const Database &db, const Database &stage, RowId sectionPos,
    const std::function<void()> &checkStop)
{
    using enum RecordKind;
    const auto targeted = [&](std::string_view targetId) {
        return !targetId.empty() && Query(db, R"(SELECT 1 FROM identity id JOIN ext_about a ON a.target_rid=id.rid
            WHERE id.public_id=?1 LIMIT 1)", targetId).next();
    };
    Query controls(stage, R"(SELECT kind,id,body FROM incoming
        WHERE section=?1 AND kind>=?2 AND kind<=?3 ORDER BY position)",
        sectionPos, RowId(Version), RowId(Binding));
    while (controls.next()) {
        checkStop();
        const auto kind = static_cast<RecordKind>(controls.integer(0));
        if (targeted(controls.text(1))) return true;
        if (kind == Trace) {
            const auto body = decodeRecord(controls.bytes(2));
            for (const auto &episode : items(member(body, "episodes"))) {
                if (targeted(textMember(episode, "id"))) return true;
            }
        }
    }
    return false;
}

std::set<std::string> listenedOccurrences(const Database &db, const std::function<void()> &checkStop)
{
    std::set<std::string> result;
    bool attached = false;
    {
        Query dbs(db, "PRAGMA database_list");
        while (dbs.next()) {
            if (dbs.text(1) == "imported_history") {
                attached = true;
                break;
            }
        }
    }
    if (!attached) return result;
    if (Query(db, "SELECT 1 FROM imported_history.sqlite_master WHERE type='table' AND name='history_recovery_occurrence'").next()) {
        Query recovered(db, "SELECT occurrence FROM imported_history.history_recovery_occurrence");
        while (recovered.next()) {
            checkStop();
            result.emplace(recovered.text(0));
        }
    }
    constexpr std::string_view key = "occurrence";
    const ByteView needle(reinterpret_cast<const std::uint8_t *>(key.data()), key.size());
    Query listens(db, "SELECT body FROM imported_history.history_record WHERE kind='listen'");
    while (listens.next()) {
        checkStop();
        const auto raw = listens.bytes(0);
        if (std::ranges::search(raw, needle).begin() == raw.end()) continue;
        const auto body = decodeRecord(raw);
        if (const auto occ = textMember(body, "occurrence"); !occ.empty())
            result.emplace(occ);
    }
    return result;
}

bool sameSourcesArray(const Value *existing, const Value::Array &candidate)
{
    if (!concrete(existing)) return candidate.empty();
    const auto *arr = get<Value::Array>(existing);
    if (!arr || arr->size() != candidate.size()) return false;
    for (std::size_t i = 0; i < candidate.size(); ++i) {
        if (encodeRecord((*arr)[i]) != encodeRecord(candidate[i])) return false;
    }
    return true;
}

bool isRowlessPlaylist(const Database &db, RowId row)
{
    return !Query(db, "SELECT 1 FROM occurrence WHERE playlist_rid=?1 LIMIT 1", row).next()
        && !Query(db, "SELECT 1 FROM playlist_history WHERE playlist_rid=?1 LIMIT 1", row).next();
}

std::vector<StageOccRow> loadStageOccurrences(const Database &stage, RowId sectionPos,
    const std::function<void()> &checkStop)
{
    std::vector<StageOccRow> result;
    Query records(stage, R"(SELECT kind,id,body FROM incoming
        WHERE section=?1 AND kind IN (?2,?3) ORDER BY position)",
        sectionPos, RowId(RecordKind::Occurrence), RowId(RecordKind::Former));
    while (records.next()) {
        checkStop();
        result.push_back({
            static_cast<RecordKind>(records.integer(0)),
            std::string(records.text(1)),
            decodeRecord(records.bytes(2)),
        });
    }
    return result;
}

void writeRemappedControls(const Database &db, const Database &stage, RowId row, RowId controlSectionPos,
    const std::vector<StageOccRow> &sourcePlaces, const std::vector<std::size_t> &sourceMap,
    const std::function<void()> &checkStop)
{
    using enum RecordKind;
    std::map<std::string, std::size_t> finalIndex;
    {
        Query ordered(db, R"(SELECT i.public_id FROM occurrence o JOIN identity i ON i.rid=o.occurrence_rid
            WHERE o.playlist_rid=?1 ORDER BY o.current DESC,o.place,i.public_id)", row);
        std::size_t idx = 0;
        while (ordered.next()) {
            checkStop();
            finalIndex.emplace(std::string(ordered.text(0)), idx++);
        }
    }

    std::vector<std::size_t> positions;
    positions.reserve(sourcePlaces.size());
    bool identityPlaces = true;
    for (const auto &entry : sourcePlaces) {
        const auto found = finalIndex.find(entry.id);
        if (found == finalIndex.end())
            fail(CoreErrorCode::Storage, "Mapped playlist occurrence is missing");
        if (found->second != positions.size()) identityPlaces = false;
        positions.push_back(found->second);
    }

    bool identitySources = true;
    for (std::size_t i = 0; i < sourceMap.size(); ++i) {
        if (sourceMap[i] != i) {
            identitySources = false;
            break;
        }
    }

    write(db, "DELETE FROM playlist_history WHERE playlist_rid=?1", row);
    Query controls(stage, R"(SELECT kind,id,body FROM incoming
        WHERE section=?1 AND kind>=?2 AND kind<=?3 ORDER BY position)",
        controlSectionPos, RowId(Version), RowId(Binding));
    RowId seq = 0;
    std::vector<std::pair<std::uint64_t, Bytes>> remappedTraces;
    const auto flushTraces = [&] {
        if (remappedTraces.empty()) return;
        std::ranges::sort(remappedTraces, {}, &std::pair<std::uint64_t, Bytes>::first);
        for (const auto &[occIdx, raw] : remappedTraces) {
            (void)occIdx;
            write(db, "INSERT INTO playlist_history VALUES(?1,?2,'trace',NULL,?3)", row, seq++, ByteView(raw));
        }
        remappedTraces.clear();
    };
    while (controls.next()) {
        checkStop();
        const auto kind = static_cast<RecordKind>(controls.integer(0));
        const auto recordId = controls.text(1);
        const auto data = controls.bytes(2);
        if (!recordId.empty()) holdIdentity(db, recordId);
        if (identityPlaces && identitySources) {
            write(db, "INSERT INTO playlist_history VALUES(?1,?2,?3,?4,?5)", row, seq++, recordName(kind),
                recordId.empty() ? std::nullopt : std::optional(recordId), data);
            continue;
        }
        auto body = decodeRecord(data);
        if (!identityPlaces) remapPlaylistHistoryPlaces(kind, body, positions);
        if (!identitySources) remapPlaylistHistorySources(kind, body, sourceMap);
        auto encoded = encodeRecord(body);
        if (kind == Trace) {
            const auto *occIdx = get<std::uint64_t>(member(body, "occurrence"));
            if (!occIdx) fail(CoreErrorCode::Storage, "Invalid remapped trace occurrence index");
            remappedTraces.emplace_back(*occIdx, std::move(encoded));
        } else {
            flushTraces();
            write(db, "INSERT INTO playlist_history VALUES(?1,?2,?3,?4,?5)", row, seq++, recordName(kind),
                recordId.empty() ? std::nullopt : std::optional(recordId), ByteView(encoded));
        }
    }
    flushTraces();
}

void remapSingleOccurrenceSource(Value &body, const Value *originSources, Value::Array &mergedSources)
{
    auto *source = editMember(body, "source");
    if (!source || !get<Value::Map>(source)) return;
    auto *index = editMember(*source, "source");
    if (!index || marked(index) || std::holds_alternative<std::monostate>(index->data)) return;
    const auto oldIdx = uintValue(*index);
    const auto *originArr = concrete(originSources) ? get<Value::Array>(originSources) : nullptr;
    if (!originArr || oldIdx >= originArr->size())
        fail(CoreErrorCode::Rejected, "Occurrence source index out of range");
    const auto encoded = encodeRecord((*originArr)[oldIdx]);
    std::size_t duplicateRank = 0;
    for (std::size_t i = 0; i < oldIdx; ++i) {
        if (encodeRecord((*originArr)[i]) == encoded) ++duplicateRank;
    }
    std::size_t seen = 0;
    for (std::size_t i = 0; i < mergedSources.size(); ++i) {
        if (encodeRecord(mergedSources[i]) == encoded) {
            if (seen == duplicateRank) {
                *index = number(i);
                return;
            }
            ++seen;
        }
    }
    while (seen < duplicateRank) {
        mergedSources.push_back(decodeRecord(encoded));
        ++seen;
    }
    const auto appended = mergedSources.size();
    mergedSources.push_back(decodeRecord(encoded));
    *index = number(appended);
}

void materializeActiveSectionRows(const Database &db, const Database &stage, RowId row, std::string_view playlistId,
    Value &header, RowId sectionPos, const Value *previousHeader, const std::vector<StageSection> *lineage,
    std::size_t targetIdx, std::optional<RowId> heldSegment, const std::function<void()> &checkStop)
{
    using enum RecordKind;
    struct PriorOcc {
        RowId rid = 0;
        std::string id;
        Value body;
    };
    std::vector<PriorOcc> priorOccs;
    if (previousHeader) {
        Query prior(db, R"(SELECT o.occurrence_rid,i.public_id,o.body FROM occurrence o
            JOIN identity i ON i.rid=o.occurrence_rid WHERE o.playlist_rid=?1
            ORDER BY o.current DESC,o.place,i.public_id)", row);
        while (prior.next()) {
            checkStop();
            priorOccs.push_back({prior.integer(0), std::string(prior.text(1)), decodeRecord(prior.bytes(2))});
        }
    }

    auto incomingPlaces = loadStageOccurrences(stage, sectionPos, checkStop);
    std::set<std::string> incomingIds;
    for (const auto &occ : incomingPlaces) incomingIds.insert(occ.id);

    // Resolve each dropped occurrence from the latest applicable predecessor:
    // staged sections strictly newer than the held segment override older held
    // rows before falling back to held rows and then older staged predecessors.
    std::set<std::string> seen = incomingIds;
    std::vector<std::pair<std::size_t, StageOccRow>> earlierCandidates;
    if (lineage && targetIdx > 0) {
        for (std::size_t i = targetIdx; i-- > 0;) {
            if ((*lineage)[i].retired) continue;
            if (heldSegment && (*lineage)[i].segment <= *heldSegment) continue;
            for (auto &occ : loadStageOccurrences(stage, (*lineage)[i].position, checkStop)) {
                if (seen.insert(occ.id).second) earlierCandidates.emplace_back(i, std::move(occ));
            }
        }
    }

    std::vector<PriorOcc> droppedCandidates;
    std::vector<std::pair<RowId, std::string>> droppedPriorRids;
    for (auto &occ : priorOccs) {
        if (incomingIds.contains(occ.id)) continue;
        droppedPriorRids.emplace_back(occ.rid, occ.id);
        if (seen.insert(occ.id).second) droppedCandidates.push_back(std::move(occ));
    }

    if (lineage && targetIdx > 0 && heldSegment) {
        for (std::size_t i = targetIdx; i-- > 0;) {
            if ((*lineage)[i].retired || (*lineage)[i].segment > *heldSegment) continue;
            for (auto &occ : loadStageOccurrences(stage, (*lineage)[i].position, checkStop)) {
                if (seen.insert(occ.id).second) earlierCandidates.emplace_back(i, std::move(occ));
            }
        }
    }

    std::vector<PriorOcc> retainedPrior;
    std::vector<std::pair<std::size_t, StageOccRow>> retainedEarlier;
    std::set<std::string> retainedIds;
    if (!droppedCandidates.empty() || !earlierCandidates.empty() || !droppedPriorRids.empty()) {
        const auto listened = listenedOccurrences(db, checkStop);
        const auto isReferenced = [&](std::optional<RowId> occRid, const std::string &occId) {
            if (listened.contains(occId)) return true;
            if (occRid)
                return Query(db, "SELECT 1 FROM ext_about WHERE target_rid=?1 LIMIT 1", *occRid).next();
            return Query(db, R"(SELECT 1 FROM identity id JOIN ext_about a ON a.target_rid=id.rid
                WHERE id.public_id=?1 LIMIT 1)", occId).next();
        };
        for (auto &occ : droppedCandidates) {
            checkStop();
            if (isReferenced(occ.rid, occ.id)) {
                retainedIds.insert(occ.id);
                retainedPrior.push_back(std::move(occ));
            }
        }
        for (auto &[secIdx, occ] : earlierCandidates) {
            checkStop();
            if (isReferenced(std::nullopt, occ.id)) {
                retainedIds.insert(occ.id);
                retainedEarlier.emplace_back(secIdx, std::move(occ));
            }
        }
        for (const auto &[rid, occId] : droppedPriorRids) {
            checkStop();
            if (!retainedIds.contains(occId))
                write(db, "DELETE FROM occurrence WHERE occurrence_rid=?1", rid);
        }
    }

    if (!retainedPrior.empty() || !retainedEarlier.empty()) {
        Value::Array mergedSources;
        if (const auto *incomingSources = member(header, "sources"); concrete(incomingSources)) {
            if (const auto *arr = get<Value::Array>(incomingSources)) {
                mergedSources.reserve(arr->size());
                for (const auto &entry : *arr) mergedSources.push_back(decodeRecord(encodeRecord(entry)));
            }
        }
        const std::size_t incomingSourceCount = mergedSources.size();
        const Value *priorSources = previousHeader ? member(*previousHeader, "sources") : nullptr;
        for (auto &occ : retainedPrior) {
            checkStop();
            remapSingleOccurrenceSource(occ.body, priorSources, mergedSources);
        }
        for (auto &[secIdx, occ] : retainedEarlier) {
            checkStop();
            remapSingleOccurrenceSource(occ.body, member((*lineage)[secIdx].header, "sources"), mergedSources);
        }
        if (mergedSources.size() > incomingSourceCount) {
            setMember(header, "sources", Value{std::move(mergedSources)});
            checkRecordShape(Header, header, Carrier::Mzt, ValueProfile::Muzaiten);
            write(db, "UPDATE playlist SET header=?2 WHERE playlist_rid=?1", row, encodeRecord(header));
        }
    }

    // Preserve referenced prior occurrences as formers while replacing current places.
    write(db, "UPDATE occurrence SET current=0,place=NULL WHERE playlist_rid=?1 AND current=1", row);
    for (const auto &occ : retainedPrior) {
        checkStop();
        saveOccurrence(db, row, occ.rid, occ.body);
    }
    for (const auto &[secIdx, occ] : retainedEarlier) {
        (void)secIdx;
        checkStop();
        const auto occRid = holdIdentity(db, occ.id);
        Query owner(db, "SELECT playlist_rid FROM occurrence WHERE occurrence_rid=?1", occRid);
        if (owner.next() && owner.integer(0) != row)
            fail(CoreErrorCode::WrongOwner, "Occurrence already belongs to another playlist");
        saveOccurrence(db, row, occRid, occ.body);
        write(db, "INSERT OR IGNORE INTO ops_portable_occurrence_owner VALUES(?1,?2)", occ.id, playlistId);
    }

    RowId place = 0;
    for (const auto &occ : incomingPlaces) {
        checkStop();
        const auto occurrence = holdIdentity(db, occ.id);
        Query owner(db, "SELECT playlist_rid FROM occurrence WHERE occurrence_rid=?1", occurrence);
        if (owner.next() && owner.integer(0) != row)
            fail(CoreErrorCode::WrongOwner, "Occurrence already belongs to another playlist");
        saveOccurrence(db, row, occurrence, occ.body);
        if (occ.kind == Occurrence)
            write(db, "UPDATE occurrence SET current=1,place=?2 WHERE occurrence_rid=?1", occurrence, place++);
        write(db, "INSERT OR IGNORE INTO ops_portable_occurrence_owner VALUES(?1,?2)", occ.id, playlistId);
    }

    if (retainedPrior.empty() && retainedEarlier.empty()) {
        write(db, "DELETE FROM playlist_history WHERE playlist_rid=?1", row);
        Query controls(stage, R"(SELECT kind,id,body FROM incoming
            WHERE section=?1 AND kind>=?2 AND kind<=?3 ORDER BY position)",
            sectionPos, RowId(Version), RowId(Binding));
        RowId seq = 0;
        while (controls.next()) {
            checkStop();
            const auto entry = static_cast<RecordKind>(controls.integer(0));
            const auto record = controls.text(1);
            if (!record.empty()) holdIdentity(db, record);
            write(db, "INSERT INTO playlist_history VALUES(?1,?2,?3,?4,?5)", row, seq++, recordName(entry),
                record.empty() ? std::nullopt : std::optional(record), controls.bytes(2));
        }
    } else {
        writeRemappedControls(db, stage, row, sectionPos, incomingPlaces, {}, checkStop);
    }
}

void recordPortableProposal(const Database &db, const Database &stage, RowId row, Carrier carrier,
    ByteView headerBytes, bool retired, RowId start, ByteView segment, ByteView digest,
    const std::function<void()> &checkStop)
{
    using enum RecordKind;
    write(db, "INSERT INTO ops_portable_proposal VALUES(?1,?2,?3,?4)", row, digest, headerBytes, RowId(retired));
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
}

void savePortableQueueMetadata(const Database &db, RowId row, std::string_view id, std::string_view kind,
    const Value &header, bool retired, RowId time, bool restoreQueue)
{
    if (kind != "queue" || restoreQueue) return;
    // An imported queue is a saved document. The active cursor and
    // playback queue belong to this installation.
    auto name = std::string(textMember(header, "name"));
    if (name.empty() || Query(db, R"(SELECT 1 FROM ops_queue_doc WHERE role='saved' AND retired=0
            AND name=?1 AND playlist_rid<>?2)", name, row).next())
        name = (name.empty() ? std::string("Imported queue") : name) + " (" + std::string(id) + ")";
    write(db, R"(INSERT INTO ops_queue_doc VALUES(?1,'saved',?2,?3,?4,-1,-1,'queue',NULL,'',?5,0,'')
        ON CONFLICT(playlist_rid) DO UPDATE SET retired=excluded.retired,name=excluded.name,
            saved_at=excluded.saved_at WHERE ops_queue_doc.role='saved')", row, RowId(retired), id, name, time);
}

struct RetiredArchivePlan {
    bool heldHasControls = false;
    std::optional<std::size_t> primaryIdx;
    std::optional<std::size_t> historyIdx;
    struct ExistingOcc {
        RowId rid = 0;
        std::string id;
        Value body;
    };
    std::vector<ExistingOcc> existingOccs;
    std::vector<ExistingOcc> retainedExistingOccs;
    std::vector<RowId> deletedExistingRids;
    std::vector<StageOccRow> primaryOccs;
    std::vector<StageOccRow> extraHistoryOccs;
    std::vector<std::pair<std::size_t, StageOccRow>> newerReferencedExtras;
    std::vector<std::pair<std::size_t, StageOccRow>> olderReferencedExtras;
    Value::Array mergedSources;
};

RetiredArchivePlan buildRetiredArchivePlan(const Database &db, const Database &stage, RowId row,
    const Value &header, const std::vector<StageSection> &lineage, std::size_t targetIdx,
    bool exists, const Value *previousHeader, std::optional<RowId> heldSegment,
    const std::function<void()> &checkStop)
{
    RetiredArchivePlan plan;
    const bool rowlessBefore = !exists || isRowlessPlaylist(db, row);
    plan.heldHasControls = exists
        && Query(db, "SELECT 1 FROM playlist_history WHERE playlist_rid=?1 LIMIT 1", row).next();

    for (std::size_t i = targetIdx; i-- > 0;) {
        if (lineage[i].retired) continue;
        if (rowlessBefore || (heldSegment && lineage[i].segment > *heldSegment)) {
            plan.primaryIdx = i;
            break;
        }
    }

    if (plan.primaryIdx) {
        if (sectionHasControls(stage, lineage[*plan.primaryIdx].position)) {
            plan.historyIdx = *plan.primaryIdx;
        } else {
            for (std::size_t i = *plan.primaryIdx; i-- > 0;) {
                if (!lineage[i].retired && sectionHasReferencedControl(db, stage, lineage[i].position, checkStop)) {
                    plan.historyIdx = i;
                    break;
                }
            }
        }
    } else if (!plan.heldHasControls) {
        for (std::size_t i = targetIdx; i-- > 0;) {
            if (!lineage[i].retired && sectionHasReferencedControl(db, stage, lineage[i].position, checkStop)) {
                plan.historyIdx = i;
                break;
            }
        }
    }

    if (exists) {
        Query prior(db, R"(SELECT o.occurrence_rid,i.public_id,o.body FROM occurrence o
            JOIN identity i ON i.rid=o.occurrence_rid WHERE o.playlist_rid=?1
            ORDER BY o.current DESC,o.place,i.public_id)", row);
        while (prior.next()) {
            checkStop();
            plan.existingOccs.push_back({prior.integer(0), std::string(prior.text(1)), decodeRecord(prior.bytes(2))});
        }
    }

    if (plan.primaryIdx)
        plan.primaryOccs = loadStageOccurrences(stage, lineage[*plan.primaryIdx].position, checkStop);
    std::set<std::string> historyRequiredIds;
    if (plan.historyIdx && plan.historyIdx != plan.primaryIdx) {
        plan.extraHistoryOccs = loadStageOccurrences(stage, lineage[*plan.historyIdx].position, checkStop);
        for (const auto &occ : plan.extraHistoryOccs) historyRequiredIds.insert(occ.id);
    }

    // Resolve each retained occurrence's body and source independently from the
    // newest applicable predecessor (strictly newer staged sections, then held
    // Core rows, then older staged sections including any separate history
    // context) rather than letting an older history section preclaim IDs.
    {
        std::set<std::string> known;
        if (plan.primaryIdx) {
            for (const auto &occ : plan.primaryOccs) known.insert(occ.id);
        } else {
            for (const auto &occ : plan.existingOccs) known.insert(occ.id);
        }

        std::optional<std::set<std::string>> listened;
        const auto isReferenced = [&](std::optional<RowId> occRid, const std::string &occId) {
            if (occRid) {
                if (Query(db, "SELECT 1 FROM ext_about WHERE target_rid=?1 LIMIT 1", *occRid).next())
                    return true;
            } else if (Query(db, R"(SELECT 1 FROM identity id JOIN ext_about a ON a.target_rid=id.rid
                WHERE id.public_id=?1 LIMIT 1)", occId).next()) {
                return true;
            }
            if (!listened) listened = listenedOccurrences(db, checkStop);
            return listened->contains(occId);
        };
        const auto scanStaged = [&](bool strictlyNewerOnly, bool olderOnly,
            std::vector<std::pair<std::size_t, StageOccRow>> &out) {
            for (std::size_t i = targetIdx; i-- > 0;) {
                if (lineage[i].retired || i == plan.primaryIdx) continue;
                if (strictlyNewerOnly && heldSegment && lineage[i].segment <= *heldSegment) continue;
                if (olderOnly && (!heldSegment || lineage[i].segment > *heldSegment)) continue;
                for (auto &occ : loadStageOccurrences(stage, lineage[i].position, checkStop)) {
                    if (known.contains(occ.id)) continue;
                    if (historyRequiredIds.contains(occ.id) || isReferenced(std::nullopt, occ.id)) {
                        known.insert(occ.id);
                        out.emplace_back(i, std::move(occ));
                    }
                }
            }
        };

        if (plan.primaryIdx) {
            scanStaged(true, false, plan.newerReferencedExtras);
            for (const auto &old : plan.existingOccs) {
                checkStop();
                if (known.contains(old.id)) continue;
                if (historyRequiredIds.contains(old.id) || isReferenced(old.rid, old.id)) {
                    known.insert(old.id);
                    plan.retainedExistingOccs.push_back({old.rid, old.id, decodeRecord(encodeRecord(old.body))});
                } else {
                    plan.deletedExistingRids.push_back(old.rid);
                }
            }
            if (heldSegment) scanStaged(false, true, plan.olderReferencedExtras);
        } else {
            scanStaged(false, false, plan.olderReferencedExtras);
        }
    }

    const auto setSources = [&](const Value *srcVal) {
        plan.mergedSources.clear();
        if (const auto *arr = concrete(srcVal) ? get<Value::Array>(srcVal) : nullptr) {
            for (const auto &entry : *arr) plan.mergedSources.push_back(decodeRecord(encodeRecord(entry)));
        }
    };
    const auto foldSources = [&](const Value *incomingVal) {
        if (!concrete(incomingVal)) return;
        Value currentVal{Value::Array{}};
        auto &curArr = std::get<Value::Array>(currentVal.data);
        curArr.reserve(plan.mergedSources.size());
        for (const auto &entry : plan.mergedSources) curArr.push_back(decodeRecord(encodeRecord(entry)));
        const Value *existingPtr = plan.mergedSources.empty() ? nullptr : &currentVal;
        if (sourcesPreservePrefix(existingPtr, incomingVal)) setSources(incomingVal);
    };

    const Value *baseSourcesHeader = plan.primaryIdx ? &lineage[*plan.primaryIdx].header
        : previousHeader ? previousHeader
        : plan.historyIdx ? &lineage[*plan.historyIdx].header : nullptr;
    setSources(baseSourcesHeader ? member(*baseSourcesHeader, "sources") : nullptr);

    // Fold every prefix-preserving retirement source extension across the staged
    // segment chain so single and staged imports converge to identical tables.
    std::size_t foldStart = targetIdx + 1;
    if (plan.primaryIdx) {
        foldStart = *plan.primaryIdx + 1;
    } else if (heldSegment) {
        for (std::size_t i = 0; i <= targetIdx; ++i) {
            if (lineage[i].segment > *heldSegment) {
                foldStart = i;
                break;
            }
        }
    } else if (!previousHeader) {
        foldStart = plan.historyIdx ? *plan.historyIdx + 1 : 0;
    }
    for (std::size_t i = foldStart; i <= targetIdx; ++i) {
        if (!lineage[i].retired) continue;
        foldSources(member(lineage[i].header, "sources"));
    }
    if (foldStart > targetIdx) foldSources(member(header, "sources"));

    return plan;
}

bool retiredArchiveAddsMaterialState(const Database &db, const Database &stage, RowId row,
    const Value &header, const std::vector<StageSection> &lineage, std::size_t targetIdx,
    bool exists, const Value *previousHeader, std::optional<RowId> heldSegment,
    const std::function<void()> &checkStop)
{
    const auto plan = buildRetiredArchivePlan(db, stage, row, header, lineage, targetIdx,
        exists, previousHeader, heldSegment, checkStop);
    if (!plan.primaryOccs.empty() || !plan.extraHistoryOccs.empty()
        || !plan.newerReferencedExtras.empty() || !plan.olderReferencedExtras.empty())
        return true;
    if (plan.historyIdx.has_value()) return true;
    if (!plan.mergedSources.empty()
        && !sameSourcesArray(previousHeader ? member(*previousHeader, "sources") : nullptr, plan.mergedSources))
        return true;
    return false;
}

void installRetiredSectionArchive(const Database &db, const Database &stage, RowId row, std::string_view id,
    std::string_view kind, Value &header, const std::vector<StageSection> &lineage, std::size_t targetIdx,
    bool exists, const Value *previousHeader, std::optional<RowId> heldSegment, bool restoreQueue,
    const std::function<void()> &checkStop)
{
    using enum RecordKind;
    const auto &target = lineage[targetIdx];
    auto plan = buildRetiredArchivePlan(db, stage, row, header, lineage, targetIdx,
        exists, previousHeader, heldSegment, checkStop);
    auto &primaryIdx = plan.primaryIdx;
    auto &historyIdx = plan.historyIdx;
    auto &existingOccs = plan.existingOccs;
    auto &retainedExistingOccs = plan.retainedExistingOccs;
    auto &deletedExistingRids = plan.deletedExistingRids;
    auto &primaryOccs = plan.primaryOccs;
    auto &extraHistoryOccs = plan.extraHistoryOccs;
    auto &newerReferencedExtras = plan.newerReferencedExtras;
    auto &olderReferencedExtras = plan.olderReferencedExtras;
    auto &mergedSources = plan.mergedSources;
    const bool heldHasControls = plan.heldHasControls;
    std::set<std::string> writtenIds;

    const auto revisionName = textMember(header, "revision");
    const auto revision = encodeRecord(*member(header, "revision"));
    const auto timestamp = get<std::uint64_t>(member(header, "updated_at"));
    const auto time = timestamp && *timestamp <= INT64_MAX ? static_cast<RowId>(*timestamp) : 0;

    // Ensure the playlist row exists before writing occurrences or history rows.
    const auto initialBytes = encodeRecord(header);
    write(db, R"(INSERT INTO playlist VALUES(?1,?2,1,?3,?4,?5)
        ON CONFLICT(playlist_rid) DO UPDATE SET retired=1,current_revision=excluded.current_revision,
            updated_at=excluded.updated_at,header=excluded.header)",
        row, kind, revisionName, time, ByteView(initialBytes));

    const auto writeExtraList = [&](std::vector<std::pair<std::size_t, StageOccRow>> &extras) {
        for (auto &[secIdx, occ] : extras) {
            checkStop();
            if (writtenIds.contains(occ.id)) continue;
            const auto occRid = holdIdentity(db, occ.id);
            Query owner(db, "SELECT playlist_rid FROM occurrence WHERE occurrence_rid=?1", occRid);
            if (owner.next() && owner.integer(0) != row)
                fail(CoreErrorCode::WrongOwner, "Occurrence already belongs to another playlist");
            remapSingleOccurrenceSource(occ.body, member(lineage[secIdx].header, "sources"), mergedSources);
            saveOccurrence(db, row, occRid, occ.body);
            write(db, "INSERT OR IGNORE INTO ops_portable_occurrence_owner VALUES(?1,?2)", occ.id, id);
            writtenIds.insert(occ.id);
        }
    };

    if (primaryIdx) {
        write(db, "UPDATE occurrence SET current=0,place=NULL WHERE playlist_rid=?1 AND current=1", row);
        for (const auto rid : deletedExistingRids) {
            checkStop();
            write(db, "DELETE FROM occurrence WHERE occurrence_rid=?1", rid);
        }
        const auto primarySrcMap = mergeSourceTable(mergedSources, member(lineage[*primaryIdx].header, "sources"));
        RowId place = 0;
        for (auto &occ : primaryOccs) {
            checkStop();
            const auto occRid = holdIdentity(db, occ.id);
            Query owner(db, "SELECT playlist_rid FROM occurrence WHERE occurrence_rid=?1", occRid);
            if (owner.next() && owner.integer(0) != row)
                fail(CoreErrorCode::WrongOwner, "Occurrence already belongs to another playlist");
            remapOccurrenceSource(occ.body, primarySrcMap);
            saveOccurrence(db, row, occRid, occ.body);
            if (occ.kind == Occurrence)
                write(db, "UPDATE occurrence SET current=1,place=?2 WHERE occurrence_rid=?1", occRid, place++);
            write(db, "INSERT OR IGNORE INTO ops_portable_occurrence_owner VALUES(?1,?2)", occ.id, id);
            writtenIds.insert(occ.id);
        }

        writeExtraList(newerReferencedExtras);

        // Preserve retained held occurrences as formers while keeping their original source entries.
        if (!retainedExistingOccs.empty()) {
            const Value *priorSources = previousHeader ? member(*previousHeader, "sources") : nullptr;
            for (auto &old : retainedExistingOccs) {
                checkStop();
                if (writtenIds.contains(old.id)) continue;
                remapSingleOccurrenceSource(old.body, priorSources, mergedSources);
                saveOccurrence(db, row, old.rid, old.body);
                writtenIds.insert(old.id);
            }
        }
    } else {
        for (const auto &old : existingOccs) writtenIds.insert(old.id);
    }

    writeExtraList(olderReferencedExtras);

    const std::vector<StageOccRow> *historyOccs = nullptr;
    std::vector<std::size_t> historySrcMap;
    if (historyIdx) {
        historyOccs = (historyIdx == primaryIdx) ? &primaryOccs : &extraHistoryOccs;
        historySrcMap = mergeSourceTable(mergedSources, member(lineage[*historyIdx].header, "sources"));
    }

    if (historyIdx) {
        writeRemappedControls(db, stage, row, lineage[*historyIdx].position, *historyOccs, historySrcMap, checkStop);
    } else if (primaryIdx) {
        write(db, "DELETE FROM playlist_history WHERE playlist_rid=?1", row);
    } else if (heldHasControls && (!newerReferencedExtras.empty() || !olderReferencedExtras.empty())) {
        std::map<std::string, std::size_t> finalIndex;
        {
            Query ordered(db, R"(SELECT i.public_id FROM occurrence o JOIN identity i ON i.rid=o.occurrence_rid
                WHERE o.playlist_rid=?1 ORDER BY o.current DESC,o.place,i.public_id)", row);
            std::size_t idx = 0;
            while (ordered.next()) {
                checkStop();
                finalIndex.emplace(std::string(ordered.text(0)), idx++);
            }
        }
        std::vector<std::size_t> positions;
        positions.reserve(existingOccs.size());
        bool identityPlaces = true;
        for (const auto &old : existingOccs) {
            const auto mapped = finalIndex.at(old.id);
            if (mapped != positions.size()) identityPlaces = false;
            positions.push_back(mapped);
        }
        if (!identityPlaces) {
            struct HeldControl {
                RecordKind kind;
                std::optional<std::string> recordId;
                Bytes body;
            };
            std::vector<HeldControl> saved;
            {
                Query rows(db, "SELECT kind,record_id,body FROM playlist_history WHERE playlist_rid=?1 ORDER BY seq", row);
                while (rows.next()) {
                    checkStop();
                    const auto raw = rows.bytes(2);
                    saved.push_back({
                        recordKind(rows.text(0)),
                        rows.null(1) ? std::nullopt : std::optional<std::string>(rows.text(1)),
                        {raw.begin(), raw.end()},
                    });
                }
            }
            write(db, "DELETE FROM playlist_history WHERE playlist_rid=?1", row);
            RowId seq = 0;
            std::vector<std::pair<std::uint64_t, Bytes>> remappedTraces;
            const auto flushTraces = [&] {
                if (remappedTraces.empty()) return;
                std::ranges::sort(remappedTraces, {}, &std::pair<std::uint64_t, Bytes>::first);
                for (const auto &[occIdx, raw] : remappedTraces) {
                    (void)occIdx;
                    write(db, "INSERT INTO playlist_history VALUES(?1,?2,'trace',NULL,?3)", row, seq++, ByteView(raw));
                }
                remappedTraces.clear();
            };
            for (const auto &entry : saved) {
                checkStop();
                auto body = decodeRecord(entry.body);
                remapPlaylistHistoryPlaces(entry.kind, body, positions);
                auto encoded = encodeRecord(body);
                if (entry.kind == Trace) {
                    const auto *occIdx = get<std::uint64_t>(member(body, "occurrence"));
                    if (!occIdx) fail(CoreErrorCode::Storage, "Invalid remapped trace occurrence index");
                    remappedTraces.emplace_back(*occIdx, std::move(encoded));
                } else {
                    flushTraces();
                    write(db, "INSERT INTO playlist_history VALUES(?1,?2,?3,?4,?5)", row, seq++, recordName(entry.kind),
                        entry.recordId ? std::optional<std::string_view>(*entry.recordId) : std::nullopt,
                        ByteView(encoded));
                }
            }
            flushTraces();
        }
    }

    normalizeStoredHeaderDraft(header);
    if (!mergedSources.empty()) {
        setMember(header, "sources", Value{std::move(mergedSources)});
        checkRecordShape(Header, header, Carrier::Mzt, ValueProfile::Muzaiten);
    }
    const auto finalBytes = encodeRecord(header);
    write(db, "UPDATE playlist SET header=?2 WHERE playlist_rid=?1", row, ByteView(finalBytes));
    validatePlaylistCoordinates(db, row, header, checkStop);
    savePortableQueueMetadata(db, row, id, kind, header, true, time, restoreQueue);
    write(db, R"(INSERT INTO ops_portable_order VALUES(?1,?2,?3)
        ON CONFLICT(playlist_rid) DO UPDATE SET revision=excluded.revision,segment=excluded.segment)",
        row, ByteView(revision), ByteView(target.segmentDigest));
}

void installActiveSection(const Database &db, const Database &stage, RowId row, std::string_view id,
    std::string_view kind, Value &header, RowId sectionPos, ByteView segmentDigest,
    const Value *previousHeader, const std::vector<StageSection> *lineage, std::size_t targetIdx,
    std::optional<RowId> heldSegment, bool restoreQueue, const std::function<void()> &checkStop)
{
    const auto revision = encodeRecord(*member(header, "revision"));
    const auto revisionName = textMember(header, "revision");
    const auto timestamp = get<std::uint64_t>(member(header, "updated_at"));
    const auto time = timestamp && *timestamp <= INT64_MAX ? static_cast<RowId>(*timestamp) : 0;
    const auto bytes = encodeRecord(header);
    write(db, R"(INSERT INTO playlist VALUES(?1,?2,0,?3,?4,?5)
        ON CONFLICT(playlist_rid) DO UPDATE SET retired=0,current_revision=excluded.current_revision,
            updated_at=excluded.updated_at,header=excluded.header)",
        row, kind, revisionName, time, ByteView(bytes));
    materializeActiveSectionRows(db, stage, row, id, header, sectionPos, previousHeader, lineage, targetIdx, heldSegment, checkStop);
    validatePlaylistCoordinates(db, row, header, checkStop);
    savePortableQueueMetadata(db, row, id, kind, header, false, time, restoreQueue);
    write(db, R"(INSERT INTO ops_portable_order VALUES(?1,?2,?3)
        ON CONFLICT(playlist_rid) DO UPDATE SET revision=excluded.revision,segment=excluded.segment)",
        row, ByteView(revision), segmentDigest);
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

std::vector<std::size_t> mergeSourceTable(Value::Array &merged, const Value *incoming)
{
    std::vector<std::size_t> map;
    if (!concrete(incoming)) return map;
    const auto *entries = get<Value::Array>(incoming);
    if (!entries) return map;
    std::vector<Bytes> existingEncoded, incomingEncoded;
    existingEncoded.reserve(merged.size());
    for (const auto &entry : merged) existingEncoded.push_back(encodeRecord(entry));
    incomingEncoded.reserve(entries->size());
    for (const auto &entry : *entries) incomingEncoded.push_back(encodeRecord(entry));

    map.resize(incomingEncoded.size());
    std::vector<bool> used(existingEncoded.size(), false);
    std::size_t prefixLen = 0;
    while (prefixLen < existingEncoded.size() && prefixLen < incomingEncoded.size()
        && existingEncoded[prefixLen] == incomingEncoded[prefixLen]) {
        map[prefixLen] = prefixLen;
        used[prefixLen] = true;
        ++prefixLen;
    }
    for (std::size_t j = prefixLen; j < incomingEncoded.size(); ++j) {
        std::optional<std::size_t> found;
        for (std::size_t i = 0; i < existingEncoded.size(); ++i) {
            if (!used[i] && existingEncoded[i] == incomingEncoded[j]) {
                found = i;
                break;
            }
        }
        if (found) {
            used[*found] = true;
            map[j] = *found;
        } else {
            map[j] = merged.size();
            merged.push_back(decodeRecord(incomingEncoded[j]));
        }
    }
    return map;
}

void remapOccurrenceSource(Value &body, const std::vector<std::size_t> &sourceMap)
{
    auto *source = editMember(body, "source");
    if (!source || !get<Value::Map>(source)) return;
    auto *index = editMember(*source, "source");
    if (!index || marked(index) || std::holds_alternative<std::monostate>(index->data)) return;
    const auto oldIdx = uintValue(*index);
    if (oldIdx >= sourceMap.size())
        fail(CoreErrorCode::Rejected, "Occurrence source index out of range");
    *index = number(sourceMap[oldIdx]);
}

void remapPlaylistHistoryPlaces(RecordKind kind, Value &body, const std::vector<std::size_t> &positions)
{
    const auto remap = [&](Value &place) {
        const auto idx = uintValue(place);
        if (idx >= positions.size()) fail(CoreErrorCode::Rejected, "Playlist history place index out of range");
        place = number(positions[idx]);
    };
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

void remapPlaylistHistorySources(RecordKind kind, Value &body, const std::vector<std::size_t> &sourceMap)
{
    if (kind != RecordKind::Version) return;
    auto *value = editMember(body, "sources");
    if (!value) return;
    auto *entries = std::get_if<Value::Array>(&value->data);
    if (!entries) fail(CoreErrorCode::Storage, "Invalid saved playlist version sources");
    for (auto &entry : *entries) {
        const auto oldIdx = uintValue(entry);
        if (oldIdx >= sourceMap.size())
            fail(CoreErrorCode::Rejected, "Version source index out of range");
        entry = number(sourceMap[oldIdx]);
    }
}

namespace {

struct ValidatedControlRow {
    RecordKind kind;
    Value body;
};

void validateControlCoordinates(const std::vector<ValidatedControlRow> &controls,
    const std::vector<std::vector<std::uint64_t>> &versionObserved, std::size_t revisionCount,
    std::size_t proposalCount, std::size_t placeCount, std::size_t sourceCount,
    bool requireSequentialTraces, const std::function<void()> &checkStop, CoreErrorCode errorCode)
{
    using enum RecordKind;
    const std::size_t versionCount = versionObserved.size();
    const auto checkedUint = [&](const Value &value, const char *detail) -> std::uint64_t {
        const auto *n = get<std::uint64_t>(&value);
        if (!n) fail(errorCode, detail);
        return *n;
    };
    const auto checkDistinctPlaces = [&](const std::vector<std::uint64_t> &indices, const char *detail) {
        auto sorted = indices;
        std::ranges::sort(sorted);
        if (!sorted.empty() && (sorted.back() >= placeCount || std::ranges::adjacent_find(sorted) != sorted.end()))
            fail(errorCode, detail);
    };
    const auto checkOptionalPlace = [&](const Value &record, std::string_view field, const char *detail)
        -> std::optional<std::uint64_t> {
        const auto *entry = member(record, field);
        if (!entry) return std::nullopt;
        const auto idx = checkedUint(*entry, detail);
        if (idx >= placeCount) fail(errorCode, detail);
        return idx;
    };
    const auto checkOptionalLimit = [&](const Value &record, std::string_view field, std::size_t limit, const char *detail) {
        if (const auto *entry = member(record, field)) {
            if (checkedUint(*entry, detail) >= limit) fail(errorCode, detail);
        }
    };

    std::vector<std::vector<std::uint64_t>> versionMembers;
    versionMembers.reserve(versionCount);
    for (const auto &obs : versionObserved) {
        auto sorted = obs;
        std::ranges::sort(sorted);
        versionMembers.push_back(std::move(sorted));
    }
    std::vector<std::optional<std::uint64_t>> versionBoundaries;
    versionBoundaries.reserve(versionCount);
    std::vector<std::vector<std::uint64_t>> revisionMembers;
    revisionMembers.reserve(revisionCount);
    std::set<std::string> seenEpisodeIds;

    std::vector<std::uint64_t> previousOrder;
    std::size_t currentRev = 0;
    std::size_t traceIndex = 0;
    std::optional<std::uint64_t> lastTraceOcc;
    std::optional<std::uint64_t> lastVersionBoundary;
    std::optional<RecordKind> prevControlKind;
    for (const auto &control : controls) {
        checkStop();
        if (prevControlKind && control.kind < *prevControlKind)
            fail(errorCode, "Playlist history controls are out of wire order");
        prevControlKind = control.kind;
        const auto &body = control.body;
        switch (control.kind) {
        case Version: {
            for (const auto &src : items(member(body, "sources"))) {
                if (checkedUint(src, "Version source index out of range") >= sourceCount)
                    fail(errorCode, "Version source index out of range");
            }
            std::vector<std::uint64_t> observed;
            for (const auto &entry : items(member(body, "observed")))
                observed.push_back(checkedUint(entry, "Version occurrence index out of range"));
            checkDistinctPlaces(observed, "Version occurrence index out of range");
            checkOptionalLimit(body, "after_revision", revisionCount, "Version revision boundary out of range");
            std::optional<std::uint64_t> boundary;
            if (const auto *after = member(body, "after_revision")) {
                boundary = checkedUint(*after, "Version revision boundary out of range");
            }
            if (requireSequentialTraces) {
                if (boundary) {
                    if (lastVersionBoundary && *boundary < *lastVersionBoundary)
                        fail(errorCode, "Version revision boundaries are out of order");
                    lastVersionBoundary = boundary;
                } else if (lastVersionBoundary) {
                    fail(errorCode, "Version revision boundaries are out of order");
                }
            }
            versionBoundaries.push_back(boundary);
            break;
        }
        case Revision: {
            std::vector<std::uint64_t> order;
            for (const auto &segment : items(member(body, "order"))) {
                if (const auto *run = get<Value::Array>(&segment)) {
                    if (run->size() != 2) fail(errorCode, "Invalid revision order span");
                    const auto spanStart = checkedUint((*run)[0], "Invalid revision order span");
                    const auto spanLength = checkedUint((*run)[1], "Invalid revision order span");
                    if (spanLength == 0 || spanStart > previousOrder.size() || spanLength > previousOrder.size() - spanStart)
                        fail(errorCode, "Revision order span out of range");
                    using Diff = std::vector<std::uint64_t>::difference_type;
                    order.insert(order.end(), previousOrder.begin() + static_cast<Diff>(spanStart),
                        previousOrder.begin() + static_cast<Diff>(spanStart + spanLength));
                } else {
                    const auto idx = checkedUint(segment, "Revision occurrence index out of range");
                    if (idx >= placeCount) fail(errorCode, "Revision occurrence index out of range");
                    order.push_back(idx);
                }
            }
            checkDistinctPlaces(order, "Revision order contains invalid occurrence index");
            auto sortedOrder = order;
            std::ranges::sort(sortedOrder);
            revisionMembers.push_back(std::move(sortedOrder));
            previousOrder = std::move(order);
            const auto occ = checkOptionalPlace(body, "occurrence", "Revision occurrence reference out of range");
            const auto below = checkOptionalPlace(body, "below", "Revision placement reference out of range");
            if (occ && below && *occ == *below)
                fail(errorCode, "Revision placement references the moved occurrence");
            checkOptionalLimit(body, "version", versionCount, "Revision version reference out of range");
            checkOptionalLimit(body, "proposal", proposalCount, "Revision proposal reference out of range");
            checkOptionalLimit(body, "restored", currentRev, "Revision undo target out of range");
            ++currentRev;
            break;
        }
        case Trace: {
            const auto *occVal = member(body, "occurrence");
            if (!occVal) fail(errorCode, "Trace occurrence index is missing");
            const auto occ = checkedUint(*occVal, "Trace occurrence index out of range");
            if (occ >= placeCount || (lastTraceOcc && occ <= *lastTraceOcc)
                || (requireSequentialTraces && occ != traceIndex))
                fail(errorCode, "Trace occurrence index out of range");
            lastTraceOcc = occ;
            ++traceIndex;
            const auto &episodes = items(member(body, "episodes"));
            if (episodes.empty()) fail(errorCode, "Trace has no episodes");
            std::optional<std::uint64_t> lastClose;
            for (std::size_t epIdx = 0; epIdx < episodes.size(); ++epIdx) {
                const auto &episode = episodes[epIdx];
                if (const auto epId = textMember(episode, "id"); !epId.empty()) {
                    if (!seenEpisodeIds.emplace(epId).second)
                        fail(errorCode, "Duplicate trace episode identifier (ID-DUP)");
                }
                const auto *verField = member(episode, "version");
                const auto *revField = member(episode, "revision");
                const auto *closedField = member(episode, "closed");
                if ((verField != nullptr) == (revField != nullptr))
                    fail(errorCode, "Trace episode opener is invalid (HIST-EPISODE)");
                std::optional<std::uint64_t> opening;
                if (verField) {
                    const auto ver = checkedUint(*verField, "Trace episode version out of range");
                    if (ver >= versionCount) fail(errorCode, "Trace episode version out of range");
                    if (!std::ranges::binary_search(versionMembers[ver], occ))
                        fail(errorCode, "Trace episode version did not observe occurrence (HIST-EPISODE)");
                    if (ver < versionBoundaries.size()) opening = versionBoundaries[ver];
                    if (lastClose && (!opening || *opening < *lastClose))
                        fail(errorCode, "Trace episode chronology is invalid (HIST-CHRONOLOGY)");
                } else {
                    const auto rev = checkedUint(*revField, "Trace episode revision out of range");
                    if (rev >= revisionCount) fail(errorCode, "Trace episode revision out of range");
                    opening = rev;
                    if (lastClose && *opening <= *lastClose)
                        fail(errorCode, "Trace episode opener does not follow prior close (HIST-EPISODE)");
                    if (rev < revisionMembers.size() && !std::ranges::binary_search(revisionMembers[rev], occ))
                        fail(errorCode, "Trace episode revision did not contain occurrence (HIST-EPISODE)");
                }
                std::optional<std::uint64_t> closed;
                if (closedField) {
                    const auto closeRev = checkedUint(*closedField, "Trace episode close revision out of range");
                    if (closeRev >= revisionCount) fail(errorCode, "Trace episode close revision out of range");
                    closed = closeRev;
                    if ((opening && *closed <= *opening)
                        || (closeRev < revisionMembers.size()
                            && std::ranges::binary_search(revisionMembers[closeRev], occ)))
                        fail(errorCode, "Trace episode close revision disagrees with occurrence membership (HIST-EPISODE)");
                } else if (epIdx + 1 != episodes.size()) {
                    fail(errorCode, "Unclosed trace episode is not final (HIST-EPISODE)");
                }
                lastClose = closed;
            }
            for (const auto &added : items(member(body, "added_at"))) {
                const auto *epField = member(added, "episode");
                const auto *verField = member(added, "version");
                const auto *posField = member(added, "position");
                if (!epField || !verField || !posField)
                    fail(errorCode, "Trace added_at coordinate is missing");
                const auto epIdx = checkedUint(*epField, "Trace added_at coordinate out of range");
                const auto verIdx = checkedUint(*verField, "Trace added_at coordinate out of range");
                const auto pos = checkedUint(*posField, "Trace added_at coordinate out of range");
                if (epIdx >= episodes.size() || verIdx >= versionCount || pos == 0
                    || pos > versionObserved[verIdx].size() || versionObserved[verIdx][pos - 1] != occ)
                    fail(errorCode, "Trace added_at coordinate out of range");
            }
            break;
        }
        case Baseline: {
            std::vector<std::uint64_t> order;
            for (const auto &entry : items(member(body, "order")))
                order.push_back(checkedUint(entry, "Baseline occurrence index out of range"));
            checkDistinctPlaces(order, "Baseline occurrence index out of range");
            break;
        }
        case Proposal: {
            if (!member(body, "version") || !member(body, "base"))
                fail(errorCode, "Proposal reference is missing");
            checkOptionalLimit(body, "version", versionCount, "Proposal version reference out of range");
            checkOptionalLimit(body, "base", revisionCount, "Proposal base revision out of range");
            for (const auto &change : items(member(body, "changes"))) {
                const auto occ = checkOptionalPlace(change, "occurrence", "Proposal change occurrence out of range");
                if (!occ) fail(errorCode, "Proposal change occurrence is missing");
                const auto below = checkOptionalPlace(change, "below", "Proposal change placement out of range");
                if (below && *below == *occ)
                    fail(errorCode, "Proposal change placement references itself");
                checkOptionalLimit(change, "applied", revisionCount, "Proposal change applied revision out of range");
            }
            break;
        }
        default: break;
        }
    }
}

} // namespace

void validatePlaylistCoordinates(const Database &db, std::int64_t playlistRow, const Value &header,
    const std::function<void()> &checkStop)
{
    const RowId row = static_cast<RowId>(playlistRow);
    using enum RecordKind;
    std::size_t sourceCount = 0;
    if (const auto *sources = member(header, "sources"); concrete(sources)) {
        const auto *arr = get<Value::Array>(sources);
        if (!arr) fail(CoreErrorCode::Rejected, "Invalid playlist sources table");
        sourceCount = arr->size();
    }

    std::size_t placeCount = 0;
    RowId expectedPlace = 0;
    {
        Query occs(db, R"(SELECT o.current,o.place,o.body FROM occurrence o
            JOIN identity i ON i.rid=o.occurrence_rid
            WHERE o.playlist_rid=?1 ORDER BY o.current DESC,o.place,i.public_id)", row);
        while (occs.next()) {
            checkStop();
            if (occs.integer(0) != 0) {
                if (occs.null(1) || occs.integer(1) != expectedPlace++)
                    fail(CoreErrorCode::Rejected, "Non-contiguous playlist occurrence positions");
            } else if (!occs.null(1)) {
                fail(CoreErrorCode::Rejected, "Former playlist occurrence has a current place");
            }
            const auto body = decodeRecord(occs.bytes(2));
            if (const auto *src = member(member(body, "source"), "source");
                src && !marked(src) && !std::holds_alternative<std::monostate>(src->data)) {
                if (uintValue(*src) >= sourceCount)
                    fail(CoreErrorCode::Rejected, "Occurrence source index out of range");
            }
            ++placeCount;
        }
    }

    std::vector<ValidatedControlRow> controls;
    std::vector<std::vector<std::uint64_t>> versionObserved;
    std::size_t revisionCount = 0, proposalCount = 0;
    {
        Query rows(db, "SELECT kind,body FROM playlist_history WHERE playlist_rid=?1 ORDER BY seq", row);
        while (rows.next()) {
            checkStop();
            const auto kind = recordKind(rows.text(0));
            auto body = decodeRecord(rows.bytes(1));
            if (kind == Version) {
                std::vector<std::uint64_t> observed;
                for (const auto &entry : items(member(body, "observed")))
                    observed.push_back(uintValue(entry));
                versionObserved.push_back(std::move(observed));
            } else if (kind == Revision) {
                ++revisionCount;
            } else if (kind == Proposal) {
                ++proposalCount;
            }
            controls.push_back({kind, std::move(body)});
        }
    }

    validateControlCoordinates(controls, versionObserved, revisionCount, proposalCount,
        placeCount, sourceCount, false, checkStop, CoreErrorCode::Rejected);
}

void validateArchivedSectionRows(const Value &header, bool retired,
    const std::vector<HistoricalSectionRow> &orderedRows, const std::function<void()> &checkStop,
    CoreErrorCode errorCode, const std::function<bool(std::string_view)> &isTargetHeld)
try {
    using enum RecordKind;
    std::size_t sourceCount = 0;
    if (const auto *sources = member(header, "sources"); concrete(sources)) {
        const auto *arr = get<Value::Array>(sources);
        if (!arr) fail(errorCode, "Invalid archived playlist sources table");
        sourceCount = arr->size();
    }

    std::size_t placeCount = 0;
    RowId expectedPlace = 0;
    std::set<std::string> seenPlaceIds;
    std::optional<RowId> lastControlSeq;
    std::vector<ValidatedControlRow> controls;
    std::vector<std::vector<std::uint64_t>> versionObserved;
    std::size_t revisionCount = 0, proposalCount = 0;

    for (const auto &entry : orderedRows) {
        checkStop();
        if (!retired) {
            if (entry.kind != Former || entry.seq != -1)
                fail(errorCode, "Invalid archived active former row");
        } else if (entry.kind == Occurrence) {
            if (entry.seq != expectedPlace++)
                fail(errorCode, "Non-contiguous playlist occurrence positions");
        } else if (entry.kind == Former) {
            if (entry.seq != -1)
                fail(errorCode, "Invalid archived occurrence position");
        } else if (entry.kind < Version || entry.kind > Binding || entry.seq < 0) {
            fail(errorCode, "Invalid archived section row position");
        } else {
            if (lastControlSeq && entry.seq <= *lastControlSeq)
                fail(errorCode, "Contradictory archived order history");
            lastControlSeq = entry.seq;
        }

        auto body = decodeRecord(entry.body);
        checkRecordShape(entry.kind, body, Carrier::Mzt, ValueProfile::Muzaiten);
        checkSemanticRecord(entry.kind, body);
        if (isTargetHeld) {
            recordReferences(Carrier::Mlb, entry.kind, body, [&](std::string_view target, ReferenceSlot slot) {
                if (slot == ReferenceSlot::Alias) return;
                const auto expectedKind = prefix(target);
                if (!carrierRequiresTarget(Carrier::Mlb, expectedKind)) return;
                if (!isTargetHeld(target))
                    fail(errorCode, "Archived section record references an unheld " + std::string(expectedKind)
                        + " (MLB-CLOSURE)");
            });
        }

        if (entry.kind == Occurrence || entry.kind == Former) {
            const auto occId = std::string(textMember(body, "id"));
            if (occId.empty() || !seenPlaceIds.insert(occId).second)
                fail(errorCode, "Contradictory archived occurrence");
            if (const auto *src = member(member(body, "source"), "source");
                src && !marked(src) && !std::holds_alternative<std::monostate>(src->data)) {
                const auto *n = get<std::uint64_t>(src);
                if (!n || *n >= sourceCount)
                    fail(errorCode, "Occurrence source index out of range");
            }
            ++placeCount;
            continue;
        }

        if (entry.kind == Version) {
            std::vector<std::uint64_t> observed;
            for (const auto &item : items(member(body, "observed"))) {
                const auto *n = get<std::uint64_t>(&item);
                if (!n) fail(errorCode, "Version occurrence index out of range");
                observed.push_back(*n);
            }
            versionObserved.push_back(std::move(observed));
        } else if (entry.kind == Revision) {
            ++revisionCount;
        } else if (entry.kind == Proposal) {
            ++proposalCount;
        }
        controls.push_back({entry.kind, std::move(body)});
    }

    if (retired) {
        validateControlCoordinates(controls, versionObserved, revisionCount, proposalCount,
            placeCount, sourceCount, false, checkStop, errorCode);
    }
} catch (const CodecError &error) {
    fail(errorCode, std::string("Invalid archived section row: ") + error.what());
} catch (const Failure &failure) {
    if (failure.error.code == CoreErrorCode::Cancelled || failure.error.code == errorCode) throw;
    fail(errorCode, failure.error.detail);
}

namespace {

class SectionHistoryLinks final : public HistoryLinks {
public:
    NodeId identify(std::string_view name, std::string_view) override
    {
        requireRule(!name.empty(), "ID-KIND");
        const auto it = byName.find(name);
        requireRule(it == byName.end(), "ID-DUP");
        const NodeId id = names.size();
        names.emplace_back(name);
        byName.emplace(names.back(), id);
        return id;
    }

    std::string_view identity(NodeId node) const override { return names[node]; }
    void connect(NodeId, NodeId) override {}
    void meaning(NodeId node, const Digest &digest) override
    {
        const auto [it, inserted] = meanings.try_emplace(node, digest);
        requireRule(inserted || it->second == digest, "HISTORY-IDENTITY");
    }

private:
    std::deque<std::string> names;
    std::map<std::string_view, NodeId> byName;
    std::map<NodeId, Digest> meanings;
};

} // namespace

void validateHistoricalSection(Carrier carrier, std::string_view playlist,
    const std::vector<HistoricalSectionRow> &rows, const std::function<void()> &checkStop,
    CoreErrorCode errorCode, const std::function<bool(std::string_view)> &isTargetHeld)
try {
    using enum RecordKind;
    if (carrier != Carrier::Mzt && carrier != Carrier::Mlb)
        fail(errorCode, "Historical section has an unsupported carrier");
    if (rows.empty())
        fail(errorCode, "Historical section is empty");

    const auto expectedHeaderKind = carrier == Carrier::Mzt ? Header : Section;
    if (rows.front().kind != expectedHeaderKind)
        fail(errorCode, "Historical section is missing its leading header");

    const auto header = decodeRecord(rows.front().body);
    checkRecordShape(expectedHeaderKind, header, carrier, ValueProfile::Muzaiten);
    checkSemanticRecord(expectedHeaderKind, header);
    if (textMember(header, "playlist") != playlist)
        fail(errorCode, "Historical section header disagrees with playlist owner");
    if (const auto *retired = get<bool>(member(header, "retired")); retired && *retired)
        fail(errorCode, "Historical section header cannot be retired");

    enum class HistoryMode { None, Orders, Full };
    HistoryMode mode = HistoryMode::None;
    if (const auto *historyField = member(header, "history"); concrete(historyField)) {
        const auto modeName = asText(*historyField);
        if (modeName == "orders") mode = HistoryMode::Orders;
        else if (modeName == "full") mode = HistoryMode::Full;
        else fail(errorCode, "Historical section has an unrecognized history mode");
    }

    std::size_t sourceCount = 0;
    if (const auto *sources = member(header, "sources"); concrete(sources)) {
        const auto *arr = get<Value::Array>(sources);
        if (!arr) fail(errorCode, "Invalid historical section sources table");
        sourceCount = arr->size();
    }

    std::size_t placeCount = 0;
    std::set<std::string> seenPlaceIds;
    std::string lastFormerId;
    RecordKind prevKind = Occurrence;
    std::vector<ValidatedControlRow> controls;
    std::vector<std::vector<std::uint64_t>> versionObserved;
    std::size_t revisionCount = 0, proposalCount = 0, traceCount = 0, baselineCount = 0;
    std::vector<std::pair<RecordKind, Value>> decodedRows;
    decodedRows.reserve(rows.size() - 1);

    for (std::size_t i = 1; i < rows.size(); ++i) {
        checkStop();
        const auto kind = rows[i].kind;
        if (kind < Occurrence || kind > Binding)
            fail(errorCode, "Historical section contains an invalid record kind");
        if (i > 1 && kind < prevKind)
            fail(errorCode, "Historical section records are out of wire order");
        prevKind = kind;

        auto body = decodeRecord(rows[i].body);
        checkRecordShape(kind, body, carrier, ValueProfile::Muzaiten);
        checkSemanticRecord(kind, body);
        if (isTargetHeld) {
            recordReferences(carrier, kind, body, [&](std::string_view target, ReferenceSlot slot) {
                if (slot == ReferenceSlot::Alias) return;
                const auto expectedKind = prefix(target);
                if (!carrierRequiresTarget(carrier, expectedKind)) return;
                if (!isTargetHeld(target))
                    fail(errorCode, "Section record references an unheld " + std::string(expectedKind)
                        + (carrier == Carrier::Mlb ? " (MLB-CLOSURE)" : " (ID-REF-UNRESOLVED)"));
            });
        }
        decodedRows.emplace_back(kind, decodeRecord(rows[i].body));

        if (kind == Occurrence || kind == Former) {
            if (kind == Former && mode == HistoryMode::None)
                fail(errorCode, "Historical section carries a former without declared history");
            const auto occId = std::string(textMember(body, "id"));
            if (occId.empty() || !seenPlaceIds.insert(occId).second)
                fail(errorCode, "Historical section has a missing or duplicate occurrence ID");
            if (kind == Former) {
                if (!lastFormerId.empty() && occId <= lastFormerId)
                    fail(errorCode, "Historical section formers are not strictly sorted");
                lastFormerId = occId;
            }
            if (const auto *src = member(member(body, "source"), "source");
                src && !marked(src) && !std::holds_alternative<std::monostate>(src->data)) {
                const auto *n = get<std::uint64_t>(src);
                if (!n || *n >= sourceCount)
                    fail(errorCode, "Historical occurrence source index out of range");
            }
            ++placeCount;
            continue;
        }

        if (mode == HistoryMode::None)
            fail(errorCode, "Historical section carries history controls without declared history");
        if (mode == HistoryMode::Orders && kind != Revision)
            fail(errorCode, "Orders-only historical section carries a full-history control");

        if (kind == Version) {
            std::vector<std::uint64_t> observed;
            for (const auto &entry : items(member(body, "observed"))) {
                const auto *n = get<std::uint64_t>(&entry);
                if (!n) fail(errorCode, "Historical version occurrence index is invalid");
                observed.push_back(*n);
            }
            versionObserved.push_back(std::move(observed));
        } else if (kind == Revision) {
            ++revisionCount;
        } else if (kind == Trace) {
            ++traceCount;
        } else if (kind == Baseline) {
            ++baselineCount;
        } else if (kind == Proposal) {
            ++proposalCount;
        }
        controls.push_back({kind, std::move(body)});
    }

    if (mode != HistoryMode::None && revisionCount == 0)
        fail(errorCode, "Historical section with declared history has no revisions");
    if (mode == HistoryMode::Full) {
        if (baselineCount != 1)
            fail(errorCode, "Full historical section must contain exactly one baseline");
        if (traceCount != placeCount)
            fail(errorCode, "Full historical section trace count disagrees with occurrences");
    }

    validateControlCoordinates(controls, versionObserved, revisionCount, proposalCount,
        placeCount, sourceCount, true, checkStop, errorCode);

    // Enforce the full native musicdata history semantics directly so
    // historical section contexts cannot diverge from DocumentReader.
    Value historyHeader = decodeRecord(rows.front().body);
    if (carrier == Carrier::Mzt) {
        if (const auto *hash = get<Bytes>(member(historyHeader, "revision"))) {
            requireRule(hash->size() == Digest{}.size(), "PRIV-CONTENT-HASH");
            eraseMember(historyHeader, "revision");
        }
    }
    SectionHistoryLinks links;
    std::pmr::monotonic_buffer_resource arena;
    const auto playlistNode = links.identify(playlist, "playlist");
    PlaylistHistory nativeHistory(historyHeader, playlistNode, links, &arena, std::nullopt);
    for (std::size_t idx = 0; idx < decodedRows.size(); ++idx) {
        checkStop();
        const auto &[kind, body] = decodedRows[idx];
        if (carrier == Carrier::Mlb) {
            auto namedBody = decodeRecord(rows[idx + 1].body);
            nativeHistory.addBytes(encodeNamed(kind, namedBody));
        }
        const auto id = textMember(body, "id");
        const NodeId node = id.empty()
            ? noNode
            : links.identify(id, kind == Former ? std::string_view("occurrence") : recordName(kind));
        if (kind == Occurrence || kind == Former)
            nativeHistory.addPlace(kind, body, node);
        else
            nativeHistory.addControl(kind, body, node);
    }
    nativeHistory.finish();
} catch (const CodecError &error) {
    fail(errorCode, std::string("Invalid historical section: ") + error.what());
} catch (const Failure &failure) {
    if (failure.error.code == CoreErrorCode::Cancelled || failure.error.code == errorCode) throw;
    fail(errorCode, failure.error.detail);
}

bool carrierRequiresTarget(Carrier carrier, std::string_view kind)
{
    if (carrier == Carrier::Mzt) return true;
    if (carrier == Carrier::Mhm) return historyRecordKind(kind);
    return !oneOf(kind, "listener|origin|run|edit");
}

bool isPortableConfigurationExt(const Value &body)
{
    const auto name = textMember(body, "kind");
    return items(member(body, "about")).empty() || name.starts_with("org.muzaiten.recovery-")
        || name == "org.muzaiten.delivery-obligation/1";
}

bool coreHoldsTarget(const Database &core, std::string_view target)
{
    const auto kind = prefix(target);
    if (kind == "track") {
        return Query(core, R"(SELECT 1 FROM identity i JOIN track t ON t.track_rid=i.rid
            WHERE i.public_id=?1 LIMIT 1)", target).next();
    }
    if (kind == "playlist") {
        return Query(core, R"(SELECT 1 FROM identity i JOIN playlist p ON p.playlist_rid=i.rid
            WHERE i.public_id=?1 LIMIT 1)", target).next();
    }
    return Query(core, R"(SELECT 1 FROM identity i JOIN record r USING(rid)
        WHERE i.public_id=?1 AND r.kind=?2 LIMIT 1)", target, kind).next();
}

void validatePortableProposal(Carrier carrier, std::string_view playlist, std::string_view expectedKind,
    const Value &header, bool retired, const std::vector<HistoricalSectionRow> &orderedRows,
    const std::function<void()> &checkStop, CoreErrorCode errorCode,
    const std::function<bool(std::string_view)> &isTargetHeld)
try {
    using enum RecordKind;
    if (carrier != Carrier::Mzt && carrier != Carrier::Mlb)
        fail(errorCode, "Portable order proposal has an unsupported carrier");
    checkRecordShape(Header, header, Carrier::Mzt, ValueProfile::Muzaiten);
    checkSemanticRecord(Header, header);
    if (textMember(header, "playlist") != playlist)
        fail(errorCode, "Portable order proposal header disagrees with playlist owner");
    if (!expectedKind.empty() && textMember(header, "kind") != expectedKind)
        fail(errorCode, "Portable order proposal header disagrees with playlist kind");
    if (const auto *hdrRetired = get<bool>(member(header, "retired")); hdrRetired && *hdrRetired)
        fail(errorCode, "Portable order proposal header cannot declare retired");

    RowId expectedSeq = 0;
    for (const auto &row : orderedRows) {
        checkStop();
        if (row.seq != expectedSeq++)
            fail(errorCode, "Portable order proposal rows are missing or out of sequence");
    }

    if (retired) {
        if (carrier == Carrier::Mzt)
            fail(errorCode, "MZT portable order proposal cannot be retired (REC-SCHEMA)");
        if (!orderedRows.empty())
            fail(errorCode, "Retired MLB portable order proposal cannot carry section rows (MLB-SECTION)");
        auto secHeader = portableBundleSection(decodeRecord(encodeRecord(header)), false);
        setMember(secHeader, "retired", Value{true});
        checkRecordShape(Section, secHeader, Carrier::Mlb, ValueProfile::Muzaiten);
        checkSemanticRecord(Section, secHeader);
        if (concrete(member(header, "history")))
            fail(errorCode, "Retired MLB portable order proposal cannot declare history (MLB-SECTION)");
        return;
    }

    std::vector<HistoricalSectionRow> sectionRows;
    sectionRows.reserve(orderedRows.size() + 1);
    if (carrier == Carrier::Mzt) {
        sectionRows.push_back({Header, -1, encodeRecord(header)});
    } else {
        auto secHeader = portableBundleSection(decodeRecord(encodeRecord(header)), false);
        sectionRows.push_back({Section, -1, encodeRecord(secHeader)});
    }
    for (const auto &row : orderedRows) sectionRows.push_back(row);
    validateHistoricalSection(carrier, playlist, sectionRows, checkStop, errorCode, isTargetHeld);
} catch (const CodecError &error) {
    fail(errorCode, std::string("Invalid portable order proposal: ") + error.what());
} catch (const Failure &failure) {
    if (failure.error.code == CoreErrorCode::Cancelled || failure.error.code == errorCode) throw;
    fail(errorCode, failure.error.detail);
}

bool normalizeStoredHeaderDraft(Value &header)
{
    if (const auto *draft = get<std::uint64_t>(member(header, "draft")); draft && (*draft == 4 || *draft == 5)) {
        setMember(header, "draft", number(6));
        return true;
    }
    return false;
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

bool rowlessRetiredOrderNeedsRepair(const Database &db, const Database &stage, std::string_view playlist,
    std::int64_t start, ByteView segment, const std::function<bool()> &cancelled)
{
    const auto checkStop = [&] {
        if (cancelled && cancelled()) fail(CoreErrorCode::Cancelled, "Portable order repair cancelled");
    };
    const auto row = identityRow(db, playlist);
    if (!row) return false;
    Query held(db, "SELECT header,retired,kind FROM playlist WHERE playlist_rid=?1", *row);
    if (!held.next() || held.integer(1) == 0 || !isRowlessPlaylist(db, *row)) return false;
    const auto heldKind = std::string(held.text(2));
    const auto previous = decodeRecord(held.bytes(0));
    const auto oldRevision = encodeRecord(*member(previous, "revision"));

    Query source(db, "SELECT revision,segment FROM ops_portable_order WHERE playlist_rid=?1", *row);
    if (!source.next() || !std::ranges::equal(source.bytes(0), oldRevision)) return false;
    if (!std::ranges::equal(source.bytes(1), segment)
        && !Query(stage, "SELECT 1 FROM segments WHERE digest=?1", source.bytes(1)).next())
        return false;

    const auto sections = loadStageSections(stage, playlist, start, checkStop);
    if (sections.empty() || !sections.back().retired || validPrefixLength(sections) != sections.size())
        return false;
    for (const auto &sec : sections) {
        if (textMember(sec.header, "kind") != heldKind) return false;
    }
    return retiredArchiveAddsMaterialState(db, stage, *row, previous, sections, sections.size() - 1,
        true, &previous, std::nullopt, checkStop);
}

bool repairRowlessRetiredOrder(const Database &db, const Database &stage, Value &header, std::int64_t start,
    ByteView segment, const std::function<bool()> &cancelled)
{
    const auto checkStop = [&] {
        if (cancelled && cancelled()) fail(CoreErrorCode::Cancelled, "Portable order repair cancelled");
    };
    const auto id = std::string(textMember(header, "playlist"));
    const auto kind = std::string(textMember(header, "kind"));
    const auto *retiredFlag = get<bool>(member(header, "retired"));
    if (!retiredFlag || !*retiredFlag) return false;
    eraseMember(header, "retired");
    checkRecordShape(RecordKind::Header, header, Carrier::Mzt, ValueProfile::Muzaiten);
    if (!rowlessRetiredOrderNeedsRepair(db, stage, id, start, segment, cancelled)) return false;

    const auto row = *identityRow(db, id);
    Query held(db, "SELECT kind,header FROM playlist WHERE playlist_rid=?1", row);
    if (!held.next() || held.text(0) != kind) return false;
    auto previous = decodeRecord(held.bytes(1));
    const auto sections = loadStageSections(stage, id, start, checkStop);
    installRetiredSectionArchive(db, stage, row, id, kind, previous, sections, sections.size() - 1,
        true, &previous, std::nullopt, false, checkStop);
    header = std::move(previous);
    return true;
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
    const auto bytes = encodeRecord(header);
    const auto row = holdIdentity(db, id);

    if (ownRestore) {
        if (carrier == Carrier::Mlb) {
            Query stagedSections(stage, "SELECT body FROM incoming WHERE kind=?1 AND owner=?2 ORDER BY position",
                RowId(Section), id);
            while (stagedSections.next()) {
                checkStop();
                const auto secHeader = decodeRecord(stagedSections.bytes(0));
                if (textMember(secHeader, "kind") != kind)
                    fail(CoreErrorCode::WrongOwner, "Portable order has another document kind");
            }
        }
        write(db, R"(INSERT INTO playlist VALUES(?1,?2,?3,?4,?5,?6)
            ON CONFLICT(playlist_rid) DO UPDATE SET retired=excluded.retired,current_revision=excluded.current_revision,
                updated_at=excluded.updated_at,header=excluded.header)", row, kind, RowId(retired), revisionName, time, ByteView(bytes));
        if (!retired) {
            materializeActiveSectionRows(db, stage, row, id, header, start, nullptr, nullptr, 0, std::nullopt, checkStop);
            validatePlaylistCoordinates(db, row, header, checkStop);
        }
        savePortableQueueMetadata(db, row, id, kind, header, retired, time, restoreQueue);
        write(db, R"(INSERT INTO ops_portable_order VALUES(?1,?2,?3)
            ON CONFLICT(playlist_rid) DO UPDATE SET revision=excluded.revision,segment=excluded.segment)",
            row, ByteView(revision), segment);
        return {.current = true};
    }

    Query held(db, "SELECT kind,header,retired FROM playlist WHERE playlist_rid=?1", row);
    const bool exists = held.next();
    if (exists) {
        if (held.text(0) != kind) fail(CoreErrorCode::WrongOwner, "Portable order has another document kind");
        if (kind == "queue" && Query(db, R"(SELECT 1 FROM ops_queue_doc WHERE playlist_rid=?1 AND role<>'saved')", row).next())
            fail(CoreErrorCode::WrongOwner, "Portable order refers to a runtime queue");
    }

    if (carrier != Carrier::Mlb) {
        if (!exists) {
            if (retired) {
                write(db, "INSERT INTO playlist VALUES(?1,?2,1,?3,?4,?5)", row, kind, revisionName, time, ByteView(bytes));
                savePortableQueueMetadata(db, row, id, kind, header, true, time, restoreQueue);
                write(db, "INSERT INTO ops_portable_order VALUES(?1,?2,?3)", row, ByteView(revision), segment);
            } else {
                installActiveSection(db, stage, row, id, kind, header, start, segment, nullptr, nullptr, 0, std::nullopt, restoreQueue, checkStop);
            }
            return {.current = true};
        }
        auto previous = decodeRecord(held.bytes(1));
        const auto *old = member(previous, "revision");
        const auto oldRevision = encodeRecord(*old);
        const auto *base = member(header, "base_revision");
        const bool precondition = !concrete(base) || sameValue(base, old);
        if (retired == (held.integer(2) != 0) && precondition && oldRevision == revision
            && (retired || sameOrder(db, stage, row, start, checkStop))
            && (retired || historyDepth(previous) != 1 || historyDepth(header) != 2
                || retainsOrderHistory(db, stage, row, start, previous, checkStop))) {
            if (!refinePortableOrder(db, stage, row, start, previous, header, checkStop))
                return {};
            return {.current = true};
        }
        recordPortableProposal(db, stage, row, carrier, ByteView(bytes), retired, start, segment, digest, checkStop);
        return {.proposal = true};
    }

    // Carrier::Mlb ordinary admission evaluates the full section chain for this playlist.
    const auto sections = loadStageSections(stage, id, start, checkStop);
    if (sections.empty() || sections.back().position != start)
        fail(CoreErrorCode::Storage, "Portable section is missing from staging");
    const auto batchKind = exists ? std::string(held.text(0)) : std::string(textMember(sections.front().header, "kind"));
    for (const auto &sec : sections) {
        if (textMember(sec.header, "kind") != batchKind)
            fail(CoreErrorCode::WrongOwner, "Portable order has another document kind");
    }
    const auto validLen = validPrefixLength(sections);
    const bool chainValid = validLen == sections.size();

    if (!exists) {
        if (chainValid) {
            if (retired) {
                installRetiredSectionArchive(db, stage, row, id, batchKind, header, sections, sections.size() - 1,
                    false, nullptr, std::nullopt, restoreQueue, checkStop);
            } else {
                installActiveSection(db, stage, row, id, batchKind, header, start, segment, nullptr, &sections,
                    sections.size() - 1, std::nullopt, restoreQueue, checkStop);
            }
            return {.current = true};
        }
        // Admit the longest consecutive base_revision-consistent prefix and
        // record the stale tip as an inspectable proposal.
        const auto &prefixTip = sections[validLen - 1];
        auto prefixHeader = decodeRecord(encodeRecord(prefixTip.header));
        const auto prefixKind = std::string(textMember(prefixHeader, "kind"));
        if (prefixTip.retired) {
            installRetiredSectionArchive(db, stage, row, id, prefixKind, prefixHeader, sections, validLen - 1,
                false, nullptr, std::nullopt, restoreQueue, checkStop);
        } else {
            installActiveSection(db, stage, row, id, prefixKind, prefixHeader, prefixTip.position,
                ByteView(prefixTip.segmentDigest), nullptr, &sections, validLen - 1, std::nullopt, restoreQueue, checkStop);
        }
        recordPortableProposal(db, stage, row, carrier, ByteView(bytes), retired, start, segment, digest, checkStop);
        return {.current = true, .proposal = true};
    }

    auto previous = decodeRecord(held.bytes(1));
    const auto *old = member(previous, "revision");
    const auto oldRevision = encodeRecord(*old);
    const bool heldRetired = held.integer(2) != 0;

    std::optional<RowId> heldSegment;
    bool exactSameSegment = false;
    {
        Query source(db, "SELECT revision,segment FROM ops_portable_order WHERE playlist_rid=?1", row);
        if (source.next()) {
            if (std::ranges::equal(source.bytes(1), segment)) exactSameSegment = true;
            if (std::ranges::equal(source.bytes(0), oldRevision)) {
                Query ancestor(stage, "SELECT segment FROM segments WHERE digest=?1", source.bytes(1));
                if (ancestor.next()) heldSegment = ancestor.integer(0);
            }
        }
    }

    if (exactSameSegment) {
        if (heldRetired && retired && chainValid && isRowlessPlaylist(db, row)
            && retiredArchiveAddsMaterialState(db, stage, row, previous, sections, sections.size() - 1,
                true, &previous, std::nullopt, checkStop)) {
            installRetiredSectionArchive(db, stage, row, id, kind, previous, sections, sections.size() - 1,
                true, &previous, std::nullopt, restoreQueue, checkStop);
            header = std::move(previous);
            return {.current = true};
        }
        return {};
    }

    if (heldSegment) {
        std::size_t firstAfter = sections.size();
        for (std::size_t i = 0; i < sections.size(); ++i) {
            if (sections[i].segment > *heldSegment) {
                firstAfter = i;
                break;
            }
        }
        if (firstAfter == sections.size()) return {};

        Value expected = decodeRecord(encodeRecord(*old));
        bool tailPreconditionOk = true;
        for (std::size_t i = firstAfter; i < sections.size(); ++i) {
            const auto *base = member(sections[i].header, "base_revision");
            if (concrete(base) && !sameValue(base, &expected)) {
                tailPreconditionOk = false;
                break;
            }
            const auto *rev = member(sections[i].header, "revision");
            if (!rev) {
                tailPreconditionOk = false;
                break;
            }
            expected = decodeRecord(encodeRecord(*rev));
        }
        if (!tailPreconditionOk) {
            recordPortableProposal(db, stage, row, carrier, ByteView(bytes), retired, start, segment, digest, checkStop);
            return {.proposal = true};
        }

        if (retired) {
            installRetiredSectionArchive(db, stage, row, id, kind, header, sections, sections.size() - 1,
                true, &previous, heldSegment, restoreQueue, checkStop);
        } else {
            installActiveSection(db, stage, row, id, kind, header, start, segment, &previous, &sections,
                sections.size() - 1, heldSegment, restoreQueue, checkStop);
        }
        return {.current = true};
    }

    // The held playlist did not originate from any segment in this MLB chain.
    // Multi-segment chains with an unlinked history or broken internal base_revision
    // must never borrow ancestor rows into the held playlist.
    const auto *base = member(header, "base_revision");
    const bool precondition = !concrete(base) || sameValue(base, old);
    if (chainValid && (sections.size() == 1 || !retired) && retired == heldRetired
        && precondition && oldRevision == revision
        && (retired || sameOrder(db, stage, row, start, checkStop))
        && (retired || historyDepth(previous) != 1 || historyDepth(header) != 2
            || retainsOrderHistory(db, stage, row, start, previous, checkStop))) {
        if (!refinePortableOrder(db, stage, row, start, previous, header, checkStop))
            return {};
        return {.current = true};
    }

    recordPortableProposal(db, stage, row, carrier, ByteView(bytes), retired, start, segment, digest, checkStop);
    return {.proposal = true};
}

ActiveSectionPartition partitionActiveSectionRows(const Database &db, std::int64_t playlistRow,
    const Value &header, const std::function<void()> &checkStop)
{
    using enum RecordKind;
    const RowId row = static_cast<RowId>(playlistRow);
    struct LoadedOcc {
        bool current = false;
        RowId place = 0;
        std::string id;
        Bytes body;
    };
    std::vector<LoadedOcc> occs;
    bool hasFormers = false;
    {
        Query places(db, R"(SELECT o.current,o.place,i.public_id,o.body
            FROM occurrence o JOIN identity i ON i.rid=o.occurrence_rid
            WHERE o.playlist_rid=?1 ORDER BY o.current DESC,o.place,i.public_id)", row);
        while (places.next()) {
            checkStop();
            const bool cur = places.integer(0) != 0;
            if (!cur) hasFormers = true;
            const auto occId = std::string(places.text(2));
            const auto raw = places.bytes(3);
            Value body;
            try {
                body = decodeRecord(raw);
            } catch (const CodecError &error) {
                fail(CoreErrorCode::RecoveryRequired,
                    std::string("Invalid playlist occurrence body: ") + error.what());
            }
            if (occId.empty() || textMember(body, "id") != occId)
                fail(CoreErrorCode::RecoveryRequired, "Playlist occurrence body disagrees with its identity");
            occs.push_back({cur, places.null(1) ? RowId(0) : places.integer(1),
                occId, {raw.begin(), raw.end()}});
        }
    }

    std::vector<ActiveSectionRow> controls;
    {
        Query revisions(db, "SELECT seq,kind,coalesce(record_id,''),body FROM playlist_history WHERE playlist_rid=?1 ORDER BY seq", row);
        while (revisions.next()) {
            checkStop();
            const auto kind = recordKind(revisions.text(1));
            if (kind < Version || kind > Binding)
                fail(CoreErrorCode::Rejected, "Unrecognized checkpoint playlist control");
            const auto raw = revisions.bytes(3);
            controls.push_back({kind, revisions.integer(0), std::string(revisions.text(2)), {raw.begin(), raw.end()}});
        }
    }

    ActiveSectionPartition result;
    if (!hasFormers) {
        result.wirePlaces.reserve(occs.size());
        for (auto &occ : occs)
            result.wirePlaces.push_back({Occurrence, occ.place, std::move(occ.id), std::move(occ.body)});
        result.wireControls = std::move(controls);
        return result;
    }

    const bool hasHistory = get<std::string>(member(header, "history")) != nullptr;
    if (!hasHistory) {
        for (auto &occ : occs) {
            if (occ.current)
                result.wirePlaces.push_back({Occurrence, occ.place, std::move(occ.id), std::move(occ.body)});
            else
                result.archivedFormers.push_back({Former, -1, std::move(occ.id), std::move(occ.body)});
        }
        return result;
    }

    std::vector<bool> referenced(occs.size(), false);
    const auto mark = [&](std::uint64_t idx) {
        if (idx < referenced.size()) referenced[idx] = true;
    };
    const auto markField = [&](const Value &record, std::string_view field) {
        if (const auto *entry = member(record, field)) mark(uintValue(*entry));
    };
    const auto markArray = [&](const Value &record, std::string_view field) {
        for (const auto &entry : items(member(record, field))) {
            if (!get<Value::Array>(&entry)) mark(uintValue(entry));
        }
    };
    for (const auto &ctrl : controls) {
        checkStop();
        const auto body = decodeRecord(ctrl.body);
        switch (ctrl.kind) {
        case Version: markArray(body, "observed"); break;
        case Revision:
            markArray(body, "order");
            markField(body, "occurrence");
            markField(body, "below");
            break;
        case Trace: markField(body, "occurrence"); break;
        case Baseline: markArray(body, "order"); break;
        case Proposal:
            for (const auto &change : items(member(body, "changes"))) {
                markField(change, "occurrence");
                markField(change, "below");
            }
            break;
        default: break;
        }
    }

    std::vector<std::size_t> sqlToWire(occs.size(), std::size_t(-1));
    for (std::size_t i = 0; i < occs.size(); ++i) {
        if (occs[i].current || referenced[i]) {
            sqlToWire[i] = result.wirePlaces.size();
            result.wirePlaces.push_back({occs[i].current ? Occurrence : Former,
                occs[i].current ? occs[i].place : RowId(0), std::move(occs[i].id), std::move(occs[i].body)});
        } else {
            result.archivedFormers.push_back({Former, -1, std::move(occs[i].id), std::move(occs[i].body)});
        }
    }

    if (result.archivedFormers.empty()) {
        result.wireControls = std::move(controls);
        return result;
    }

    RowId seq = 0;
    std::vector<std::pair<std::uint64_t, ActiveSectionRow>> remappedTraces;
    const auto flushTraces = [&] {
        if (remappedTraces.empty()) return;
        std::ranges::sort(remappedTraces, {}, &std::pair<std::uint64_t, ActiveSectionRow>::first);
        for (auto &[occIdx, entry] : remappedTraces) {
            (void)occIdx;
            entry.seq = seq++;
            result.wireControls.push_back(std::move(entry));
        }
        remappedTraces.clear();
    };
    for (auto &ctrl : controls) {
        checkStop();
        auto body = decodeRecord(ctrl.body);
        remapPlaylistHistoryPlaces(ctrl.kind, body, sqlToWire);
        auto encoded = encodeRecord(body);
        if (ctrl.kind == Trace) {
            const auto *occIdx = get<std::uint64_t>(member(body, "occurrence"));
            if (!occIdx) fail(CoreErrorCode::Storage, "Invalid remapped active trace occurrence index");
            remappedTraces.emplace_back(*occIdx, ActiveSectionRow{Trace, 0, {}, std::move(encoded)});
        } else {
            flushTraces();
            result.wireControls.push_back({ctrl.kind, seq++, std::move(ctrl.id), std::move(encoded)});
        }
    }
    flushTraces();
    return result;
}

void mergeRetiredHistoricalContext(const Database &db, std::int64_t playlistRow, std::string_view playlistId,
    Value &heldHeader, const Value *ancestorSources,
    const std::vector<RetiredSourceRow> &ancestorPlaces, const std::vector<RetiredSourceRow> &ancestorControls,
    bool mergeControls, const std::function<void()> &checkStop)
{
    using enum RecordKind;
    const RowId row = static_cast<RowId>(playlistRow);

    Order preMergePlaces;
    std::set<std::string> writtenIds;
    {
        Query existing(db, R"(SELECT i.public_id FROM occurrence o JOIN identity i ON i.rid=o.occurrence_rid
            WHERE o.playlist_rid=?1 ORDER BY o.current DESC,o.place,i.public_id)", row);
        while (existing.next()) {
            checkStop();
            preMergePlaces.emplace_back(existing.text(0));
            writtenIds.insert(preMergePlaces.back());
        }
    }

    Value::Array mergedSources;
    if (const auto *heldSources = member(heldHeader, "sources"); concrete(heldSources)) {
        if (const auto *arr = get<Value::Array>(heldSources)) {
            mergedSources.reserve(arr->size());
            for (const auto &entry : *arr) mergedSources.push_back(decodeRecord(encodeRecord(entry)));
        }
    }
    const std::size_t initialSourceCount = mergedSources.size();
    std::vector<std::size_t> ancSrcMap;
    if (mergeControls && ancestorSources && concrete(ancestorSources))
        ancSrcMap = mergeSourceTable(mergedSources, ancestorSources);

    bool addedOccurrences = false;
    for (const auto &occ : ancestorPlaces) {
        checkStop();
        if (writtenIds.contains(occ.id)) continue;
        const auto occRid = holdIdentity(db, occ.id);
        Query owner(db, "SELECT playlist_rid FROM occurrence WHERE occurrence_rid=?1", occRid);
        if (owner.next() && owner.integer(0) != row)
            fail(CoreErrorCode::WrongOwner, "Occurrence already belongs to another playlist");
        auto body = decodeRecord(occ.body);
        if (mergeControls) {
            remapOccurrenceSource(body, ancSrcMap);
        } else {
            remapSingleOccurrenceSource(body, ancestorSources, mergedSources);
        }
        saveOccurrence(db, row, occRid, body);
        write(db, "INSERT OR IGNORE INTO ops_portable_occurrence_owner VALUES(?1,?2)", occ.id, playlistId);
        writtenIds.insert(occ.id);
        addedOccurrences = true;
    }

    std::map<std::string, std::size_t> finalIndex;
    {
        Query ordered(db, R"(SELECT i.public_id FROM occurrence o JOIN identity i ON i.rid=o.occurrence_rid
            WHERE o.playlist_rid=?1 ORDER BY o.current DESC,o.place,i.public_id)", row);
        std::size_t idx = 0;
        while (ordered.next()) {
            checkStop();
            finalIndex.emplace(std::string(ordered.text(0)), idx++);
        }
    }

    struct HeldControl {
        RecordKind kind;
        std::optional<std::string> recordId;
        Bytes body;
    };
    std::vector<HeldControl> heldControls;
    bool heldAllRevisions = true;
    {
        Query rows(db, "SELECT kind,record_id,body FROM playlist_history WHERE playlist_rid=?1 ORDER BY seq", row);
        while (rows.next()) {
            checkStop();
            const auto kind = recordKind(rows.text(0));
            if (kind != Revision) heldAllRevisions = false;
            const auto raw = rows.bytes(2);
            heldControls.push_back({
                kind,
                rows.null(1) ? std::nullopt : std::optional<std::string>(rows.text(1)),
                {raw.begin(), raw.end()},
            });
        }
    }

    if (mergeControls && !ancestorControls.empty() && (heldControls.empty() || heldAllRevisions)) {
        std::vector<std::size_t> ancPositions;
        ancPositions.reserve(ancestorPlaces.size());
        for (const auto &entry : ancestorPlaces) {
            const auto found = finalIndex.find(entry.id);
            if (found == finalIndex.end())
                fail(CoreErrorCode::Storage, "Merged historical occurrence is missing");
            ancPositions.push_back(found->second);
        }

        std::vector<std::pair<std::optional<std::string>, Bytes>> versions, revisions, baselines, proposals, bindings;
        std::vector<std::pair<std::uint64_t, Bytes>> traces;
        std::set<std::string> ancRevIds;

        for (const auto &entry : ancestorControls) {
            checkStop();
            auto body = decodeRecord(entry.body);
            remapPlaylistHistoryPlaces(entry.kind, body, ancPositions);
            remapPlaylistHistorySources(entry.kind, body, ancSrcMap);
            if (!entry.id.empty()) holdIdentity(db, entry.id);
            auto recId = entry.id.empty() ? std::nullopt : std::optional<std::string>(entry.id);
            auto encoded = encodeRecord(body);
            switch (entry.kind) {
            case Version: versions.emplace_back(std::move(recId), std::move(encoded)); break;
            case Revision:
                if (recId) ancRevIds.insert(*recId);
                revisions.emplace_back(std::move(recId), std::move(encoded));
                break;
            case Trace: {
                const auto *occIdx = get<std::uint64_t>(member(body, "occurrence"));
                if (!occIdx) fail(CoreErrorCode::Storage, "Invalid merged trace occurrence index");
                traces.emplace_back(*occIdx, std::move(encoded));
                break;
            }
            case Baseline: baselines.emplace_back(std::move(recId), std::move(encoded)); break;
            case Proposal: proposals.emplace_back(std::move(recId), std::move(encoded)); break;
            case Binding: bindings.emplace_back(std::move(recId), std::move(encoded)); break;
            default: break;
            }
        }

        if (!heldControls.empty()) {
            std::vector<std::size_t> preToFinal;
            preToFinal.reserve(preMergePlaces.size());
            for (const auto &occId : preMergePlaces) preToFinal.push_back(finalIndex.at(occId));

            Order prevOrder;
            std::vector<std::size_t> localRevMap;
            localRevMap.reserve(heldControls.size());
            for (const auto &entry : heldControls) {
                checkStop();
                auto body = decodeRecord(entry.body);
                auto currentOrder = decodeOrder(body, prevOrder, preMergePlaces);
                prevOrder = currentOrder;
                if (entry.recordId && ancRevIds.contains(*entry.recordId)) {
                    std::size_t existingIdx = 0;
                    for (std::size_t i = 0; i < revisions.size(); ++i) {
                        if (revisions[i].first == entry.recordId) {
                            existingIdx = i;
                            break;
                        }
                    }
                    localRevMap.push_back(existingIdx);
                    continue;
                }
                Value::Array literalOrder;
                literalOrder.reserve(currentOrder.size());
                for (const auto &occId : currentOrder) literalOrder.push_back(number(finalIndex.at(occId)));
                setMember(body, "order", Value{std::move(literalOrder)});
                for (const auto field : {"occurrence", "below"}) {
                    if (auto *place = editMember(body, field)) {
                        const auto idx = uintValue(*place);
                        if (idx >= preToFinal.size())
                            fail(CoreErrorCode::Rejected, "Playlist history place index out of range");
                        *place = number(preToFinal[idx]);
                    }
                }
                if (auto *restored = editMember(body, "restored")) {
                    const auto oldIdx = uintValue(*restored);
                    if (oldIdx >= localRevMap.size())
                        fail(CoreErrorCode::Rejected, "Revision undo target out of range");
                    *restored = number(localRevMap[oldIdx]);
                }
                localRevMap.push_back(revisions.size());
                revisions.emplace_back(entry.recordId, encodeRecord(body));
            }
        }

        std::ranges::sort(traces, {}, &std::pair<std::uint64_t, Bytes>::first);
        write(db, "DELETE FROM playlist_history WHERE playlist_rid=?1", row);
        RowId seq = 0;
        const auto writeBucket = [&](RecordKind kind, const std::vector<std::pair<std::optional<std::string>, Bytes>> &bucket) {
            for (const auto &[recId, raw] : bucket) {
                write(db, "INSERT INTO playlist_history VALUES(?1,?2,?3,?4,?5)", row, seq++, recordName(kind),
                    recId ? std::optional<std::string_view>(*recId) : std::nullopt, ByteView(raw));
            }
        };
        writeBucket(Version, versions);
        writeBucket(Revision, revisions);
        for (const auto &[occIdx, raw] : traces) {
            (void)occIdx;
            write(db, "INSERT INTO playlist_history VALUES(?1,?2,'trace',NULL,?3)", row, seq++, ByteView(raw));
        }
        writeBucket(Baseline, baselines);
        writeBucket(Proposal, proposals);
        writeBucket(Binding, bindings);
    } else if (addedOccurrences && !heldControls.empty()) {
        std::vector<std::size_t> positions;
        positions.reserve(preMergePlaces.size());
        bool identityPlaces = true;
        for (const auto &occId : preMergePlaces) {
            const auto mapped = finalIndex.at(occId);
            if (mapped != positions.size()) identityPlaces = false;
            positions.push_back(mapped);
        }
        if (!identityPlaces) {
            write(db, "DELETE FROM playlist_history WHERE playlist_rid=?1", row);
            RowId seq = 0;
            std::vector<std::pair<std::uint64_t, Bytes>> remappedTraces;
            const auto flushTraces = [&] {
                if (remappedTraces.empty()) return;
                std::ranges::sort(remappedTraces, {}, &std::pair<std::uint64_t, Bytes>::first);
                for (const auto &[occIdx, raw] : remappedTraces) {
                    (void)occIdx;
                    write(db, "INSERT INTO playlist_history VALUES(?1,?2,'trace',NULL,?3)", row, seq++, ByteView(raw));
                }
                remappedTraces.clear();
            };
            for (const auto &entry : heldControls) {
                checkStop();
                auto body = decodeRecord(entry.body);
                remapPlaylistHistoryPlaces(entry.kind, body, positions);
                auto encoded = encodeRecord(body);
                if (entry.kind == Trace) {
                    const auto *occIdx = get<std::uint64_t>(member(body, "occurrence"));
                    if (!occIdx) fail(CoreErrorCode::Storage, "Invalid remapped trace occurrence index");
                    remappedTraces.emplace_back(*occIdx, std::move(encoded));
                } else {
                    flushTraces();
                    write(db, "INSERT INTO playlist_history VALUES(?1,?2,?3,?4,?5)", row, seq++, recordName(entry.kind),
                        entry.recordId ? std::optional<std::string_view>(*entry.recordId) : std::nullopt,
                        ByteView(encoded));
                }
            }
            flushTraces();
        }
    }

    if (!mergedSources.empty() && mergedSources.size() != initialSourceCount) {
        setMember(heldHeader, "draft", number(6));
        setMember(heldHeader, "sources", Value{std::move(mergedSources)});
        checkRecordShape(Header, heldHeader, Carrier::Mzt, ValueProfile::Muzaiten);
        write(db, "UPDATE playlist SET header=?2 WHERE playlist_rid=?1", row, encodeRecord(heldHeader));
    }
}

namespace {

struct LegacyResolvedControls {
    struct ResolvedRevision {
        std::vector<std::string> order;
        std::string occurrence;
        std::string below;
        bool operator==(const ResolvedRevision &) const = default;
    };
    bool valid = true;
    std::map<std::string, std::vector<std::string>> versionObserved;
    std::map<std::string, ResolvedRevision> revisionTargets;
    std::map<std::string, std::string> episodeOccurrence;
    std::vector<std::vector<std::string>> baselines;
    std::map<std::string, std::vector<std::pair<std::string, std::string>>> proposalChanges;
    std::set<std::string> referencedOccurrences;
};

LegacyResolvedControls resolveLegacyControlTargets(const std::vector<RetiredSourceRow> &controls,
    const std::vector<std::string> &places)
{
    using enum RecordKind;
    LegacyResolvedControls out;
    const auto resolveIndex = [&](const Value *entry, std::string &target) -> bool {
        const auto *idx = get<std::uint64_t>(entry);
        if (!idx || *idx >= places.size()) {
            out.valid = false;
            return false;
        }
        target = places[*idx];
        out.referencedOccurrences.insert(target);
        return true;
    };
    std::vector<std::string> previousOrder;
    for (const auto &ctrl : controls) {
        const auto body = decodeRecord(ctrl.body);
        switch (ctrl.kind) {
        case Version: {
            std::vector<std::string> observed;
            for (const auto &entry : items(member(body, "observed"))) {
                std::string occ;
                if (!resolveIndex(&entry, occ)) return out;
                observed.push_back(std::move(occ));
            }
            if (!ctrl.id.empty()) out.versionObserved.emplace(ctrl.id, std::move(observed));
            break;
        }
        case Revision: {
            LegacyResolvedControls::ResolvedRevision rev;
            for (const auto &segment : items(member(body, "order"))) {
                if (const auto *run = get<Value::Array>(&segment)) {
                    if (run->size() != 2) { out.valid = false; return out; }
                    const auto *start = get<std::uint64_t>(&(*run)[0]);
                    const auto *length = get<std::uint64_t>(&(*run)[1]);
                    if (!start || !length || *length == 0
                        || *start > previousOrder.size() || *length > previousOrder.size() - *start) {
                        out.valid = false;
                        return out;
                    }
                    using Diff = std::vector<std::string>::difference_type;
                    rev.order.insert(rev.order.end(),
                        previousOrder.begin() + static_cast<Diff>(*start),
                        previousOrder.begin() + static_cast<Diff>(*start + *length));
                } else {
                    std::string occ;
                    if (!resolveIndex(&segment, occ)) return out;
                    rev.order.push_back(std::move(occ));
                }
            }
            if (const auto *occ = member(body, "occurrence")) {
                if (!resolveIndex(occ, rev.occurrence)) return out;
            }
            if (const auto *below = member(body, "below")) {
                if (!resolveIndex(below, rev.below)) return out;
            }
            previousOrder = rev.order;
            if (!ctrl.id.empty()) out.revisionTargets.emplace(ctrl.id, std::move(rev));
            break;
        }
        case Trace: {
            std::string occ;
            if (!resolveIndex(member(body, "occurrence"), occ)) return out;
            for (const auto &episode : items(member(body, "episodes"))) {
                if (const auto epId = textMember(episode, "id"); !epId.empty())
                    out.episodeOccurrence.emplace(std::string(epId), occ);
            }
            break;
        }
        case Baseline: {
            std::vector<std::string> order;
            for (const auto &entry : items(member(body, "order"))) {
                std::string occ;
                if (!resolveIndex(&entry, occ)) return out;
                order.push_back(std::move(occ));
            }
            out.baselines.push_back(std::move(order));
            break;
        }
        case Proposal: {
            std::vector<std::pair<std::string, std::string>> changes;
            for (const auto &change : items(member(body, "changes"))) {
                std::string occ, below;
                if (!resolveIndex(member(change, "occurrence"), occ)) return out;
                if (const auto *belowVal = member(change, "below")) {
                    if (!resolveIndex(belowVal, below)) return out;
                }
                changes.emplace_back(std::move(occ), std::move(below));
            }
            if (!ctrl.id.empty()) out.proposalChanges.emplace(ctrl.id, std::move(changes));
            break;
        }
        default: break;
        }
    }
    return out;
}

} // namespace

bool reconstructLegacyRetiredArchive(std::string_view playlistId, Value &header,
    std::vector<HistoricalSectionRow> &rows, const std::vector<LegacyActiveAncestor> &activeAncestors,
    const std::set<std::string> &allReferencedTargets, const std::set<std::string> &proposalCoveredTargets,
    const std::function<void()> &checkStop, CoreErrorCode errorCode,
    const std::function<bool(std::string_view)> &isTargetHeld)
try {
    (void)playlistId;
    using enum RecordKind;
    struct HeldOcc {
        std::string id;
        bool current = false;
        std::optional<RowId> place;
        Bytes raw;
    };
    struct HeldControl {
        RecordKind kind = Version;
        RowId seq = 0;
        std::string id;
        Bytes body;
    };

    std::vector<HeldOcc> heldOccs;
    std::vector<HeldControl> heldControls;
    std::set<std::string> initialOccIds;
    std::set<RowId> initialCtrlSeqs;
    for (const auto &entry : rows) {
        checkStop();
        const auto body = decodeRecord(entry.body);
        checkRecordShape(entry.kind, body, Carrier::Mzt, ValueProfile::Muzaiten);
        checkSemanticRecord(entry.kind, body);
        if (entry.kind == Occurrence || entry.kind == Former) {
            if ((entry.kind == Former && entry.seq != -1) || (entry.kind == Occurrence && entry.seq < 0))
                fail(errorCode, "Invalid archived occurrence position");
            const auto occId = std::string(textMember(body, "id"));
            if (occId.empty() || !initialOccIds.insert(occId).second)
                fail(errorCode, "Contradictory archived occurrence");
            heldOccs.push_back({
                occId,
                entry.kind == Occurrence,
                entry.kind == Occurrence ? std::optional<RowId>(entry.seq) : std::nullopt,
                entry.body,
            });
        } else if (entry.kind >= Version && entry.kind <= Binding && entry.seq >= 0) {
            if (!initialCtrlSeqs.insert(entry.seq).second)
                fail(errorCode, "Contradictory archived order history");
            heldControls.push_back({entry.kind, entry.seq, std::string(textMember(body, "id")), entry.body});
        } else {
            fail(errorCode, "Invalid archived section row position");
        }
    }

    const auto sortHeldOccs = [&] {
        std::ranges::sort(heldOccs, [](const HeldOcc &a, const HeldOcc &b) {
            if (a.current != b.current) return a.current > b.current;
            if (a.current) {
                const RowId pa = a.place.value_or(-1);
                const RowId pb = b.place.value_or(-1);
                if (pa != pb) return pa < pb;
            }
            return a.id < b.id;
        });
    };
    const auto sortHeldControls = [&] {
        std::ranges::sort(heldControls, [](const HeldControl &a, const HeldControl &b) {
            return a.seq < b.seq;
        });
    };
    const auto buildUnitRows = [&] {
        sortHeldOccs();
        sortHeldControls();
        std::vector<HistoricalSectionRow> out;
        out.reserve(heldOccs.size() + heldControls.size());
        for (const auto &occ : heldOccs) {
            out.push_back({occ.current ? Occurrence : Former,
                occ.current ? occ.place.value_or(0) : RowId(-1), occ.raw});
        }
        for (const auto &ctrl : heldControls)
            out.push_back({ctrl.kind, ctrl.seq, ctrl.body});
        return out;
    };
    const auto toControlSourceRows = [&] {
        std::vector<RetiredSourceRow> out;
        out.reserve(heldControls.size());
        for (const auto &ctrl : heldControls)
            out.push_back({ctrl.kind, ctrl.id, ctrl.body});
        return out;
    };
    const auto collectHeldTargets = [&] {
        std::set<std::string> targets = proposalCoveredTargets;
        for (const auto &occ : heldOccs) targets.insert(occ.id);
        for (const auto &ctrl : heldControls) {
            if (!ctrl.id.empty()) targets.insert(ctrl.id);
            if (ctrl.kind == Trace) {
                const auto body = decodeRecord(ctrl.body);
                for (const auto &episode : items(member(body, "episodes"))) {
                    if (const auto epId = textMember(episode, "id"); !epId.empty())
                        targets.emplace(epId);
                }
            }
        }
        return targets;
    };
    const auto hasNumericSource = [](const Value &occBody) -> std::optional<std::uint64_t> {
        const auto *src = member(member(occBody, "source"), "source");
        if (!src || marked(src) || std::holds_alternative<std::monostate>(src->data)) return std::nullopt;
        if (const auto *n = get<std::uint64_t>(src)) return *n;
        return std::nullopt;
    };

    sortHeldOccs();
    sortHeldControls();
    auto heldTargets = collectHeldTargets();
    bool headerChanged = false;
    bool handledPrimaryAncestor = false;

    for (const auto &anc : activeAncestors) {
        checkStop();
        std::set<std::string> ancPlaceIds, ancControlIds;
        for (const auto &entry : anc.occurrences) ancPlaceIds.insert(entry.id);
        for (const auto &entry : anc.formers) ancPlaceIds.insert(entry.id);
        for (const auto &entry : anc.controls) {
            if (!entry.id.empty()) ancControlIds.insert(entry.id);
            if (entry.kind == Trace) {
                const auto body = decodeRecord(entry.body);
                for (const auto &episode : items(member(body, "episodes"))) {
                    if (const auto epId = textMember(episode, "id"); !epId.empty())
                        ancControlIds.emplace(epId);
                }
            }
        }

        std::set<std::string> missingPlaceIds, missingControlIds;
        for (const auto &pid : ancPlaceIds) {
            if (allReferencedTargets.contains(pid) && !heldTargets.contains(pid))
                missingPlaceIds.insert(pid);
        }
        for (const auto &cid : ancControlIds) {
            if (allReferencedTargets.contains(cid) && !heldTargets.contains(cid))
                missingControlIds.insert(cid);
        }

        if (handledPrimaryAncestor) {
            const bool heldAllRevisions = std::ranges::all_of(heldControls,
                [](const auto &ctrl) { return ctrl.kind == Revision; });
            const bool canMergeControls = heldControls.empty() || heldAllRevisions;
            const bool mergeControls = canMergeControls && !missingControlIds.empty();
            if (!mergeControls && missingPlaceIds.empty()) continue;

            std::vector<RetiredSourceRow> ancPlaces;
            if (mergeControls) {
                ancPlaces.reserve(anc.occurrences.size() + anc.formers.size());
                for (const auto &entry : anc.occurrences) ancPlaces.push_back(entry);
                for (const auto &entry : anc.formers) ancPlaces.push_back(entry);
            } else {
                for (const auto &entry : anc.occurrences) {
                    if (missingPlaceIds.contains(entry.id)) ancPlaces.push_back(entry);
                }
                for (const auto &entry : anc.formers) {
                    if (missingPlaceIds.contains(entry.id)) ancPlaces.push_back(entry);
                }
            }

            sortHeldOccs();
            Order preMergePlaces;
            std::set<std::string> writtenIds;
            for (const auto &occ : heldOccs) {
                preMergePlaces.push_back(occ.id);
                writtenIds.insert(occ.id);
            }

            Value::Array mergedSources;
            if (const auto *heldSources = member(header, "sources"); concrete(heldSources)) {
                if (const auto *arr = get<Value::Array>(heldSources)) {
                    mergedSources.reserve(arr->size());
                    for (const auto &entry : *arr) mergedSources.push_back(decodeRecord(encodeRecord(entry)));
                }
            }
            const std::size_t initialSourceCount = mergedSources.size();
            const Value *ancestorSources = member(anc.header, "sources");
            std::vector<std::size_t> ancSrcMap;
            if (mergeControls && ancestorSources && concrete(ancestorSources))
                ancSrcMap = mergeSourceTable(mergedSources, ancestorSources);

            bool addedOccurrences = false;
            for (const auto &occ : ancPlaces) {
                checkStop();
                if (writtenIds.contains(occ.id)) continue;
                auto body = decodeRecord(occ.body);
                if (mergeControls) remapOccurrenceSource(body, ancSrcMap);
                else remapSingleOccurrenceSource(body, ancestorSources, mergedSources);
                heldOccs.push_back({occ.id, false, std::nullopt, encodeRecord(body)});
                writtenIds.insert(occ.id);
                addedOccurrences = true;
            }

            sortHeldOccs();
            std::map<std::string, std::size_t> finalIndex;
            for (std::size_t idx = 0; idx < heldOccs.size(); ++idx)
                finalIndex.emplace(heldOccs[idx].id, idx);

            if (mergeControls && !anc.controls.empty() && (heldControls.empty() || heldAllRevisions)) {
                std::vector<std::size_t> ancPositions;
                ancPositions.reserve(ancPlaces.size());
                for (const auto &entry : ancPlaces) {
                    const auto found = finalIndex.find(entry.id);
                    if (found == finalIndex.end())
                        fail(errorCode, "Merged historical occurrence is missing");
                    ancPositions.push_back(found->second);
                }

                std::vector<std::pair<std::string, Bytes>> versions, revisions, baselines, proposals, bindings;
                std::vector<std::pair<std::uint64_t, Bytes>> traces;
                std::set<std::string> ancRevIds;
                for (const auto &entry : anc.controls) {
                    checkStop();
                    auto body = decodeRecord(entry.body);
                    remapPlaylistHistoryPlaces(entry.kind, body, ancPositions);
                    remapPlaylistHistorySources(entry.kind, body, ancSrcMap);
                    auto encoded = encodeRecord(body);
                    switch (entry.kind) {
                    case Version: versions.emplace_back(entry.id, std::move(encoded)); break;
                    case Revision:
                        if (!entry.id.empty()) ancRevIds.insert(entry.id);
                        revisions.emplace_back(entry.id, std::move(encoded));
                        break;
                    case Trace: {
                        const auto *occIdx = get<std::uint64_t>(member(body, "occurrence"));
                        if (!occIdx) fail(errorCode, "Invalid merged trace occurrence index");
                        traces.emplace_back(*occIdx, std::move(encoded));
                        break;
                    }
                    case Baseline: baselines.emplace_back(entry.id, std::move(encoded)); break;
                    case Proposal: proposals.emplace_back(entry.id, std::move(encoded)); break;
                    case Binding: bindings.emplace_back(entry.id, std::move(encoded)); break;
                    default: break;
                    }
                }

                if (!heldControls.empty()) {
                    std::vector<std::size_t> preToFinal;
                    preToFinal.reserve(preMergePlaces.size());
                    for (const auto &occId : preMergePlaces) preToFinal.push_back(finalIndex.at(occId));
                    Order prevOrder;
                    std::vector<std::size_t> localRevMap;
                    localRevMap.reserve(heldControls.size());
                    for (const auto &entry : heldControls) {
                        checkStop();
                        auto body = decodeRecord(entry.body);
                        auto currentOrder = decodeOrder(body, prevOrder, preMergePlaces);
                        prevOrder = currentOrder;
                        if (!entry.id.empty() && ancRevIds.contains(entry.id)) {
                            std::size_t existingIdx = 0;
                            for (std::size_t i = 0; i < revisions.size(); ++i) {
                                if (revisions[i].first == entry.id) {
                                    existingIdx = i;
                                    break;
                                }
                            }
                            localRevMap.push_back(existingIdx);
                            continue;
                        }
                        Value::Array literalOrder;
                        literalOrder.reserve(currentOrder.size());
                        for (const auto &occId : currentOrder) literalOrder.push_back(number(finalIndex.at(occId)));
                        setMember(body, "order", Value{std::move(literalOrder)});
                        for (const auto field : {"occurrence", "below"}) {
                            if (auto *place = editMember(body, field)) {
                                const auto idx = uintValue(*place);
                                if (idx >= preToFinal.size())
                                    fail(errorCode, "Playlist history place index out of range");
                                *place = number(preToFinal[idx]);
                            }
                        }
                        if (auto *restored = editMember(body, "restored")) {
                            const auto oldIdx = uintValue(*restored);
                            if (oldIdx >= localRevMap.size())
                                fail(errorCode, "Revision undo target out of range");
                            *restored = number(localRevMap[oldIdx]);
                        }
                        localRevMap.push_back(revisions.size());
                        revisions.emplace_back(entry.id, encodeRecord(body));
                    }
                }

                std::ranges::sort(traces, {}, &std::pair<std::uint64_t, Bytes>::first);
                heldControls.clear();
                RowId seq = 0;
                const auto pushBucket = [&](RecordKind kind, const std::vector<std::pair<std::string, Bytes>> &bucket) {
                    for (const auto &[recId, raw] : bucket)
                        heldControls.push_back({kind, seq++, recId, raw});
                };
                pushBucket(Version, versions);
                pushBucket(Revision, revisions);
                for (const auto &[occIdx, raw] : traces) {
                    (void)occIdx;
                    heldControls.push_back({Trace, seq++, {}, raw});
                }
                pushBucket(Baseline, baselines);
                pushBucket(Proposal, proposals);
                pushBucket(Binding, bindings);
            } else if (addedOccurrences && !heldControls.empty()) {
                std::vector<std::size_t> positions;
                positions.reserve(preMergePlaces.size());
                bool identityPlaces = true;
                for (const auto &occId : preMergePlaces) {
                    const auto mapped = finalIndex.at(occId);
                    if (mapped != positions.size()) identityPlaces = false;
                    positions.push_back(mapped);
                }
                if (!identityPlaces) {
                    std::vector<HeldControl> rebuilt;
                    RowId seq = 0;
                    std::vector<std::pair<std::uint64_t, Bytes>> remappedTraces;
                    const auto flushTraces = [&] {
                        if (remappedTraces.empty()) return;
                        std::ranges::sort(remappedTraces, {}, &std::pair<std::uint64_t, Bytes>::first);
                        for (const auto &[occIdx, raw] : remappedTraces) {
                            (void)occIdx;
                            rebuilt.push_back({Trace, seq++, {}, raw});
                        }
                        remappedTraces.clear();
                    };
                    for (const auto &entry : heldControls) {
                        checkStop();
                        auto body = decodeRecord(entry.body);
                        remapPlaylistHistoryPlaces(entry.kind, body, positions);
                        auto encoded = encodeRecord(body);
                        if (entry.kind == Trace) {
                            const auto *occIdx = get<std::uint64_t>(member(body, "occurrence"));
                            if (!occIdx) fail(errorCode, "Invalid remapped trace occurrence index");
                            remappedTraces.emplace_back(*occIdx, std::move(encoded));
                        } else {
                            flushTraces();
                            rebuilt.push_back({entry.kind, seq++, entry.id, std::move(encoded)});
                        }
                    }
                    flushTraces();
                    heldControls = std::move(rebuilt);
                }
            }

            if (!mergedSources.empty() && mergedSources.size() != initialSourceCount) {
                setMember(header, "sources", Value{std::move(mergedSources)});
                headerChanged = true;
            }
            heldTargets = collectHeldTargets();
            continue;
        }
        handledPrimaryAncestor = true;

        const bool needOccurrences = heldOccs.empty();
        const bool needHistory = heldControls.empty();
        const bool needSources = !concrete(member(header, "sources"));

        bool coordsValid = true;
        try {
            validateArchivedSectionRows(header, true, buildUnitRows(), checkStop, errorCode);
        } catch (const Failure &failure) {
            if (failure.error.code == CoreErrorCode::Cancelled) throw;
            coordsValid = false;
        }

        const auto *heldRev = member(header, "revision");
        const auto *heldBaseRev = member(header, "base_revision");
        const auto *ancRev = member(anc.header, "revision");
        const bool sameRevision = heldRev && ancRev && encodeRecord(*heldRev) == encodeRecord(*ancRev);
        const bool baseMatchesAncestor = concrete(heldBaseRev) && ancRev
            && encodeRecord(*heldBaseRev) == encodeRecord(*ancRev);
        const bool ancHasNeededTarget = !missingPlaceIds.empty() || !missingControlIds.empty();

        const auto sameControls = [&] {
            if (heldControls.size() != anc.controls.size()) return false;
            for (std::size_t i = 0; i < heldControls.size(); ++i) {
                if (heldControls[i].kind != anc.controls[i].kind
                    || heldControls[i].body != anc.controls[i].body)
                    return false;
            }
            return true;
        };

        std::vector<std::string> heldPlaceIds, ancOrderedPlaceIds;
        std::set<std::string> heldPlaceSet;
        heldPlaceIds.reserve(heldOccs.size());
        for (const auto &occ : heldOccs) {
            heldPlaceIds.push_back(occ.id);
            heldPlaceSet.insert(occ.id);
        }
        ancOrderedPlaceIds.reserve(anc.occurrences.size() + anc.formers.size());
        for (const auto &entry : anc.occurrences) ancOrderedPlaceIds.push_back(entry.id);
        for (const auto &entry : anc.formers) ancOrderedPlaceIds.push_back(entry.id);

        const auto heldRes = resolveLegacyControlTargets(toControlSourceRows(), heldPlaceIds);
        const auto ancRes = resolveLegacyControlTargets(anc.controls, ancOrderedPlaceIds);

        const auto sameControlIdentitySet = [&] {
            if (heldControls.size() != anc.controls.size() || anc.controls.empty()) return false;
            for (std::size_t i = 0; i < heldControls.size(); ++i) {
                if (heldControls[i].kind != anc.controls[i].kind
                    || heldControls[i].id != anc.controls[i].id)
                    return false;
            }
            if (heldRes.episodeOccurrence.size() != ancRes.episodeOccurrence.size()) return false;
            for (const auto &[epId, _] : ancRes.episodeOccurrence) {
                if (!heldRes.episodeOccurrence.contains(epId)) return false;
            }
            return true;
        };

        const bool exactSameControls = sameControls();
        const bool matchingControlSet = exactSameControls || sameControlIdentitySet();
        bool controlIdentityMismatch = !heldControls.empty() && !heldRes.valid;
        if (!heldControls.empty() && !anc.controls.empty() && heldRes.valid && ancRes.valid) {
            for (const auto &[verId, heldObs] : heldRes.versionObserved) {
                if (const auto it = ancRes.versionObserved.find(verId); it != ancRes.versionObserved.end() && it->second != heldObs)
                    controlIdentityMismatch = true;
            }
            for (const auto &[revId, heldRevTarget] : heldRes.revisionTargets) {
                if (const auto it = ancRes.revisionTargets.find(revId); it != ancRes.revisionTargets.end() && !(it->second == heldRevTarget))
                    controlIdentityMismatch = true;
            }
            for (const auto &[epId, heldEpOcc] : heldRes.episodeOccurrence) {
                if (const auto it = ancRes.episodeOccurrence.find(epId); it != ancRes.episodeOccurrence.end() && it->second != heldEpOcc)
                    controlIdentityMismatch = true;
            }
            for (const auto &[propId, heldProp] : heldRes.proposalChanges) {
                if (const auto it = ancRes.proposalChanges.find(propId); it != ancRes.proposalChanges.end() && it->second != heldProp)
                    controlIdentityMismatch = true;
            }
            if (matchingControlSet) {
                if (heldRes.baselines != ancRes.baselines) controlIdentityMismatch = true;
                for (const auto &occId : ancRes.referencedOccurrences) {
                    if (!heldPlaceSet.contains(occId)) controlIdentityMismatch = true;
                }
            }
        }

        bool missingAncControlOcc = false;
        for (const auto &occId : ancRes.referencedOccurrences) {
            if (!heldPlaceSet.contains(occId)) {
                missingAncControlOcc = true;
                break;
            }
        }

        bool hasCurrentHeld = false;
        for (const auto &occ : heldOccs) hasCurrentHeld |= occ.current;
        const bool recoverEmptyLegacy = needOccurrences
            && (sameRevision || baseMatchesAncestor || ancHasNeededTarget);
        const bool recoverMissingHistory = needHistory && !anc.controls.empty()
            && (sameRevision || baseMatchesAncestor || ancHasNeededTarget);
        const bool canRecoverPartial = matchingControlSet
            && (exactSameControls || missingAncControlOcc || !hasCurrentHeld);
        const bool recoverPartial = !needOccurrences && !needHistory
            && (!coordsValid || controlIdentityMismatch
                || (!hasCurrentHeld && !anc.occurrences.empty()))
            && !anc.controls.empty() && canRecoverPartial;
        if (controlIdentityMismatch && !recoverPartial)
            fail(errorCode, "Archived playlist controls disagree with ancestor occurrence identities");

        bool restoredFromAncestor = false;
        if (recoverEmptyLegacy || recoverMissingHistory || recoverPartial) {
            std::map<std::string, std::size_t> heldMap;
            std::set<RowId> usedPlaces;
            bool hasCurrent = false;
            for (std::size_t idx = 0; idx < heldOccs.size(); ++idx) {
                hasCurrent |= heldOccs[idx].current;
                if (heldOccs[idx].current && heldOccs[idx].place) usedPlaces.insert(*heldOccs[idx].place);
                heldMap.emplace(heldOccs[idx].id, idx);
            }

            if (!hasCurrent) {
                RowId place = 0;
                for (const auto &entry : anc.occurrences) {
                    checkStop();
                    if (const auto found = heldMap.find(entry.id); found != heldMap.end()) {
                        heldOccs[found->second].current = true;
                        heldOccs[found->second].place = place++;
                    } else {
                        heldOccs.push_back({entry.id, true, place++, entry.body});
                    }
                    restoredFromAncestor = true;
                }
                for (const auto &entry : anc.formers) {
                    checkStop();
                    if (!heldMap.contains(entry.id)) {
                        heldOccs.push_back({entry.id, false, std::nullopt, entry.body});
                        restoredFromAncestor = true;
                    }
                }
            } else {
                for (std::size_t i = 0; i < anc.occurrences.size(); ++i) {
                    checkStop();
                    const auto &entry = anc.occurrences[i];
                    if (!heldMap.contains(entry.id)) {
                        const bool fitCurrent = recoverPartial && !usedPlaces.contains(RowId(i));
                        heldOccs.push_back({entry.id, fitCurrent,
                            fitCurrent ? std::optional<RowId>(RowId(i)) : std::nullopt, entry.body});
                        if (fitCurrent) usedPlaces.insert(RowId(i));
                        restoredFromAncestor = true;
                    }
                }
                for (const auto &entry : anc.formers) {
                    checkStop();
                    if (!heldMap.contains(entry.id)) {
                        heldOccs.push_back({entry.id, false, std::nullopt, entry.body});
                        restoredFromAncestor = true;
                    }
                }
            }

            sortHeldOccs();
            if ((recoverMissingHistory || recoverPartial) && !anc.controls.empty()) {
                std::map<std::string, std::size_t> finalIndex;
                for (std::size_t idx = 0; idx < heldOccs.size(); ++idx)
                    finalIndex.emplace(heldOccs[idx].id, idx);
                std::vector<std::size_t> positions;
                positions.reserve(anc.occurrences.size() + anc.formers.size());
                bool identityMap = true;
                const auto addPlace = [&](const std::string &occId) {
                    const auto mapped = finalIndex.at(occId);
                    if (mapped != positions.size()) identityMap = false;
                    positions.push_back(mapped);
                };
                for (const auto &entry : anc.occurrences) addPlace(entry.id);
                for (const auto &entry : anc.formers) addPlace(entry.id);

                if (needHistory || !identityMap || !exactSameControls) {
                    heldControls.clear();
                    RowId control = 0;
                    if (identityMap) {
                        for (const auto &entry : anc.controls) {
                            checkStop();
                            heldControls.push_back({entry.kind, control++, entry.id, entry.body});
                        }
                    } else {
                        std::vector<std::pair<std::uint64_t, Bytes>> remappedTraces;
                        const auto flushTraces = [&] {
                            if (remappedTraces.empty()) return;
                            std::ranges::sort(remappedTraces, {}, &std::pair<std::uint64_t, Bytes>::first);
                            for (const auto &[occIdx, raw] : remappedTraces) {
                                (void)occIdx;
                                heldControls.push_back({Trace, control++, {}, raw});
                            }
                            remappedTraces.clear();
                        };
                        for (const auto &entry : anc.controls) {
                            checkStop();
                            auto body = decodeRecord(entry.body);
                            remapPlaylistHistoryPlaces(entry.kind, body, positions);
                            auto encoded = encodeRecord(body);
                            if (entry.kind == Trace) {
                                const auto *occIdx = get<std::uint64_t>(member(body, "occurrence"));
                                if (!occIdx) fail(errorCode, "Invalid restored trace occurrence index");
                                remappedTraces.emplace_back(*occIdx, std::move(encoded));
                            } else {
                                flushTraces();
                                heldControls.push_back({entry.kind, control++, entry.id, std::move(encoded)});
                            }
                        }
                        flushTraces();
                    }
                    restoredFromAncestor = true;
                }
            }
            if (restoredFromAncestor) heldTargets = collectHeldTargets();
        }

        if (const auto *ancestorSources = member(anc.header, "sources");
            (!heldOccs.empty() || !heldControls.empty())
            && concrete(ancestorSources) && !sourcesPreservePrefix(ancestorSources, member(header, "sources"))) {
            std::map<std::string, Bytes> ancestorOccBodies;
            for (const auto &entry : anc.occurrences) ancestorOccBodies.emplace(entry.id, entry.body);
            for (const auto &entry : anc.formers) ancestorOccBodies.emplace(entry.id, entry.body);

            const auto *ancArr = get<Value::Array>(ancestorSources);
            const auto *heldArr = concrete(member(header, "sources"))
                ? get<Value::Array>(member(header, "sources")) : nullptr;
            const bool rowsFromAncestor = sameRevision || restoredFromAncestor
                || (needSources && (!heldOccs.empty() || !heldControls.empty()));

            if (rowsFromAncestor) {
                for (const auto &occ : heldOccs) {
                    if (ancestorOccBodies.contains(occ.id)) continue;
                    const auto srcIdx = hasNumericSource(decodeRecord(occ.raw));
                    if (!srcIdx) continue;
                    if (!ancArr || *srcIdx >= ancArr->size()
                        || (heldArr && *srcIdx < heldArr->size()
                            && encodeRecord((*heldArr)[*srcIdx]) != encodeRecord((*ancArr)[*srcIdx])))
                        fail(errorCode, "Contradictory archived playlist sources");
                }
                setMember(header, "sources", decodeRecord(encodeRecord(*ancestorSources)));
                headerChanged = true;
            }
        }
        if (allReferencedTargets.empty()) break;
    }

    rows = buildUnitRows();
    validateArchivedSectionRows(header, true, rows, checkStop, errorCode, isTargetHeld);
    return headerChanged;
} catch (const CodecError &error) {
    fail(errorCode, std::string("Invalid legacy archived section: ") + error.what());
} catch (const Failure &failure) {
    if (failure.error.code == CoreErrorCode::Cancelled || failure.error.code == errorCode) throw;
    fail(errorCode, failure.error.detail);
}

bool restoreArchivedActiveFormer(const Database &db, std::string_view playlist, ByteView bytes)
{
    using enum RecordKind;
    const auto body = decodeRecord(bytes);
    checkRecordShape(Former, body, Carrier::Mzt, ValueProfile::Muzaiten);
    checkSemanticRecord(Former, body);
    Query owner(db, R"(SELECT p.playlist_rid,p.header FROM playlist p JOIN identity i ON i.rid=p.playlist_rid
        WHERE i.public_id=?1 AND p.retired=0)", playlist);
    if (!owner.next()) return false;
    const auto row = owner.integer(0);
    const auto header = decodeRecord(owner.bytes(1));
    if (const auto *src = member(member(body, "source"), "source");
        src && !marked(src) && !std::holds_alternative<std::monostate>(src->data)) {
        const auto *sources = member(header, "sources");
        const auto *arr = concrete(sources) ? get<Value::Array>(sources) : nullptr;
        if (!arr || uintValue(*src) >= arr->size()) return false;
    }
    const auto id = textMember(body, "id");
    const auto occurrence = holdIdentity(db, id);
    Query prior(db, "SELECT playlist_rid,current,body FROM occurrence WHERE occurrence_rid=?1", occurrence);
    if (prior.next()) {
        if (prior.integer(0) != row)
            fail(CoreErrorCode::WrongOwner, "Contradictory archived occurrence");
        if (prior.integer(1) != 0) return false;
        if (!std::ranges::equal(prior.bytes(2), bytes))
            fail(CoreErrorCode::WrongOwner, "Contradictory archived occurrence");
        return false;
    }
    saveOccurrence(db, row, occurrence, body);
    return true;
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

namespace {

void preserveRetiredInertContext(const Database &db, RowId row, std::string_view playlistId,
    Value &header, const std::function<bool()> &cancelled)
{
    using enum RecordKind;
    const auto checkStop = [&] {
        if (cancelled && cancelled()) fail(CoreErrorCode::Cancelled, "Playlist command cancelled");
    };
    if (!Query(db, "SELECT 1 FROM sqlite_master WHERE type='table' AND name='ops_portable_inert'").next())
        return;

    const auto loadMissingTargets = [&] {
        std::set<std::string> held;
        {
            Query occs(db, R"(SELECT i.public_id FROM occurrence o JOIN identity i ON i.rid=o.occurrence_rid)");
            while (occs.next()) {
                checkStop();
                held.emplace(occs.text(0));
            }
            Query hist(db, "SELECT kind,coalesce(record_id,''),body FROM playlist_history");
            while (hist.next()) {
                checkStop();
                if (!hist.text(1).empty()) held.emplace(hist.text(1));
                if (recordKind(hist.text(0)) == Trace) {
                    const auto body = decodeRecord(hist.bytes(2));
                    for (const auto &episode : items(member(body, "episodes"))) {
                        if (const auto epId = textMember(episode, "id"); !epId.empty())
                            held.emplace(epId);
                    }
                }
            }
            if (Query(db, "SELECT 1 FROM sqlite_master WHERE type='table' AND name='ops_portable_proposal_record'").next()) {
                Query props(db, "SELECT kind,body FROM ops_portable_proposal_record");
                while (props.next()) {
                    checkStop();
                    const auto kind = recordKind(props.text(0));
                    const auto body = decodeRecord(props.bytes(1));
                    if (kind == Occurrence || kind == Former || kind == Version || kind == Revision || kind == Proposal) {
                        if (const auto recId = textMember(body, "id"); !recId.empty())
                            held.emplace(recId);
                    } else if (kind == Trace) {
                        for (const auto &episode : items(member(body, "episodes"))) {
                            if (const auto epId = textMember(episode, "id"); !epId.empty())
                                held.emplace(epId);
                        }
                    }
                }
            }
        }
        std::set<std::string> missing;
        Query targets(db, "SELECT DISTINCT i.public_id FROM ext_about a JOIN identity i ON i.rid=a.target_rid");
        while (targets.next()) {
            checkStop();
            const auto targetId = targets.text(0);
            if (!oneOf(prefix(targetId), "occurrence|version|revision|proposal|episode")) continue;
            if (!held.contains(std::string(targetId))) missing.emplace(targetId);
        }
        return missing;
    };

    auto missing = loadMissingTargets();
    if (missing.empty()) return;

    struct InertSection {
        Value header;
        std::vector<RetiredSourceRow> places;
        std::vector<RetiredSourceRow> controls;
        std::set<std::string> definedPlaceIds;
        std::set<std::string> definedControlIds;
    };
    std::vector<InertSection> sections;
    {
        const bool hasProposalSegment =
            Query(db, "SELECT 1 FROM sqlite_master WHERE type='table' AND name='ops_portable_proposal_segment'").next();
        Query rows(db, R"(SELECT e.digest,e.kind,e.body FROM ops_portable_inert e
            LEFT JOIN ops_portable_import imp ON imp.digest=e.digest
            WHERE e.kind IN ('header','section','occurrence','former','version','revision','trace','baseline','proposal','binding')
            ORDER BY coalesce(imp.core_frontier,0) DESC,e.digest,e.seq)");
        Bytes currentDigest;
        bool activeCapture = false;
        while (rows.next()) {
            checkStop();
            const auto digView = rows.bytes(0);
            const Bytes dig(digView.begin(), digView.end());
            const auto kind = recordKind(rows.text(1));
            const auto raw = rows.bytes(2);
            if (dig != currentDigest) {
                currentDigest = dig;
                activeCapture = false;
            }
            if (kind == Header || kind == Section) {
                activeCapture = false;
                auto hdr = decodeRecord(raw);
                if (kind == Header) normalizeStoredHeaderDraft(hdr);
                const auto *retFlag = get<bool>(member(hdr, "retired"));
                if (textMember(hdr, "playlist") != playlistId || (retFlag && *retFlag)) continue;
                if (hasProposalSegment && Query(db, R"(SELECT 1 FROM ops_portable_proposal_segment
                        WHERE playlist_rid=?1 AND segment=?2 LIMIT 1)", row, ByteView(dig)).next())
                    continue;
                sections.push_back({std::move(hdr), {}, {}, {}, {}});
                activeCapture = true;
                continue;
            }
            if (!activeCapture || sections.empty()) continue;
            auto &sec = sections.back();
            const auto body = decodeRecord(raw);
            std::string recId(textMember(body, "id"));
            Bytes copy(raw.begin(), raw.end());
            if (kind == Occurrence || kind == Former) {
                if (!recId.empty()) sec.definedPlaceIds.insert(recId);
                sec.places.push_back({kind, std::move(recId), std::move(copy)});
            } else {
                if (!recId.empty()) sec.definedControlIds.insert(recId);
                if (kind == Trace) {
                    for (const auto &episode : items(member(body, "episodes"))) {
                        if (const auto epId = textMember(episode, "id"); !epId.empty())
                            sec.definedControlIds.insert(std::string(epId));
                    }
                }
                sec.controls.push_back({kind, std::move(recId), std::move(copy)});
            }
        }
    }

    bool mergedAny = false;
    for (const auto &sec : sections) {
        checkStop();
        if (missing.empty()) break;
        const bool canMergeControls = !Query(db, R"(SELECT 1 FROM playlist_history
            WHERE playlist_rid=?1 AND kind<>'revision' LIMIT 1)", row).next();
        bool needControls = false;
        if (canMergeControls) {
            for (const auto &id : sec.definedControlIds) {
                if (missing.contains(id)) {
                    needControls = true;
                    break;
                }
            }
        }
        std::vector<RetiredSourceRow> neededPlaces;
        if (!needControls) {
            for (const auto &occ : sec.places) {
                if (missing.contains(occ.id)) neededPlaces.push_back(occ);
            }
            if (neededPlaces.empty()) continue;
        }
        mergeRetiredHistoricalContext(db, row, playlistId, header, member(sec.header, "sources"),
            needControls ? sec.places : neededPlaces, sec.controls, needControls, checkStop);
        mergedAny = true;
        missing = loadMissingTargets();
    }
    if (mergedAny) validatePlaylistCoordinates(db, row, header, checkStop);
}

void appendEntryProvenanceRecord(const Database &db, std::string_view writerOrigin, std::uint64_t nowMs,
    std::string_view occurrenceId, RowId occurrenceRid, const EntryProvenanceInput &provenance,
    std::vector<CatalogueItem> &out)
{
    if (provenance.act.empty()) return;
    auto payload = object();
    setMember(payload, "act", stringValue(provenance.act));
    if (provenance.via && !provenance.via->empty())
        setMember(payload, "via", stringValue(*provenance.via));
    if (provenance.run && !provenance.run->empty())
        setMember(payload, "run", stringValue(*provenance.run));
    const auto encodedPayload = encodeRecord(payload);
    Query existing(db, R"(SELECT r.body FROM evidence e
        JOIN record r ON r.rid=e.rid
        WHERE e.subject_rid=?1 AND e.kind='entry/1')", occurrenceRid);
    while (existing.next()) {
        try {
            const auto prevEv = decodeRecord(existing.bytes(0));
            if (textMember(prevEv, "origin") != writerOrigin) continue;
            if (const auto *prevVal = member(prevEv, "value");
                prevVal && encodeRecord(*prevVal) == encodedPayload) {
                return;
            }
        } catch (const CodecError &) {
        }
    }
    auto ev = object();
    setMember(ev, "id", stringValue(TypeId::mint("evidence").format()));
    setMember(ev, "subject", stringValue(occurrenceId));
    setMember(ev, "kind", stringValue("entry/1"));
    setMember(ev, "origin", stringValue(writerOrigin));
    setMember(ev, "at", Value{nowMs});
    setMember(ev, "method", stringValue("observed"));
    setMember(ev, "attribution", object());
    setMember(ev, "value", std::move(payload));
    out.push_back({RecordKind::Evidence, encodeRecord(ev)});
}

void acceptOccurrenceSidecars(const Database &db, const std::string &origin,
    const std::vector<CatalogueItem> &items, const std::function<bool()> &cancelled)
{
    // CatalogueRecord borrows each body until admission returns.
    std::vector<CatalogueRecord> batch;
    batch.reserve(std::min(items.size(), CatalogueBatch::maxRecords));
    std::size_t bytes = 0;
    const auto flush = [&] {
        if (batch.empty()) return;
        (void)acceptCatalogue(db, {{Carrier::Mzt, origin, {}, {}, ValueProfile::Muzaiten, true},
            batch}, cancelled);
        batch.clear();
        bytes = 0;
    };
    for (const auto &item : items) {
        if (batch.size() == CatalogueBatch::maxRecords || bytes + item.body.size() > CatalogueBatch::maxBytes)
            flush();
        batch.push_back({item.kind, item.body});
        bytes += item.body.size();
    }
    flush();
}

void savePlaylistOccurrenceSidecars(const Database &db, std::string_view occurrenceId, RowId occurrenceRid,
    const PlaylistOccurrenceInput &input, const std::function<bool()> &cancelled)
{
    if (!input.comment && !input.privateMetadata && !input.entryProvenance) return;
    if (input.comment && input.commentTruncated)
        fail(CoreErrorCode::Rejected, "Refusing to supersede a comment from a truncated copy");
    const auto installation = readInstallation(db);
    const auto nowMs = static_cast<std::uint64_t>(std::max<std::int64_t>(1, nowEpochMilliseconds()));
    std::vector<CatalogueItem> ownedRecords;

    if (input.comment) {
        std::vector<std::string> headIds;
        bool alreadyMatches = false;
        Query heads(db, R"(SELECT i.public_id,a.state,r.body
            FROM identity l
            JOIN annotation_key k ON k.listener_rid=l.rid
            JOIN annotation_head h ON h.k=k.k
            JOIN annotation a ON a.rid=h.rid
            JOIN identity i ON i.rid=a.rid
            JOIN record r ON r.rid=a.rid
            WHERE l.public_id=?1 AND k.subject_rid=?2 AND k.kind='comment/1'
            ORDER BY i.public_id)", installation.listener, occurrenceRid);
        std::string singleState, singleValue;
        while (heads.next()) {
            headIds.emplace_back(heads.text(0));
            if (headIds.size() == 1) {
                singleState = std::string(heads.text(1));
                if (singleState == "set") {
                    const auto body = decodeRecord(heads.bytes(2));
                    singleValue = std::string(textMember(body, "value"));
                }
            }
        }
        if (headIds.empty()) {
            alreadyMatches = input.comment->empty();
        } else if (headIds.size() == 1) {
            alreadyMatches = input.comment->empty()
                ? singleState == "cleared"
                : (singleState == "set" && singleValue == *input.comment);
        }
        if (!alreadyMatches) {
            auto ann = object();
            setMember(ann, "id", stringValue(TypeId::mint("annotation").format()));
            setMember(ann, "listener", stringValue(installation.listener));
            setMember(ann, "subject", stringValue(occurrenceId));
            setMember(ann, "kind", stringValue("comment/1"));
            setMember(ann, "origin", stringValue(installation.writerOrigin));
            setMember(ann, "at", Value{nowMs});
            setMember(ann, "state", stringValue(input.comment->empty() ? "cleared" : "set"));
            if (!input.comment->empty())
                setMember(ann, "value", stringValue(*input.comment));
            Value::Array supersedes;
            supersedes.reserve(headIds.size());
            for (const auto &head : headIds) supersedes.push_back(stringValue(head));
            setMember(ann, "supersedes", Value{std::move(supersedes)});
            ownedRecords.emplace_back(RecordKind::Annotation, encodeRecord(ann));
        }
    }

    if (input.privateMetadata) {
        const auto &meta = *input.privateMetadata;
        const bool hasPatch = meta.query.has_value() || meta.externalId.has_value()
            || meta.addedAt.has_value() || meta.modifiedAt.has_value() || meta.clearCandidates
            || meta.candidatePaths.has_value() || meta.reviewStatus.has_value()
            || meta.clearExtensionOrigin || meta.extensionId.has_value()
            || meta.service.has_value() || meta.serviceKey.has_value() || meta.mediaUri.has_value()
            || meta.suppliedTitle.has_value() || meta.suppliedArtist.has_value()
            || meta.suppliedAlbum.has_value() || meta.suppliedDurationMs.has_value();
        if (hasPatch) {
            auto payload = object();
            // Editor metadata projection reads only the newest private sidecar row,
            // so merge each patch into the previous held metadata before emitting.
            Query previous(db, R"(SELECT r.body FROM evidence e JOIN record r ON r.rid=e.rid
                WHERE e.subject_rid=?1 AND e.kind=?2
                ORDER BY e.rid DESC LIMIT 1)", occurrenceRid, playlistItemMetadataKind);
            if (previous.next()) {
                const auto prevEv = decodeRecord(previous.bytes(0));
                const auto *prevValue = member(prevEv, "value");
                if (textMember(prevEv, "class") == "private" && prevValue && get<Value::Map>(prevValue)) {
                    payload = decodeRecord(encodeRecord(*prevValue));
                }
            }
            if (meta.query) setMember(payload, "query", stringValue(*meta.query));
            if (meta.externalId) setMember(payload, "external_id", stringValue(*meta.externalId));
            if (meta.addedAt)
                setMember(payload, "added_at", Value{static_cast<std::uint64_t>(std::max<std::int64_t>(0, *meta.addedAt))});
            if (meta.modifiedAt)
                setMember(payload, "modified_at", Value{static_cast<std::uint64_t>(std::max<std::int64_t>(0, *meta.modifiedAt))});
            if (meta.clearCandidates) {
                eraseMember(payload, "candidates");
                setMember(payload, "candidates_cleared", Value{true});
            }
            if (meta.candidatePaths) {
                eraseMember(payload, "candidates_cleared");
                setMember(payload, "candidates", orderArray(*meta.candidatePaths));
            }
            if (meta.reviewStatus)
                setMember(payload, "review_status", stringValue(*meta.reviewStatus));
            if (meta.clearExtensionOrigin) {
                eraseMember(payload, "extension");
                eraseMember(payload, "service");
                eraseMember(payload, "service_key");
                eraseMember(payload, "media_uri");
                eraseMember(payload, "supplied_title");
                eraseMember(payload, "supplied_artist");
                eraseMember(payload, "supplied_album");
                eraseMember(payload, "supplied_duration_ms");
            }
            if (meta.extensionId && !meta.extensionId->empty())
                setMember(payload, "extension", stringValue(*meta.extensionId));
            if (meta.service && !meta.service->empty())
                setMember(payload, "service", stringValue(*meta.service));
            if (meta.serviceKey && !meta.serviceKey->empty())
                setMember(payload, "service_key", stringValue(*meta.serviceKey));
            if (meta.mediaUri && !meta.mediaUri->empty())
                setMember(payload, "media_uri", stringValue(*meta.mediaUri));
            if (meta.suppliedTitle && !meta.suppliedTitle->empty())
                setMember(payload, "supplied_title", stringValue(*meta.suppliedTitle));
            if (meta.suppliedArtist && !meta.suppliedArtist->empty())
                setMember(payload, "supplied_artist", stringValue(*meta.suppliedArtist));
            if (meta.suppliedAlbum && !meta.suppliedAlbum->empty())
                setMember(payload, "supplied_album", stringValue(*meta.suppliedAlbum));
            if (meta.suppliedDurationMs && *meta.suppliedDurationMs > 0)
                setMember(payload, "supplied_duration_ms", Value{static_cast<std::uint64_t>(*meta.suppliedDurationMs)});
            if (!get<Value::Map>(&payload)->empty()) {
                auto ev = object();
                setMember(ev, "id", stringValue(TypeId::mint("evidence").format()));
                setMember(ev, "subject", stringValue(occurrenceId));
                setMember(ev, "kind", stringValue(playlistItemMetadataKind));
                setMember(ev, "class", stringValue("private"));
                setMember(ev, "origin", stringValue(installation.writerOrigin));
                setMember(ev, "at", Value{nowMs});
                setMember(ev, "method", stringValue("playlist-editor"));
                setMember(ev, "attribution", object());
                setMember(ev, "value", std::move(payload));
                ownedRecords.emplace_back(RecordKind::Evidence, encodeRecord(ev));
            }
        }
    }

    if (input.entryProvenance) {
        appendEntryProvenanceRecord(db, installation.writerOrigin, nowMs,
            occurrenceId, occurrenceRid, *input.entryProvenance, ownedRecords);
    }
    acceptOccurrenceSidecars(db, installation.writerOrigin, ownedRecords, cancelled);
}

} // namespace

CoreCommandOutcome writePlaylist(const Database &db, const PlaylistCommand &command, const std::function<bool()> &cancelled)
{
    CoreCommandOutcome outcome{std::nullopt, true, false, {}};
    const auto append = [&](RowId row, const std::vector<PlaylistOccurrenceInput> &inputs) {
        for (const auto &input : inputs) {
            if (cancelled && cancelled()) fail(CoreErrorCode::Cancelled, "Playlist command cancelled");
            auto occurrence = TypeId::mint("occurrence").format();
            auto value = checkedOccurrence(input, occurrence);
            const auto occRid = holdIdentity(db, occurrence);
            saveOccurrence(db, row, occRid, value);
            savePlaylistOccurrenceSidecars(db, occurrence, occRid, input, cancelled);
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
        const auto updateOccurrence = [&](const UpdatePlaylistOccurrence &edit) {
            if (std::ranges::find(order, edit.occurrence) == order.end())
                fail(CoreErrorCode::Rejected, "Playlist occurrence is unavailable");
            const auto occRid = *identityRow(db, edit.occurrence);
            saveOccurrence(db, row, occRid, checkedOccurrence(edit.value, edit.occurrence));
            savePlaylistOccurrenceSidecars(db, edit.occurrence, occRid, edit.value, cancelled);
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
                auto insertion = order.end();
                if (edit.afterOccurrence) {
                    if (fullHistory)
                        fail(CoreErrorCode::Rejected, "Cannot insert tracks into a playlist with full imported history");
                    if (!edit.afterOccurrence->empty() || !order.empty()) {
                        insertion = std::ranges::find(order, *edit.afterOccurrence);
                        if (insertion == order.end()) fail(CoreErrorCode::Rejected, "Playlist anchor is unavailable");
                        ++insertion;
                    }
                }
                append(row, edit.occurrences);
                all.insert(outcome.occurrenceIds.begin(), outcome.occurrenceIds.end());
                order.insert(insertion, outcome.occurrenceIds.begin(), outcome.occurrenceIds.end());
            },
            updateOccurrence,
            [&](const UpdatePlaylistOccurrences &edit) {
                std::set<std::string> seen;
                for (const auto &update : edit.updates) {
                    if (cancelled && cancelled()) fail(CoreErrorCode::Cancelled, "Playlist command cancelled");
                    if (update.playlist != edit.playlist || !seen.insert(update.occurrence).second)
                        fail(CoreErrorCode::Rejected, "Invalid playlist occurrence update");
                    updateOccurrence(update);
                }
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
        if (retire) preserveRetiredInertContext(db, row, id, header, cancelled);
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

enum class QueueMediaContext {
    OccurrenceBody,
    PrivateHints,
};

bool isSecretQueueKey(std::string_view field)
{
    return field == "token" || field == "access_token" || field == "refresh_token"
        || field == "credentials" || field == "authorization" || field == "password";
}

bool containsHttpScheme(std::string_view text)
{
    const auto lower = native::toLowerAscii(text);
    return lower.find("http://") != std::string::npos || lower.find("https://") != std::string::npos;
}

void checkQueueMediaStrict(const Value &value)
{
    if (const auto *text = get<std::string>(&value)) {
        if (containsHttpScheme(*text))
            fail(CoreErrorCode::Rejected, "Stream URLs cannot be saved in queues");
    } else if (const auto *bytes = get<Bytes>(&value)) {
        const std::string_view data(reinterpret_cast<const char *>(bytes->data()), bytes->size());
        if (containsHttpScheme(data))
            fail(CoreErrorCode::Rejected, "Stream URLs cannot be saved in queues");
    } else if (const auto *tag = get<Tag>(&value)) {
        if (tag->item) checkQueueMediaStrict(*tag->item);
    } else if (const auto *map = get<Value::Map>(&value)) {
        for (const auto &[key, entry] : *map) {
            checkQueueMediaStrict(key);
            if (isSecretQueueKey(asText(key)))
                fail(CoreErrorCode::Rejected, "Credentials cannot be saved in queues");
            checkQueueMediaStrict(entry);
        }
    } else if (const auto *array = get<Value::Array>(&value)) {
        for (const auto &entry : *array) checkQueueMediaStrict(entry);
    }
}

void checkQueueDisplayTextField(const Value &entry)
{
    if (get<std::string>(&entry)) return;
    checkQueueMediaStrict(entry);
}

void checkQueueLocalPathField(const Value &entry)
{
    if (const auto *text = get<std::string>(&entry)) {
        if (!text->empty() && text->front() == '/') return;
    }
    checkQueueMediaStrict(entry);
}

void checkQueueMedia(const Value &value, QueueMediaContext context)
{
    const auto *map = get<Value::Map>(&value);
    if (!map) {
        checkQueueMediaStrict(value);
        return;
    }
    for (const auto &[key, entry] : *map) {
        checkQueueMediaStrict(key);
        const auto field = asText(key);
        if (isSecretQueueKey(field))
            fail(CoreErrorCode::Rejected, "Credentials cannot be saved in queues");

        if (context == QueueMediaContext::OccurrenceBody) {
            if (field == "display") {
                if (const auto *displayMap = get<Value::Map>(&entry)) {
                    for (const auto &[dKey, dEntry] : *displayMap) {
                        checkQueueMediaStrict(dKey);
                        const auto dField = asText(dKey);
                        if (isSecretQueueKey(dField))
                            fail(CoreErrorCode::Rejected, "Credentials cannot be saved in queues");
                        if (dField == "title" || dField == "artist" || dField == "album"
                            || dField == "source_attribution") {
                            checkQueueDisplayTextField(dEntry);
                        } else {
                            checkQueueMediaStrict(dEntry);
                        }
                    }
                    continue;
                }
            } else if (field == "extensions") {
                if (const auto *extMap = get<Value::Map>(&entry)) {
                    for (const auto &[eKey, eEntry] : *extMap) {
                        checkQueueMediaStrict(eKey);
                        const auto eField = asText(eKey);
                        if (isSecretQueueKey(eField))
                            fail(CoreErrorCode::Rejected, "Credentials cannot be saved in queues");
                        if (eField == "org.muzaiten") {
                            if (const auto *mztMap = get<Value::Map>(&eEntry)) {
                                for (const auto &[mKey, mEntry] : *mztMap) {
                                    checkQueueMediaStrict(mKey);
                                    const auto mField = asText(mKey);
                                    if (isSecretQueueKey(mField))
                                        fail(CoreErrorCode::Rejected, "Credentials cannot be saved in queues");
                                    if (mField == "queue") {
                                        if (const auto *qMap = get<Value::Map>(&mEntry)) {
                                            for (const auto &[qKey, qEntry] : *qMap) {
                                                checkQueueMediaStrict(qKey);
                                                const auto qField = asText(qKey);
                                                if (isSecretQueueKey(qField))
                                                    fail(CoreErrorCode::Rejected, "Credentials cannot be saved in queues");
                                                if (qField == "albumArtistName") {
                                                    checkQueueDisplayTextField(qEntry);
                                                } else {
                                                    checkQueueMediaStrict(qEntry);
                                                }
                                            }
                                            continue;
                                        }
                                    }
                                    checkQueueMediaStrict(mEntry);
                                }
                                continue;
                            }
                        }
                        checkQueueMediaStrict(eEntry);
                    }
                    continue;
                }
            }
            checkQueueMediaStrict(entry);
        } else {
            if (field == "source_attribution" || field == "supplied_title"
                || field == "supplied_artist" || field == "supplied_album") {
                checkQueueDisplayTextField(entry);
            } else if (field == "local_hint" || field == "parentDir") {
                checkQueueLocalPathField(entry);
            } else {
                checkQueueMediaStrict(entry);
            }
        }
    }
}

Bytes saveQueueHints(const Database &db, RowId occurrenceRid, ByteView hints)
{
    if (hints.empty()) {
        write(db, "DELETE FROM ops_queue_occurrence_hint WHERE occurrence_rid=?1", occurrenceRid);
        return {};
    }
    const auto decoded = decodeRecord(hints);
    if (!get<Value::Map>(&decoded))
        fail(CoreErrorCode::Rejected, "Invalid queue occurrence hints");
    checkQueueMedia(decoded, QueueMediaContext::PrivateHints);
    auto encoded = encodeRecord(decoded);
    if (encoded.size() > 64 * 1024)
        fail(CoreErrorCode::ResourceRefused, "Queue occurrence hints exceed the record limit");
    write(db, R"(INSERT INTO ops_queue_occurrence_hint VALUES(?1,?2)
        ON CONFLICT(occurrence_rid) DO UPDATE SET body=excluded.body)", occurrenceRid, ByteView(encoded));
    return encoded;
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

// Automatic and radio lists that ended before the newest ?1 and still have a
// cursor. Cleaning a list removes its cursor, so each one is looked at once.
constexpr auto settledQueues = R"(FROM (SELECT playlist_rid,current_index FROM ops_queue_doc
    WHERE retired=1 AND role IN ('auto','radio')
    ORDER BY saved_at DESC,playlist_rid DESC LIMIT -1 OFFSET ?1) WHERE current_index>=0)";

// Rows and public IDs of songs that left the queue.
struct EndedSongs {
    void add(RowId row, std::string_view id)
    {
        ids.emplace(row, id);
        rows.emplace(id, row);
    }

    std::unordered_map<RowId, std::string> ids;
    std::unordered_map<std::string, RowId> rows;
};

// The songs that anything besides their own queue refers to. References to an
// identity are declared foreign keys, so the schema names all the columns.
std::set<RowId> referredSongs(const Database &db, const EndedSongs &songs, const std::set<std::string> &mentioned,
    const std::function<bool()> &cancelled)
{
    std::set<RowId> referred;
    const auto name = [&](std::string_view id) {
        if (const auto held = songs.rows.find(std::string(id)); held != songs.rows.end()) referred.insert(held->second);
    };
    for (const auto &id : mentioned) name(id);
    // Records and imported documents also name occurrences in their bodies.
    for (const auto &id : occurrenceMentions(db, "record", cancelled)) name(id);
    std::vector<std::string> imported;
    Query tables(db, "SELECT name FROM sqlite_master WHERE type='table' AND name GLOB 'ops_portable_*'");
    while (tables.next()) imported.emplace_back(tables.text(0));
    for (const auto &table : imported)
        for (const auto &id : occurrenceMentions(db, table, cancelled)) name(id);

    std::vector<std::pair<std::string, std::string>> columns;
    Query keys(db, R"(SELECT t.name,f."from" FROM sqlite_master t JOIN pragma_foreign_key_list(t.name) f
        WHERE t.type='table' AND f."table" IN ('identity','occurrence')
        AND t.name NOT IN ('occurrence','ops_queue_occurrence_hint'))");
    while (keys.next()) columns.emplace_back(keys.text(0), keys.text(1));
    for (const auto &[table, column] : columns) {
        Query used(db, "SELECT \"" + column + "\" FROM \"" + table + "\"");
        for (std::size_t count = 0; used.next(); ++count) {
            if (count % 1024 == 0 && cancelled && cancelled()) fail(CoreErrorCode::Cancelled, "Queue command cancelled");
            if (used.type(0) == SQLITE_TEXT) name(used.text(0));
            else if (used.type(0) == SQLITE_INTEGER && songs.ids.contains(used.integer(0))) referred.insert(used.integer(0));
        }
    }
    return referred;
}

void forgetSongs(const Database &db, const std::vector<RowId> &songs)
{
    for (const auto song : songs) {
        write(db, "DELETE FROM ops_queue_occurrence_hint WHERE occurrence_rid=?1", song);
        write(db, "DELETE FROM occurrence WHERE occurrence_rid=?1", song);
    }
}

// The current queue is one document whose history grows with every change.
// This is the part older than its newest revisions.
struct OldQueueHistory {
    RowId row = 0;
    std::vector<SavedRevision> recent;
    std::vector<RowId> songs; // In the order they were first queued.
};

std::optional<OldQueueHistory> oldQueueHistory(const Database &db, std::size_t keep, EndedSongs &songs,
    const std::function<bool()> &cancelled)
{
    Query queue(db, "SELECT playlist_rid FROM ops_queue_doc WHERE role='current' AND retired=0");
    if (!queue.next()) return std::nullopt;
    OldQueueHistory result;
    result.row = queue.integer(0);
    Order places;
    std::map<std::string, RowId> formers;
    Query held(db, R"(SELECT o.occurrence_rid,i.public_id,o.current FROM occurrence o JOIN identity i ON i.rid=o.occurrence_rid
        WHERE o.playlist_rid=?1 ORDER BY o.current DESC,o.place,i.public_id)", result.row);
    while (held.next()) {
        places.emplace_back(held.text(1));
        if (!held.integer(2)) formers.emplace(places.back(), held.integer(0));
    }
    Query rows(db, "SELECT kind,body FROM playlist_history WHERE playlist_rid=?1 ORDER BY seq", result.row);
    while (rows.next()) {
        if (cancelled && cancelled()) fail(CoreErrorCode::Cancelled, "Queue command cancelled");
        if (rows.text(0) != "revision") return std::nullopt;
        auto body = decodeRecord(rows.bytes(1));
        auto order = decodeOrder(body, result.recent.empty() ? Order{} : result.recent.back().order, places);
        result.recent.push_back({std::move(body), std::move(order)});
    }
    if (result.recent.size() <= keep) return std::nullopt;
    const auto split = result.recent.end() - static_cast<std::ptrdiff_t>(keep);
    for (auto kept = split; kept != result.recent.end(); ++kept)
        for (const auto &id : kept->order) formers.erase(id);
    for (auto old = result.recent.begin(); old != split; ++old) {
        for (const auto &id : old->order) {
            const auto former = formers.find(id);
            if (former == formers.end()) continue;
            songs.add(former->second, id);
            result.songs.push_back(former->second);
            formers.erase(former);
        }
    }
    result.recent.erase(result.recent.begin(), split);
    return result;
}

// Replaces the old part with one order that holds the songs that stay. Every
// song has to be in some order, because a recovery copy defines only those.
void replaceOldHistory(const Database &db, OldQueueHistory &queue, const EndedSongs &songs,
    const std::vector<RowId> &kept, const std::function<bool()> &cancelled)
{
    Order opening;
    for (const auto song : kept) opening.push_back(songs.ids.at(song));
    auto body = object();
    setMember(body, "id", stringValue(TypeId::mint("revision").format()));
    setMember(body, "at", number(static_cast<std::uint64_t>(nowEpochSeconds())));
    setMember(body, "cause", stringValue("snapshot"));
    queue.recent.insert(queue.recent.begin(), {std::move(body), std::move(opening)});

    std::map<std::string, std::size_t> places;
    Query held(db, R"(SELECT i.public_id FROM occurrence o JOIN identity i ON i.rid=o.occurrence_rid
        WHERE o.playlist_rid=?1 ORDER BY o.current DESC,o.place,i.public_id)", queue.row);
    while (held.next()) places.emplace(held.text(0), places.size());
    write(db, "DELETE FROM playlist_history WHERE playlist_rid=?1", queue.row);
    const Order empty;
    const Order *previous = &empty;
    for (std::size_t seq = 0; seq < queue.recent.size(); ++seq) {
        if (cancelled && cancelled()) fail(CoreErrorCode::Cancelled, "Queue command cancelled");
        auto &saved = queue.recent[seq];
        setMember(saved.body, "order", encodeOrder(saved.order, *previous, places));
        checkRecordShape(RecordKind::Revision, saved.body, Carrier::Mzt, ValueProfile::Muzaiten);
        const auto bytes = encodeRecord(saved.body);
        write(db, "INSERT INTO playlist_history VALUES(?1,?2,'revision',?3,?4)", queue.row,
            static_cast<RowId>(seq), textMember(saved.body, "id"), ByteView(bytes));
        previous = &saved.order;
    }
}

// Deletes songs that left the queue long ago and that nothing refers to. A song
// that was played stays, because a library with a listen that names a missing
// occurrence can't be restored. Documents and identities stay as well: recovery
// chains protect them, and the ID of a deleted song must never name another one.
void forgetEndedQueues(const Database &db, const ForgetEndedQueues &edit, const std::function<bool()> &cancelled)
{
    if (!edit.keep) fail(CoreErrorCode::Rejected, "The newest queue change has to stay");
    EndedSongs songs;
    std::vector<std::pair<RowId, std::vector<RowId>>> lists;
    Query older(db, std::string("SELECT playlist_rid ") + settledQueues, static_cast<RowId>(edit.keep));
    while (older.next()) {
        auto &[row, held] = lists.emplace_back(older.integer(0), std::vector<RowId>{});
        Query rows(db, R"(SELECT o.occurrence_rid,i.public_id FROM occurrence o JOIN identity i ON i.rid=o.occurrence_rid
            WHERE o.playlist_rid=?1 ORDER BY o.current DESC,o.place,i.public_id)", row);
        while (rows.next()) {
            held.push_back(rows.integer(0));
            songs.add(rows.integer(0), rows.text(1));
        }
    }
    auto queue = oldQueueHistory(db, edit.keep, songs, cancelled);
    if (lists.empty() && !queue) return;
    const auto referred = referredSongs(db, songs, edit.mentioned, cancelled);
    const auto split = [&](const std::vector<RowId> &held) {
        std::pair<std::vector<RowId>, std::vector<RowId>> result;
        for (const auto song : held) (referred.contains(song) ? result.first : result.second).push_back(song);
        return result;
    };

    if (queue) {
        const auto [kept, gone] = split(queue->songs);
        forgetSongs(db, gone);
        replaceOldHistory(db, *queue, songs, kept, cancelled);
    }
    for (const auto &[row, held] : lists) {
        if (cancelled && cancelled()) fail(CoreErrorCode::Cancelled, "Queue command cancelled");
        write(db, "UPDATE ops_queue_doc SET current_index=-1,play_next_index=-1 WHERE playlist_rid=?1", row);
        const auto [kept, gone] = split(held);
        if (gone.empty()) continue;
        // The old order gives places to songs that are gone.
        write(db, "DELETE FROM playlist_history WHERE playlist_rid=?1", row);
        write(db, "UPDATE occurrence SET current=0,place=NULL WHERE playlist_rid=?1", row);
        forgetSongs(db, gone);
        Order order;
        for (const auto song : kept) {
            write(db, "UPDATE occurrence SET current=1,place=?2 WHERE occurrence_rid=?1",
                song, static_cast<RowId>(order.size()));
            order.push_back(songs.ids.at(song));
        }
        Query document(db, "SELECT header FROM playlist WHERE playlist_rid=?1", row);
        if (!document.next()) fail(CoreErrorCode::Storage, "Queue document is unavailable");
        auto header = decodeRecord(document.bytes(0));
        const std::set<std::string> all(order.begin(), order.end());
        saveRevision(db, row, header, std::move(order), {}, all, true, false, cancelled);
    }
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
    std::vector<CatalogueItem> entryRecords;
    std::optional<std::string> writerOrigin;
    std::uint64_t nowMs = 0;
    for (const auto &input : inputs) {
        if (cancelled && cancelled()) fail(CoreErrorCode::Cancelled, "Queue command cancelled");
        auto occurrence = current ? input.id : std::string{};
        if (!occurrence.empty()) checkIdentity(occurrence, "occurrence");
        if (occurrence.empty() || seen.contains(occurrence)
            || (!all.contains(occurrence) && identityRow(db, occurrence))) {
            occurrence = TypeId::mint("occurrence").format();
        }
        const auto value = checkedOccurrence(input.value, occurrence);
        checkQueueMedia(value, QueueMediaContext::OccurrenceBody);
        const auto occRid = holdIdentity(db, occurrence);
        saveOccurrence(db, row, occRid, value);
        (void)saveQueueHints(db, occRid, input.privateHints);
        if (input.value.entryProvenance && !input.value.entryProvenance->act.empty()) {
            if (!writerOrigin) {
                writerOrigin = readInstallation(db).writerOrigin;
                nowMs = static_cast<std::uint64_t>(std::max<std::int64_t>(1, nowEpochMilliseconds()));
            }
            appendEntryProvenanceRecord(db, *writerOrigin, nowMs,
                occurrence, occRid, *input.value.entryProvenance, entryRecords);
        }
        seen.insert(occurrence);
        all.insert(occurrence);
        order.push_back(std::move(occurrence));
    }
    if (!entryRecords.empty())
        acceptOccurrenceSidecars(db, *writerOrigin, entryRecords, cancelled);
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

void appendCurrentQueue(const Database &db, const AppendQueueOccurrences &edit, CoreCommandOutcome &outcome,
    const std::function<bool()> &cancelled)
{
    if (edit.extension.empty() || edit.occurrences.empty() || edit.occurrences.size() > 200)
        fail(CoreErrorCode::Rejected, "Invalid queue append command");
    for (const auto &listing : edit.listingIds) {
        if (!listingOwnedBy(db, edit.extension, edit.connection, listing, edit.allowedServices))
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
        metadata.savedAt = nowEpochSeconds();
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
        auto value = checkedOccurrence(input.value, occurrence);
        checkQueueMedia(value, QueueMediaContext::OccurrenceBody);
        bool boundPublicListing = false;
        if (const auto bound = textMember(value, "bound_to"); !bound.empty() && prefix(bound) == "listing") {
            if (!listingOwnedBy(db, edit.extension, edit.connection, bound, edit.allowedServices))
                fail(CoreErrorCode::Rejected, "scope_denied");
            Query lst(db, R"(SELECT r.body FROM identity i JOIN entity e USING(rid) JOIN record r USING(rid)
                WHERE i.public_id=?1 AND e.kind='listing')", bound);
            if (lst.next()) {
                const auto lstBody = decodeRecord(lst.bytes(0));
                boundPublicListing = textMember(lstBody, "scope") == "public";
            }
        }
        if (boundPublicListing) {
            eraseMember(value, "connection");
        } else if (const auto conn = textMember(value, "connection"); !conn.empty()) {
            Query heldConn(db, "SELECT 1 FROM identity i JOIN record r ON r.rid=i.rid "
                "WHERE i.public_id=?1 AND r.kind='connection' LIMIT 1", conn);
            if (!heldConn.next()) eraseMember(value, "connection");
        }
        Bytes privateHints = input.privateHints;
        if (boundPublicListing && !privateHints.empty()) {
            auto decodedHints = decodeRecord(privateHints);
            eraseMember(decodedHints, "extension_connection");
            privateHints = encodeRecord(decodedHints);
        }
        const auto occRid = holdIdentity(db, occurrence);
        auto savedBody = saveOccurrence(db, row, occRid, value);
        auto savedHints = saveQueueHints(db, occRid, privateHints);
        outcome.committedQueueAppend.push_back({std::move(savedBody), -1, std::move(savedHints)});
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

std::set<std::string> occurrenceMentions(const Database &db, std::string_view table,
    const std::function<bool()> &cancelled)
{
    // A public occurrence ID is this prefix and 26 characters of base 32.
    constexpr std::string_view prefix = "occurrence_";
    constexpr std::size_t length = prefix.size() + 26;
    std::set<std::string> found;
    std::vector<std::string> columns;
    Query fields(db, "SELECT name FROM pragma_table_info(?1)", table);
    while (fields.next()) columns.emplace_back(fields.text(0));
    for (const auto &column : columns) {
        Query cells(db, "SELECT CAST(\"" + column + "\" AS BLOB) FROM \"" + std::string(table)
            + "\" WHERE typeof(\"" + column + "\") IN ('text','blob')");
        for (std::size_t count = 0; cells.next(); ++count) {
            if (count % 1024 == 0 && cancelled && cancelled()) fail(CoreErrorCode::Cancelled, "Reference scan cancelled");
            const auto cell = cells.bytes(0);
            const std::string_view text(reinterpret_cast<const char *>(cell.data()), cell.size());
            for (auto at = text.find(prefix); at != text.npos; at = text.find(prefix, at + prefix.size()))
                if (text.size() - at >= length) found.emplace(text.substr(at, length));
        }
    }
    return found;
}

std::size_t settledQueueCount(const Database &db, std::size_t keep)
{
    if (!Query(db, "SELECT 1 FROM sqlite_master WHERE name='ops_queue_doc'").next()) return 0;
    Query lists(db, std::string("SELECT count(*) ") + settledQueues, static_cast<RowId>(keep));
    // The opening order of a cleaned queue isn't due again.
    Query orders(db, R"(SELECT max(0,count(*)-1-?1) FROM playlist_history JOIN ops_queue_doc USING(playlist_rid)
        WHERE role='current' AND retired=0)", static_cast<RowId>(keep));
    return static_cast<std::size_t>((lists.next() ? lists.integer(0) : 0) + (orders.next() ? orders.integer(0) : 0));
}

void projectReplayedQueueAppend(const Database &db, CoreCommandOutcome &outcome)
{
    if (!outcome.playlistId) return;
    Query current(db, R"(SELECT d.playlist_rid,d.queue_key FROM ops_queue_doc d JOIN identity i ON i.rid=d.playlist_rid
        WHERE d.role='current' AND d.retired=0 AND i.public_id=?1)", *outcome.playlistId);
    if (!current.next()) return;
    outcome.committedQueueKey = current.text(1);
    std::map<RowId, std::pair<Bytes, Bytes>> byPlace;
    for (const auto &id : outcome.occurrenceIds) {
        Query row(db, R"(SELECT o.place,o.body,h.body FROM occurrence o JOIN identity i ON i.rid=o.occurrence_rid
            LEFT JOIN ops_queue_occurrence_hint h ON h.occurrence_rid=o.occurrence_rid
            WHERE i.public_id=?1 AND o.playlist_rid=?2 AND o.current=1)", id, current.integer(0));
        if (row.next()) {
            const auto body = row.bytes(1);
            const auto hints = row.bytes(2);
            byPlace.emplace(row.integer(0), std::pair{Bytes(body.begin(), body.end()), Bytes(hints.begin(), hints.end())});
        }
    }
    for (auto &[place, entry] : byPlace)
        outcome.committedQueueAppend.push_back({std::move(entry.first), place, std::move(entry.second)});
}

Bytes queueFingerprint(const QueueCommand &command, std::optional<std::uint64_t> frontier)
{
    auto body = object();
    setMember(body, "operation", number(command.body.index()));
    if (frontier) setMember(body, "frontier", number(*frontier));
    const auto encodeQueueOccurrence = [](const QueueOccurrenceInput &input) -> Value {
        Value::Array encoded;
        encoded.push_back(stringValue(input.id));
        encoded.push_back(Value{input.value.body});
        if (!input.privateHints.empty()) encoded.push_back(Value{input.privateHints});
        if (input.value.entryProvenance) {
            auto prov = object();
            setMember(prov, "act", stringValue(input.value.entryProvenance->act));
            if (input.value.entryProvenance->via)
                setMember(prov, "via", stringValue(*input.value.entryProvenance->via));
            if (input.value.entryProvenance->run)
                setMember(prov, "run", stringValue(*input.value.entryProvenance->run));
            encoded.push_back(std::move(prov));
        }
        return Value{std::move(encoded)};
    };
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
            for (const auto &input : edit.occurrences) values.push_back(encodeQueueOccurrence(input));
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
        } else if constexpr (std::is_same_v<T, ForgetEndedQueues>) {
            setMember(body, "keep", number(edit.keep));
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
            for (const auto &input : edit.occurrences) values.push_back(encodeQueueOccurrence(input));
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
        [&](const ForgetEndedQueues &edit) { forgetEndedQueues(db, edit, cancelled); },
    }, command.body);
    outcome.queueChanged = true;
    outcome.queueSnapshotsChanged = !std::holds_alternative<ReplaceCurrentQueue>(command.body)
        && !std::holds_alternative<UpdateQueueCursor>(command.body)
        && !std::holds_alternative<AppendQueueOccurrences>(command.body);
    outcome.acceptedFrontier = commitFrontier(db, true);
    return outcome;
}

std::vector<CoreQueueDocument> readQueues(const Database &db, std::string_view role, std::string_view key,
    bool hasQueueHints)
{
    constexpr auto kSelectPrefix =
        "SELECT q.playlist_rid,i.public_id,q.role,q.queue_key,q.name,q.current_index,q.play_next_index,"
        "q.source_kind,coalesce(q.source_playlist,''),q.source_name,q.saved_at,q.radio_session,q.ring_seq "
        "FROM ops_queue_doc q JOIN identity i ON i.rid=q.playlist_rid ";
    std::optional<Query> documents;
    if (role == "current") {
        documents.emplace(db, std::string(kSelectPrefix)
            + "WHERE q.retired=0 AND q.role='current'");
    } else if (!role.empty()) {
        documents.emplace(db, std::string(kSelectPrefix)
            + "WHERE q.retired=0 AND q.role=?1 "
              "ORDER BY q.saved_at DESC,q.ring_seq DESC,q.playlist_rid DESC", role);
    } else if (!key.empty()) {
        documents.emplace(db, std::string(kSelectPrefix)
            + "WHERE q.retired=0 AND (q.queue_key=?1 OR q.playlist_rid=(SELECT rid FROM identity WHERE public_id=?1)) "
              "ORDER BY q.saved_at DESC,q.ring_seq DESC,q.playlist_rid DESC", key);
    } else {
        documents.emplace(db, std::string(kSelectPrefix)
            + "WHERE q.retired=0 AND q.role IN ('saved','auto','radio') "
              "ORDER BY q.saved_at DESC,q.ring_seq DESC,q.playlist_rid DESC");
    }
    std::vector<CoreQueueDocument> result;
    while (documents->next()) {
        const auto text = [&](int column) { return std::string(documents->text(column)); };
        QueueMetadata metadata{text(3), text(4), documents->integer(5), documents->integer(6),
            text(7), text(8), text(9), documents->integer(10), text(11)};
        CoreQueueDocument document{text(1), text(2), std::move(metadata), documents->integer(12), {}};
        Query rows(db, hasQueueHints
                ? R"(SELECT o.occurrence_rid,o.place,o.body,h.body FROM occurrence o
                    LEFT JOIN ops_queue_occurrence_hint h ON h.occurrence_rid=o.occurrence_rid
                    WHERE o.playlist_rid=?1 AND o.current=1 ORDER BY o.place)"
                : "SELECT occurrence_rid,place,body,NULL FROM occurrence WHERE playlist_rid=?1 AND current=1 ORDER BY place",
            documents->integer(0));
        while (rows.next()) {
            const auto hints = rows.bytes(3);
            document.occurrences.push_back({rows.integer(0), rows.integer(1), decodeRecord(rows.bytes(2)),
                hints.empty() ? Value{} : decodeRecord(hints)});
        }
        result.push_back(std::move(document));
    }
    return result;
}

} // namespace muzaiten::domain::detail

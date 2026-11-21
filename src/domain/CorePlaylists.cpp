#include "domain/CorePlaylists.h"

#include "domain/CoreGraph.h"
#include "musicdata/ReaderRules.h"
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

void saveOccurrence(const Database &db, RowId playlist, RowId occurrence, const Value &value)
{
    const auto reference = [&](std::string_view field) -> std::optional<RowId> {
        const auto id = textMember(value, field);
        if (id.empty()) return std::nullopt;
        return holdIdentity(db, id);
    };
    const auto bytes = encodeRecord(value);
    write(db, R"(INSERT INTO occurrence VALUES(?1,?2,0,NULL,?3,?4,?5,?6)
        ON CONFLICT(occurrence_rid) DO UPDATE SET recording_rid=excluded.recording_rid,
        bound_to_rid=excluded.bound_to_rid,status=excluded.status,body=excluded.body)",
        occurrence, playlist, reference("recording"), reference("bound_to"), textMember(value, "status"), ByteView(bytes));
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

    setMember(header, "revision", stringValue(revision));
    setMember(header, "updated_at", number(now));
    checkRecordShape(RecordKind::Header, header, Carrier::Mzt, ValueProfile::Muzaiten);
    const auto bytes = encodeRecord(header);
    write(db, "UPDATE playlist SET retired=?2,current_revision=?3,updated_at=?4,header=?5 WHERE playlist_rid=?1",
        row, RowId(retire), revision, RowId(now), ByteView(bytes));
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
        auto header = object();
        setMember(header, "format", stringValue("mzt"));
        setMember(header, "version", number(1));
        setMember(header, "draft", number(4));
        setMember(header, "profile", stringValue("private"));
        setMember(header, "playlist", stringValue(id));
        setMember(header, "kind", stringValue("playlist"));
        setMember(header, "name", stringValue(create->name));
        setMember(header, "description", stringValue(create->description));
        setMember(header, "ordering", stringValue(create->ordering));
        setMember(header, "visibility", stringValue(create->visibility));
        setMember(header, "collaborative", Value{create->collaborative});
        setMember(header, "voting", Value{create->voting});
        setMember(header, "created_at", number(QDateTime::currentSecsSinceEpoch()));
        setMember(header, "history", stringValue("orders"));
        setMember(header, "extensions", object());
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
            [&](const RestorePlaylistOccurrences &edit) { checkOrder(edit.order, false); order = edit.order; },
        }, command.body);
        if (order != original) {
            write(db, "UPDATE occurrence SET current=0,place=NULL WHERE playlist_rid=?1 AND current=1", row);
            for (std::size_t place = 0; place < order.size(); ++place)
                write(db, "UPDATE occurrence SET current=1,place=?2 WHERE occurrence_rid=?1",
                    *identityRow(db, order[place]), static_cast<RowId>(place));
        }
        saveRevision(db, row, header, std::move(order), oldPlaces, all, retire,
            std::holds_alternative<RestorePlaylistOccurrences>(command.body), cancelled);
        outcome.playlistId = std::string(id);
    }
    outcome.playlistChanged = true;
    outcome.acceptedFrontier = commitFrontier(db, true);
    return outcome;
}

} // namespace muzaiten::domain::detail

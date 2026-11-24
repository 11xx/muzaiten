#include "domain/PortableExport.h"

#include "domain/DomainCoordinator.h"
#include "domain/CoreGraph.h"
#include "domain/PairProtocol.h"
#include "musicdata/ReaderRules.h"
#include "musicdata/SharingProjection.h"
#include "musicdata/TypeId.h"

#include <algorithm>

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
    setMember(header, "draft", number(4));
    setMember(header, "profile", stringValue("private"));
    setMember(header, "generation", stringValue(TypeId::mint("generation").format()));
    setMember(header, "origin", stringValue(origin));
    return header;
}

bool privateOperationalField(const Value &value)
{
    if (const auto *map = get<Value::Map>(&value)) {
        return std::ranges::any_of(*map, [](const auto &entry) {
            return oneOf(asText(entry.first), "access_token|refresh_token|authorization|password|credentials|credential|lease_id")
                || privateOperationalField(entry.second);
        });
    }
    if (const auto *array = get<Value::Array>(&value))
        return std::ranges::any_of(*array, privateOperationalField);
    if (const auto *tag = get<Tag>(&value); tag && tag->item)
        return privateOperationalField(*tag->item);
    return false;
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
            Artwork, Collection, Member, History, Listen, Evidence, Link, Annotation, Ext}) {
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

ExportNames privateOrigins(const Database &core, TransformContext &context)
{
    ExportNames ids(&context.memory);
    Query rows(core, "SELECT body FROM record WHERE kind='link'");
    while (rows.next()) {
        context.checkpoint();
        const auto body = decodeRecord(rows.bytes(0));
        if (const auto id = textMember(body, "private_derived"); !id.empty()) ids.emplace(id);
    }
    return ids;
}

void addOrder(const Database &core, RowId playlist, bool hasHistory, TransformRecords &records, TransformContext &context)
{
    Query places(core, R"(SELECT current,body FROM occurrence o JOIN identity i ON i.rid=o.occurrence_rid
        WHERE playlist_rid=?1 AND (current=1 OR ?2) ORDER BY current DESC,place,i.public_id)", playlist, RowId(hasHistory));
    while (places.next())
        add(records, places.integer(0) ? Occurrence : Former, decodeRecord(places.bytes(1)), context);
    Query revisions(core, "SELECT kind,body FROM playlist_history WHERE playlist_rid=?1 ORDER BY seq", playlist);
    while (revisions.next())
        add(records, recordKind(revisions.text(0)), decodeRecord(revisions.bytes(1)), context);
}

Value playlistHeader(const Database &core, std::string_view id, RowId &row)
{
    checkIdentity(id, "playlist");
    Query current(core, R"(SELECT p.playlist_rid,p.header FROM identity i JOIN playlist p ON p.playlist_rid=i.rid
        WHERE i.public_id=?1 AND p.retired=0)", id);
    if (!current.next()) fail(CoreErrorCode::Unheld, "Portable playlist is unavailable");
    row = current.integer(0);
    return decodeRecord(current.bytes(1));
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
        auto header = decodeRecord(playlists.bytes(2));
        for (const auto field : {"format", "version", "draft", "profile", "origin", "projection", "requires"})
            eraseMember(header, field);
        if (playlists.integer(1)) {
            setMember(header, "retired", Value{true});
            eraseMember(header, "history");
        }
        const bool hasHistory = get<std::string>(member(header, "history")) != nullptr;
        add(records, Section, std::move(header), context);
        if (!playlists.integer(1)) addOrder(core, playlists.integer(0), hasHistory, records, context);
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
    options.reader.cancelled = options.cancelled;
    TransformContext context(options);
    TransformRecords records(&context.memory);
    ExportNames knownDerived(&context.memory);
    if (command.sharing) knownDerived = privateOrigins(core, context);
    addPassage(core, history, command.carrier, records, context);
    Value header;
    if (command.carrier == Carrier::Mzt) {
        RowId row = 0;
        header = playlistHeader(core, command.selection, row);
        // MZT places and history controls precede extension records.
        TransformRecords extensions(&context.memory);
        while (!records.empty() && records.back().kind == Ext) {
            extensions.push_back(std::move(records.back()));
            records.pop_back();
        }
        addOrder(core, row, get<std::string>(member(header, "history")) != nullptr, records, context);
        records.insert(records.end(), std::make_move_iterator(extensions.begin()), std::make_move_iterator(extensions.end()));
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
        header = privateHeader(Carrier::Mhm, installation.writerOrigin);
        setMember(header, "selection", historyScope(listeners, histories));
        describePrivateHistory(header, records, context);
    } else {
        header = privateHeader(Carrier::Mlb, installation.writerOrigin);
        sortExtensions(records, context);
        addSections(core, records, context);
        bundleInventory(header, records, command.sharing, context);
    }

    if (command.sharing) {
        projectSharingRecords(command.carrier, header, records, {}, knownDerived, context);
        if (command.carrier == Carrier::Mlb) {
            rehashBundleSections(records, context);
            bundleInventory(header, records, true, context);
        }
    } else if (command.carrier != Carrier::Mlb)
        sortExtensions(records, context);
    requireRule(!privateOperationalField(header), "PRIV-OPERATIONAL-PAYLOAD");
    for (const auto &record : records) {
        context.checkpoint();
        requireRule(!privateOperationalField(decodeNamed(record.bytes, context).second), "PRIV-OPERATIONAL-PAYLOAD");
    }
    writeCheckedDocument(command.carrier, header, records, command.file, context, command.sharing);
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

#include "AdapterStore.h"

#include "AdapterDatabase.h"
#include "AdapterIndex.h"
#include "RecordReferences.h"
#include "TransformRecords.h"
#include "TypeId.h"

#include <algorithm>
#include <set>

namespace muzaiten::musicdata {
namespace {

using enum RecordKind;
using Name = std::pmr::string;
using Names = std::pmr::set<Name, std::less<>>;
using RowId = sqlite3_int64;

Bytes mediaForPlaylist(Value &held, ByteView original, TransformContext &context)
{
    const auto [kind, source] = decodeNamed(original, context);
    std::pmr::set<std::string_view> tracks(&context.memory);
    releaseTracks(held, [&](const Value &track) { tracks.insert(textMember(track, "id")); });
    bool needsSource = false;
    releaseTracks(source, [&](const Value &track) { needsSource |= !tracks.contains(textMember(track, "id")); });
    if (!needsSource)
        return {};
    // The source can name a track that another observation of this release
    // did not carry. Its nested identities must remain available in MZT.
    setMember(held, "media", decodeRecord(encodeRecord(*member(source, "media")),
        context.options.reader.structure.recordValueBudget));
    return encodeNamed(kind, held);
}

class PlaylistExport {
public:
    PlaylistExport(AdapterDatabase &database, TransformContext &transform, std::string_view id)
        : records(&transform.memory), db(database), context(transform), playlist(id),
          identities(&context.memory), alternates(&context.memory), placeRecordings(&context.memory) {}

    void collect(RowId document, const Value &header, bool sharing);
    TransformRecords records;

private:
    void add(RecordKind kind, ByteView raw, ByteView alternate = {});
    void index(RecordKind kind, const Value &body, std::size_t index);
    bool dependency(std::string_view id);
    bool resolve(RecordKind kind, const Value &body);
    void resolveAll();
    void selectConnected(const Value &header);
    Names includePlaceOrigins();
    void order();

    AdapterDatabase &db;
    TransformContext &context;
    std::string_view playlist;
    static constexpr auto missing = static_cast<std::size_t>(-1);
    std::pmr::map<Name, std::size_t, std::less<>> identities;
    std::pmr::map<std::size_t, std::pmr::vector<std::uint8_t>> alternates;
    Names placeRecordings;
};

void PlaylistExport::index(RecordKind kind, const Value &body, std::size_t i)
{
    const auto put = [&](std::string_view id) {
        if (!id.empty())
            identities.insert_or_assign(Name(id, &context.memory), i);
    };
    put(textMember(body, "id"));
    if (kind == Occurrence || kind == Former) {
        const auto recording = textMember(body, "recording");
        if (!recording.empty())
            placeRecordings.emplace(recording);
    }
    if (kind == Release)
        releaseTracks(body, [&](const Value &track) { put(textMember(track, "id")); });
    if (kind == Trace)
        for (const auto &episode : items(member(body, "episodes")))
            put(textMember(episode, "id"));
}

void PlaylistExport::add(RecordKind kind, ByteView raw, ByteView alternate)
{
    const auto [name, body] = decodeNamed(raw, context);
    index(kind, body, records.size());
    if (!alternate.empty() && !std::ranges::equal(raw, alternate))
        alternates.try_emplace(records.size(), alternate.begin(), alternate.end());
    records.emplace_back(kind, raw, &context.memory);
}

bool PlaylistExport::dependency(std::string_view id)
{
    if (id == playlist)
        return true;
    if (const auto held = identities.find(id); held != identities.end())
        return held->second != missing;
    AdapterQuery candidate(db, "SELECT raw FROM holdings WHERE key=COALESCE("
        "(SELECT owner FROM identities WHERE id=?1 AND kind='track'),?1)");
    candidate.bind(1, id);
    if (candidate.next()) {
        const auto raw = candidate.bytes(0);
        const auto [kind, body] = decodeNamed(raw, context);
        if (kind >= Artist && kind <= Mark) {
            // The owning release may already be present with a different
            // carried track list. One export can carry only one release body.
            if (!identities.contains(textMember(body, "id"))) {
                add(kind, raw);
                if (identities.contains(id))
                    return true;
            }
        }
    }
    identities.emplace(Name(id, &context.memory), missing);
    return false;
}

bool PlaylistExport::resolve(RecordKind kind, const Value &body)
{
    bool complete = true;
    recordReferences(Carrier::Mzt, kind, body, [&](std::string_view target, ReferenceSlot slot) {
        if (slot != ReferenceSlot::Alias)
            complete &= dependency(target);
    });
    return complete;
}

void PlaylistExport::resolveAll()
{
    // A filled assertion can require context outside the playlist's carrier
    // (for example a listen). In that case use its original MZT observation.
    std::pmr::vector<bool> refused(&context.memory);
    for (std::size_t i = 0; i < records.size(); ++i) {
        context.checkpoint();
        const auto [kind, body] = decodeNamed(records[i].bytes, context);
        bool admitted = resolve(kind, body);
        if (!admitted) {
            if (const auto alternate = alternates.find(i); alternate != alternates.end()) {
                const auto [oldKind, previous] = decodeNamed(alternate->second, context);
                if ((admitted = resolve(oldKind, previous)))
                    records[i].replace(alternate->second);
            }
        }
        refused.push_back(!admitted);
    }

    // A row can refer to another candidate that was excluded later in the
    // walk. Propagate those exclusions along required edges before projecting.
    struct Dependant { std::size_t index; bool alias; };
    std::pmr::multimap<std::size_t, Dependant> referredBy(&context.memory);
    std::pmr::vector<unsigned> aliasEndpoints(records.size(), 0, &context.memory);
    std::pmr::vector<std::size_t> work(&context.memory);
    for (std::size_t i = 0; i < records.size(); ++i) {
        context.checkpoint();
        if (refused[i]) {
            work.push_back(i);
            continue;
        }
        const auto [kind, body] = decodeNamed(records[i].bytes, context);
        bool alias = false;
        recordReferences(Carrier::Mzt, kind, body, [&](std::string_view target, ReferenceSlot slot) {
            const bool endpoint = slot == ReferenceSlot::Alias;
            alias |= endpoint;
            if (target == playlist) {
                aliasEndpoints[i] += endpoint;
            } else if (const auto it = identities.find(target); it != identities.end() && it->second != missing) {
                referredBy.emplace(it->second, Dependant{i, endpoint});
                aliasEndpoints[i] += endpoint;
            }
        });
        if (alias && aliasEndpoints[i] == 0) {
            refused[i] = true;
            work.push_back(i);
        }
    }
    while (!work.empty()) {
        context.checkpoint();
        const auto rejected = work.back();
        work.pop_back();
        const auto [begin, end] = referredBy.equal_range(rejected);
        for (auto it = begin; it != end; ++it) {
            const auto [index, alias] = it->second;
            if (!refused[index] && (!alias || --aliasEndpoints[index] == 0)) {
                refused[index] = true;
                work.push_back(index);
            }
        }
    }
    std::size_t i = 0;
    std::erase_if(records, [&](const TransformRecord &record) {
        const bool omit = refused[i++];
        requireRule(!omit || (record.kind != Occurrence && record.kind != Former), "ADAPTER-PLAYLIST-CLOSURE");
        return omit;
    });
}

void PlaylistExport::selectConnected(const Value &header)
{
    std::pmr::vector<ByteView> views(&context.memory);
    for (const auto &record : records)
        views.emplace_back(record.bytes);
    std::pmr::vector<std::uint8_t> selected(views.size(), &context.memory);
    selectProjectionRecords(Carrier::Mzt, header, context.options.reader, views, selected,
        [&] { context.checkpoint(); });
    std::size_t i = 0;
    std::erase_if(records, [&](const TransformRecord &record) {
        return !selected[i++] && (record.kind < Occurrence || record.kind > Binding);
    });
}

Names PlaylistExport::includePlaceOrigins()
{
    Names flagged(&context.memory);
    if (placeRecordings.empty())
        return flagged;
    AdapterQuery links(db, "SELECT h.raw FROM holding_index i JOIN holdings h USING(key) "
        "WHERE i.anchor=?1 AND i.role=?2");
    for (const auto &recording : placeRecordings) {
        links.bind(1, recording);
        links.bind(2, static_cast<RowId>(HoldingRole::PrivateOrigin));
        while (links.next()) {
            context.checkpoint();
            const auto raw = links.bytes(0);
            const auto [kind, body] = decodeNamed(raw, context);
            flagged.emplace(recording);
            if (!identities.contains(textMember(body, "id")))
                add(kind, raw);
        }
        links.reset();
    }
    return flagged;
}

void PlaylistExport::order()
{
    struct Key {
        std::size_t index;
        unsigned rank;
        Name id;
    };
    std::pmr::vector<Key> keys(&context.memory);
    for (std::size_t i = 0; i < records.size(); ++i) {
        const auto [kind, body] = decodeNamed(records[i].bytes, context);
        const auto rank = kind == Ext ? static_cast<unsigned>(Binding) + 1 : static_cast<unsigned>(kind);
        keys.push_back({i, rank, Name(kind < Ext ? textMember(body, "id") : "", &context.memory)});
    }
    std::ranges::sort(keys, [](const Key &a, const Key &b) {
        return std::tie(a.rank, a.id, a.index) < std::tie(b.rank, b.id, b.index);
    });
    TransformRecords ordered(&context.memory);
    ordered.reserve(records.size());
    for (const auto &key : keys)
        ordered.push_back(std::move(records[key.index]));
    records.swap(ordered);
    sortExtensions(records, context);
}

void PlaylistExport::collect(RowId document, const Value &header, bool sharing)
{
    AdapterQuery rows(db, "SELECT s.kind,coalesce(p.raw,s.raw),s.raw FROM source_records s "
        "LEFT JOIN places p ON p.playlist=?1 AND p.id=s.id AND s.kind=?2 "
        "WHERE document=?3 AND s.kind BETWEEN ?2 AND ?4 ORDER BY position");
    rows.bind(1, playlist);
    rows.bind(2, static_cast<RowId>(Occurrence));
    rows.bind(3, document);
    rows.bind(4, static_cast<RowId>(sharing ? Occurrence : Binding));
    while (rows.next()) {
        context.checkpoint();
        add(static_cast<RecordKind>(rows.integer(0)), rows.bytes(1), rows.bytes(2));
    }
    AdapterQuery shared(db, "SELECT h.raw,p.raw FROM playlist_records p "
        "JOIN holdings h USING(key) WHERE p.playlist=?1");
    shared.bind(1, playlist);
    while (shared.next()) {
        context.checkpoint();
        auto [kind, body] = decodeNamed(shared.bytes(0), context);
        const auto raw = shared.bytes(0), original = shared.bytes(1);
        const auto selected = kind == Release && !std::ranges::equal(raw, original)
            ? mediaForPlaylist(body, original, context) : Bytes{};
        add(kind, selected.empty() ? raw : ByteView(selected), original);
    }
    // A downstream projector only knows the provenance carried in this file.
    auto requiredOrigins = sharing ? Names(&context.memory) : includePlaceOrigins();
    resolveAll();
    selectConnected(header);
    for (const auto &record : records) {
        if (requiredOrigins.empty())
            break;
        context.checkpoint();
        if (record.kind == Link) {
            const auto named = decodeNamed(record.bytes, context);
            if (const auto found = requiredOrigins.find(textMember(named.second, "private_derived"));
                found != requiredOrigins.end())
                requiredOrigins.erase(found);
        }
    }
    requireRule(requiredOrigins.empty(), "ADAPTER-PLAYLIST-CLOSURE");
    order();
}

}

TransformReport exportAdapterPlaylist(const std::filesystem::path &state, std::string_view playlist,
    const std::filesystem::path &output, const AdapterOptions &options)
{
    return exportAdapterPlaylist(state, playlist, output, std::nullopt, options);
}

TransformReport exportAdapterPlaylist(const std::filesystem::path &state, std::string_view playlist,
    const std::filesystem::path &output, std::optional<SharingOptions> sharing, const AdapterOptions &options)
{
    requireRule(TypeId::parse(playlist).prefix == "playlist", "ADAPTER-PLAYLIST");
    TransformContext context(options.io);
    AdapterDatabase db(state, context);
    ensureHoldingIndex(db, context);
    AdapterTransaction transaction(db);
    AdapterQuery active(db, "SELECT document,header FROM playlists WHERE id=?1");
    active.bind(1, playlist);
    requireRule(active.next(), "ADAPTER-PLAYLIST");
    auto [kind, header] = decodeNamed(active.bytes(1), context);
    setMember(header, "profile", stringValue("private"));
    eraseMember(header, "projection");
    PlaylistExport selected(db, context, playlist);
    selected.collect(active.integer(0), header, sharing.has_value());
    active.reset();
    auto known = sharing ? knownPrivateOrigins(db, Carrier::Mzt, selected.records, context) : Names(&context.memory);
    transaction.commit();
    if (sharing) {
        const auto places = std::ranges::count(selected.records, Occurrence, &TransformRecord::kind);
        projectSharingRecords(Carrier::Mzt, header, selected.records, *sharing, known, context);
        requireRule(places == std::ranges::count(selected.records, Occurrence, &TransformRecord::kind),
            "ADAPTER-PLAYLIST-CLOSURE");
    }
    writeCheckedDocument(Carrier::Mzt, header, selected.records, output, context, sharing.has_value());
    return context.result();
}

}

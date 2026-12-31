#include "ProcessCoordinator.h"

#include "musicdata/ReaderRules.h"
#include "musicdata/TransformRecords.h"
#include "musicdata/TypeId.h"
#include "native/EventLoop.h"
#include "native_test/NativeTestSupport.h"

#include <iostream>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

using namespace muzaiten::domain;
using namespace muzaiten::musicdata;

namespace {

using Rows = std::vector<std::pair<RecordKind, Value>>;

void require(bool condition, const std::string &message)
{
    if (!condition) throw std::runtime_error(message);
}

template<class T>
T take(CoreResult<T> result)
{
    if (!result) throw std::runtime_error(result.error().detail);
    if constexpr (!std::is_void_v<T>) return std::move(*result);
}

template<class T, class Start>
CoreResult<T> await(Start start)
{
    std::optional<CoreResult<T>> result;
    start([&](CoreResult<T> value) { result.emplace(std::move(value)); });
    require(nt::waitFor([&] { return result.has_value(); }, 8000), "Core callback timed out");
    return std::move(*result);
}

CoreCommandOutcome run(DomainCoordinator &owner, const char *key, PlaylistCommand act)
{
    auto result = await<CoreCommandOutcome>([&](auto done) {
        take(owner.submit(owner.aliveToken(), CoreCommand{key, std::move(act), {}}, done));
    });
    if (!result) throw std::runtime_error(std::string(key) + ": " + result.error().detail);
    return std::move(*result);
}

Value text(std::string_view value) { return stringValue(value); }
Value count(std::uint64_t value) { return Value{value}; }

void fill(Value &) {}

template<class... Rest>
void fill(Value &value, std::string_view key, Value entry, Rest &&...rest)
{
    setMember(value, key, std::move(entry));
    fill(value, std::forward<Rest>(rest)...);
}

template<class... Fields>
Value body(Fields &&...fields)
{
    auto value = object();
    fill(value, std::forward<Fields>(fields)...);
    return value;
}

template<class... Items>
Value list(Items &&...entries)
{
    Value::Array values;
    (values.push_back(std::forward<Items>(entries)), ...);
    return {std::move(values)};
}

Value song(std::string_view id, std::string_view title)
{
    return body("id", text(id), "display", body("title", text(title)),
        "status", text("missing"), "recording", Value{});
}

PlaylistOccurrenceInput newSong(std::string_view title)
{
    return {encodeRecord(body("display", body("title", text(title)),
        "status", text("missing"), "recording", Value{}))};
}

void importDocument(DomainCoordinator &owner, const std::filesystem::path &file, Value header, Rows rows)
{
    const TransformOptions options;
    TransformContext context(options);
    TransformRecords records(&context.memory);
    for (auto &[kind, value] : rows) records.emplace_back(kind, encodeNamed(kind, value), &context.memory);
    writeCheckedDocument(Carrier::Mzt, header, records, file, context, false);
    const auto outcome = take(await<PortableImportOutcome>([&](auto done) {
        take(owner.submit(owner.aliveToken(), ImportPortable{file, {}}, done));
    }));
    require(outcome.playlists == 1, "Playlist import failed");
}

void exportDocument(DomainCoordinator &owner, const std::string &playlist, const std::filesystem::path &file)
{
    take(await<PairedCut>([&](auto done) {
        take(owner.submit(owner.aliveToken(), ExportPortable{Carrier::Mzt, file, playlist}, done));
    }));
    require(readDocumentFile(file).carrier == Carrier::Mzt, "Native reader refused the exported playlist");
}

std::vector<std::string> order(const HistoryPath &pair, const std::string &playlist)
{
    std::vector<std::string> ids;
    for (const auto &row : take(take(CoreStore::open(pair.corePath())).playlistOccurrences(playlist)))
        ids.emplace_back(textMember(row.body, "id"));
    return ids;
}

// Three current songs that a source version introduced.
struct FullPlaylist {
    std::string playlist = TypeId::mint("playlist").format();
    std::vector<std::string> ids;
    std::string opening = TypeId::mint("revision").format();
};

FullPlaylist importFull(DomainCoordinator &owner, const nt::TempDir &scratch)
{
    FullPlaylist made;
    Rows rows;
    for (const auto title : {"First", "Second", "Third"}) {
        made.ids.push_back(TypeId::mint("occurrence").format());
        rows.emplace_back(RecordKind::Occurrence, song(made.ids.back(), title));
    }
    rows.emplace_back(RecordKind::Version, body("id", text(TypeId::mint("version").format()), "at", count(1),
        "observed", list(count(0), count(1), count(2)), "sources", list(count(0))));
    rows.emplace_back(RecordKind::Revision, body("id", text(made.opening), "at", count(1),
        "cause", text("first-source-version"), "version", count(0), "order", list(count(0), count(1), count(2))));
    for (std::uint64_t place = 0; place < made.ids.size(); ++place)
        rows.emplace_back(RecordKind::Trace, body("occurrence", count(place), "episodes",
            list(body("id", text(TypeId::mint("episode").format()), "version", count(0)))));
    rows.emplace_back(RecordKind::Baseline, body("order", list(count(0), count(1), count(2))));
    importDocument(owner, scratch.filePath("full.mzt"),
        body("format", text("mzt"), "version", count(1), "draft", count(6), "profile", text("private"),
            "kind", text("playlist"), "playlist", text(made.playlist), "revision", text(made.opening),
            "name", text("Full history"), "history", text("full"),
            "sources", list(body("locator", text("https://example.invalid/list")))),
        std::move(rows));
    return made;
}

void exercise(DomainCoordinator &owner, const HistoryPath &pair, const nt::TempDir &scratch)
{
    const auto made = importFull(owner, scratch);
    const auto &id = made.playlist;
    const auto &ids = made.ids;

    const auto added = run(owner, "append", {AppendPlaylistOccurrences{id, {newSong("Last")}}}).occurrenceIds;
    const auto inserted = run(owner, "insert",
        {AppendPlaylistOccurrences{id, {newSong("Between")}, ids[0]}}).occurrenceIds;
    require(added.size() == 1 && inserted.size() == 1, "Added songs have no IDs");
    const std::vector full{ids[0], inserted[0], ids[1], ids[2], added[0]};
    require(order(pair, id) == full, "Songs were added in the wrong place");

    run(owner, "remove", {RemovePlaylistOccurrences{id, {ids[1], added[0]}}});
    require(order(pair, id) == std::vector{ids[0], inserted[0], ids[2]}, "Songs were not removed");
    run(owner, "undo", {RestorePlaylistOccurrences{id, full}});
    require(order(pair, id) == full, "Undo did not bring the removed songs back");
    run(owner, "remove again", {RemovePlaylistOccurrences{id, {ids[1]}}});

    // One save can add, remove and move songs.
    const auto playlist = take(take(CoreStore::open(pair.corePath())).playlist(id));
    const auto joined = run(owner, "save", {SavePlaylistOccurrences{id,
        std::string(textMember(playlist->header, "revision")), {added[0], "", ids[0]}, {newSong("Joined")}}}).occurrenceIds;
    require(joined.size() == 1 && order(pair, id) == std::vector{added[0], joined[0], ids[0]},
        "A save did not store its whole result");

    std::size_t versions = 0, baselines = 0, episodes = 0;
    std::string opening;
    for (const auto &[kind, record] : take(take(CoreStore::open(pair.corePath())).playlistHistory(id))) {
        if (kind == RecordKind::Version) ++versions;
        if (kind == RecordKind::Baseline) ++baselines;
        if (kind == RecordKind::Revision && opening.empty()) opening = textMember(record, "id");
        if (kind == RecordKind::Trace) episodes += items(member(record, "episodes")).size();
    }
    require(versions == 1 && baselines == 1 && opening == made.opening, "Editing changed the imported history");
    // Three imported songs, three added ones and two that came back.
    require(episodes == 8, "Songs did not record when they joined the playlist");

    // A library that holds the original accepts the edited copy, so every
    // imported record still means what it did.
    exportDocument(owner, id, scratch.filePath("edited.mzt"));
    const auto other = take(HistoryPath::checked(AppPaths::resolveProfile(), GenerationId::mint()));
    muzaiten::test::ProcessCoordinator peer;
    take(await<void>([&](auto ready) {
        peer = muzaiten::test::makeProcessCoordinator(other, DomainOpen::InitializePair, ready);
    }));
    for (const auto file : {"full.mzt", "edited.mzt"}) {
        const auto outcome = take(await<PortableImportOutcome>([&](auto done) {
            take(peer->submit(peer->aliveToken(), ImportPortable{scratch.filePath(file), {}}, done));
        }));
        require(outcome.playlists + outcome.proposals == 1, "Exchange with the original library failed");
    }
}

} // namespace

int main()
{
    muzaiten::native::EventLoop loop;
    muzaiten::native::EventLoopScope loopScope(&loop);
    try {
        nt::TempDir scratch;
        require(scratch.isValid(), "Private playlist test root missing");
        nt::ScopedEnv stateEnv("MUZAITEN_STATE_ROOT", scratch.pathString());
        const auto pair = take(HistoryPath::checked(AppPaths::resolveProfile(), GenerationId::mint()));
        muzaiten::test::ProcessCoordinator owner;
        take(await<void>([&](auto ready) {
            owner = muzaiten::test::makeProcessCoordinator(pair, DomainOpen::InitializePair, ready);
        }));
        exercise(*owner, pair, scratch);
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}

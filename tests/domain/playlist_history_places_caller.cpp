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

void exercise(DomainCoordinator &owner, const HistoryPath &pair, const nt::TempDir &scratch)
{
    const auto playlist = TypeId::mint("playlist").format();
    const auto first = TypeId::mint("occurrence").format(), second = TypeId::mint("occurrence").format();
    const auto removed = TypeId::mint("occurrence").format();
    const auto opening = TypeId::mint("revision").format(), removal = TypeId::mint("revision").format();
    Rows rows;
    rows.emplace_back(RecordKind::Occurrence, song(first, "First"));
    rows.emplace_back(RecordKind::Occurrence, song(second, "Second"));
    rows.emplace_back(RecordKind::Former, song(removed, "Removed"));
    // Places count current songs first, so the removed song is number 2.
    rows.emplace_back(RecordKind::Revision, body("id", text(opening), "at", count(1), "cause", text("snapshot"),
        "order", list(count(0), count(2), count(1))));
    rows.emplace_back(RecordKind::Revision, body("id", text(removal), "at", count(2), "cause", text("remove"),
        "occurrence", count(2), "order", list(list(count(0), count(1)), list(count(2), count(1)))));
    importDocument(owner, scratch.filePath("orders.mzt"),
        body("format", text("mzt"), "version", count(1), "draft", count(6), "profile", text("private"),
            "kind", text("playlist"), "playlist", text(playlist), "revision", text(removal),
            "name", text("Order history"), "history", text("orders")),
        std::move(rows));

    const auto namedByRemoval = [&] {
        const auto store = take(CoreStore::open(pair.corePath()));
        // Former places follow the current ones.
        auto places = order(pair, playlist);
        places.push_back(removed);
        for (const auto &[kind, revision] : take(store.playlistHistory(playlist))) {
            if (textMember(revision, "id") != removal) continue;
            const auto *place = get<std::uint64_t>(member(revision, "occurrence"));
            require(place && *place < places.size(), "Removal entry lost its song");
            return places[*place];
        }
        throw std::runtime_error("Removal entry is missing");
    };
    require(namedByRemoval() == removed, "Import changed the removal entry");
    run(owner, "append", {AppendPlaylistOccurrences{playlist, {newSong("Added")}}});
    require(namedByRemoval() == removed, "Adding a song changed which song the removal entry names");
    exportDocument(owner, playlist, scratch.filePath("edited.mzt"));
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

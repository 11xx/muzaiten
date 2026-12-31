#include "ProcessCoordinator.h"

#include "domain/CoreStore.h"
#include "musicdata/TransformRecords.h"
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

struct Queue {
    std::string id;
    std::vector<std::string> songs;
};

QueueOccurrenceInput song(std::string id, std::string_view title)
{
    auto display = object();
    setMember(display, "title", stringValue(title));
    auto body = object();
    setMember(body, "display", std::move(display));
    setMember(body, "status", stringValue("missing"));
    setMember(body, "recording", Value{});
    return {std::move(id), {encodeRecord(body)}};
}

std::vector<std::string> replace(DomainCoordinator &owner, const char *key, std::vector<QueueOccurrenceInput> songs)
{
    QueueMetadata metadata{};
    metadata.key = "queue:current";
    metadata.currentIndex = songs.empty() ? -1 : 0;
    metadata.playNextIndex = songs.empty() ? -1 : 1;
    metadata.sourceKind = "queue";
    return take(await<CoreCommandOutcome>([&](auto done) {
        take(owner.submit(owner.aliveToken(), CoreCommand{key,
            QueueCommand{ReplaceCurrentQueue{std::move(metadata), std::move(songs)}}, {}}, done));
    })).occurrenceIds;
}

Queue currentQueue(const HistoryPath &pair)
{
    auto held = take(take(CoreStore::open(pair.corePath())).currentQueue());
    require(held.has_value(), "No current queue");
    Queue result{held->id, {}};
    for (const auto &row : held->occurrences) result.songs.emplace_back(textMember(row.body, "id"));
    return result;
}

void exercise(DomainCoordinator &owner, const HistoryPath &pair, const nt::TempDir &scratch)
{
    const auto album = replace(owner, "album", {song({}, "First"), song({}, "Second")});
    const auto first = currentQueue(pair);

    // An edit that keeps a song stays in the same queue.
    const auto edited = replace(owner, "edit", {song(album[1], "Second"), song({}, "Third")});
    require(edited[0] == album[1], "An edit changed the ID of a song it kept");
    require(currentQueue(pair).id == first.id, "An edit started a new queue");

    // Another album is a queue of its own, so it carries none of the old songs.
    const auto other = replace(owner, "other", {song({}, "Fourth"), song({}, "Fifth")});
    const auto second = currentQueue(pair);
    require(second.id != first.id, "A new queue was added to the history of the last one");
    require(second.songs == other, "The new queue lost its songs");

    // A library export carries the current queue and not the ones before it.
    const auto file = scratch.filePath("library.mlb");
    take(await<PairedCut>([&](auto done) {
        take(owner.submit(owner.aliveToken(), ExportPortable{Carrier::Mlb, file, {}}, done));
    }));
    const auto peerPair = take(HistoryPath::checked(AppPaths::resolveProfile(), GenerationId::mint()));
    muzaiten::test::ProcessCoordinator peer;
    take(await<void>([&](auto ready) {
        peer = muzaiten::test::makeProcessCoordinator(peerPair, DomainOpen::InitializePair, ready);
    }));
    const auto imported = take(await<PortableImportOutcome>([&](auto done) {
        take(peer->submit(peer->aliveToken(), ImportPortable{file, {}}, done));
    }));
    require(imported.playlists == 1, "The export carried a queue that had ended");

    // Going back to the first queue finds its songs under their own IDs.
    const auto back = replace(owner, "back", {song(edited[0], "Second"), song(edited[1], "Third")});
    require(back == edited, "Returning to a queue changed the IDs of its songs");
    require(currentQueue(pair).id == first.id, "Returning to a queue did not reopen it");

    // Clearing the queue leaves an empty current queue.
    require(replace(owner, "clear", {}).empty() && currentQueue(pair).songs.empty(), "The queue was not cleared");
}

} // namespace

int main()
{
    muzaiten::native::EventLoop loop;
    muzaiten::native::EventLoopScope loopScope(&loop);
    try {
        nt::TempDir scratch;
        require(scratch.isValid(), "Private queue test root missing");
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

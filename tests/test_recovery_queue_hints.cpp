#include "domain/Checkpoint.h"
#include "domain/CheckpointRestore.h"
#include "domain/CoreStore.h"
#include "domain/HistoryStore.h"
#include "domain/ProcessCoordinator.h"
#include "musicdata/TransformRecords.h"
#include "native_test/NativeTest.h"
#include "native_test/NativeTestSupport.h"

#include <cstdlib>
#include <filesystem>

#include <optional>
#include <string>
#include <sys/stat.h>
#include <utility>
#include <vector>

using namespace muzaiten::domain;
using namespace muzaiten::musicdata;
namespace fs = std::filesystem;

namespace {

AppPaths::Profile profileAt(const fs::path &root)
{
    return {root.string(), (root / "data").string(), (root / "state").string(),
        (root / "cache").string(), (root / "config").string()};
}

std::string songPath(int song)
{
    return "/synthetic/music/An Invented Ensemble/An Album That Never Existed (2024)/"
        + std::to_string(100000 + song) + " - A Song With No Recording.flac";
}

QueueOccurrenceInput song(int number, const std::string &path, std::string id = {})
{
    auto display = object();
    setMember(display, "title", stringValue("Song " + std::to_string(number)));
    auto body = object();
    setMember(body, "display", std::move(display));
    setMember(body, "status", stringValue("missing"));
    setMember(body, "recording", Value{});
    QueueOccurrenceInput row{std::move(id), {encodeRecord(body)}, {}};
    if (!path.empty()) {
        auto hints = object();
        setMember(hints, "local_hint", stringValue(path));
        row.privateHints = encodeRecord(hints);
    }
    return row;
}

class Store {
public:
    void open()
    {
        std::error_code ec;
        root = fs::canonical(fixture.path(), ec);
        NT_VERIFY(!ec);
        for (const auto *variable : {"XDG_CONFIG_HOME", "XDG_DATA_HOME", "XDG_STATE_HOME", "XDG_CACHE_HOME"})
            NT_COMPARE(::setenv(variable, (root / variable).c_str(), 1), 0);
        for (const auto *name : {"installation", "recovery", "restored"})
            NT_COMPARE(::mkdir((root / name).c_str(), 0700), 0);
        const auto path = HistoryPath::checked(profileAt(root / "installation"), GenerationId::mint());
        NT_VERIFY2(path.has_value(), path ? "" : path.error().detail);
        std::optional<CoreResult<void>> ready;
        owner = muzaiten::test::makeProcessCoordinator(*path, DomainOpen::InitializePair,
            [&](CoreResult<void> result) { ready = std::move(result); });
        NT_VERIFY(nt::waitFor([&] { return ready.has_value(); }, 10000));
        NT_VERIFY2(ready->has_value(), *ready ? "" : ready->error().detail);
    }

    std::vector<std::string> play(std::vector<QueueOccurrenceInput> rows)
    {
        std::optional<CoreResult<CoreCommandOutcome>> queued;
        const auto request = owner->submit(owner->aliveToken(),
            CoreCommand{"queue-" + std::to_string(++command), QueueCommand{ReplaceCurrentQueue{
                {.key = "queue:current", .name = "Current queue", .currentIndex = 0, .playNextIndex = 1,
                    .sourcePlaylist = {}, .sourceName = {}, .radioSession = {}}, std::move(rows)}}, {}},
            [&](CoreResult<CoreCommandOutcome> result) { queued = std::move(result); });
        NT_VERIFY2(request.has_value(), request ? "" : request.error().detail);
        NT_VERIFY(nt::waitFor([&] { return queued.has_value(); }, 30000));
        NT_VERIFY2(queued->has_value(), *queued ? "" : queued->error().detail);
        return (*queued)->occurrenceIds;
    }

    void protect(CheckpointMode mode = CheckpointMode::Rollover)
    {
        std::optional<CoreResult<CheckpointOutcome>> saved;
        const auto capture = checkpoint(*owner, owner->aliveToken(), root / "recovery", mode,
            [&](CoreResult<CheckpointOutcome> result) { saved = std::move(result); });
        NT_VERIFY2(capture.has_value(), capture ? "" : capture.error().detail);
        NT_VERIFY(nt::waitFor([&] { return saved.has_value(); }, 60000));
        NT_VERIFY2(saved->has_value(), *saved ? "" : saved->error().detail);
        manifest = (*saved)->manifest;
    }

    void verifyRestoredPaths(const std::vector<std::string> &expected)
    {
        const auto name = "profile-" + std::to_string(++command);
        const auto profile = root / "restored" / name;
        const auto restored = restoreCheckpoint({root / "recovery", profile, manifest.lineage,
            manifest.segments.back(), name, {}});
        NT_VERIFY2(restored.has_value(), restored ? "" : restored.error().detail);
        const auto generation = GenerationId::parse(restored->installed.installation);
        NT_VERIFY(generation.has_value());
        const auto target = HistoryPath::checked(profileAt(profile), *generation);
        NT_VERIFY(target.has_value());
        const auto core = CoreStore::open(target->corePath());
        NT_VERIFY2(core.has_value(), core ? "" : core.error().detail);
        std::size_t place = 0;
        while (place < expected.size()) {
            const auto page = core->currentQueuePage(static_cast<int>(place), 100);
            NT_VERIFY2(page.has_value(), page ? "" : page.error().detail);
            NT_VERIFY(page->has_value() && !(*page)->empty());
            for (const auto &row : **page)
                NT_COMPARE(std::string(textMember(row.privateHints, "local_hint")), expected.at(place++));
        }
        NT_COMPARE(place, expected.size());
    }

private:
    const nt::TempDir fixture;
    fs::path root;
    muzaiten::test::ProcessCoordinator owner;
    CheckpointManifest manifest;
    int command = 0;
};

} // namespace

// The current queue keeps a private path hint for each song, including songs
// that already left the queue. Every published recovery point must stay
// restorable and give back the paths that the store held at its cut.
class RecoveryQueueHintsTest final {
public:
    NT_SUITE(RecoveryQueueHintsTest)
        NT_DATA_CASE(restoresEveryQueue)
        NT_CASE(restoresTheLatestPaths)
        NT_CASE(compactKeepsTheLatestPaths)
    NT_END_SUITE()

    void restoresEveryQueue_data()
    {
        nt::addRow("one-short-queue", 1, 100);
        nt::addRow("many-queues", 18, 500);
        nt::addRow("many-long-queues", 9, 4000);
    }

    void restoresEveryQueue()
    {
        const auto [queues, songs] = nt::fetch<int, int>();
        Store store;
        store.open();
        std::vector<std::string> paths;
        for (int queue = 0; queue < queues; ++queue) {
            std::vector<QueueOccurrenceInput> rows;
            paths.clear();
            for (int i = 0; i < songs; ++i) {
                paths.push_back(songPath(queue * songs + i));
                rows.push_back(song(i, paths.back()));
            }
            store.play(std::move(rows));
        }
        store.protect();
        store.verifyRestoredPaths(paths);
    }

    void restoresTheLatestPaths()
    {
        Store store;
        store.open();
        const auto id = store.play({song(1, "/synthetic/a.flac")}).front();
        store.protect();
        store.play({song(1, "/synthetic/b.flac", id)});
        store.protect();
        store.verifyRestoredPaths({"/synthetic/b.flac"});
        store.play({song(1, "/synthetic/a.flac", id)});
        store.protect();
        store.verifyRestoredPaths({"/synthetic/a.flac"});
        store.play({song(1, {}, id)});
        store.protect();
        store.verifyRestoredPaths({""});
    }

    void compactKeepsTheLatestPaths()
    {
        for (const auto &[first, last] : {std::pair{"/synthetic/a.flac", "/synthetic/b.flac"},
                 std::pair{"/synthetic/b.flac", "/synthetic/a.flac"}}) {
            Store store;
            store.open();
            const auto id = store.play({song(1, first)}).front();
            store.protect();
            store.play({song(1, last, id)});
            store.protect();
            store.protect(CheckpointMode::Compact);
            store.verifyRestoredPaths({last});
        }
    }
};

NT_MAIN(RecoveryQueueHintsTest)

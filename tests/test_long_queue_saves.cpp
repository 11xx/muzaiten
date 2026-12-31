#include <any>
#include <chrono>
#include <functional>
#include <map>
#include <string>
#include <unordered_map>
#include <vector>

#define private public
#include "app/AppCore.h"
#undef private

#include "test_runtime_ipc_v2_common.h"

#include "domain/Checkpoint.h"
#include "domain/CheckpointRestore.h"
#include "musicdata/ReaderRules.h"
#include "musicdata/TransformRecords.h"
#include "native_test/NativeRuntimeFixture.h"
#include "player/PlayerCore.h"
#include "runtime/QueueSession.h"
#include "runtime/ScanService.h"

using namespace ipc_v2_test;
using namespace muzaiten::domain;
using namespace muzaiten::musicdata;

namespace {

constexpr int kSongs = 200;

// A scanned Core library of four songs, open in this process.
struct Library {
    ipc_v2_test::RuntimeFixture seed;
    std::optional<nt::ScopedEnv> root;
    std::optional<GenerationId> generation;
    std::unique_ptr<nt::RuntimeFixture> runtime;
    std::vector<Track> songs;

    Library()
    {
        NT_VERIFY(seed.seedSlice2Core());
        root.emplace("MUZAITEN_STATE_ROOT", seed.stateRoot);
        const auto parsed = GenerationId::parse(seed.coreGeneration);
        NT_VERIFY(parsed.has_value());
        generation = *parsed;
        open();
        bool scanned = false;
        const auto done = app().scanService()->finished.connectScoped([&](const ScanOutcome &) { scanned = true; });
        app().scanService()->scanEnabledSourceDirectories(true);
        NT_VERIFY(nt::waitFor([&] { return scanned; }, 15000));
        const auto sources = app().radioSources();
        for (const auto &path : {seed.track1Path, seed.track2Path, seed.track3Path, seed.track4Path}) {
            songs.push_back(app().ipcPathTrack(sources, path));
            NT_VERIFY(songs.back().localFile.has_value() && songs.back().localCatalogue.has_value());
        }
    }

    void open()
    {
        runtime = std::make_unique<nt::RuntimeFixture>();
        NT_VERIFY2(runtime->start({}, 15000, &*generation), runtime->startupError());
    }

    void close()
    {
        NT_VERIFY(runtime->shutdown());
        runtime.reset();
    }

    AppCore &app() const { return runtime->core(); }
    PlayerCore &player() const { return *app().player(); }
    QueueSession &session() const { return *app().queueSession(); }
    const QueueSession::SavedCoreRows &work() const { return session().savedCoreRows(); }

    void save() const
    {
        std::optional<bool> saved;
        session().flushCoreQueue([&](bool ok) { saved = ok; });
        NT_VERIFY(nt::waitFor([&] { return saved.has_value(); }, 15000));
        NT_VERIFY(*saved);
    }

    void fill(int count) const
    {
        std::vector<Track> tracks;
        for (int i = 0; i < count; ++i) tracks.push_back(songs[static_cast<std::size_t>(i) % songs.size()]);
        player().resetQueue(tracks, 0);
        save();
    }

    HistoryPath pair() const
    {
        auto path = HistoryPath::checked(AppPaths::resolveProfile(), *generation);
        NT_VERIFY(path.has_value());
        return *path;
    }
};

struct StoredRow {
    std::string id;
    Bytes body;
    Bytes hints;
    bool operator==(const StoredRow &) const = default;
};

std::vector<StoredRow> storedRows(const CoreQueueDocument &queue, bool withIds)
{
    std::vector<StoredRow> rows;
    for (const auto &row : queue.occurrences) {
        auto body = decodeRecord(encodeRecord(row.body));
        std::string id(textMember(body, "id"));
        eraseMember(body, "id");
        rows.push_back({withIds ? std::move(id) : std::string{}, encodeRecord(body), encodeRecord(row.privateHints)});
    }
    return rows;
}

CoreQueueDocument storedQueue(const CorePath &path)
{
    const auto core = CoreStore::open(path);
    NT_VERIFY(core.has_value());
    auto queue = core->currentQueue();
    NT_VERIFY(queue.has_value() && queue->has_value());
    return std::move(**queue);
}

std::vector<std::string> occurrences(const std::vector<Track> &queue)
{
    std::vector<std::string> ids;
    for (const auto &track : queue) ids.push_back(track.queueOccurrenceId);
    return ids;
}

} // namespace

// Each edit of the queue saves the whole queue. Only the songs that the edit
// changed may cost a lookup in Core.
class LongQueueSavesTest final {
public:
    NT_SUITE(LongQueueSavesTest)
        NT_CASE(anEditLooksUpOnlyTheSongsItChanged)
        NT_CASE(aChangedTitleIsSaved)
        NT_CASE(aSongUnknownToCoreIsLookedUpAgain)
        NT_CASE(aHundredEditsKeepTheQueueAndItsRecoveryCopies)
    NT_END_SUITE()

    void anEditLooksUpOnlyTheSongsItChanged()
    {
        Library library;
        library.fill(kSongs);
        NT_COMPARE(library.work().lookups, std::uint64_t{kSongs});
        const auto cost = [&](const std::function<void()> &edit) {
            const auto built = library.work().built;
            const auto lookups = library.work().lookups;
            edit();
            library.save();
            NT_COMPARE(library.work().built - built, library.work().lookups - lookups);
            return library.work().lookups - lookups;
        };
        auto &player = library.player();
        NT_COMPARE(cost([&] { player.appendTracks({library.songs[0]}); }), std::uint64_t{1});
        NT_COMPARE(cost([&] { player.insertTracksAt(5, {library.songs[1], library.songs[2]}); }), std::uint64_t{2});
        NT_COMPARE(cost([&] { player.moveRows({150}, 3); }), std::uint64_t{0});
        NT_COMPARE(cost([&] { player.removeRows({10, 11, 12}); }), std::uint64_t{0});
        // Undo brings three songs back that the last save no longer had.
        NT_COMPARE(cost([&] { NT_VERIFY(player.undoQueueEdit()); }), std::uint64_t{3});
        library.close();
    }

    void aChangedTitleIsSaved()
    {
        Library library;
        library.fill(8);
        auto tracks = library.player().queue();
        tracks[1].title = "Corrected title";
        library.player().resetQueue(tracks, 0);
        library.save();
        const auto queue = storedQueue(library.pair().corePath());
        NT_COMPARE(queue.occurrences.size(), std::size_t{8});
        for (std::size_t i = 0; i < 8; ++i) {
            const auto title = textMember(*member(queue.occurrences[i].body, "display"), "title");
            NT_COMPARE(std::string(title), library.player().queue()[i].title);
            NT_COMPARE(title == "Corrected title", i == 1);
        }
        library.close();
    }

    // A scan can add the file after its song was queued, so a failed lookup
    // must not be remembered.
    void aSongUnknownToCoreIsLookedUpAgain()
    {
        Library library;
        library.fill(8);
        auto unknown = library.songs[0];
        unknown.localFile->id = TypeId::mint("file").format();
        library.player().appendTracks({unknown});
        library.save();
        const auto lookups = library.work().lookups;
        library.player().moveRows({3}, 0);
        library.save();
        NT_COMPARE(library.work().lookups - lookups, std::uint64_t{1});
        library.close();
    }

    void aHundredEditsKeepTheQueueAndItsRecoveryCopies()
    {
        Library library;
        const auto recovery = std::filesystem::path(library.seed.tempDir.pathString()) / "recovery";
        NT_VERIFY(mkpath(recovery.string()));
        ::chmod(recovery.c_str(), 0700);
        library.fill(kSongs);
        auto &player = library.player();
        const auto protect = [&] {
            std::optional<CoreResult<CheckpointOutcome>> made;
            auto &owner = *library.app().m_catalogueOwner;
            NT_VERIFY(checkpoint(owner, owner.aliveToken(), recovery, CheckpointMode::Rollover,
                [&](auto result) { made.emplace(std::move(result)); }).has_value());
            NT_VERIFY(nt::waitFor([&] { return made.has_value(); }, 30000));
            NT_VERIFY2(made->has_value(), *made ? "" : made->error().detail);
            return (*made)->manifest;
        };
        for (int edit = 0; edit < 100; ++edit) {
            const auto size = static_cast<int>(player.queue().size());
            const int row = (edit * 37) % size;
            switch (edit % 7) {
            case 0: player.appendTracks({library.songs[static_cast<std::size_t>(edit) % 4]}); break;
            case 1: player.insertTracksAt(row, {library.songs[0], library.songs[3]}); break;
            case 2: player.moveRows({row}, size / 2); break;
            case 3: player.removeRows({row, (row + 9) % size}); break;
            case 4: NT_VERIFY(player.undoQueueEdit()); break;
            case 5: NT_VERIFY(player.redoQueueEdit()); break;
            case 6: player.playAt(row, false, true); break;
            }
            library.save();
            // More copies than one chain holds, so that a new one has to start.
            if (edit % 5 == 0) protect();
        }
        const auto copy = protect();

        // A named queue is encoded from the songs themselves, whatever the
        // current queue kept from earlier saves.
        const auto path = library.pair().corePath();
        const auto current = storedQueue(path);
        library.session().saveCurrentQueueAs("Everything again");
        library.save();
        {
            const auto core = CoreStore::open(path);
            NT_VERIFY(core.has_value());
            const auto saved = core->savedQueues();
            NT_VERIFY(saved.has_value());
            const auto named = std::ranges::find(*saved, std::string("saved"), &CoreQueueDocument::role);
            NT_VERIFY(named != saved->end());
            NT_VERIFY(storedRows(current, false) == storedRows(*named, false));
        }

        const auto ids = occurrences(player.queue());
        const int index = player.queueIndex();
        NT_VERIFY(index > 0);
        NT_COMPARE(static_cast<int>(current.metadata.currentIndex), index);
        library.close();

        const auto restored = std::filesystem::path(library.seed.tempDir.pathString()) / "restored";
        const auto outcome = restoreCheckpoint({recovery, restored, copy.lineage, copy.segments.back(), "restored", {}});
        NT_VERIFY2(outcome.has_value(), outcome ? "" : outcome.error().detail);
        const AppPaths::Profile profile{restored.string(), (restored / "data").string(), (restored / "state").string(),
            (restored / "cache").string(), (restored / "config").string()};
        const auto pair = HistoryPath::checked(profile, *GenerationId::parse(outcome->installed.installation));
        NT_VERIFY(pair.has_value());
        const auto recovered = storedQueue(pair->corePath());
        NT_VERIFY(storedRows(recovered, true) == storedRows(current, true));

        library.open();
        NT_VERIFY(occurrences(library.player().queue()) == ids);
        NT_COMPARE(library.player().queueIndex(), index);
        library.close();
    }
};

NT_MAIN(LongQueueSavesTest)

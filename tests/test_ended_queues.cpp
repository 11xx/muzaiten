#include "domain/Checkpoint.h"
#include "domain/CheckpointRestore.h"
#include "domain/CoreStore.h"
#include "domain/HistoryStore.h"
#include "domain/ProcessCoordinator.h"
#include "musicdata/TransformRecords.h"
#include "musicdata/TypeId.h"
#include "native_test/NativeTest.h"
#include "native_test/NativeTestSupport.h"

#include <cstdlib>
#include <filesystem>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <sys/stat.h>
#include <utility>
#include <vector>

using namespace muzaiten::domain;
using namespace muzaiten::musicdata;
namespace fs = std::filesystem;

namespace {

template<class T>
T take(CoreResult<T> result)
{
    NT_VERIFY2(result.has_value(), result ? "" : result.error().detail);
    if constexpr (!std::is_void_v<T>) return std::move(*result);
}

template<class T, class Start>
T await(Start start)
{
    std::optional<CoreResult<T>> result;
    start([&](CoreResult<T> value) { result.emplace(std::move(value)); });
    NT_VERIFY(nt::waitFor([&] { return result.has_value(); }, 60000));
    return take(std::move(*result));
}

AppPaths::Profile profileAt(const fs::path &root)
{
    return {root.string(), (root / "data").string(), (root / "state").string(),
        (root / "cache").string(), (root / "config").string()};
}

PlaylistOccurrenceInput song(const std::string &title)
{
    auto display = object();
    setMember(display, "title", stringValue(title));
    auto body = object();
    setMember(body, "display", std::move(display));
    setMember(body, "status", stringValue("missing"));
    setMember(body, "recording", Value{});
    return {encodeRecord(body)};
}

using Songs = std::vector<std::string>;

// Everything the program shows from these stores.
struct Shown {
    std::vector<std::pair<std::string, Songs>> queues, playlists;
    std::map<std::string, std::string> listens;
    bool operator==(const Shown &) const = default;
};

Songs titles(const std::vector<CorePlaylistOccurrence> &rows)
{
    Songs result;
    for (const auto &row : rows) result.emplace_back(textMember(*member(row.body, "display"), "title"));
    return result;
}

class Installation {
public:
    Installation(const fs::path &at, const GenerationId &generation, bool fresh)
        : pair(take(HistoryPath::checked(profileAt(at), generation)))
    {
        await<void>([&](auto done) {
            owner = muzaiten::test::makeProcessCoordinator(pair,
                fresh ? DomainOpen::InitializePair : DomainOpen::ExistingPair, done);
        });
    }

    Songs queue(const std::string &name, int size, bool noted = false, const Songs &ids = {})
    {
        QueueMetadata metadata{.key = "queue:" + name, .name = {}, .currentIndex = 0, .playNextIndex = 1,
            .sourcePlaylist = {}, .sourceName = {}, .savedAt = ++clock, .radioSession = {}};
        std::vector<QueueOccurrenceInput> rows;
        for (int i = 0; i < size; ++i) {
            QueueOccurrenceInput row{ids.empty() ? std::string() : ids[static_cast<std::size_t>(i)], song(name + " " + std::to_string(i)), {}};
            auto hints = object();
            setMember(hints, "local_hint", stringValue("/synthetic/" + name + "/" + std::to_string(i) + ".flac"));
            row.privateHints = encodeRecord(hints);
            if (noted && i == 0) row.value.entryProvenance = EntryProvenanceInput{.act = "generated", .via = {}, .run = {}};
            rows.push_back(std::move(row));
        }
        return submit(QueueCommand{ReplaceCurrentQueue{std::move(metadata), std::move(rows)}}).occurrenceIds;
    }

    CoreCommandOutcome submit(auto body)
    {
        return await<CoreCommandOutcome>([&](auto done) {
            take(owner->submit(owner->aliveToken(), CoreCommand{TypeId::mint("revision").format(), std::move(body), {}}, done));
        });
    }

    void listen(const std::string &occurrence)
    {
        auto at = object();
        setMember(at, "utc", Value{static_cast<std::uint64_t>(++clock) * 1000});
        setMember(at, "precision", stringValue("millisecond"));
        setMember(at, "anchor", stringValue("start"));
        auto display = object();
        setMember(display, "title", stringValue("Played"));
        await<NativeListenOutcome>([&](auto done) {
            take(owner->submit(owner->aliveToken(), ListenCommand{.id = TypeId::mint("listen").format(), .recording = {},
                .at = encodeRecord(at), .source = {}, .expectedFrontier = {}, .display = encodeRecord(display),
                .occurrence = occurrence, .snapshot = R"({"title":"Played"})", .association = {}}, done));
        });
    }

    bool forget(std::size_t keep)
    {
        return await<bool>([&](auto done) { owner->forgetEndedQueues(owner->aliveToken(), keep, 1, done); });
    }

    CheckpointManifest protect(const fs::path &folder, CheckpointMode mode)
    {
        return await<CheckpointOutcome>([&](auto done) {
            take(checkpoint(*owner, owner->aliveToken(), folder, mode, done));
        }).manifest;
    }

    bool holds(const std::string &occurrence) const
    {
        return take(take(CoreStore::open(pair.corePath())).holdsOccurrence(occurrence));
    }

    Shown shown() const
    {
        const auto core = take(CoreStore::open(pair.corePath()));
        const auto history = take(HistoryStore::open(pair));
        Shown result;
        const auto current = take(core.currentQueue());
        NT_VERIFY(current.has_value());
        result.queues.emplace_back("current", titles(current->occurrences));
        for (const auto &saved : take(core.savedQueues())) result.queues.emplace_back(saved.metadata.name, titles(saved.occurrences));
        for (const auto &id : playlists) result.playlists.emplace_back(id, titles(take(core.playlistOccurrences(id))));
        for (const auto &row : take(history.recentListens(100))) {
            const auto occurrence = take(history.listenOccurrence(*row.entry.listen.id));
            NT_VERIFY(occurrence.has_value() && take(core.holdsOccurrence(*occurrence)));
            result.listens.emplace(*row.entry.listen.id, *occurrence);
        }
        return result;
    }

    const HistoryPath pair;
    muzaiten::test::ProcessCoordinator owner;
    std::vector<std::string> playlists;
    std::int64_t clock = 1000;
};

} // namespace

// Old queues lose the songs that nothing refers to. What the program shows and
// every recovery point, older or newer, has to survive that.
class EndedQueuesTest final {
public:
    NT_SUITE(EndedQueuesTest)
        NT_CASE(keepsWhatIsShownAndRestorable)
    NT_END_SUITE()

    void keepsWhatIsShownAndRestorable()
    {
        const nt::TempDir fixture;
        std::error_code ec;
        const auto root = fs::canonical(fixture.path(), ec);
        NT_VERIFY(!ec);
        for (const auto *variable : {"XDG_CONFIG_HOME", "XDG_DATA_HOME", "XDG_STATE_HOME", "XDG_CACHE_HOME"})
            NT_COMPARE(::setenv(variable, (root / variable).c_str(), 1), 0);
        for (const auto *name : {"installation", "recovery", "restored"})
            NT_COMPARE(::mkdir((root / name).c_str(), 0700), 0);
        Installation home(root / "installation", GenerationId::mint(), true);

        const auto played = home.queue("played", 5);
        home.listen(played[3]);
        const auto unplayed = home.queue("unplayed", 5);
        const auto noted = home.queue("noted", 5, true);
        home.submit(QueueCommand{SaveNamedQueue{{.key = "queue:named", .name = "Named", .currentIndex = 0,
            .playNextIndex = 1, .sourcePlaylist = {}, .sourceName = {}, .savedAt = 1, .radioSession = {}},
            {{{}, song("Saved"), {}}}}});
        home.playlists.push_back(*home.submit(PlaylistCommand{CreatePlaylist{.name = "List", .description = {},
            .occurrences = {song("Listed")}}}).playlistId);
        const auto recent = home.queue("recent", 5);
        (void)home.queue("current", 5);
        auto before = home.shown();
        const auto atOlder = before;
        const auto older = home.protect(root / "recovery", CheckpointMode::Rollover);

        NT_VERIFY(!home.forget(100));
        NT_VERIFY(home.holds(unplayed[0]));
        NT_VERIFY(home.forget(2));
        NT_VERIFY(!home.forget(2));
        NT_VERIFY(home.shown() == before);
        for (std::size_t i = 0; i < 5; ++i) {
            NT_COMPARE(home.holds(played[i]), i == 3);
            NT_COMPARE(home.holds(unplayed[i]), false);
            NT_COMPARE(home.holds(noted[i]), i == 0);
            NT_VERIFY(home.holds(recent[i]));
        }

        std::map<fs::path, GenerationId> generations;
        const auto selected = [&](const fs::path &profile) { return generations.at(profile); };
        const auto restored = [&](const CheckpointManifest &manifest, const std::string &name) {
            const auto profile = root / "restored" / name;
            const auto outcome = take(restoreCheckpoint({root / "recovery", profile, manifest.lineage,
                manifest.segments.back(), name, {}}));
            generations.insert_or_assign(profile, *GenerationId::parse(outcome.installed.installation));
            Installation copy(profile, selected(profile), false);
            copy.playlists = home.playlists;
            const auto now = copy.shown();
            NT_VERIFY2(now.queues == before.queues, name);
            NT_VERIFY2(now.playlists == before.playlists, name);
            NT_VERIFY2(now.listens == before.listens, name);
            return copy.holds(unplayed[0]);
        };
        // The older point still has the songs that were deleted later.
        NT_VERIFY(restored(older, "older"));
        for (const auto &[mode, name] : {std::pair{CheckpointMode::Advance, "advance"},
                 std::pair{CheckpointMode::Compact, "compact"}, std::pair{CheckpointMode::Rollover, "rollover"}}) {
            (void)restored(home.protect(root / "recovery", mode), name);
        }
        NT_VERIFY(restored(older, "older-again"));

        // A deleted song that comes back is a new song. Its old ID still belongs
        // to the ended queue in earlier points, and no point may name it twice.
        const auto back = home.queue("unplayed", 5, false, unplayed);
        for (std::size_t i = 0; i < 5; ++i) NT_VERIFY(back[i] != unplayed[i]);
        before = home.shown();
        (void)restored(home.protect(root / "recovery", CheckpointMode::Advance), "returned");

        // Recovering an older point into a profile that has moved on gives the
        // same result with and without the clean-up.
        const auto recovered = [&](const std::string &name, bool cleanup) {
            before = atOlder;
            NT_VERIFY(restored(older, name));
            const auto profile = root / "restored" / name;
            std::string prior;
            {
                Installation used(profile, selected(profile), false);
                used.clock = 5000;
                const auto since = used.queue("since", 5);
                used.listen(since[1]);
                for (int i = 0; i < 3; ++i) (void)used.queue("filler " + std::to_string(i), 5);
                if (cleanup) {
                    NT_VERIFY(used.forget(1));
                    NT_VERIFY(!used.holds(since[0]) && used.holds(since[1]));
                }
                prior = used.pair.corePath().generationId().text();
            }
            const auto outcome = take(activateCheckpointRestore({root / "recovery", profile, older.lineage,
                older.segments.back(), prior, name + "-recover", {}, ListenerReconciliation::None, false}));
            Installation merged(profile, *GenerationId::parse(outcome.installed.installation), false);
            merged.playlists = home.playlists;
            auto result = merged.shown();
            for (auto &queue : result.queues) queue.first.clear(); // A name can hold a minted ID.
            NT_COMPARE(result.listens.size(), std::size_t{2});
            result.listens.clear();
            return result;
        };
        NT_VERIFY(recovered("cleaned", true) == recovered("untouched", false));
    }
};

NT_MAIN(EndedQueuesTest)

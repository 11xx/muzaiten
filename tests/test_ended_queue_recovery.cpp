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

// The queue, and each listen with the song it names.
struct Shown {
    Songs queue;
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

    Songs queue(const std::string &name, int size)
    {
        QueueMetadata metadata{.key = "queue:" + name, .name = {}, .currentIndex = 0, .playNextIndex = 1,
            .sourcePlaylist = {}, .sourceName = {}, .savedAt = ++clock, .radioSession = {}};
        std::vector<QueueOccurrenceInput> rows;
        for (int i = 0; i < size; ++i) {
            QueueOccurrenceInput row{{}, song(name + " " + std::to_string(i)), {}};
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

    CheckpointManifest protect(const fs::path &folder, CheckpointMode mode)
    {
        return await<CheckpointOutcome>([&](auto done) {
            take(checkpoint(*owner, owner->aliveToken(), folder, mode, done));
        }).manifest;
    }

    Shown shown() const
    {
        const auto core = take(CoreStore::open(pair.corePath()));
        const auto history = take(HistoryStore::open(pair));
        Shown result;
        const auto current = take(core.currentQueue());
        NT_VERIFY(current.has_value());
        result.queue = titles(current->occurrences);
        for (const auto &row : take(history.recentListens(100))) {
            const auto occurrence = take(history.listenOccurrence(*row.entry.listen.id));
            NT_VERIFY(occurrence.has_value() && take(core.holdsOccurrence(*occurrence)));
            result.listens.emplace(*row.entry.listen.id, *occurrence);
        }
        return result;
    }

    const HistoryPath pair;
    muzaiten::test::ProcessCoordinator owner;
    std::int64_t clock = 1000;
};

} // namespace

// A listen names a song of the queue it was played from. Recovery points have to
// stay publishable and restorable after that queue has ended.
class EndedQueueRecoveryTest final {
public:
    NT_SUITE(EndedQueueRecoveryTest)
        NT_CASE(copiesContinueAfterQueuesEnd)
    NT_END_SUITE()

    void copiesContinueAfterQueuesEnd()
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
        const auto verify = [&](const CheckpointManifest &manifest, const std::string &name) {
            const auto profile = root / "restored" / name;
            const auto outcome = take(restoreCheckpoint({root / "recovery", profile, manifest.lineage,
                manifest.segments.back(), name, {}}));
            const Installation copy(profile, *GenerationId::parse(outcome.installed.installation), false);
            NT_VERIFY2(copy.shown() == home.shown(), name);
        };

        // A chain holds 16 segments. After that a copy needs a new root.
        CheckpointManifest last;
        for (int i = 0; i < 20; ++i) {
            home.listen(home.queue("Queue " + std::to_string(i), 3)[1]);
            last = home.protect(root / "recovery", CheckpointMode::Rollover);
        }
        NT_COMPARE(home.shown().listens.size(), std::size_t{20});
        verify(last, "rolled-over");
        last = home.protect(root / "recovery", CheckpointMode::Compact);
        NT_COMPARE(last.segments.size(), std::size_t{1});
        verify(last, "compacted");
    }
};

NT_MAIN(EndedQueueRecoveryTest)

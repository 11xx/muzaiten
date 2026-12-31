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
    DomainCoordinator &owner() const { return *app().m_catalogueOwner; }

    CoreStore store() const
    {
        const auto path = HistoryPath::checked(AppPaths::resolveProfile(), *generation);
        NT_VERIFY(path.has_value());
        auto core = CoreStore::open(path->corePath());
        NT_VERIFY(core.has_value());
        return std::move(*core);
    }

    CoreCommandOutcome edit(PlaylistCommand command) const
    {
        std::optional<CoreResult<CoreCommandOutcome>> result;
        NT_VERIFY(owner().submit(owner().aliveToken(), {TypeId::mint("edit").format(), std::move(command), {}},
            [&](CoreResult<CoreCommandOutcome> outcome) { result.emplace(std::move(outcome)); }).has_value());
        NT_VERIFY(nt::waitFor([&] { return result.has_value(); }, 10000));
        NT_VERIFY(result->has_value());
        return std::move(**result);
    }

    std::string revision(const std::string &playlist) const
    {
        return std::string(textMember((*store().playlist(playlist))->header, "revision"));
    }

    std::string titles(const std::string &playlist) const
    {
        std::string text;
        for (const auto &row : *store().playlistOccurrences(playlist))
            text += (text.empty() ? "" : ", ") + std::string(textMember(*member(row.body, "display"), "title"));
        return text;
    }
};

PlaylistOccurrenceInput named(const std::string &title)
{
    auto display = object();
    for (const char *field : {"title", "artist", "album"}) setMember(display, field, stringValue(title));
    setMember(display, "duration_ms", Value{std::uint64_t{800}});
    auto body = object();
    setMember(body, "display", std::move(display));
    setMember(body, "status", stringValue("missing"));
    setMember(body, "recording", Value{});
    return {encodeRecord(body)};
}

} // namespace

// Two windows change one playlist of the Core library.
class PlaylistSaveOutdatedTest final {
public:
    NT_SUITE(PlaylistSaveOutdatedTest)
        NT_CASE(aSongAddedElsewhereStays)
    NT_END_SUITE()

    void aSongAddedElsewhereStays()
    {
        Library library;
        const auto created = library.edit({CreatePlaylist{.name = "Evening", .description = {},
            .occurrences = {named("One"), named("Two")}}});
        const std::string playlist = *created.playlistId;
        std::vector<Track> queue{library.songs[0], library.songs[1]};
        library.player().resetQueue(queue, 0);
        queue = library.player().queue();
        auto &session = library.session();
        session.setQueueIdentity("evening", "playlist", 0, "Evening", playlist);
        session.setPlaylistLinks({{queue[0].queueOccurrenceId, created.occurrenceIds[0]},
                                  {queue[1].queueOccurrenceId, created.occurrenceIds[1]}});
        session.setBasePlaylistTracks(queue);

        // This window saw two songs and takes the first one out. Another one adds a song first.
        const auto save = [&](const std::string &seen) {
            std::optional<std::pair<std::string, bool>> answer;
            const auto status = session.applyTracksToBackingPlaylistFenced({queue[1]},
                {library.player().queueRevision(), session.playlistRevision(), seen}, {},
                [&](const std::string &error, bool outdated, const auto &) { answer.emplace(error, outdated); });
            NT_VERIFY(status == QueueSession::PreconditionStatus::Ok);
            NT_VERIFY(nt::waitFor([&] { return answer.has_value(); }, 10000));
            return *answer;
        };
        const std::string seen = library.revision(playlist);
        library.edit({AppendPlaylistOccurrences{playlist, {named("Three")}}});
        const auto refused = save(seen);
        NT_COMPARE(library.titles(playlist), "One, Two, Three");
        NT_VERIFY(refused.second && !refused.first.empty());
        NT_COMPARE(session.basePlaylistTracks().size(), std::size_t{2});
        library.close();
    }
};

NT_MAIN(PlaylistSaveOutdatedTest)

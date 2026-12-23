#include "native_test/NativeRuntimeFixture.h"
#include "native_test/NativeTest.h"

#include "db/Database.h"
#include "db/PlaylistDatabase.h"
#include "native/EventLoop.h"
#include "native/Json.h"
#include "runtime/LibraryReader.h"
#include "runtime/QueueSession.h"

#include <taglib/tpropertymap.h>
#include <taglib/wavfile.h>

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <iterator>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace {

using muzaiten::native::Json;

constexpr auto chorus = "chorus.wav";
constexpr auto copy = "chorus-copy.wav";
constexpr auto interlude = "interlude.wav";
constexpr auto absent = "absent.wav";
constexpr auto neverRadio = "never_radio";
constexpr auto noLearn = "no_learn";
constexpr std::int64_t firstPlay = 1704067200;  // 2024-01-01 UTC
constexpr std::int64_t secondPlay = 1704153600; // 2024-01-02 UTC

bool envNonEmpty(const char *name) noexcept
{
    const char *v = std::getenv(name);
    return v != nullptr && v[0] != '\0';
}

void require(bool ok, const std::string &message)
{
    if (!ok) {
        throw std::runtime_error(message);
    }
}

template <typename T, typename Submit>
T await(const std::string &operation, Submit submit)
{
    const auto result = std::make_shared<std::optional<Async::Result<T>>>();
    muzaiten::native::AliveGuard context;
    submit(context.token(), [result](Async::Result<T> ready) { result->emplace(std::move(ready)); });
    require(nt::waitFor([&] { return result->has_value(); }, 5000), operation + ": timed out");
    auto &ready = result->value();
    require(ready.ok(), operation + ": " + ready.error.message);
    return std::move(ready.value.value());
}

template <typename Work>
auto read(LibraryReader &reader, const std::string &operation, Work work)
{
    using T = std::invoke_result_t<Work, LibraryReader::Stores &>;
    return await<T>(operation, [&](muzaiten::native::AliveToken context, auto done) {
        reader.read(std::move(context), 1, std::move(work), std::move(done));
    });
}

LibraryReader::Paths readerPaths(CoreClient &client)
{
    const auto &environment = client.environment();
    return {environment.libraryPath, environment.playlistPath, environment.historyPath, environment.featuresPath};
}

void scan(nt::RuntimeFixture &runtime, const std::filesystem::path &music)
{
    std::vector<ScanOutcome> finished;
    auto scanConn = runtime.client().scanFinished.connectScoped([&](const ScanOutcome &outcome) {
        finished.push_back(outcome);
    });
    runtime.client().post([path = music.string()](AppCore &core) { core.scanService()->startScan(path); });
    require(nt::waitFor([&] {
        return !finished.empty() && runtime.core().scanService()->idle();
    }, 10000), "scan: timed out waiting for committed metadata");
    for (const auto &outcome : finished) {
        require(outcome.error.empty() && !outcome.canceled && !outcome.enumerationIncomplete,
                "scan: incomplete scan " + outcome.error);
    }
}

Json relativePath(const std::filesystem::path &music, const std::string &path)
{
    if (path.empty()) {
        return nullptr;
    }
    return std::filesystem::path(path).lexically_relative(music).generic_string();
}

std::string rawRating(const std::filesystem::path &path)
{
    TagLib::RIFF::WAV::File file(path.c_str());
    require(file.isValid(), "rating: could not open synthetic WAV");
    const auto raw = file.properties().value("RATING");
    return raw.isEmpty() ? std::string{} : raw.front().to8Bit(true);
}

struct PlaylistSeed {
    std::int64_t id = 0;
    std::vector<std::int64_t> occurrences;
};

PlaylistSeed writePlaylist(AppCore &core, const std::filesystem::path &music, const Track &a, const Track &other)
{
    auto &store = *core.playlistDatabase();
    const std::int64_t id = store.createPlaylist("Fixture playlist");
    require(id > 0, "playlist: create failed " + store.lastError());
    const PlaylistItem first{.trackPath = a.path, .titleSnapshot = a.title, .addedAt = firstPlay};
    const PlaylistItem between{.trackPath = other.path, .titleSnapshot = other.title, .addedAt = firstPlay};
    const PlaylistItem missing{.trackPath = (music / absent).string(), .titleSnapshot = "Absent song",
                               .addedAt = firstPlay, .status = PlaylistItemStatus::Missing};
    const auto ids = store.appendItems(id, {first, first, between, missing});
    require(ids.size() == 4, "playlist: append failed " + store.lastError());
    require(store.reorderItems(id, {ids.at(0), ids.at(2), ids.at(1), ids.at(3)}),
            "playlist: reorder failed " + store.lastError());
    return {id, ids};
}

std::string occurrence(std::int64_t id, const std::vector<std::int64_t> &ids, std::initializer_list<std::string_view> names)
{
    const auto it = std::find(ids.begin(), ids.end(), id);
    if (it == ids.end()) {
        return "unexpected id " + std::to_string(id);
    }
    const auto idx = static_cast<std::size_t>(std::distance(ids.begin(), it));
    return std::string(*(names.begin() + idx));
}

struct HistorySeed {
    std::vector<std::int64_t> listens;
    std::vector<std::int64_t> plays;
};

HistorySeed writeHistory(HistoryWriter &writer, const Track &track)
{
    HistorySeed ids;
    for (const std::int64_t start : {firstPlay, secondPlay}) {
        // Fixed, synthetic history through the same writer used by the runtime's trackers.
        ids.listens.push_back(await<std::int64_t>("history: record listen", [&](muzaiten::native::AliveToken, auto done) {
            writer.recordListen(track, start, {}, std::move(done));
        }));
        const ListenHistoryStore::PlayEvent event{
            .startedAtSecs = start, .endedAtSecs = start + 2, .playedMs = 2000, .durationMs = 2000,
            .completion = 1.0, .outcome = "completed", .userInitiated = true, .source = "queue",
            .shuffleMode = "off", .track = track, .sessionId = "fixture-session"};
        ids.plays.push_back(await<std::int64_t>("history: record play", [&](muzaiten::native::AliveToken, auto done) {
            writer.recordPlayEvent(event, std::move(done));
        }));
    }
    require(ids.listens.at(0) > 0 && ids.listens.at(1) > 0 && ids.plays.at(0) > 0 && ids.plays.at(1) > 0,
            "history: expected each write to create a row");
    return ids;
}

void writeQueues(CoreClient &client, const Track &a, const Track &b, const Track &other)
{
    client.player()->resetQueue({a, other, a, b}, 2, 4);
    client.post([](AppCore &core) { core.queueSession()->saveCurrentQueueAs("Fixture saved queue"); });
    client.player()->resetQueue({b, a, other, a}, 1, 3);
    client.post([](AppCore &core) {
        core.queueSession()->setQueueIdentity("fixture-current");
        core.queueSession()->scheduleQueueStateSave(true);
    });
}

Json observeLibrary(LibraryReader::Stores &stores, const std::filesystem::path &music)
{
    // The batched frontend read preserves lookup positions, including an absent path.
    const auto tracks = stores.library.tracksForPaths({
        (music / copy).string(),
        (music / absent).string(),
        (music / chorus).string(),
        (music / interlude).string(),
    });
    Json lookups = Json::array();
    for (Track track : tracks) {
        if (track.path.empty()) {
            lookups.push_back(nullptr);
            continue;
        }
        stores.library.enrichTrackForStatus(track);
        lookups.push_back(Json::object({
            {"path", relativePath(music, track.path)},
            {"title", track.title},
            {"artist", track.artistName},
            {"recording", track.musicBrainz.recordingId},
        }));
    }
    Track rated = stores.library.trackForPath((music / chorus).string());
    stores.library.enrichTrackForStatus(rated);
    return Json::object({
        {"library", std::move(lookups)},
        {"rating", Json::object({
            {"raw_tag", rawRating(music / chorus)},
            {"scanned", rated.rating0To100},
            {"effective", rated.effectiveRating0To100},
            {"stars", Rating::displayText(rated.effectiveRating0To100)},
            {"musicbee_source", rated.ratingSource == Rating::Source::MusicBeeCompatible},
            {"has_user_rating", rated.hasUserRating},
        })},
    });
}

Json observePlaylist(LibraryReader::Stores &stores, const std::filesystem::path &music, const PlaylistSeed &seed)
{
    const auto playlist = stores.playlists.playlist(seed.id);
    Json rows = Json::array();
    for (const auto &item : stores.playlists.items(seed.id)) {
        const auto id = occurrence(item.id, seed.occurrences, {"first-chorus", "second-chorus", "interlude", "absent"});
        rows.push_back(Json::object({
            {"occurrence", id},
            {"ordinal", item.ordinal},
            {"path", relativePath(music, item.trackPath)},
            {"title_snapshot", item.titleSnapshot},
            {"added_at", static_cast<std::int64_t>(item.addedAt)},
            {"matched", item.status == PlaylistItemStatus::Matched},
            {"missing", item.status == PlaylistItemStatus::Missing},
        }));
    }
    return Json::object({
        {"name", playlist.name},
        {"item_count", playlist.itemCount},
        {"rows", std::move(rows)},
    });
}

Json observeHistory(LibraryReader::Stores &stores, const std::filesystem::path &music, const HistorySeed &seed)
{
    const std::initializer_list<std::string_view> names{"first", "second"};
    Json listens = Json::array();
    for (const auto &row : stores.history.historyRows(10)) {
        listens.push_back(Json::object({
            {"occurrence", occurrence(row.id, seed.listens, names)},
            {"path", relativePath(music, row.track.path)},
            {"listened_at", static_cast<std::int64_t>(row.listenedAtSecs)},
            {"owed_destinations", row.owedCount()},
        }));
    }
    Json plays = Json::array();
    for (const auto &row : stores.history.recentPlayEvents(10)) {
        plays.push_back(Json::object({
            {"occurrence", occurrence(row.id, seed.plays, names)},
            {"path", relativePath(music, row.track.path)},
            {"started_at", static_cast<std::int64_t>(row.startedAtSecs)},
            {"ended_at", static_cast<std::int64_t>(row.endedAtSecs)},
            {"played_ms", static_cast<std::int64_t>(row.playedMs)},
            {"outcome", row.outcome},
            {"session", row.sessionId},
        }));
    }
    return Json::object({
        {"listen_count", stores.history.totalCount()},
        {"listens", std::move(listens)},
        {"play_count", stores.history.playEventCount()},
        {"plays", std::move(plays)},
    });
}

Json observeQueues(CoreClient &client, const std::filesystem::path &music)
{
    const std::string queueId = client.snapshot().queue.id;
    const auto loadSnapshotsRoot = [&]() -> Json {
        if (client.environment().localCatalogue) {
            return client.queueSnapshots();
        }
        auto parsed = muzaiten::native::parseJsonObject(client.environment().stateSettings->setting("queue.snapshots"));
        return parsed.has_value() ? std::move(*parsed) : Json::object();
    };
    const Json snapshotsRoot = loadSnapshotsRoot();
    const auto snapshotByKey = [&](const std::string &key) -> Json {
        const auto matches = [&key](const Json &value) {
            if (!value.is_object()) {
                return false;
            }
            const std::string id = muzaiten::native::getString(value, "id");
            const std::string k = muzaiten::native::getString(value, "key");
            const std::int64_t savedAt = muzaiten::native::getInt64(value, "savedAt");
            const std::string name = muzaiten::native::getString(value, "name");
            return id == key || k == key || (id + "|" + std::to_string(savedAt) + "|" + name) == key;
        };
        for (const std::string_view collection : {"backlog", "radioBacklog", "saved"}) {
            if (const Json *arr = muzaiten::native::getArray(snapshotsRoot, collection)) {
                for (const auto &item : arr->asArray()) {
                    if (matches(item)) {
                        return item;
                    }
                }
            }
        }
        if (const Json *previous = muzaiten::native::getObject(snapshotsRoot, "previous")) {
            if (matches(*previous)) {
                return *previous;
            }
        }
        return Json::object();
    };
    const PlayerClient &player = *client.player();
    Json current = Json::array();
    for (const auto &track : player.queue()) {
        current.push_back(relativePath(music, track.path));
    }

    Json saved = Json::array();
    if (const Json *savedArr = muzaiten::native::getArray(snapshotsRoot, "saved")) {
        for (const auto &snapshot : savedArr->asArray()) {
            const std::string id = muzaiten::native::getString(snapshot, "id");
            Json paths = Json::array();
            if (const Json *tracksArr = muzaiten::native::getArray(snapshot, "tracks")) {
                for (const auto &track : tracksArr->asArray()) {
                    paths.push_back(relativePath(music, muzaiten::native::getString(track, "path")));
                }
            }
            saved.push_back(Json::object({
                {"name", muzaiten::native::getValue(snapshot, "name")},
                {"paths", std::move(paths)},
                {"index", muzaiten::native::getValue(snapshot, "index")},
                {"play_next", muzaiten::native::getValue(snapshot, "playNextInsertIndex")},
                {"has_distinct_id", !id.empty() && id != queueId},
                {"lookup_matches", !id.empty() && snapshotByKey(id) == snapshot},
            }));
        }
    }
    return Json::object({
        {"current", Json::object({
            {"id", queueId},
            {"paths", std::move(current)},
            {"index", player.queueIndex()},
            {"play_next", player.playNextInsertIndex()},
        })},
        {"saved", std::move(saved)},
    });
}

Json readFlags(CoreClient &client, const std::filesystem::path &music)
{
    return await<Json>("flags: read", [&](muzaiten::native::AliveToken context, auto done) {
        client.queryValue(std::move(context), [music](AppCore &core) {
            Json files = Json::object();
            const auto radio = core.database()->flaggedPaths(Database::TrackFlag::NeverRadio);
            const auto learning = core.database()->flaggedPaths(Database::TrackFlag::NoLearn);
            for (const auto *file : {chorus, copy, interlude, absent}) {
                const std::string path = (music / file).string();
                files[file] = Json::object({
                    {neverRadio, radio.contains(path)},
                    {noLearn, learning.contains(path)},
                });
            }
            return files;
        }, std::move(done));
    });
}

Json observe(const std::filesystem::path &music)
{
    PlaylistSeed playlist;
    HistorySeed history;
    {
        nt::RuntimeFixture runtime;
        require(runtime.start(), "seed: runtime startup failed " + runtime.startupError());
        scan(runtime, music);
        AppCore &core = runtime.core();
        const Track a = core.database()->trackForPath((music / chorus).string());
        const Track b = core.database()->trackForPath((music / copy).string());
        const Track other = core.database()->trackForPath((music / interlude).string());
        require(!a.path.empty() && !b.path.empty() && !other.path.empty(), "seed: scanned paths unavailable");

        playlist = writePlaylist(core, music, a, other);
        history = writeHistory(*core.historyWriter(), a);
        // Deliberately seed different flags on the two copies before invoking the song command.
        require(core.database()->setTrackFlag(a.path, Database::TrackFlag::NeverRadio, true), "flags: seed radio exclusion");
        require(core.database()->setTrackFlag(b.path, Database::TrackFlag::NoLearn, true), "flags: seed learning exclusion");
        writeQueues(runtime.client(), a, b, other);
        require(runtime.drain() && runtime.shutdown(), "seed: runtime shutdown failed");
    }

    nt::RuntimeFixture runtime;
    require(runtime.start(), "reopen: runtime startup failed " + runtime.startupError());
    auto &client = runtime.client();
    LibraryReader reader(readerPaths(client));
    Json result = read(reader, "library, playlist and history: read", [=](LibraryReader::Stores &stores) {
        Json value = observeLibrary(stores, music);
        value["playlist"] = observePlaylist(stores, music, playlist);
        value["history"] = observeHistory(stores, music, history);
        return value;
    });
    result["queue"] = observeQueues(client, music);
    const Json perFile = readFlags(client, music);
    const bool updated = await<bool>("flags: apply track menu command", [&](muzaiten::native::AliveToken context, auto done) {
        client.queryValue(std::move(context), [path = (music / copy).string()](AppCore &core) {
            return core.setTrackFlagForSong(path, neverRadio, false);
        }, std::move(done));
    });
    result["flags"] = Json::object({
        {"per_file_after_reopen", perFile},
        {"song_write_succeeded", updated},
        {"after_song_write", readFlags(client, music)},
    });
    require(runtime.shutdown(), "reopen: runtime shutdown failed");
    return result;
}

} // namespace

int main(int argc, char **argv)
{
    muzaiten::native::EventLoop loop;
    muzaiten::native::EventLoopScope loopScope(&loop);
    try {
        require(argc == 2 && envNonEmpty("MUZAITEN_STATE_ROOT")
                && envNonEmpty("DBUS_SESSION_BUS_ADDRESS"),
                "run the parity adapter through check.py with synthetic media and a private runtime");
        const std::filesystem::path music = std::filesystem::path(argv[1]).lexically_normal();
        const std::string report = muzaiten::native::dumpJsonSafe(observe(music), 2) + "\n";
        std::cout.write(report.data(), static_cast<std::streamsize>(report.size()));
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
    return 0;
}

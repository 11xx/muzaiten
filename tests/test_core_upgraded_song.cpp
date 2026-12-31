#include "app/StoreGeneration.h"
#include "core/ScanRoot.h"
#include "db/Database.h"
#include "domain/CoreStore.h"
#include "domain/DomainCommands.h"
#include "domain/DomainCoordinator.h"
#include "domain/HistoryStore.h"
#include "musicdata/TypeId.h"

#define private public
#include "app/AppCore.h"
#undef private

#include "native_test/NativeRuntimeFixture.h"
#include "native_test/NativeTest.h"
#include "native_test/NativeTestSupport.h"
#include "runtime/CoreClient.h"
#include "runtime/ScanService.h"

#include <taglib/fileref.h>
#include <taglib/tpropertymap.h>

#include <array>
#include <filesystem>
#include <optional>
#include <sqlite3.h>
#include <string>
#include <sys/stat.h>
#include <vector>

namespace domain = muzaiten::domain;
namespace fs = std::filesystem;

namespace {

constexpr auto studioIdentifier = "00000000-0000-4000-8000-000000000014";
constexpr auto otherIdentifier = "00000000-0000-4000-8000-000000000015";

struct Song {
    std::string title = "One Title", album = "Studio Album", identifier = studioIdentifier, seconds = "8.0";
    int seed = 1;
    std::vector<std::string> encoding = {};
    std::string track = "3";
};

bool writeSong(const fs::path &path, const Song &song)
{
    std::vector<std::string> arguments{"-v", "error", "-y", "-f", "lavfi",
        "-i", "anoisesrc=r=44100:d=" + song.seconds + ":seed=" + std::to_string(song.seed), "-ac", "2"};
    arguments.insert(arguments.end(), song.encoding.begin(), song.encoding.end());
    arguments.push_back(path.string());
    if (!nt::runProcess("ffmpeg", arguments, 15000).ok()) return false;
    TagLib::FileRef file(path.c_str(), false);
    TagLib::PropertyMap tags;
    for (const auto &[key, value] : {std::pair{"TITLE", song.title}, {"ARTIST", std::string("Invented Band")},
             {"ALBUMARTIST", std::string("Invented Band")}, {"ALBUM", song.album}, {"DATE", std::string("2024")},
             {"DISCNUMBER", std::string("1")}, {"TRACKNUMBER", song.track}})
        tags.insert(key, TagLib::String(value));
    if (!song.identifier.empty()) tags.insert("MUSICBRAINZ_TRACKID", TagLib::String(song.identifier));
    return !file.isNull() && file.file()->setProperties(tags).isEmpty() && file.file()->save();
}

bool initializePair(const AppPaths::Profile &profile, const domain::GenerationId &generation)
{
    for (const auto &path : {profile.data, profile.state, profile.cache, profile.config}) {
        fs::create_directories(path);
        ::chmod(path.c_str(), 0700);
    }
    const auto path = domain::HistoryPath::checked(profile, generation);
    if (!path) return false;
    std::optional<domain::CoreResult<void>> ready;
    domain::DomainCoordinator owner(*path, domain::DomainOpen::InitializePair, [&](auto value) { ready = std::move(value); });
    if (!nt::waitFor([&] { return ready.has_value(); }, 10000) || !ready->has_value()) return false;
    bool stopped = false;
    owner.close([&] { stopped = true; });
    return nt::waitFor([&] { return stopped; }, 10000);
}

class Library {
public:
    Library() : stateEnv("MUZAITEN_STATE_ROOT", state.pathString()), generation(domain::GenerationId::mint())
    {
        const auto profile = StoreGeneration::select().profile();
        ready = initializePair(profile, generation);
        database = profile.data + "/generations/" + generation.text() + "/core.sqlite";
        const auto pair = domain::HistoryPath::checked(profile, generation);
        if (pair) corePath = pair->corePath();
        root = media.filePath("Music");
        fs::create_directories(root);
    }

    bool start()
    {
        if (!ready || !fixture.start({}, 10000, &generation)) return false;
        ScanRoot source;
        source.path = root.string();
        source.name = "Music";
        source.scanEnabled = source.libraryEnabled = true;
        return fixture.core().database()->saveScanRoot(source);
    }

    bool scan()
    {
        bool finished = false, succeeded = false;
        auto connection = fixture.client().scanFinished.connectScoped([&](const ScanOutcome &outcome) {
            if (outcome.background) return;
            finished = true;
            succeeded = outcome.error.empty() && !outcome.canceled;
        });
        fixture.core().scanService()->startScan(root.string());
        return nt::waitFor([&] { return finished; }, 60000) && succeeded
            && nt::waitFor([&] { return fixture.core().scanService()->idle(); }, 60000);
    }

    // The recording that the file at a path was first captured as.
    std::string recording(const fs::path &path) const
    {
        return text("SELECT c.recording FROM ops_file_capture c JOIN ops_file_placement p USING(file_rid)"
                    " WHERE p.relative_path=?1", fs::relative(path, root).string());
    }

    std::string text(const char *sql, const std::string &argument = {}) const
    {
        sqlite3 *db = nullptr;
        sqlite3_stmt *row = nullptr;
        std::string result;
        if (sqlite3_open_v2(database.c_str(), &db, SQLITE_OPEN_READONLY, nullptr) == SQLITE_OK
            && sqlite3_prepare_v2(db, sql, -1, &row, nullptr) == SQLITE_OK) {
            if (!argument.empty())
                sqlite3_bind_text(row, 1, argument.data(), static_cast<int>(argument.size()), SQLITE_TRANSIENT);
            if (sqlite3_step(row) == SQLITE_ROW && sqlite3_column_type(row, 0) != SQLITE_NULL)
                result = reinterpret_cast<const char *>(sqlite3_column_text(row, 0));
        }
        sqlite3_finalize(row);
        sqlite3_close(db);
        return result;
    }

    nt::TempDir state, media;
    nt::ScopedEnv stateEnv;
    domain::GenerationId generation;
    bool ready = false;
    std::string database;
    std::optional<domain::CorePath> corePath;
    fs::path root;
    nt::RuntimeFixture fixture;
};

}

class CoreUpgradedSongTest final {
public:
    NT_SUITE(CoreUpgradedSongTest)
        NT_CASE(betterRipKeepsTheRating)
        NT_CASE(retitledMp3KeepsTheRating)
        NT_CASE(liveVersionWithItsOwnIdentifier)
        NT_CASE(liveVersionWithTheWrongIdentifier)
        NT_CASE(longerVersionWithTheWrongIdentifier)
        NT_CASE(otherSongWithTheWrongIdentifier)
        NT_CASE(ripWithoutIdentifier)
        NT_CASE(otherSongInTheSamePlace)
        NT_CASE(retitledMp3FromAnotherPlace)
    NT_END_SUITE()

    const Song studio;
    const Song untagged{.identifier = {}};
    const std::vector<std::string> highResolution{"-ar", "96000", "-sample_fmt", "s32"};

    void betterRipKeepsTheRating()
    {
        replace(".flac", studio, {.seconds = "8.6", .seed = 2, .encoding = highResolution}, true);
    }
    void retitledMp3KeepsTheRating() { replace(".mp3", untagged, {.title = "Corrected", .identifier = {}}, true); }
    void liveVersionWithItsOwnIdentifier()
    {
        replace(".flac", studio, {.album = "Live Album", .identifier = otherIdentifier, .seconds = "8.3", .seed = 2}, false);
    }
    void liveVersionWithTheWrongIdentifier()
    {
        replace(".flac", studio, {.album = "Live Album", .seconds = "8.3", .seed = 2}, false);
    }
    void longerVersionWithTheWrongIdentifier() { replace(".flac", studio, {.seconds = "10.5", .seed = 2}, false); }
    void otherSongWithTheWrongIdentifier() { replace(".flac", studio, {.title = "Another Title", .seed = 2}, false); }
    void ripWithoutIdentifier() { replace(".flac", untagged, {.identifier = {}, .seed = 2}, false); }
    void otherSongInTheSamePlace()
    {
        replace(".mp3", untagged, {.title = "Another Title", .identifier = {}, .seconds = "8.3", .seed = 2}, false);
    }
    void retitledMp3FromAnotherPlace()
    {
        replace(".mp3", untagged, {.title = "Another Title", .identifier = {}, .seed = 2, .track = "4"}, false);
    }

private:
    void replace(const std::string &extension, const Song &before, const Song &after, bool kept);
};

// The new file takes the path of the old one, as a tagger, a sync tool or a
// listener with a better copy leaves it.
void CoreUpgradedSongTest::replace(const std::string &extension, const Song &before, const Song &after, bool kept)
{
    Library library;
    const auto path = library.root / ("song" + extension);
    NT_VERIFY(writeSong(path, before));
    NT_VERIFY(library.start() && library.scan());
    const auto recording = library.recording(path);
    NT_VERIFY(!recording.empty());

    const fs::path other = library.media.filePath("other" + extension);
    NT_VERIFY(writeSong(other, after));
    fs::rename(other, path);
    NT_VERIFY(library.scan());
    NT_COMPARE(library.text("SELECT count(*) FROM ops_file_capture"), std::string("1"));
    NT_COMPARE(library.recording(path) == recording, kept);
    NT_VERIFY(library.fixture.shutdown());
}

NT_MAIN(CoreUpgradedSongTest)

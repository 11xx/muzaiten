#include "CatalogueContents.h"
#include "app/StoreGeneration.h"
#include "core/ScanRoot.h"
#include "db/Database.h"
#include "domain/CoreStore.h"
#include "domain/DomainCommands.h"
#include "domain/DomainCoordinator.h"
#include "domain/CoreSql.h"
#include "domain/HistoryStore.h"
#include "domain/SourceIndexWriter.h"
#include "musicdata/TransformRecords.h"
#include "musicdata/TypeId.h"
#include "projections/CatalogueCompiler.h"

#define private public
#include "app/AppCore.h"
#undef private

#include "native_test/NativeRuntimeFixture.h"
#include "native_test/NativeTest.h"
#include "native_test/NativeTestSupport.h"
#include "runtime/CoreClient.h"
#include "runtime/LibraryReader.h"
#include "runtime/ScanService.h"

#include <taglib/fileref.h>
#include <taglib/tpropertymap.h>

#include <algorithm>
#include <array>
#include <filesystem>
#include <format>
#include <optional>
#include <sqlite3.h>
#include <string>
#include <sys/stat.h>
#include <vector>

namespace domain = muzaiten::domain;
namespace fs = std::filesystem;
namespace projections = muzaiten::projections;

namespace {

bool writeSong(const fs::path &path, const std::string &sound = "sine=frequency=440:sample_rate=44100:duration=0.4")
{
    if (!nt::runProcess("ffmpeg", {"-v", "error", "-f", "lavfi", "-i", sound, "-ac", "2", "-sample_fmt",
            path.extension() == ".flac" ? "s16" : "s16p", path.string()}, 30000).ok())
        return false;
    TagLib::FileRef file(path.c_str(), false);
    TagLib::PropertyMap tags;
    for (const auto &[key, value] : {std::pair{"TITLE", "Invented Song"}, {"ARTIST", "Invented Band"},
             {"ALBUMARTIST", "Invented Band"}, {"ALBUM", "Invented Album"}, {"DATE", "2024"},
             {"DISCNUMBER", "1"}, {"TRACKNUMBER", "1"}})
        tags.insert(key, TagLib::String(value));
    return !file.isNull() && file.file()->setProperties(tags).isEmpty() && file.file()->save();
}

bool setTag(const fs::path &path, const char *key, const char *value)
{
    TagLib::FileRef file(path.c_str(), false);
    if (file.isNull()) return false;
    auto tags = file.file()->properties();
    tags.replace(key, TagLib::StringList{TagLib::String(value)});
    return file.file()->setProperties(tags).isEmpty() && file.file()->save();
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

    // The files that are on disk and belong to the recording.
    std::string presentFile(const std::string &recording) const
    {
        return text("SELECT group_concat(p.relative_path) FROM link_key k JOIN ops_file_placement p ON p.file_rid=k.from_rid"
                    " WHERE k.relation='file-of' AND k.state=3 AND p.present=1 AND k.to_term=?1", recording);
    }

    // The recording that a rating of the file at a path belongs to.
    std::string rated(const fs::path &path) const
    {
        const auto store = domain::CoreStore::open(*corePath);
        if (!store) return {};
        const auto selection = store->ratingSelection(path.string());
        return selection && *selection ? (*selection)->recording : std::string();
    }

    // The library as readers see it: brought up to date from the changed files
    // where possible, which has to give the same as building it from nothing.
    std::shared_ptr<const projections::CatalogueSnapshot> list()
    {
        const auto &config = *fixture.core().database();
        auto core = domain::CoreStore::open(*corePath);
        if (!core) return nullptr;
        auto current = projections::currentCatalogue(config, *corePath, *core);
        refreshed = current && current != held;
        projections::CatalogueRegistry::invalidate(projections::catalogueProjectionPath(*corePath));
        const auto built = projections::compileCatalogueProjection(config, *corePath);
        if (!built.ok) return nullptr;
        if (current) {
            const auto difference = catalogue_contents::firstDifference(
                catalogue_contents::contents(*current), catalogue_contents::contents(*built.snapshot));
            NT_VERIFY2(difference.empty(), difference);
        }
        return held = built.snapshot;
    }

    // Each row as its file, recording, title, album, artist, date, position and rating.
    std::vector<std::string> rows()
    {
        const auto snapshot = list();
        std::vector<std::string> out;
        for (std::uint32_t i = 0; snapshot && i < snapshot->trackCount(); ++i) {
            const auto &row = snapshot->tracks()[i];
            const auto track = snapshot->materializeTrack(i);
            out.push_back(std::format("{} {} {}|{}|{}|{}|{}.{}|{}", fs::relative(track.path, root).string(),
                snapshot->string(row.recording), track.title, track.albumTitle, track.albumArtistName, track.date,
                track.discNumber, track.trackNumber, track.hasUserRating ? track.effectiveRating0To100 : -1));
        }
        return out;
    }

    std::vector<std::string> albums()
    {
        const auto snapshot = list();
        std::vector<std::string> out;
        for (std::uint32_t i = 0; snapshot && i < snapshot->browseAlbums().size(); ++i) {
            const auto album = projections::browseAlbumFromSnapshot(*snapshot, i).display;
            out.push_back(std::format("{}|{}|{}|{}", album.title, album.albumArtistName, album.date, album.trackCount));
        }
        return out;
    }

    template<class Command>
    bool submit(std::string id, Command command)
    {
        std::optional<bool> done;
        auto &owner = *fixture.core().m_catalogueOwner;
        const auto sent = owner.submit(owner.aliveToken(), domain::CoreCommand{std::move(id), std::move(command), {}},
            [&](auto result) { done = result.has_value(); });
        return sent && nt::waitFor([&] { return done.has_value(); }, 10000) && *done;
    }

    bool rate(const std::string &recording, unsigned score)
    {
        const auto listener = domain::CoreStore::open(*corePath)->installation()->listener;
        return submit(muzaiten::musicdata::TypeId::mint("edit").format(),
            domain::EditAnnotation{listener, recording, 1, domain::RatingEdit{score}, {}});
    }

    bool listen(const std::string &recording)
    {
        using namespace muzaiten::musicdata;
        auto at = object();
        setMember(at, "utc", Value{std::uint64_t{1700000000000}});
        setMember(at, "precision", stringValue("millisecond"));
        setMember(at, "anchor", stringValue("start"));
        std::optional<bool> done;
        auto &owner = *fixture.core().m_catalogueOwner;
        const auto sent = owner.submit(owner.aliveToken(), domain::ListenCommand{TypeId::mint("listen").format(), recording,
            encodeRecord(at), {}, {}}, [&](auto result) { done = result.has_value(); });
        return sent && nt::waitFor([&] { return done.has_value(); }, 10000) && *done;
    }

    // Every stored source group.
    std::string groups() const
    {
        return text("SELECT group_concat(canonical||hex(body)) FROM (SELECT * FROM ops_source_group ORDER BY canonical)");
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
    std::shared_ptr<const projections::CatalogueSnapshot> held;
    bool refreshed = false;
    nt::RuntimeFixture fixture;
};

}


class CoreRetagAfterMoveTest final {
public:
    NT_SUITE(CoreRetagAfterMoveTest)
        NT_CASE(flacKeepsItsRating)
        NT_CASE(mp3KeepsItsRating)
        NT_CASE(replacedSongLosesTheMove)
        NT_CASE(sameSoundOnAnotherDiscLosesTheMove)
        NT_CASE(replacementSeenTwiceLosesTheMove)
        NT_CASE(longSilenceIsNoProof)
        NT_CASE(movedSongsAreListedOnce)
        NT_CASE(usedRecordingStaysListed)
        NT_CASE(olderStoreListsMovedSongsOnce)
        NT_CASE(newTrackNumberKeepsOneRow)
        NT_CASE(foldersShowTheRatingOfAMovedSong)
    NT_END_SUITE()

    void flacKeepsItsRating() { editMovedSong(".flac"); }
    void mp3KeepsItsRating() { editMovedSong(".mp3"); }
    void replacedSongLosesTheMove();
    void sameSoundOnAnotherDiscLosesTheMove();
    void replacementSeenTwiceLosesTheMove();
    void longSilenceIsNoProof();
    void movedSongsAreListedOnce();
    void usedRecordingStaysListed();
    void olderStoreListsMovedSongsOnce();
    void newTrackNumberKeepsOneRow();
    void foldersShowTheRatingOfAMovedSong();

private:
    void editMovedSong(const std::string &extension);
};

void CoreRetagAfterMoveTest::editMovedSong(const std::string &extension)
{
    Library library;
    const auto first = library.root / ("first" + extension), second = library.root / ("second" + extension),
               third = library.root / ("third" + extension);
    NT_VERIFY(writeSong(first));
    NT_VERIFY(library.start() && library.scan());
    const auto recording = library.recording(first);
    NT_VERIFY(!recording.empty());
    fs::rename(first, second);
    NT_VERIFY(library.scan());
    NT_COMPARE(library.rated(second), recording);

    NT_VERIFY(setTag(second, "GENRE", "Folk"));
    NT_VERIFY(library.scan());
    NT_COMPARE(library.rated(second), recording);

    fs::rename(second, third);
    NT_VERIFY(library.scan());
    NT_COMPARE(library.rated(third), recording);
    NT_COMPARE(library.presentFile(recording), "third" + extension);
    NT_VERIFY(library.fixture.shutdown());
}

// Another song under the name of a moved one does not take over its recording.
void CoreRetagAfterMoveTest::replacedSongLosesTheMove()
{
    Library library;
    const auto first = library.root / "first.mp3", second = library.root / "second.mp3";
    NT_VERIFY(writeSong(first));
    NT_VERIFY(library.start() && library.scan());
    const auto recording = library.recording(first);
    fs::rename(first, second);
    NT_VERIFY(library.scan());
    NT_COMPARE(library.rated(second), recording);

    const fs::path other = library.media.filePath("other.mp3");
    NT_VERIFY(writeSong(other) && setTag(other, "TITLE", "Another Song") && setTag(other, "TRACKNUMBER", "7"));
    fs::rename(other, second);
    NT_VERIFY(library.scan());
    NT_VERIFY(library.rated(second) != recording);
    NT_VERIFY(library.fixture.shutdown());
}

// Two discs can hold the same sound, such as a hidden silent track.
void CoreRetagAfterMoveTest::sameSoundOnAnotherDiscLosesTheMove()
{
    Library library;
    const auto first = library.root / "first.flac", second = library.root / "second.flac";
    NT_VERIFY(writeSong(first));
    NT_VERIFY(library.start() && library.scan());
    const auto recording = library.recording(first);
    fs::rename(first, second);
    NT_VERIFY(library.scan());
    NT_COMPARE(library.rated(second), recording);

    const fs::path other = library.media.filePath("other.flac");
    NT_VERIFY(writeSong(other) && setTag(other, "DISCNUMBER", "2") && setTag(other, "TRACKNUMBER", "9"));
    fs::rename(other, second);
    NT_VERIFY(library.scan());
    NT_VERIFY(library.rated(second) != recording);
    NT_VERIFY(library.fixture.shutdown());
}

// Another sound with the same tags does not become the moved song once it is read again.
void CoreRetagAfterMoveTest::replacementSeenTwiceLosesTheMove()
{
    Library library;
    const auto first = library.root / "first.mp3", second = library.root / "second.mp3";
    NT_VERIFY(writeSong(first));
    NT_VERIFY(library.start() && library.scan());
    const auto recording = library.recording(first);
    fs::rename(first, second);
    NT_VERIFY(library.scan());
    NT_COMPARE(library.rated(second), recording);

    const fs::path other = library.media.filePath("other.mp3");
    NT_VERIFY(writeSong(other, "sine=frequency=880:sample_rate=44100:duration=0.4"));
    fs::rename(other, second);
    NT_VERIFY(library.scan());
    NT_VERIFY(library.rated(second) != recording);
    fs::last_write_time(second, fs::last_write_time(second) + std::chrono::seconds(5));
    NT_VERIFY(library.scan());
    NT_VERIFY(library.rated(second) != recording);
    NT_VERIFY(library.fixture.shutdown());
}

// Two silent files sound the same whatever they are. A long file with sound is
// still the same song under a new title.
void CoreRetagAfterMoveTest::longSilenceIsNoProof()
{
    Library library;
    const std::vector<std::pair<std::string, std::string>> songs{
        {"silent.flac", "anullsrc=sample_rate=44100:duration=420"}, {"noise.flac", "anoisesrc=sample_rate=44100:duration=420:seed=7"}};
    for (const auto &[name, sound] : songs) NT_VERIFY(writeSong(library.root / name, sound));
    NT_VERIFY(library.start() && library.scan());
    for (const auto &[name, sound] : songs) {
        const auto path = library.root / name, other = library.media.filePath(name);
        const auto recording = library.recording(path);
        NT_VERIFY(!recording.empty());
        fs::copy_file(path, other);
        NT_VERIFY(setTag(other, "TITLE", "Another Song") && setTag(other, "ARTIST", "Another Band"));
        fs::rename(other, path);
        NT_VERIFY(library.scan());
        NT_VERIFY2((library.recording(path) == recording) == name.starts_with("noise"), name);
    }
    NT_VERIFY(library.fixture.shutdown());
}

// An album whose folder was renamed keeps one row for each song, with its
// recording, rating, tags and position. Another file in the place of a moved
// song is listed as itself.
void CoreRetagAfterMoveTest::movedSongsAreListedOnce()
{
    Library library;
    std::vector<std::string> recordings;
    fs::create_directories(library.root / "a");
    for (int i = 1; i <= 3; ++i) {
        const auto path = library.root / "a" / std::format("{}.mp3", i);
        NT_VERIFY(writeSong(path, std::format("sine=frequency={}:sample_rate=44100:duration=0.4", 300 + 100 * i)));
        NT_VERIFY(setTag(path, "TITLE", std::format("Song {}", i).c_str()) && setTag(path, "TRACKNUMBER", std::to_string(i).c_str()));
    }
    NT_VERIFY(library.start() && library.scan());
    for (int i = 1; i <= 3; ++i) {
        recordings.push_back(library.recording(library.root / "a" / std::format("{}.mp3", i)));
        NT_VERIFY(library.rate(recordings.back(), 20 * i));
    }
    const auto expected = [&](const std::string &folder) {
        std::vector<std::string> out;
        for (int i = 1; i <= 3; ++i)
            out.push_back(std::format("{}/{}.mp3 {} Song {}|Invented Album|Invented Band|2024|1.{}|{}", folder, i,
                recordings[i - 1], i, i, 20 * i));
        return out;
    };
    const std::vector<std::string> album{"Invented Album|Invented Band|2024|3"};
    NT_COMPARE(library.rows(), expected("a"));
    NT_COMPARE(library.albums(), album);
    // The second rename and the return to the first name start from a moved song.
    for (const auto &[from, to] : {std::pair{"a", "b"}, {"b", "c"}, {"c", "a"}}) {
        fs::rename(library.root / from, library.root / to);
        NT_VERIFY(library.scan());
        NT_COMPARE(library.rows(), expected(to));
        NT_VERIFY(library.refreshed);
        NT_COMPARE(library.albums(), album);
        for (int i = 1; i <= 3; ++i)
            NT_COMPARE(library.rated(library.root / to / std::format("{}.mp3", i)), recordings[i - 1]);
    }

    fs::rename(library.root / "a", library.root / "d");
    NT_VERIFY(library.scan());
    NT_COMPARE(library.rows(), expected("d"));
    const auto second = library.root / "d" / "2.mp3", other = fs::path(library.media.filePath("other.mp3"));
    NT_VERIFY(writeSong(other, "sine=frequency=880:sample_rate=44100:duration=0.4") && setTag(other, "TITLE", "Another Song")
        && setTag(other, "ALBUM", "Another Album") && setTag(other, "TRACKNUMBER", "9"));
    fs::rename(other, second);
    NT_VERIFY(library.scan());
    const auto rows = library.rows();
    NT_VERIFY(library.refreshed);
    NT_COMPARE(rows.size(), std::size_t(3));
    NT_COMPARE(rows[0], expected("d")[0]);
    NT_COMPARE(rows[1], std::format("d/2.mp3 {} Another Song|Another Album|Invented Band|2024|1.9|-1", library.recording(second)));
    NT_VERIFY(library.recording(second) != recordings[1]);
    NT_COMPARE(rows[2], expected("d")[2]);
    NT_COMPARE(library.albums().size(), std::size_t(2));
    NT_VERIFY(library.fixture.shutdown());
}

// The recording that the scan gave a moved file stays listed once the listener
// has rated or played it.
void CoreRetagAfterMoveTest::usedRecordingStaysListed()
{
    for (const bool played : {false, true}) {
        Library library;
        const auto first = library.root / "first.mp3", second = library.root / "second.mp3";
        NT_VERIFY(writeSong(first));
        NT_VERIFY(library.start() && library.scan());
        const auto song = library.recording(first);
        fs::rename(first, second);
        NT_VERIFY(library.scan());
        NT_COMPARE(library.rows().size(), std::size_t(1));
        const auto own = library.recording(second);
        NT_VERIFY(own != song);
        NT_VERIFY(played ? library.listen(own) : library.rate(own, 40));
        if (played) {
            fs::last_write_time(second, fs::last_write_time(second) + std::chrono::seconds(5));
            NT_VERIFY(library.scan());
        }
        const auto rows = library.rows();
        NT_COMPARE(rows.size(), std::size_t(2));
        for (const auto &recording : {song, own})
            NT_VERIFY(std::ranges::any_of(rows, [&](const auto &row) { return row.contains(recording); }));
        // Another rename takes both along.
        fs::rename(second, library.root / "third.mp3");
        NT_VERIFY(library.scan());
        const auto later = library.rows();
        NT_COMPARE(later.size(), std::size_t(2));
        for (const auto &recording : {song, own})
            NT_VERIFY(std::ranges::any_of(later, [&](const auto &row) { return row.contains(recording); }));
        NT_VERIFY(library.fixture.shutdown());
    }
}

// A new track number gives the file another track beside its moved one.
void CoreRetagAfterMoveTest::newTrackNumberKeepsOneRow()
{
    Library library;
    const auto first = library.root / "first.flac", second = library.root / "second.flac",
               third = library.root / "third.flac";
    NT_VERIFY(writeSong(first));
    NT_VERIFY(library.start() && library.scan());
    const auto song = library.recording(first);
    NT_VERIFY(library.rate(song, 60));
    fs::rename(first, second);
    NT_VERIFY(library.scan());
    const auto expected = [&](const std::string &name, int position) {
        return std::vector{std::format("{} {} Invented Song|Invented Album|Invented Band|2024|1.{}|60", name, song, position)};
    };
    NT_COMPARE(library.rows(), expected("second.flac", 1));
    for (const int position : {2, 3}) {
        NT_VERIFY(setTag(second, "TRACKNUMBER", std::to_string(position).c_str()));
        NT_VERIFY(library.scan());
        NT_COMPARE(library.rows(), expected("second.flac", position));
        NT_VERIFY(library.refreshed);
    }
    fs::rename(second, third);
    NT_VERIFY(library.scan());
    NT_COMPARE(library.rows(), expected("third.flac", 3));
    NT_COMPARE(library.rated(third), song);
    NT_VERIFY(library.fixture.shutdown());
}

// Files reads a folder without the stored list.
void CoreRetagAfterMoveTest::foldersShowTheRatingOfAMovedSong()
{
    Library library;
    const auto first = library.root / "first.mp3", second = library.root / "second.mp3";
    NT_VERIFY(writeSong(first));
    NT_VERIFY(library.start() && library.scan());
    NT_VERIFY(library.rate(library.recording(first), 60));
    fs::rename(first, second);
    NT_VERIFY(library.scan());

    LibraryReader reader({library.fixture.core().m_stores.library(false), {}, {}, {}},
        std::make_shared<const domain::CorePath>(*library.corePath));
    std::optional<std::vector<Track>> present, recorded;
    reader.localDirectory(library.fixture.client().aliveToken(), 1, library.root.string(), [&](auto result) {
        if (result.value) present = result.value->tracks;
    });
    reader.recordedDirectory(library.fixture.client().aliveToken(), 1, library.root.string(), true, [&](auto result) {
        if (result.value) recorded = result.value->rows.tracks;
    });
    NT_VERIFY(nt::waitFor([&] { return present && recorded; }, 10000));
    for (const auto &tracks : {*present, *recorded}) {
        const auto row = std::ranges::find(tracks, second.string(), &Track::path);
        NT_VERIFY(row != tracks.end());
        NT_VERIFY(row->hasUserRating);
        NT_COMPARE(row->effectiveRating0To100, 60);
    }
    bool stopped = false;
    auto connection = reader.stopped.connectScoped([&] { stopped = true; });
    reader.stop();
    NT_VERIFY(nt::waitFor([&] { return stopped; }, 10000));
    NT_VERIFY(library.fixture.shutdown());
}

// A store of Core schema 34 lists a moved song under both of its recordings.
void CoreRetagAfterMoveTest::olderStoreListsMovedSongsOnce()
{
    Library library;
    const auto first = library.root / "first.mp3", second = library.root / "second.mp3";
    NT_VERIFY(writeSong(first));
    NT_VERIFY(library.start() && library.scan());
    fs::rename(first, second);
    NT_VERIFY(library.scan());
    const auto groups = library.groups(), own = library.recording(second);
    NT_VERIFY(!groups.contains(own));
    NT_VERIFY(library.fixture.shutdown());
    {
        namespace detail = domain::detail;
        const detail::Database db(library.database, true);
        detail::Transaction tx(db);
        db.exec("CREATE TEMP TABLE held AS SELECT * FROM ops_binding_source");
        // Without the proof of the move the recording of the scan is listed.
        db.exec("UPDATE ops_binding_source SET rule='held'");
        detail::SourceIndexWriter::backfill(db, {});
        db.exec("UPDATE ops_binding_source SET rule=(SELECT h.rule FROM temp.held h"
                " WHERE h.file_rid=ops_binding_source.file_rid AND h.target=ops_binding_source.target)");
        db.exec("DROP TABLE temp.held");
        for (const auto *index : {"ops_track_owner_release", "occurrence_recording", "occurrence_bound", "ops_rating_act_recording",
                 "ops_binding_restore_target", "ops_binding_restore_recording"})
            db.exec((std::string("DROP INDEX ") + index).c_str());
        db.exec("PRAGMA user_version=34");
        tx.commit();
    }
    NT_VERIFY(library.groups().contains(own));
    {
        nt::RuntimeFixture again;
        NT_VERIFY(again.start({}, 10000, &library.generation));
        NT_COMPARE(library.text("PRAGMA user_version"), std::string("35"));
        NT_COMPARE(library.groups(), groups);
        NT_VERIFY(again.shutdown());
    }
}

NT_MAIN(CoreRetagAfterMoveTest)

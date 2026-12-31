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
#include "runtime/RatingSyncService.h"
#include "runtime/ScanService.h"

#include <taglib/fileref.h>
#include <taglib/tpropertymap.h>

#include <fcntl.h>
#include <array>
#include <algorithm>
#include <filesystem>
#include <optional>
#include <sqlite3.h>
#include <string>
#include <sys/stat.h>
#include <vector>

namespace domain = muzaiten::domain;
namespace fs = std::filesystem;

namespace {

// The files are larger than the 32 MiB that a scan hashes, so they have no
// checksum. Everything after the short song is a hole.
bool writeSong(const fs::path &path, const std::string &title, int seed)
{
    if (!nt::runProcess("ffmpeg", {"-v", "error", "-y", "-f", "lavfi",
            "-i", "anoisesrc=r=44100:d=1:seed=" + std::to_string(seed),
            "-ac", "2", "-b:a", "320k", path.string()}, 60000).ok())
        return false;
    TagLib::FileRef file(path.c_str(), false);
    TagLib::PropertyMap tags;
    if (!title.empty())
        for (const auto &[key, value] : {std::pair{"TITLE", title}, {"ARTIST", std::string("Invented Band")},
                 {"ALBUMARTIST", std::string("Invented Band")}, {"ALBUM", std::string("Invented Album")},
                 {"DATE", std::string("2024")}, {"DISCNUMBER", std::string("1")}, {"TRACKNUMBER", std::string("1")}})
            tags.insert(key, TagLib::String(value));
    if (file.isNull() || !file.file()->setProperties(tags).isEmpty() || !file.file()->save()) return false;
    fs::resize_file(path, 33u * 1024 * 1024);
    return true;
}

// Another song with the size and the modification time of the first one.
bool imitate(const fs::path &path, const struct stat &model)
{
    fs::resize_file(path, static_cast<std::uintmax_t>(model.st_size));
    const timespec times[]{model.st_atim, model.st_mtim};
    return ::utimensat(AT_FDCWD, path.c_str(), times, 0) == 0;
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


class CoreRenameWithoutChecksumTest final {
public:
    NT_SUITE(CoreRenameWithoutChecksumTest)
        NT_CASE(renamedFolderKeepsItsRatings)
        NT_CASE(secondRenameKeepsTheRating)
        NT_CASE(newSongWithTheOldFileNumber)
        NT_CASE(untitledSongWithTheOldFileNumber)
        NT_CASE(filesWithTheSameSizeAndTime)
        NT_CASE(copiedFileIsNotARename)
        NT_CASE(twoNewCandidates)
        NT_CASE(twoLostSongs)
        NT_CASE(replacedSongIsNotInherited)
        NT_CASE(sameTagsAndDifferentChecksum)
        NT_CASE(newRatingKeepsTheRenamedSong)
        NT_CASE(renameOnARenumberedDisk)
        NT_CASE(renameOnADiskWithExchangedNumbers)
    NT_END_SUITE()

    void renamedFolderKeepsItsRatings();
    void secondRenameKeepsTheRating();
    void newSongWithTheOldFileNumber() { reuseNumber("First Song", "Second Song"); }
    void untitledSongWithTheOldFileNumber() { reuseNumber({}, {}); }
    void filesWithTheSameSizeAndTime();
    void copiedFileIsNotARename();
    void twoNewCandidates();
    void twoLostSongs();
    void replacedSongIsNotInherited();
    void sameTagsAndDifferentChecksum();
    void newRatingKeepsTheRenamedSong();
    void renameOnARenumberedDisk() { renumberAndRename(false); }
    void renameOnADiskWithExchangedNumbers() { renumberAndRename(true); }

private:
    void reuseNumber(const std::string &before, const std::string &after);
    void renumberAndRename(bool exchanged);
};

void CoreRenameWithoutChecksumTest::renamedFolderKeepsItsRatings()
{
    Library library;
    const auto before = library.root / "Before", after = library.root / "After";
    fs::create_directories(before);
    const auto name = [](int number) { return std::to_string(number) + ".mp3"; };
    for (int number = 1; number <= 20; ++number)
        NT_VERIFY(writeSong(before / name(number), "Song " + std::to_string(number), number));
    NT_VERIFY(library.start() && library.scan());
    NT_COMPARE(library.text("SELECT count(whole) FROM ops_binding_content"), std::string("0"));
    std::vector<std::string> recordings;
    for (int number = 1; number <= 20; ++number) recordings.push_back(library.recording(before / name(number)));

    fs::rename(before, after);
    NT_VERIFY(library.scan());
    for (int number = 1; number <= 20; ++number)
        NT_COMPARE(library.rated(after / name(number)), recordings[static_cast<std::size_t>(number - 1)]);
    NT_VERIFY(library.fixture.shutdown());
}

void CoreRenameWithoutChecksumTest::secondRenameKeepsTheRating()
{
    Library library;
    const auto first = library.root / "first.mp3", second = library.root / "second.mp3", third = library.root / "third.mp3";
    NT_VERIFY(writeSong(first, "First Song", 1));
    NT_VERIFY(library.start() && library.scan());
    const auto recording = library.recording(first);
    fs::rename(first, second);
    NT_VERIFY(library.scan());
    fs::rename(second, third);
    NT_VERIFY(library.scan());
    NT_COMPARE(library.rated(third), recording);
    NT_COMPARE(library.presentFile(recording), std::string("third.mp3"));
    NT_VERIFY(library.fixture.shutdown());
}

// A disk can give the number of a deleted file to the next new file. Writing
// another song into the renamed file has the same result on every file system.
void CoreRenameWithoutChecksumTest::reuseNumber(const std::string &before, const std::string &after)
{
    Library library;
    const auto old = library.root / "old.mp3", fresh = library.root / "new.mp3";
    NT_VERIFY(writeSong(old, before, 1));
    NT_VERIFY(library.start() && library.scan());
    const auto recording = library.recording(old);
    struct stat was {}, now {};
    NT_COMPARE(::stat(old.c_str(), &was), 0);

    const fs::path other = library.media.filePath("other.mp3");
    NT_VERIFY(writeSong(other, after, 2));
    fs::rename(old, fresh);
    fs::copy_file(other, fresh, fs::copy_options::overwrite_existing);
    const timespec times[]{was.st_atim, was.st_mtim};
    NT_COMPARE(::utimensat(AT_FDCWD, fresh.c_str(), times, 0), 0);
    NT_COMPARE(::stat(fresh.c_str(), &now), 0);
    NT_VERIFY(now.st_ino == was.st_ino && now.st_size == was.st_size
        && now.st_mtim.tv_sec == was.st_mtim.tv_sec && now.st_mtim.tv_nsec == was.st_mtim.tv_nsec);
    NT_VERIFY(library.scan());

    NT_COMPARE(library.presentFile(recording), std::string());
    NT_VERIFY(library.rated(fresh) != recording);
    NT_VERIFY(library.fixture.shutdown());
}

void CoreRenameWithoutChecksumTest::filesWithTheSameSizeAndTime()
{
    Library library;
    const auto first = library.root / "a.mp3", second = library.root / "b.mp3";
    NT_VERIFY(writeSong(first, "First Song", 1) && writeSong(second, "Second Song", 2));
    struct stat info {};
    NT_COMPARE(::stat(first.c_str(), &info), 0);
    const timespec times[]{info.st_atim, info.st_mtim};
    NT_COMPARE(::utimensat(AT_FDCWD, second.c_str(), times, 0), 0);
    NT_COMPARE(fs::file_size(first), fs::file_size(second));
    NT_VERIFY(library.start() && library.scan());
    const auto one = library.recording(first), two = library.recording(second);

    const auto third = library.root / "c.mp3", fourth = library.root / "d.mp3";
    fs::rename(first, fourth);
    fs::rename(second, third);
    NT_VERIFY(library.scan());
    NT_COMPARE(library.rated(fourth), one);
    NT_COMPARE(library.rated(third), two);
    NT_VERIFY(library.fixture.shutdown());
}

// A copy with preserved times has a number of its own and no checksum to prove it.
void CoreRenameWithoutChecksumTest::copiedFileIsNotARename()
{
    Library library;
    const auto old = library.root / "old.mp3", copy = library.root / "copy.mp3";
    NT_VERIFY(writeSong(old, "First Song", 1));
    NT_VERIFY(library.start() && library.scan());
    const auto recording = library.recording(old);
    NT_VERIFY(nt::runProcess("cp", {"-p", old.string(), copy.string()}, 15000).ok());
    fs::remove(old);
    NT_VERIFY(library.scan());
    NT_VERIFY(library.rated(copy) != recording);
    NT_VERIFY(library.fixture.shutdown());
}

// Two names of one file describe the lost song equally well.
void CoreRenameWithoutChecksumTest::twoNewCandidates()
{
    Library library;
    const auto old = library.root / "old.mp3", one = library.root / "one.mp3", two = library.root / "two.mp3";
    NT_VERIFY(writeSong(old, "First Song", 1));
    NT_VERIFY(library.start() && library.scan());
    const auto recording = library.recording(old);
    fs::rename(old, one);
    fs::create_hard_link(one, two);
    NT_VERIFY(library.scan());
    NT_COMPARE(library.presentFile(recording), std::string());
    NT_VERIFY(library.rated(one) != recording && library.rated(two) != recording);
    NT_VERIFY(library.fixture.shutdown());
}

// Two lost songs with the same description leave one new file. The number alone
// does not say whose it is.
void CoreRenameWithoutChecksumTest::twoLostSongs()
{
    Library library;
    const auto first = library.root / "a.mp3", second = library.root / "b.mp3", fresh = library.root / "c.mp3";
    NT_VERIFY(writeSong(first, "First Song", 1) && writeSong(second, "First Song", 2));
    struct stat model {};
    NT_COMPARE(::stat(first.c_str(), &model), 0);
    NT_VERIFY(imitate(second, model));
    NT_VERIFY(library.start() && library.scan());
    const auto one = library.recording(first), two = library.recording(second);
    fs::rename(first, fresh);
    fs::remove(second);
    NT_VERIFY(library.scan());
    NT_COMPARE(library.presentFile(one), std::string());
    NT_COMPARE(library.presentFile(two), std::string());
    NT_VERIFY(library.fixture.shutdown());
}

// A renamed song was replaced by another one with the same tags. The next
// rename does not bring the rating of the first song back.
void CoreRenameWithoutChecksumTest::replacedSongIsNotInherited()
{
    Library library;
    const auto first = library.root / "first.mp3", second = library.root / "second.mp3", third = library.root / "third.mp3";
    NT_VERIFY(writeSong(first, "First Song", 1));
    NT_VERIFY(library.start() && library.scan());
    const auto recording = library.recording(first);
    fs::rename(first, second);
    NT_VERIFY(library.scan());
    NT_COMPARE(library.rated(second), recording);

    const fs::path other = library.media.filePath("other.mp3");
    NT_VERIFY(writeSong(other, "First Song", 2));
    fs::resize_file(other, 34u * 1024 * 1024);
    fs::rename(other, second);
    NT_VERIFY(library.scan());
    NT_VERIFY(library.rated(second) != recording);
    fs::rename(second, third);
    NT_VERIFY(library.scan());
    NT_VERIFY(library.rated(third) != recording);
    NT_VERIFY(library.fixture.shutdown());
}

// Where both files were read whole, a different checksum outweighs the number.
void CoreRenameWithoutChecksumTest::sameTagsAndDifferentChecksum()
{
    Library library;
    const auto old = library.root / "old.mp3", fresh = library.root / "new.mp3";
    const fs::path other = library.media.filePath("other.mp3");
    NT_VERIFY(writeSong(old, "First Song", 1) && writeSong(other, "First Song", 2));
    fs::resize_file(old, 1024 * 1024);
    fs::resize_file(other, 1024 * 1024);
    NT_VERIFY(library.start() && library.scan());
    NT_COMPARE(library.text("SELECT count(whole) FROM ops_binding_content"), std::string("1"));
    const auto recording = library.recording(old);
    struct stat model {};
    NT_COMPARE(::stat(old.c_str(), &model), 0);
    fs::rename(old, fresh);
    fs::copy_file(other, fresh, fs::copy_options::overwrite_existing);
    NT_VERIFY(imitate(fresh, model));
    NT_VERIFY(library.scan());
    NT_COMPARE(library.presentFile(recording), std::string());
    NT_VERIFY(library.rated(fresh) != recording);
    NT_VERIFY(library.fixture.shutdown());
}

// A rating is written into the file, which gives it another number and time.
void CoreRenameWithoutChecksumTest::newRatingKeepsTheRenamedSong()
{
    Library library;
    const auto first = library.root / "first.mp3", second = library.root / "second.mp3", third = library.root / "third.mp3";
    NT_VERIFY(writeSong(first, "First Song", 1));
    NT_VERIFY(library.start() && library.scan());
    const auto recording = library.recording(first);
    fs::rename(first, second);
    NT_VERIFY(library.scan());
    NT_COMPARE(library.rated(second), recording);

    std::optional<std::string> refused;
    auto *ratings = library.fixture.core().ratingSyncService();
    ratings->selectTrackForRating(second.string(), [&](Track track, std::string error) {
        if (!error.empty()) refused = error;
        else ratings->applyIsolatedRating(track, 80, [&](RatingEditAck ack) { refused = ack.error; });
    });
    NT_VERIFY(nt::waitFor([&] { return refused.has_value(); }, 10000));
    NT_COMPARE(*refused, std::string());
    NT_VERIFY(nt::waitFor([&] {
        return library.text("SELECT count(*) FROM ops_rating_publication WHERE settled=1") == "1";
    }, 20000));
    NT_COMPARE(library.text("SELECT count(*) FROM ops_rating_publication WHERE settled=0"), std::string("0"));
    NT_COMPARE(library.rated(second), recording);
    NT_VERIFY(library.scan());
    NT_COMPARE(library.rated(second), recording);
    fs::rename(second, third);
    NT_VERIFY(library.scan());
    NT_COMPARE(library.rated(third), recording);
    NT_VERIFY(library.fixture.shutdown());
}

// FAT stores no file numbers and keeps times in steps of two seconds. Each
// mount numbers the files again, so a song can get the number that another song
// had before. This repeats both properties with ordinary files.
void CoreRenameWithoutChecksumTest::renumberAndRename(bool exchanged)
{
    constexpr int songs = 6;
    Library library;
    const auto before = library.root / "Before", after = library.root / "After";
    fs::create_directories(before);
    const auto name = [](int number) { return std::to_string(number) + ".mp3"; };
    const auto number = [](const fs::path &path) {
        struct stat info {};
        return ::stat(path.c_str(), &info) == 0 ? info.st_ino : 0;
    };
    const auto coarseTime = [](const fs::path &path) {
        const timespec times[]{{.tv_sec = 1700000000, .tv_nsec = 0}, {.tv_sec = 1700000000, .tv_nsec = 0}};
        return ::utimensat(AT_FDCWD, path.c_str(), times, 0) == 0;
    };
    for (int song = 0; song < songs; ++song)
        NT_VERIFY(writeSong(before / name(song), "Song " + std::to_string(song), song + 1) && coarseTime(before / name(song)));
    NT_VERIFY(library.start() && library.scan());
    std::vector<std::string> recordings;
    std::vector<ino_t> numbers;
    for (int song = 0; song < songs; ++song) {
        recordings.push_back(library.recording(before / name(song)));
        numbers.push_back(number(before / name(song)));
    }

    // The song takes the file of the next one, or a file of its own.
    const fs::path mount = library.media.filePath("mount");
    fs::create_directories(mount);
    for (int song = 0; song < songs; ++song) fs::copy_file(before / name(song), mount / name(song));
    fs::create_directories(after);
    for (int song = 0; song < songs; ++song) {
        const auto file = after / name(song);
        if (exchanged) {
            fs::rename(before / name((song + 1) % songs), file);
            fs::copy_file(mount / name(song), file, fs::copy_options::overwrite_existing);
            NT_COMPARE(number(file), numbers[static_cast<std::size_t>((song + 1) % songs)]);
        } else {
            fs::rename(mount / name(song), file);
            NT_VERIFY(!std::ranges::contains(numbers, number(file)));
        }
        NT_VERIFY(coarseTime(file));
    }
    fs::remove_all(before);
    NT_VERIFY(library.scan());

    for (int song = 0; song < songs; ++song) {
        const auto rated = library.rated(after / name(song));
        NT_VERIFY(!rated.empty());
        NT_VERIFY(!std::ranges::contains(recordings, rated));
    }
    NT_VERIFY(library.fixture.shutdown());
}

NT_MAIN(CoreRenameWithoutChecksumTest)

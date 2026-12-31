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

bool writeSong(const fs::path &path, int frequency, const std::string &title)
{
    fs::create_directories(path.parent_path());
    if (!nt::runProcess("ffmpeg", {"-v", "error", "-f", "lavfi",
            "-i", "sine=frequency=" + std::to_string(frequency) + ":sample_rate=8000:duration=0.4",
            "-ac", "2", "-y", path.string()}, 15000).ok())
        return false;
    TagLib::FileRef file(path.c_str(), false);
    TagLib::PropertyMap tags;
    for (const auto &[key, value] : {std::pair{"TITLE", title}, {"ARTIST", std::string("Invented Band")},
             {"ALBUM", std::string("Invented Album")}, {"TRACKNUMBER", std::string("1")}})
        tags.insert(key, TagLib::String(value, TagLib::String::UTF8));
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

class CoreFileRetitleTest final {
public:
    NT_SUITE(CoreFileRetitleTest)
        NT_CASE(rewrittenFlacKeepsItsRecording)
        NT_CASE(rewrittenWaveKeepsItsRecording)
        NT_CASE(otherAudioStartsAnotherRecording)
    NT_END_SUITE()

    void rewrittenFlacKeepsItsRecording() { replaceFile("flac", 440, true); }
    void rewrittenWaveKeepsItsRecording() { replaceFile("wav", 440, true); }
    void otherAudioStartsAnotherRecording() { replaceFile("flac", 550, false); }

private:
    void replaceFile(const std::string &format, int frequency, bool kept);
};

// Tag editors and sync tools write a new file and rename it over the old one.
void CoreFileRetitleTest::replaceFile(const std::string &format, int frequency, bool kept)
{
    Library library;
    const auto path = library.root / ("song." + format);
    NT_VERIFY(writeSong(path, 440, "Speling Mistake"));
    NT_VERIFY(library.start());
    NT_VERIFY(library.scan());
    const auto before = library.recording(path);
    NT_VERIFY(!before.empty());

    const auto rewritten = library.media.filePath("rewritten." + format);
    NT_VERIFY(writeSong(rewritten, frequency, "Spelling Mistake"));
    fs::rename(rewritten, path);
    NT_VERIFY(library.scan());

    NT_COMPARE(library.text("SELECT count(*) FROM ops_file_capture"), std::string("1"));
    NT_COMPARE(library.recording(path) == before, kept);
    NT_COMPARE(library.text("SELECT count(*) FROM link_key WHERE relation='file-of' AND state=3 AND to_term=?1", before),
        std::string(kept ? "1" : "0"));
    NT_VERIFY(library.fixture.shutdown());
}

NT_MAIN(CoreFileRetitleTest)

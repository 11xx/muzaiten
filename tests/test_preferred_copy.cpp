// Choosing the preferred copy of a song reads the whole library and the
// analysis store. The runtime thread must stay free meanwhile, and choices must
// commit in the order they were made.
#include <any>
#include <sstream>
#define private public
#include "app/AppCore.h"
#undef private

#include "app/AppPaths.h"
#include "app/StoreGeneration.h"
#include "db/Database.h"
#include "domain/DomainCoordinator.h"
#include "domain/HistoryStore.h"
#include "features/AnalysisSource.h"
#include "native/SqliteDb.h"
#include "native_test/NativeRuntimeFixture.h"
#include "native_test/NativeTest.h"
#include "native_test/NativeTestSupport.h"
#include "reco/SelectedRadioLibrary.h"
#include "runtime/ScanService.h"

#include <taglib/fileref.h>
#include <taglib/tpropertymap.h>

#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>

namespace {

void appendLe(std::string &out, std::uint32_t value, int bytes)
{
    for (int i = 0; i < bytes; ++i) out.push_back(static_cast<char>((value >> (8 * i)) & 0xffu));
}

bool writeSong(const std::string &path, const char *title, const char *artist, const char *albumArtist,
               const char *album, char fill)
{
    constexpr std::uint32_t rate = 8000;
    constexpr std::uint32_t bytes = rate * 2 * 2;
    std::string wav = "RIFF";
    appendLe(wav, 36 + bytes, 4);
    wav += "WAVEfmt ";
    appendLe(wav, 16, 4);
    appendLe(wav, 1, 2);
    appendLe(wav, 1, 2);
    appendLe(wav, rate, 4);
    appendLe(wav, rate * 2, 4);
    appendLe(wav, 2, 2);
    appendLe(wav, 16, 2);
    wav += "data";
    appendLe(wav, bytes, 4);
    wav.append(bytes, fill);
    if (!nt::writeFile(path, wav)) return false;
    TagLib::FileRef ref(path.c_str(), false);
    if (ref.isNull() || ref.file() == nullptr) return false;
    TagLib::PropertyMap tags;
    tags.insert("TITLE", TagLib::String(title, TagLib::String::UTF8));
    tags.insert("ARTIST", TagLib::String(artist, TagLib::String::UTF8));
    tags.insert("ALBUMARTIST", TagLib::String(albumArtist, TagLib::String::UTF8));
    tags.insert("ALBUM", TagLib::String(album, TagLib::String::UTF8));
    tags.insert("GENRE", TagLib::String("Drift", TagLib::String::UTF8));
    ref.file()->setProperties(tags);
    return ref.file()->save();
}

} // namespace

class PreferredCopyTest final {
public:
    NT_SUITE(PreferredCopyTest)
        NT_CASE(choiceReturnsBeforeTheLibraryIsRead)
        NT_CASE(choicesCommitInOrder)
        NT_CASE(choicesMadeJustBeforeQuittingAreKept)
    NT_END_SUITE()

    void init()
    {
        using namespace muzaiten::domain;
        m_root = std::make_unique<nt::TempDir>("muzaiten-preferred-copy-");
        NT_VERIFY(m_root->isValid());
        m_env = std::make_unique<nt::ScopedEnv>("MUZAITEN_STATE_ROOT", m_root->filePathString("profile"));
        NT_VERIFY(m_root->mkpath("profile"));
        NT_VERIFY(m_root->mkpath("music"));
        NT_VERIFY(writeSong(song("one"), "First Light", "Copy Player", "Copy Player", "Copies", 0x11));
        NT_VERIFY(writeSong(song("two"), "First Light", "Copy Player", "Copy Player", "Copies", 0x22));

        m_generation = GenerationId::mint();
        const auto pair = HistoryPath::checked(AppPaths::resolveProfile(), m_generation);
        NT_VERIFY2(pair.has_value(), pair.has_value() ? "" : pair.error().detail.c_str());
        std::optional<CoreResult<void>> opened;
        DomainCoordinator owner(*pair, DomainOpen::InitializePair,
            [&](CoreResult<void> result) { opened = std::move(result); });
        NT_TRY_VERIFY_WITH_TIMEOUT(opened.has_value(), 10000);
        NT_VERIFY(opened->has_value());
        bool closed = false;
        owner.close([&] { closed = true; });
        NT_TRY_VERIFY_WITH_TIMEOUT(closed, 5000);

        writeAnalysis();
        startRuntime();
        ScanRoot scan;
        scan.path = m_root->filePathString("music");
        scan.name = "music";
        scan.scanEnabled = scan.libraryEnabled = true;
        NT_VERIFY(m_runtime->core().database()->saveScanRoot(scan));
        std::optional<ScanOutcome> outcome;
        const auto finished = m_runtime->client().scanFinished.connectScoped([&](const ScanOutcome &result) {
            if (!result.background) outcome = result;
        });
        m_runtime->core().scanService()->startScan(scan.path);
        NT_TRY_VERIFY_WITH_TIMEOUT(outcome.has_value() && m_runtime->core().scanService()->idle(), 20000);
        NT_COMPARE(outcome->error, std::string{});
    }

    void cleanup()
    {
        if (m_runtime) m_runtime->shutdown();
        m_runtime.reset();
        m_env.reset();
        m_root.reset();
    }

    void choiceReturnsBeforeTheLibraryIsRead()
    {
        std::optional<bool> accepted;
        choose("/not/in/this/group.wav", accepted);
        // Only the library can tell that the path is no copy of the song.
        NT_VERIFY2(!accepted.has_value(), "the library was read before the call returned");
        NT_TRY_VERIFY_WITH_TIMEOUT(accepted.has_value(), 10000);
        NT_VERIFY(!*accepted);
        NT_COMPARE(preferred(), std::string{});
    }

    void choicesCommitInOrder()
    {
        std::optional<bool> first, second, third;
        choose(song("one"), first);
        choose(song("two"), second);
        NT_TRY_VERIFY_WITH_TIMEOUT(first.has_value() && second.has_value(), 10000);
        NT_VERIFY2(*first && *second, m_refusal);
        NT_COMPARE(preferred(), song("two"));
        choose({}, third);
        NT_TRY_VERIFY_WITH_TIMEOUT(third.has_value(), 10000);
        NT_VERIFY(*third);
        NT_COMPARE(preferred(), std::string{});
    }

    void choicesMadeJustBeforeQuittingAreKept()
    {
        std::optional<bool> first, second;
        choose(song("one"), first);
        choose(song("two"), second);
        NT_VERIFY2(!first && !second, "the choices were already saved");
        NT_VERIFY(m_runtime->shutdown());
        startRuntime();
        NT_COMPARE(preferred(), song("two"));
    }

private:
    std::string song(const std::string &name) const { return m_root->filePathString("music/" + name + ".wav"); }

    void startRuntime()
    {
        m_runtime = std::make_unique<nt::RuntimeFixture>([] { return new nt::InertPlayback; });
        NT_VERIFY2(m_runtime->start({}, 10000, &m_generation), m_runtime->startupError());
    }

    void choose(const std::string &path, std::optional<bool> &accepted)
    {
        AppCore &core = m_runtime->core();
        core.editContentGroupPin(7, path, core.aliveToken(),
            [this, &accepted](muzaiten::domain::CoreResult<void> result) {
                accepted = result.has_value();
                if (!result) m_refusal = result.error().detail;
            });
    }

    std::string preferred() const
    {
        AppCore &core = m_runtime->core();
        const auto corePath = core.m_selectedHistory->corePath();
        const auto store = muzaiten::domain::CoreStore::open(corePath);
        NT_VERIFY(store.has_value());
        const auto files = SelectedRadioLibrary::read(*store, *core.database(), &corePath);
        NT_VERIFY(files.has_value());
        std::string path;
        for (const auto &[name, file] : *files) {
            if (file.contentPin) path += name;
        }
        return path;
    }

    // One analyzed group holding both copies.
    void writeAnalysis()
    {
        auto db = muzaiten::native::SqliteDb::open(std::filesystem::path(StoreGeneration::select().features(true)));
        NT_VERIFY(db.has_value());
        for (const char *sql : {
                 "CREATE TABLE meta(key TEXT PRIMARY KEY, value TEXT)",
                 "INSERT INTO meta VALUES('schema_version', '5')",
                 "CREATE TABLE files(path TEXT PRIMARY KEY, content_group_id INTEGER, status TEXT NOT NULL DEFAULT 'ok')",
                 "CREATE TABLE content_groups(id INTEGER PRIMARY KEY)",
                 "INSERT INTO content_groups VALUES(7)",
                 "CREATE TABLE analysis_file_sources(path TEXT PRIMARY KEY, file_version TEXT NOT NULL,"
                 " content_key TEXT, scalar_version TEXT)",
             }) {
            NT_VERIFY2(db->exec(sql).has_value(), sql);
        }
        auto file = db->prepare("INSERT INTO files(path, content_group_id) VALUES(?, 7)");
        auto source = db->prepare("INSERT INTO analysis_file_sources VALUES(?, ?, 'same', NULL)");
        NT_VERIFY(file.has_value() && source.has_value());
        for (const char *name : {"one", "two"}) {
            const auto witness = AnalysisSource::observe(song(name));
            NT_VERIFY(witness.has_value());
            file->resetAndClear();
            file->bind(1, song(name));
            NT_VERIFY(file->exec().has_value());
            source->resetAndClear();
            source->bind(1, song(name));
            source->bind(2, AnalysisSource::version(*witness));
            NT_VERIFY(source->exec().has_value());
        }
    }

    std::string m_refusal;
    std::unique_ptr<nt::TempDir> m_root;
    std::unique_ptr<nt::ScopedEnv> m_env;
    muzaiten::domain::GenerationId m_generation = muzaiten::domain::GenerationId::mint();
    std::unique_ptr<nt::RuntimeFixture> m_runtime;
};

NT_MAIN(PreferredCopyTest)

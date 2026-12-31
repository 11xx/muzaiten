// A song named by its file or recording ID is found in the library, and only
// its own file is looked up on the disk, which may be slow or asleep.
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

#include <dlfcn.h>
#include <sys/stat.h>

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>

namespace {

std::string watchedFolder;
std::atomic<int> songLookups{0};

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

// std::filesystem asks for a file's kind with stat().
extern "C" int stat(const char *path, struct stat *result) noexcept
{
    static const auto real = reinterpret_cast<int (*)(const char *, struct stat *)>(dlsym(RTLD_NEXT, "stat"));
    if (!watchedFolder.empty() && std::string_view(path).starts_with(watchedFolder)) ++songLookups;
    return real(path, result);
}

class PortableTrackDiskTest final {
public:
    NT_SUITE(PortableTrackDiskTest)
        NT_CASE(onlyTheNamedSongIsLookedUp)
    NT_END_SUITE()

    void init()
    {
        using namespace muzaiten::domain;
        m_root = std::make_unique<nt::TempDir>("muzaiten-portable-disk-");
        NT_VERIFY(m_root->isValid());
        m_env = std::make_unique<nt::ScopedEnv>("MUZAITEN_STATE_ROOT", m_root->filePathString("profile"));
        NT_VERIFY(m_root->mkpath("profile"));
        NT_VERIFY(m_root->mkpath("music"));
        for (int i = 0; i < kSongs; ++i) {
            const std::string title = "Song " + std::to_string(i);
            NT_VERIFY(writeSong(song(std::to_string(i)), title.c_str(), "Artist", "Artist", "Album", static_cast<char>(i)));
        }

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

    void onlyTheNamedSongIsLookedUp()
    {
        AppCore &core = m_runtime->core();
        for (int i = 0; i < kSongs; ++i) {
            const Track track = core.radioSources().trackForPath(song(std::to_string(i)));
            NT_VERIFY(track.localFile.has_value() && track.localCatalogue.has_value());
            NT_COMPARE(lookedUp(core, "file", track.localFile->id, track.path), 1);
            NT_COMPARE(lookedUp(core, "recording", track.localCatalogue->recording, track.path), 1);
        }
    }

private:
    std::string song(const std::string &name) const { return m_root->filePathString("music/" + name + ".wav"); }

    void startRuntime()
    {
        m_runtime = std::make_unique<nt::RuntimeFixture>([] { return new nt::InertPlayback; });
        NT_VERIFY2(m_runtime->start({}, 10000, &m_generation), m_runtime->startupError());
    }

    // How many songs the disk is asked about while one is found.
    int lookedUp(AppCore &core, const std::string &kind, const std::string &id, const std::string &path) const
    {
        watchedFolder = m_root->filePathString("music/");
        songLookups = 0;
        const auto tracks = core.portableTracks(kind, id);
        const int count = songLookups.exchange(0);
        watchedFolder.clear();
        NT_COMPARE(tracks.size(), std::size_t{1});
        NT_COMPARE(tracks.front().path, path);
        return count;
    }

    static constexpr int kSongs = 5;
    std::unique_ptr<nt::TempDir> m_root;
    std::unique_ptr<nt::ScopedEnv> m_env;
    muzaiten::domain::GenerationId m_generation = muzaiten::domain::GenerationId::mint();
    std::unique_ptr<nt::RuntimeFixture> m_runtime;
};

NT_MAIN(PortableTrackDiskTest)

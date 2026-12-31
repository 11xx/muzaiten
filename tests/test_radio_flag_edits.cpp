// Marking songs for Radio looks for every copy of them, which reads the whole
// library. The runtime thread must stay free meanwhile, marks must commit in the
// order they were made, and one made just before closing must not be lost.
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

class RadioFlagEditsTest final {
public:
    NT_SUITE(RadioFlagEditsTest)
        NT_CASE(markReturnsBeforeTheLibraryIsRead)
        NT_CASE(marksCommitInOrder)
        NT_CASE(markMadeBeforeClosingIsKept)
    NT_END_SUITE()

    void init()
    {
        using namespace muzaiten::domain;
        m_root = std::make_unique<nt::TempDir>("muzaiten-radio-flags-");
        NT_VERIFY(m_root->isValid());
        m_env = std::make_unique<nt::ScopedEnv>("MUZAITEN_STATE_ROOT", m_root->filePathString("profile"));
        NT_VERIFY(m_root->mkpath("profile"));
        NT_VERIFY(m_root->mkpath("music"));
        NT_VERIFY(writeSong(song("one"), "First Light", "Artist", "Artist", "Album", 0x11));
        NT_VERIFY(writeSong(song("two"), "Second Light", "Artist", "Artist", "Album", 0x22));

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

    void markReturnsBeforeTheLibraryIsRead()
    {
        std::optional<bool> saved;
        // Only the library can tell that it holds no such song.
        mark("never_radio", song("absent"), true, saved);
        NT_VERIFY2(!saved.has_value(), "the library was read before the call returned");
        NT_TRY_VERIFY_WITH_TIMEOUT(saved.has_value(), 10000);
        NT_VERIFY(!*saved);
        NT_VERIFY(!isMarked("one"));
    }

    void marksCommitInOrder()
    {
        std::optional<bool> first, second, third, other;
        mark("never_radio", song("one"), true, first);
        mark("no_learn", song("one"), true, other);
        mark("never_radio", song("one"), false, second);
        mark("never_radio", song("two"), true, third);
        NT_TRY_VERIFY_WITH_TIMEOUT(first && second && third && other, 10000);
        NT_VERIFY(*first && *second && *third && *other);
        NT_VERIFY(!isMarked("one"));
        NT_VERIFY(isMarked("two"));
    }

    void markMadeBeforeClosingIsKept()
    {
        std::optional<bool> first, second;
        mark("never_radio", song("one"), true, first);
        mark("never_radio", song("two"), true, second);
        NT_VERIFY(m_runtime->shutdown());
        m_runtime.reset();
        startRuntime();
        NT_VERIFY(isMarked("one"));
        NT_VERIFY(isMarked("two"));
    }

private:
    std::string song(const std::string &name) const { return m_root->filePathString("music/" + name + ".wav"); }

    void startRuntime()
    {
        m_runtime = std::make_unique<nt::RuntimeFixture>([] { return new nt::InertPlayback; });
        NT_VERIFY2(m_runtime->start({}, 10000, &m_generation), m_runtime->startupError());
    }

    void mark(const std::string &flag, const std::string &path, bool on, std::optional<bool> &saved)
    {
        m_runtime->core().setTrackFlagForSongAsync(path, flag, on,
            [&saved](bool ok, const std::vector<std::string> &) { saved = ok; });
    }

    bool isMarked(const std::string &name) const
    {
        const auto sources = m_runtime->core().radioSources();
        return sources.trackFlag(sources.trackForPath(song(name)), Database::TrackFlag::NeverRadio);
    }

    std::unique_ptr<nt::TempDir> m_root;
    std::unique_ptr<nt::ScopedEnv> m_env;
    muzaiten::domain::GenerationId m_generation = muzaiten::domain::GenerationId::mint();
    std::unique_ptr<nt::RuntimeFixture> m_runtime;
};

NT_MAIN(RadioFlagEditsTest)

// The metadata cache of extension songs can hold thousands of entries.
// Encoding and syncing it takes long enough to notice, so the runtime thread
// must not wait for it while metadata arrives.
#include <any>
#include <sstream>
#define private public
#include "app/AppCore.h"
#undef private

#include "app/AppPaths.h"
#include "native/Fs.h"
#include "native/Json.h"
#include "native_test/NativeRuntimeFixture.h"
#include "native_test/NativeTest.h"
#include "native_test/NativeTestSupport.h"

#include <filesystem>
#include <memory>
#include <string>

namespace {

constexpr int kEntries = 12000;

} // namespace

class MetadataCacheSaveTest final {
public:
    NT_SUITE(MetadataCacheSaveTest)
        NT_CASE(saveReturnsBeforeTheFileIsWritten)
        NT_CASE(changeDuringASaveIsKept)
        NT_CASE(forcedSaveWaitsForARunningOne)
    NT_END_SUITE()

    void init()
    {
        m_root = std::make_unique<nt::TempDir>("muzaiten-metadata-cache-");
        NT_VERIFY(m_root->isValid());
        m_env = std::make_unique<nt::ScopedEnv>("MUZAITEN_STATE_ROOT", m_root->pathString());
        m_file = std::filesystem::path(AppPaths::resolveProfile().cache) / "extension-metadata-v1.json";
        startRuntime();
        AppCore &core = m_runtime->core();
        for (int i = 0; i < kEntries; ++i) {
            auto &entry = core.m_extensionTrackMetaCache["fixture-" + std::to_string(i)];
            entry.title = "Fixture song " + std::to_string(i);
            entry.artist = "Fixture artist";
            entry.updatedMs = 1'700'000'000'000 + i;
        }
        core.m_extensionMetaCacheDirty = true;
        core.m_extensionMetaLastSavedMs = 0;
    }

    void cleanup()
    {
        if (m_runtime) NT_VERIFY(m_runtime->shutdown());
        m_runtime.reset();
        m_env.reset();
        m_root.reset();
    }

    void saveReturnsBeforeTheFileIsWritten()
    {
        m_runtime->core().saveExtensionMetadataCache();
        NT_VERIFY2(!nt::fileExists(m_file), "the runtime thread wrote the file");
        NT_TRY_VERIFY_WITH_TIMEOUT(nt::fileExists(m_file), 20000);
        NT_COMPARE(savedEntries(), std::size_t{kEntries});
    }

    void changeDuringASaveIsKept()
    {
        AppCore &core = m_runtime->core();
        core.saveExtensionMetadataCache();
        core.m_extensionTrackMetaCache["fixture-late"].title = "Late song";
        core.m_extensionMetaCacheDirty = true;
        core.saveExtensionMetadataCache();
        NT_VERIFY(m_runtime->shutdown());
        NT_COMPARE(savedEntries(), std::size_t{kEntries + 1});
    }

    void forcedSaveWaitsForARunningOne()
    {
        AppCore &core = m_runtime->core();
        core.saveExtensionMetadataCache();
        NT_VERIFY(!core.m_extensionMetaCacheDirty);
        core.saveExtensionMetadataCache(true);
        NT_COMPARE(savedEntries(), std::size_t{kEntries});
    }

private:
    void startRuntime()
    {
        m_runtime = std::make_unique<nt::RuntimeFixture>([] { return new nt::InertPlayback; });
        NT_VERIFY2(m_runtime->start(), m_runtime->startupError());
    }

    std::size_t savedEntries() const
    {
        const auto text = muzaiten::native::readFileText(m_file);
        if (!text) return 0;
        const auto root = muzaiten::native::parseJsonObject(*text);
        return root ? muzaiten::native::getObjectOrEmpty(*root, "tracks").size() : 0;
    }

    std::unique_ptr<nt::TempDir> m_root;
    std::unique_ptr<nt::ScopedEnv> m_env;
    std::unique_ptr<nt::RuntimeFixture> m_runtime;
    std::filesystem::path m_file;
};

NT_MAIN(MetadataCacheSaveTest)

// Volume, repeat and shuffle are settings of their own. A saved queue that
// cannot be read must not reset them: the next song would start at full volume.
#include <any>
#include <sstream>
#define private public
#include "app/AppCore.h"
#undef private

#include "app/AppPaths.h"
#include "domain/DomainCoordinator.h"
#include "domain/HistoryStore.h"
#include "native/SqliteDb.h"
#include "native_test/NativeRuntimeFixture.h"
#include "native_test/NativeTest.h"
#include "native_test/NativeTestSupport.h"
#include "player/PlayerCore.h"
#include "runtime/QueueSession.h"

#include <cmath>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <vector>

class ModesWithoutQueueTest final {
public:
    NT_SUITE(ModesWithoutQueueTest)
        NT_CASE(damagedQueueKeepsVolumeAndModes)
    NT_END_SUITE()

    void damagedQueueKeepsVolumeAndModes()
    {
        using namespace muzaiten::domain;
        nt::TempDir root("muzaiten-modes-");
        NT_VERIFY(root.isValid());
        nt::ScopedEnv env("MUZAITEN_STATE_ROOT", root.pathString());
        const auto generation = GenerationId::mint();
        const auto pair = HistoryPath::checked(AppPaths::resolveProfile(), generation);
        NT_VERIFY2(pair.has_value(), pair.has_value() ? "" : pair.error().detail.c_str());
        {
            std::optional<CoreResult<void>> opened;
            DomainCoordinator owner(*pair, DomainOpen::InitializePair,
                [&](CoreResult<void> result) { opened = std::move(result); });
            NT_TRY_VERIFY_WITH_TIMEOUT(opened.has_value(), 10000);
            NT_VERIFY(opened->has_value());
            bool closed = false;
            owner.close([&] { closed = true; });
            NT_TRY_VERIFY_WITH_TIMEOUT(closed, 5000);
        }

        {
            nt::RuntimeFixture runtime([] { return new nt::InertPlayback; });
            NT_VERIFY2(runtime.start({}, 10000, &generation), runtime.startupError());
            PlayerCore &player = *runtime.core().player();
            Track track;
            track.path = "/music/one.flac";
            track.title = "One";
            track.mpdCatalogue = true;
            player.resetQueue({track}, 0);
            player.setVolume(0.3);
            player.setRepeatMode(RepeatMode::All);
            player.setShuffleMode(ShuffleMode::Queue);
            NT_VERIFY(runtime.shutdown());
        }

        const std::string corePath = AppPaths::resolveProfile().data + "/generations/" + generation.text() + "/core.sqlite";
        {
            auto db = muzaiten::native::SqliteDb::open(std::filesystem::path(corePath));
            NT_VERIFY(db.has_value());
            NT_VERIFY(db->exec("UPDATE occurrence SET body=x'ff' WHERE playlist_rid IN "
                               "(SELECT playlist_rid FROM ops_queue_doc WHERE role='current')").has_value());
            NT_COMPARE(db->changes(), 1);
        }

        nt::RuntimeFixture runtime([] { return new nt::InertPlayback; });
        NT_VERIFY2(runtime.start({}, 10000, &generation), runtime.startupError());
        const PlayerCore &player = *runtime.core().player();
        NT_VERIFY2(player.queue().empty(), "the damaged queue was read");
        NT_COMPARE(std::lround(player.volume() * 100.0), 30L);
        NT_COMPARE(player.repeatMode(), RepeatMode::All);
        NT_COMPARE(player.shuffleMode(), ShuffleMode::Queue);
        runtime.shutdown();
    }
};

NT_MAIN(ModesWithoutQueueTest)

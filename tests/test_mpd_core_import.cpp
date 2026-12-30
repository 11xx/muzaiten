#include "NativeMpdLoopbackFixture.h"
#include "NativeTest.h"
#include "NativeTestSupport.h"
#include "app/AppPaths.h"
#include "app/StoreFile.h"
#include "db/Database.h"

class StoreFixtureFile {
public:
    static StoreFile at(std::string path) { return StoreFile(std::move(path)); }
};
#include "domain/CoreStore.h"
#include "domain/DomainCommands.h"
#include "domain/DomainCoordinator.h"
#include "musicdata/TypeId.h"
#include "runtime/ImportService.h"

#include <functional>
#include <string>
#include <utility>

using namespace muzaiten::domain;

// Importing an MPD library into Core storage.
class MpdCoreImportTest final {
public:
    NT_SUITE(MpdCoreImportTest)
        NT_CASE(importStoresTheListing)
        NT_CASE(importWaitsForAFullWriter)
        NT_CASE(cancelEndsTheWait)
    NT_END_SUITE()

private:
    struct Profile {
        nt::TempDir dir{"mpd-core-import-"};
        std::unique_ptr<DomainCoordinator> coordinator;
        std::string libraryPath;
        // Keeps the writer full until released.
        bool holding = false;
        bool refused = false;
        std::function<void()> fill = [this] {
            while (holding) {
                const auto sent = coordinator->submit(coordinator->aliveToken(),
                    CoreCommand{muzaiten::musicdata::TypeId::mint("evidence").format(),
                        PlaylistCommand{UpdatePlaylist{playlist, {}, std::string("Busy"), false}}, {}},
                    [this](CoreResult<CoreCommandOutcome>) { fill(); });
                if (!sent) {
                    refused = refused || sent.error().code == CoreErrorCode::Busy;
                    return;
                }
            }
        };
        std::string playlist;

        bool open()
        {
            libraryPath = dir.filePathString("library.sqlite");
            Database library("mpd-core-import");
            if (!library.open(libraryPath)) return false;
            AppPaths::Profile paths;
            paths.root = dir.pathString();
            for (const auto &[member, name] : {std::pair{&paths.data, "data"}, std::pair{&paths.state, "state"},
                                               std::pair{&paths.cache, "cache"}, std::pair{&paths.config, "config"}}) {
                *member = dir.filePathString(name);
                if (!dir.mkpath(name)) return false;
            }
            const auto history = HistoryPath::checked(paths, GenerationId::mint());
            if (!history) return false;
            bool ready = false;
            bool opened = false;
            coordinator = std::make_unique<DomainCoordinator>(*history, DomainOpen::InitializePair, [&](CoreResult<void> result) {
                ready = true;
                opened = result.has_value();
            });
            if (!nt::waitFor([&] { return ready; }, 10000) || !opened) return false;
            const auto sent = coordinator->submit(coordinator->aliveToken(),
                CoreCommand{muzaiten::musicdata::TypeId::mint("evidence").format(),
                    PlaylistCommand{CreatePlaylist{"Evening", {}, "manual", "private", false, false, {}}}, {}},
                [&](CoreResult<CoreCommandOutcome> result) { if (result) playlist = result->playlistId.value_or(std::string()); });
            return sent && nt::waitFor([&] { return !playlist.empty(); }, 10000);
        }
        void hold() { holding = true; fill(); }
        ~Profile()
        {
            holding = false;
            if (!coordinator) return;
            bool closed = false;
            coordinator->close([&] { closed = true; });
            (void)nt::waitFor([&] { return closed; }, 10000);
        }
    };

    struct Import {
        ImportService service;
        bool finished = false;
        int imported = 0;
        std::string error;
        bool cancelled = false;

        Import(Profile &profile, std::uint16_t port)
            : service(StoreFixtureFile::at(profile.libraryPath), StoreFixtureFile::at({}), true)
        {
            service.bindCore(*profile.coordinator);
            service.mpdFinished.connect(service.aliveToken(), [this](int count, const std::string &message, bool wasCancelled) {
                finished = true;
                imported = count;
                error = message;
                cancelled = wasCancelled;
            });
            MpdImportRequest request;
            request.musicDirectory = profile.dir.pathString();
            request.port = port;
            service.importMpd(std::move(request));
        }
        ~Import()
        {
            service.shutdown();
            (void)nt::waitFor([&] { return service.idle(); }, 10000);
        }
    };

    void importStoresTheListing()
    {
        Profile profile;
        NT_VERIFY(profile.open());
        nt::MpdLoopbackFixture server;
        NT_VERIFY(server.listen());
        Import import(profile, server.port());
        NT_VERIFY(nt::waitFor([&] { return import.finished || server.requested(); }, 5000));
        NT_COMPARE(import.error, std::string());
        server.send(nt::MpdLoopbackFixture::listing("Performer", 3, "stored") + "OK\n");
        NT_VERIFY(nt::waitFor([&] { return import.finished; }, 10000));
        NT_COMPARE(import.error, std::string());
        NT_COMPARE(import.imported, 3);
    }

    void importWaitsForAFullWriter()
    {
        Profile profile;
        NT_VERIFY(profile.open());
        nt::MpdLoopbackFixture server;
        NT_VERIFY(server.listen());
        profile.hold();
        NT_VERIFY(profile.refused);
        Import import(profile, server.port());
        (void)nt::waitFor([&] { return import.finished; }, 300);
        NT_COMPARE(import.error, std::string());
        NT_VERIFY(!import.finished);

        profile.holding = false;
        NT_VERIFY(nt::waitFor([&] { return server.requested(); }, 5000));
        profile.hold();
        server.send(nt::MpdLoopbackFixture::listing("Performer", 3, "waited") + "OK\n");
        (void)nt::waitFor([&] { return import.finished; }, 300);
        NT_COMPARE(import.error, std::string());
        profile.holding = false;
        NT_VERIFY(nt::waitFor([&] { return import.finished; }, 10000));
        NT_COMPARE(import.error, std::string());
        NT_COMPARE(import.imported, 3);
    }

    void cancelEndsTheWait()
    {
        Profile profile;
        NT_VERIFY(profile.open());
        nt::MpdLoopbackFixture server;
        NT_VERIFY(server.listen());
        profile.hold();
        Import import(profile, server.port());
        (void)nt::waitFor([&] { return import.finished; }, 200);
        NT_VERIFY(!import.finished);
        import.service.cancelMpd();
        NT_VERIFY(nt::waitFor([&] { return import.finished; }, 5000));
        NT_VERIFY(import.cancelled);
        NT_COMPARE(import.imported, 0);
    }
};

NT_MAIN(MpdCoreImportTest)

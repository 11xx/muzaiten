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
#include "domain/DomainCoordinator.h"
#include "runtime/ImportService.h"

#include <memory>
#include <string>
#include <utility>

using namespace muzaiten::domain;

// Importing an MPD library into Core storage.
class MpdCoreImportTest final {
public:
    NT_SUITE(MpdCoreImportTest)
        NT_CASE(importStoresTheListing)
    NT_END_SUITE()

private:
    struct Profile {
        nt::TempDir dir{"mpd-core-import-"};
        std::unique_ptr<DomainCoordinator> coordinator;
        std::string libraryPath;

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
            return nt::waitFor([&] { return ready; }, 10000) && opened;
        }
        ~Profile()
        {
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
};

NT_MAIN(MpdCoreImportTest)

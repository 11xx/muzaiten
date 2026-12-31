#include "app/AppPaths.h"
#include "core/ScanRoot.h"
#include "db/Database.h"
#include "db/PlaylistDatabase.h"
#include "native_test/NativeTest.h"
#include "native_test/NativeTestSupport.h"
#include "runtime/LibraryWriter.h"
#include "scrobble/ListenHistoryStore.h"

#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <utility>

class StoreFixtureFile {
public:
    static StoreFile make(std::string path) { return StoreFile(std::move(path)); }
};

namespace {

using Store = LibraryWriter::Store;
using Stores = LibraryWriter::Stores;

ScanRoot root(const nt::TempDir &music)
{
    ScanRoot value;
    value.name = "Invented music";
    value.path = music.path().string();
    return value;
}

struct Profile {
    nt::TempDir temp;
    nt::TempDir music;
    std::string library = (temp.path() / "library.sqlite").string();
    std::string playlists = (temp.path() / "playlists.sqlite").string();
    std::string history = (temp.path() / "history.sqlite").string();
    LibraryWriter writer{{StoreFixtureFile::make(library), StoreFixtureFile::make(playlists),
        StoreFixtureFile::make(history), {}}};
    bool stopped = false;

    std::optional<Async::Status> run(LibraryWriter::StoreMask stores, std::function<bool(Stores &, std::string &)> batch)
    {
        const auto status = std::make_shared<std::optional<Async::Status>>();
        writer.write({}, 1, stores, std::move(batch),
            [status](Async::Result<bool> result) { *status = result.status; });
        (void)nt::waitFor([&] { return status->has_value(); }, 10000);
        return *status;
    }
    std::size_t rootCount() const
    {
        Database db("roots");
        return db.open(library) ? db.scanRoots().size() : 99;
    }
    std::size_t playlistCount() const
    {
        PlaylistDatabase db("playlists");
        return db.open(playlists) ? db.playlists().size() : 99;
    }
    ~Profile()
    {
        auto done = writer.stopped.connectScoped([this] { stopped = true; });
        writer.stop();
        (void)nt::waitFor([this] { return stopped; }, 10000);
    }
};

} // namespace

class TestLibraryWriterStores {
public:
    NT_SUITE(TestLibraryWriterStores)
        NT_CASE(declaredStoresCommitTogether)
        NT_CASE(rejectedBatchLeavesNoUndeclaredWrite)
        NT_CASE(undeclaredWriteFailsTheBatch)
        NT_CASE(undeclaredHistoryAndDeliveryAreClosed)
    NT_END_SUITE()

    void declaredStoresCommitTogether()
    {
        Profile profile;
        const auto status = profile.run(Store::Library | Store::Playlists, [&](Stores &stores, std::string &) {
            return stores.library.saveScanRoot(root(profile.music)) && stores.playlists.createPlaylist("Kept") > 0;
        });
        NT_VERIFY(status == Async::Status::Ok);
        NT_COMPARE(profile.rootCount(), std::size_t{1});
        NT_COMPARE(profile.playlistCount(), std::size_t{1});
    }

    void rejectedBatchLeavesNoUndeclaredWrite()
    {
        Profile profile;
        const auto status = profile.run(Store::Library, [](Stores &stores, std::string &error) {
            (void)stores.playlists.createPlaylist("Half done");
            error = "The rest of the batch failed";
            return false;
        });
        NT_VERIFY(status.has_value() && *status != Async::Status::Ok);
        NT_COMPARE(profile.playlistCount(), std::size_t{0});
    }

    void undeclaredWriteFailsTheBatch()
    {
        Profile profile;
        // The result of the undeclared write is ignored, as a careless batch would.
        const auto playlist = profile.run(Store::Library, [&](Stores &stores, std::string &) {
            (void)stores.playlists.createPlaylist("Outside");
            return stores.library.saveScanRoot(root(profile.music));
        });
        NT_VERIFY(playlist == Async::Status::Failed);
        NT_COMPARE(profile.playlistCount(), std::size_t{0});
        NT_COMPARE(profile.rootCount(), std::size_t{0});

        const auto library = profile.run(Store::Playlists, [&](Stores &stores, std::string &) {
            (void)stores.library.saveScanRoot(root(profile.music));
            return stores.playlists.createPlaylist("Inside") > 0;
        });
        NT_VERIFY(library == Async::Status::Failed);
        NT_COMPARE(profile.playlistCount(), std::size_t{0});
        NT_COMPARE(profile.rootCount(), std::size_t{0});

        const auto next = profile.run(Store::Playlists, [](Stores &stores, std::string &) {
            return stores.playlists.createPlaylist("Later") > 0;
        });
        NT_VERIFY(next == Async::Status::Ok);
        NT_COMPARE(profile.playlistCount(), std::size_t{1});
    }

    void undeclaredHistoryAndDeliveryAreClosed()
    {
        Profile profile;
        bool open = true;
        bool delivery = true;
        const auto status = profile.run(Store::Library, [&](Stores &stores, std::string &) {
            open = stores.history.isOpen();
            delivery = stores.delivery != nullptr;
            return true;
        });
        NT_VERIFY(status == Async::Status::Ok);
        NT_VERIFY(!open);
        NT_VERIFY(!delivery);
    }
};

NT_MAIN(TestLibraryWriterStores)

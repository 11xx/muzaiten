#include "runtime/LibraryWriter.h"
#include "core/AllocatorTuning.h"

#include "app/StorePathChecks.h"
#include "db/AsyncStoreWorker.h"
#include "db/Database.h"
#include "db/PlaylistDatabase.h"
#include "native/Crypto.h"
#include "native/SqliteDb.h"
#include "scrobble/ListenHistoryStore.h"

#include <stdexcept>
#if defined(__GLIBC__)
#include <malloc.h>
#endif

namespace {
class WriteStores final {
public:
    explicit WriteStores(LibraryWriter::Paths storePaths)
        : paths(std::move(storePaths)), library(muzaiten::native::randomUuidV4()),
          playlists(muzaiten::native::randomUuidV4()), history(this->paths.history.path()),
          closedLibrary(muzaiten::native::randomUuidV4()), closedPlaylists(muzaiten::native::randomUuidV4()),
          closedHistory(std::string{}) {}
    bool open(std::string &error)
    {
        if (ready) return true;
        if (!library.open(paths.library.path())) { error = library.lastError(); return false; }
        if (paths.selectedHistory) library.setRejectContentGroupPinWrites(true);
        if (!paths.playlists.isEmpty() && !playlists.open(paths.playlists.path())) { error = playlists.lastError(); return false; }
        if (!paths.history.isEmpty() && !history.isOpen()) { error = history.lastError(); return false; }
        if (paths.delivery.legacyBridge && !paths.history.isEmpty()) {
            history.setBridgedDeliveriesPath(paths.delivery.file.path());
        }
        ready = true;
        return true;
    }
    bool run(LibraryWriter::StoreMask stores, const std::function<bool(LibraryWriter::Stores &, std::string &)> &batch,
             std::string &error)
    {
        const bool writesLibrary = stores.testFlag(LibraryWriter::Store::Library);
        const bool writesPlaylists = stores.testFlag(LibraryWriter::Store::Playlists);
        const bool writesHistory = stores.testFlag(LibraryWriter::Store::History);
        if (writesHistory && paths.history.isEmpty())
            throw AsyncStoreRejection("Legacy history store is unavailable");
        if (writesPlaylists && paths.playlists.isEmpty()) {
            error = "Legacy playlist store is unavailable";
            return false;
        }
        const bool writesDelivery = stores.testFlag(LibraryWriter::Store::ScrobbleDelivery);
        if (writesDelivery && !delivery) {
            if (paths.delivery.isEmpty()) {
                error = "Scrobble delivery store is unavailable";
                return false;
            }
            auto selected = std::make_unique<ScrobbleDeliveryStore>(paths.delivery);
            if (!selected->isOpen()) {
                error = selected->lastError();
                return false;
            }
            delivery = std::move(selected);
        }
        const auto rootsLock = (writesLibrary && !paths.library.path().empty())
            ? StorePaths::lockLibraryRoots(StorePaths::absolute(paths.library.path()))
            : StorePaths::LibraryRootsLock{};
        const auto rollback = [&] {
            if (writesDelivery) delivery->rollbackBatch();
            if (writesHistory) history.rollbackBatch();
            if (writesPlaylists && !paths.playlists.isEmpty()) playlists.rollbackBatch();
            if (writesLibrary) library.rollbackTransaction();
        };
        if (writesLibrary && !library.beginImmediateTransaction()) {
            error = library.lastError();
            return false;
        }
        if (writesPlaylists && !playlists.beginBatch()) {
            error = playlists.lastError();
            rollback();
            return false;
        }
        if (writesHistory && !history.beginBatch()) {
            error = history.lastError();
            rollback();
            return false;
        }
        if (writesDelivery && !delivery->beginBatch()) {
            error = delivery->lastError();
            rollback();
            return false;
        }
        bool accepted = false;
        bool sqlFault = false;
        try {
            muzaiten::native::SqliteErrorCapture nativeFailures;
            // An undeclared store has no transaction. Its closed stand-in refuses
            // every statement, and the recorded failure rolls the batch back.
            LibraryWriter::Stores written{writesLibrary ? library : closedLibrary,
                writesPlaylists ? playlists : closedPlaylists, writesHistory ? history : closedHistory,
                writesDelivery ? delivery.get() : nullptr};
            accepted = batch(written, error);
            if (!nativeFailures.error().empty()) {
                error = nativeFailures.error();
                accepted = false;
                sqlFault = true;
            }
        } catch (...) {
            rollback();
            throw;
        }
        if (!accepted) {
            if (error.empty()) error = "Storage batch was rejected";
            rollback();
            if (!sqlFault) {
                throw AsyncStoreRejection(Async::classifyStorageMessage(error, "library_write"));
            }
            return false;
        }
        if (writesHistory && !history.commitBatch()) {
            error = history.lastError();
            rollback();
            return false;
        }
        if (writesPlaylists && !playlists.commitBatch()) {
            error = playlists.lastError();
            rollback();
            return false;
        }
        if (writesDelivery && !delivery->commitBatch()) {
            error = delivery->lastError();
            rollback();
            return false;
        }
        if (writesLibrary && !library.commitTransaction()) {
            error = library.lastError();
            rollback();
            return false;
        }
        return true;
    }
    LibraryWriter::Paths paths;
    Database library;
    PlaylistDatabase playlists;
    ListenHistoryStore history;
    std::unique_ptr<ScrobbleDeliveryStore> delivery;
    Database closedLibrary;
    PlaylistDatabase closedPlaylists;
    ListenHistoryStore closedHistory;
    bool ready = false;
};
}

class LibraryWriter::Impl final {
public:
    Impl(muzaiten::native::EventLoop &loop, muzaiten::native::AliveToken ownerAlive, Paths paths)
        : workers(loop, std::move(ownerAlive), 1, [paths = std::move(paths)] { return std::make_unique<WriteStores>(paths); },
                  AsyncStoreWorker<WriteStores>::Policy::AcceptedWrite) {}
    AsyncStoreWorker<WriteStores> workers;
};

LibraryWriter::LibraryWriter(Paths paths)
    : m_selectedHistory(bool(paths.selectedHistory))
    , m_impl(std::make_unique<Impl>(muzaiten::native::EventLoop::requireCurrent(), m_alive.token(), std::move(paths))) {}
LibraryWriter::~LibraryWriter()
{
    m_alive.invalidate();
    m_impl.reset();
}

Async::RequestId LibraryWriter::write(muzaiten::native::AliveToken context, Async::Revision revision, StoreMask stores,
    std::function<bool(Stores &, std::string &)> batch, std::function<void(Async::Result<bool>)> done)
{
    const auto recipient = !context.isEmpty() ? context : m_alive.token();
    return m_impl->workers.submit(std::move(context), revision, [stores, batch = std::move(batch)](WriteStores &writes) {
        std::string error;
        if (!writes.run(stores, batch, error))
            throw AsyncStoreFault(Async::classifyStorageMessage(error, "library_write"));
    }, [this, recipient, done = std::move(done)](Async::RequestId id, Async::Revision rev, Async::Status status, Async::Error error) mutable {
        if (status == Async::Status::Failed) writeFailed(id, error.message);
        if (status == Async::Status::Ok) committed(id, rev);
        if (!recipient.alive() || !done) return;
        Async::Result<bool> result;
        result.request = id;
        result.revision = rev;
        result.status = status;
        if (status == Async::Status::Ok) result.value = true;
        result.error = std::move(error);
        done(std::move(result));
    });
}

Async::RequestId LibraryWriter::appendPlaylistItems(muzaiten::native::AliveToken context, Async::Revision revision,
    std::int64_t playlistId, std::vector<PlaylistItem> items,
    std::function<void(Async::Result<std::vector<std::int64_t>>)> done)
{
    auto ids = std::make_shared<std::vector<std::int64_t>>();
    return write(std::move(context), revision, Store::Playlists,
        [playlistId, items = std::move(items), ids](Stores &stores, std::string &error) {
            *ids = stores.playlists.appendItems(playlistId, items);
            if (ids->size() == items.size()) return true;
            error = stores.playlists.lastError();
            return false;
        }, [ids, done = std::move(done)](Async::Result<bool> result) mutable {
            if (!done) return;
            Async::Result<std::vector<std::int64_t>> reply;
            reply.request = result.request;
            reply.revision = result.revision;
            reply.status = result.status;
            reply.error = std::move(result.error);
            if (result.ok()) reply.value = std::move(*ids);
            done(std::move(reply));
        });
}

void LibraryWriter::supersede(muzaiten::native::AliveToken context, Async::Revision revision) { m_impl->workers.supersede(std::move(context), revision); }
void LibraryWriter::cancel(Async::RequestId request) { m_impl->workers.cancel(request); }
void LibraryWriter::flush(muzaiten::native::AliveToken context, std::function<void(bool)> done) { m_impl->workers.flush(std::move(context), std::move(done)); }
void LibraryWriter::releaseIdleMemory()
{
    m_impl->workers.forEachLane([](WriteStores &writes) {
        if (!writes.ready) return;
        writes.library.shrinkCacheMemory();
        writes.playlists.releaseCacheMemory();
        writes.history.releaseCacheMemory();
        muzaiten::AllocatorTuning::reclaimUnusedMemory();
    });
}
void LibraryWriter::stop() { m_impl->workers.stop([this] { stopped(); }); }

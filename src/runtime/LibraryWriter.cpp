#include "runtime/LibraryWriter.h"
#include "core/AllocatorTuning.h"

#include "app/StorePathChecks.h"
#include "db/AsyncStoreWorker.h"
#include "db/Database.h"
#include "db/PlaylistDatabase.h"
#include "db/SqlUtil.h"
#include "scrobble/ListenHistoryStore.h"

#include <QUuid>
#include <stdexcept>
#if defined(__GLIBC__)
#include <malloc.h>
#endif

namespace {
class WriteStores final {
public:
    explicit WriteStores(LibraryWriter::Paths storePaths)
        : paths(std::move(storePaths)), library(QUuid::createUuid().toString()),
          playlists(QUuid::createUuid().toString()), history(this->paths.history.path()) {}
    bool open(QString &error)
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
    bool run(LibraryWriter::StoreMask stores, const std::function<bool(LibraryWriter::Stores &, QString &)> &batch,
             QString &error)
    {
        const bool writesLibrary = stores.testFlag(LibraryWriter::Store::Library);
        const bool writesPlaylists = stores.testFlag(LibraryWriter::Store::Playlists);
        const bool writesHistory = stores.testFlag(LibraryWriter::Store::History);
        if (writesHistory && paths.history.isEmpty())
            throw AsyncStoreRejection("Legacy history store is unavailable");
        if (writesPlaylists && paths.playlists.isEmpty()) {
            error = QStringLiteral("Legacy playlist store is unavailable");
            return false;
        }
        const bool writesDelivery = stores.testFlag(LibraryWriter::Store::ScrobbleDelivery);
        if (writesDelivery && !delivery) {
            if (paths.delivery.isEmpty()) {
                error = QStringLiteral("Scrobble delivery store is unavailable");
                return false;
            }
            auto selected = std::make_unique<ScrobbleDeliveryStore>(paths.delivery);
            if (!selected->isOpen()) {
                error = selected->lastError();
                return false;
            }
            delivery = std::move(selected);
        }
        const auto rootsLock = (writesLibrary && !paths.library.path().isEmpty())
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
            SqlUtil::ErrorCapture failures;
            muzaiten::native::SqliteErrorCapture nativeFailures;
            LibraryWriter::Stores written{library, playlists, history, delivery.get()};
            accepted = batch(written, error);
            if (!failures.error().isEmpty()) {
                error = failures.error();
                accepted = false;
                sqlFault = true;
            } else if (!nativeFailures.error().empty()) {
                error = QString::fromStdString(nativeFailures.error());
                accepted = false;
                sqlFault = true;
            }
        } catch (...) {
            rollback();
            throw;
        }
        if (!accepted) {
            if (error.isEmpty()) error = QStringLiteral("Storage batch was rejected");
            rollback();
            if (!sqlFault) {
                throw AsyncStoreRejection(Async::classifyStorageMessage(error, QStringLiteral("library_write")));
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
    bool ready = false;
};
}

class LibraryWriter::Impl final {
public:
    Impl(LibraryWriter *owner, Paths paths)
        : workers(owner, 1, [paths = std::move(paths)] { return std::make_unique<WriteStores>(paths); }, AsyncStoreWorker<WriteStores>::Policy::AcceptedWrite) {}
    AsyncStoreWorker<WriteStores> workers;
};

LibraryWriter::LibraryWriter(Paths paths, QObject *parent)
    : QObject(parent), m_selectedHistory(bool(paths.selectedHistory)), m_impl(std::make_unique<Impl>(this, std::move(paths))) {}
LibraryWriter::~LibraryWriter() = default;

Async::RequestId LibraryWriter::write(QObject *context, Async::Revision revision, StoreMask stores,
    std::function<bool(Stores &, QString &)> batch, std::function<void(Async::Result<bool>)> done)
{
    const QPointer<QObject> recipient(context != nullptr ? context : this);
    return m_impl->workers.submit(context, revision, [stores, batch = std::move(batch)](WriteStores &writes) {
        QString error;
        if (!writes.run(stores, batch, error))
            throw AsyncStoreFault(Async::classifyStorageMessage(error, QStringLiteral("library_write")));
    }, [this, recipient, done = std::move(done)](Async::RequestId id, Async::Revision rev, Async::Status status, Async::Error error) mutable {
        if (status == Async::Status::Failed) emit writeFailed(id, error.message);
        if (status == Async::Status::Ok) emit committed(id, rev);
        if (!recipient || !done) return;
        Async::Result<bool> result;
        result.request = id;
        result.revision = rev;
        result.status = status;
        if (status == Async::Status::Ok) result.value = true;
        result.error = std::move(error);
        done(std::move(result));
    });
}

Async::RequestId LibraryWriter::appendPlaylistItems(QObject *context, Async::Revision revision,
    qint64 playlistId, QVector<PlaylistItem> items,
    std::function<void(Async::Result<QVector<qint64>>)> done)
{
    auto ids = std::make_shared<QVector<qint64>>();
    return write(context, revision, Store::Playlists,
        [playlistId, items = std::move(items), ids](Stores &stores, QString &error) {
            *ids = stores.playlists.appendItems(playlistId, items);
            if (ids->size() == items.size()) return true;
            error = stores.playlists.lastError();
            return false;
        }, [ids, done = std::move(done)](Async::Result<bool> result) mutable {
            if (!done) return;
            Async::Result<QVector<qint64>> reply;
            reply.request = result.request;
            reply.revision = result.revision;
            reply.status = result.status;
            reply.error = std::move(result.error);
            if (result.ok()) reply.value = std::move(*ids);
            done(std::move(reply));
        });
}

void LibraryWriter::supersede(QObject *context, Async::Revision revision) { m_impl->workers.supersede(context, revision); }
void LibraryWriter::cancel(Async::RequestId request) { m_impl->workers.cancel(request); }
void LibraryWriter::flush(QObject *context, std::function<void(bool)> done) { m_impl->workers.flush(context, std::move(done)); }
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
void LibraryWriter::stop() { m_impl->workers.stop([this] { emit stopped(); }); }

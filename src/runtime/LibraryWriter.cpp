#include "runtime/LibraryWriter.h"

#include "db/AsyncStoreWorker.h"
#include "db/Database.h"
#include "db/PlaylistDatabase.h"
#include "db/SqlUtil.h"
#include "scrobble/ListenHistoryStore.h"

#include <QUuid>
#include <stdexcept>

namespace {
class WriteStores final {
public:
    explicit WriteStores(LibraryWriter::Paths storePaths)
        : paths(std::move(storePaths)), library(QUuid::createUuid().toString()),
          playlists(QUuid::createUuid().toString()), history(this->paths.history) {}
    bool open(QString &error)
    {
        if (ready) return true;
        if (!library.open(paths.library)) { error = library.lastError(); return false; }
        if (!playlists.open(paths.playlists)) { error = playlists.lastError(); return false; }
        if (!history.isOpen()) { error = history.lastError(); return false; }
        ready = true;
        return true;
    }
    bool run(const std::function<bool(LibraryWriter::Stores &, QString &)> &batch, QString &error)
    {
        if (!library.beginImmediateTransaction()) { error = library.lastError(); return false; }
        if (!playlists.beginBatch()) {
            error = playlists.lastError();
            library.rollbackTransaction();
            return false;
        }
        if (!history.beginBatch()) {
            error = history.lastError();
            playlists.rollbackBatch();
            library.rollbackTransaction();
            return false;
        }
        bool accepted = false;
        try {
            SqlUtil::ErrorCapture failures;
            LibraryWriter::Stores stores{library, playlists, history};
            accepted = batch(stores, error);
            if (!failures.error().isEmpty()) {
                error = failures.error();
                accepted = false;
            }
        } catch (...) {
            history.rollbackBatch();
            playlists.rollbackBatch();
            library.rollbackTransaction();
            throw;
        }
        if (!accepted) {
            if (error.isEmpty()) error = QStringLiteral("Storage batch was rejected");
            history.rollbackBatch();
            playlists.rollbackBatch();
            library.rollbackTransaction();
            return false;
        }
        if (!history.commitBatch()) {
            error = history.lastError();
            history.rollbackBatch();
            playlists.rollbackBatch();
            library.rollbackTransaction();
            return false;
        }
        if (!playlists.commitBatch()) {
            error = playlists.lastError();
            playlists.rollbackBatch();
            library.rollbackTransaction();
            return false;
        }
        if (!library.commitTransaction()) { error = library.lastError(); library.rollbackTransaction(); return false; }
        return true;
    }
    LibraryWriter::Paths paths;
    Database library;
    PlaylistDatabase playlists;
    ListenHistoryStore history;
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
    : QObject(parent), m_impl(std::make_unique<Impl>(this, std::move(paths))) {}
LibraryWriter::~LibraryWriter() = default;

Async::RequestId LibraryWriter::write(QObject *context, Async::Revision revision,
    std::function<bool(Stores &, QString &)> batch, std::function<void(Async::Result<bool>)> done)
{
    const QPointer<QObject> recipient(context != nullptr ? context : this);
    return m_impl->workers.submit(context, revision, [batch = std::move(batch)](WriteStores &stores) {
        QString error;
        if (!stores.run(batch, error)) throw std::runtime_error(error.toStdString());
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
    return write(context, revision,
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
void LibraryWriter::stop() { m_impl->workers.stop([this] { emit stopped(); }); }

#pragma once

#include "runtime/LibraryReader.h"
#include "native/EventLoop.h"
#include "native/Signal.h"

#include <QFlags>

class LibraryWriter final {
public:
    using Paths = LibraryReader::Paths;
    // The stores a batch writes. Declare every store the batch touches: only a
    // declared store opens a write transaction, so an undeclared write is not
    // atomic while an over-declared one queues behind that store's writers.
    enum class Store : quint8 {
        Library = 0x1,
        Playlists = 0x2,
        History = 0x4,
        ScrobbleDelivery = 0x8,
    };
    Q_DECLARE_FLAGS(StoreMask, Store)
    struct Stores {
        Database &library;
        PlaylistDatabase &playlists;
        ListenHistoryStore &history;
        ScrobbleDeliveryStore *delivery = nullptr;
    };
    explicit LibraryWriter(Paths paths);
    ~LibraryWriter();

    LibraryWriter(const LibraryWriter &) = delete;
    LibraryWriter &operator=(const LibraryWriter &) = delete;

    [[nodiscard]] muzaiten::native::AliveToken aliveToken() const noexcept { return m_alive.token(); }

    // Accepted edits are serialized and survive the frontend context closing.
    // The callback is lifetime-guarded; committed/writeFailed remain observable.
    // A false batch rolls back all open savepoints. Commits are per file.
    Async::RequestId write(muzaiten::native::AliveToken context, Async::Revision revision, StoreMask stores,
        std::function<bool(Stores &, QString &)> batch,
        std::function<void(Async::Result<bool>)> done = {});
    Async::RequestId appendPlaylistItems(muzaiten::native::AliveToken context, Async::Revision revision,
        qint64 playlistId, QVector<PlaylistItem> items,
        std::function<void(Async::Result<QVector<qint64>>)> done = {});
    bool usesSelectedHistory() const { return m_selectedHistory; }
    void supersede(muzaiten::native::AliveToken context, Async::Revision revision);
    void cancel(Async::RequestId request);
    void flush(muzaiten::native::AliveToken context, std::function<void(bool)> done);
    void releaseIdleMemory();
    void stop();

    muzaiten::native::Signal<quint64, QString> writeFailed;
    muzaiten::native::Signal<quint64, quint64> committed;
    muzaiten::native::Signal<> stopped;

private:
    bool m_selectedHistory;
    muzaiten::native::AliveGuard m_alive;
    class Impl;
    std::unique_ptr<Impl> m_impl;
};

Q_DECLARE_OPERATORS_FOR_FLAGS(LibraryWriter::StoreMask)

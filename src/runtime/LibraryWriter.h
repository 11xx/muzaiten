#pragma once

#include "runtime/LibraryReader.h"

#include <QFlags>

class LibraryWriter final : public QObject {
    Q_OBJECT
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
    explicit LibraryWriter(Paths paths, QObject *parent = nullptr);
    ~LibraryWriter() override;

    // Accepted edits are serialized and survive the frontend context closing.
    // The callback is lifetime-guarded; committed/writeFailed remain observable.
    // A false batch rolls back all open savepoints. Commits are per file.
    Async::RequestId write(QObject *context, Async::Revision revision, StoreMask stores,
        std::function<bool(Stores &, QString &)> batch,
        std::function<void(Async::Result<bool>)> done = {});
    Async::RequestId appendPlaylistItems(QObject *context, Async::Revision revision,
        qint64 playlistId, QVector<PlaylistItem> items,
        std::function<void(Async::Result<QVector<qint64>>)> done = {});
    bool usesSelectedHistory() const { return m_selectedHistory; }
    void supersede(QObject *context, Async::Revision revision);
    void cancel(Async::RequestId request);
    void flush(QObject *context, std::function<void(bool)> done);
    void releaseIdleMemory();
    void stop();

signals:
    void writeFailed(quint64 request, QString error);
    void committed(quint64 request, quint64 revision);
    void stopped();

private:
    bool m_selectedHistory;
    class Impl;
    std::unique_ptr<Impl> m_impl;
};

Q_DECLARE_OPERATORS_FOR_FLAGS(LibraryWriter::StoreMask)

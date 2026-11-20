#pragma once

#include "app/StoreFile.h"

// Parses and matches dropped playlists over worker-owned SQL connections.
// Persistent mode commits bounded item batches before publishing value updates.
// Cancellation preserves every committed batch.

#include "playlist/PlaylistImport.h"
#include "core/Playlist.h"
#include "playlist/PlaylistImportWorker.h"  // PlaylistImportMatch
#include "search/SearchIndex.h"

#include <QMetaType>
#include <QMutex>
#include <QObject>
#include <QSet>
#include <QString>
#include <QVector>
#include <atomic>
#include <memory>

class Database;
class PlaylistDatabase;

// One placeholder playlist plus the entries to resolve into it.
struct DropImportJob {
    qint64 playlistId = 0;
    QVector<PlaylistImport::ImportEntry> entries;
};

class PlaylistDropImportWorker : public QObject {
    Q_OBJECT
public:
    explicit PlaylistDropImportWorker(StoreFile dbPath, QObject *parent = nullptr);
    PlaylistDropImportWorker(StoreFile dbPath, StoreFile playlistDbPath, QObject *parent = nullptr);
    ~PlaylistDropImportWorker() override;

    // Thread-safe: asks the run loop to stop after the current entry.
    void requestStop() { m_stop->store(true, std::memory_order_relaxed); }

    // Thread-safe: asks the run loop to stop filling just this playlist (and
    // skip it if it hasn't started yet), leaving the rest of the batch running.
    void skipPlaylist(qint64 playlistId);

public slots:
    // Builds the exclude-filtered index once and resolves entries in order.
    // With a playlist store, itemsCommitted follows each committed batch;
    // otherwise itemMatched carries each match without writing it.
    void run(QVector<DropImportJob> jobs);
    void runFiles(QStringList paths);

signals:
    void indexBuilding();
    void playlistsCreated(QVector<Playlist> playlists);
    void itemsCommitted(qint64 playlistId, QVector<PlaylistItem> items);
    void itemMatched(qint64 playlistId, PlaylistImportMatch match);
    void playlistFinished(qint64 playlistId);
    void finished(bool interrupted);
    void error(QString message);

private:
    bool ensureIndex();
    bool isSkipped(qint64 playlistId);
    bool ensurePlaylists();
    bool commitBatch(qint64 playlistId, QVector<PlaylistItem> &items);

    StoreFile m_dbPath;
    Search::SearchIndex m_index;
    bool m_indexBuilt = false;
    Database *m_db = nullptr;  // opened on the worker thread
    StoreFile m_playlistDbPath;
    PlaylistDatabase *m_playlists = nullptr;
    std::shared_ptr<std::atomic_bool> m_stop = std::make_shared<std::atomic_bool>(false);
    QMutex m_skipMutex;
    QSet<qint64> m_skip;  // playlists to stop filling individually
};

Q_DECLARE_METATYPE(DropImportJob)
Q_DECLARE_METATYPE(QVector<DropImportJob>)

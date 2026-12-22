#pragma once

#include "app/StoreFile.h"

// Parses and matches dropped playlists over worker-owned SQL connections.
// Commits bounded item batches before publishing value updates.
// Cancellation preserves every committed batch.

#include "playlist/PlaylistImport.h"
#include "core/Playlist.h"
#include "search/SearchIndex.h"

#include <mutex>
#include <QObject>
#include <QSet>
#include <QString>
#include <QVector>
#include <atomic>
#include <memory>

class Database;
class PlaylistDatabase;

class PlaylistDropImportWorker : public QObject {
    Q_OBJECT
public:
    PlaylistDropImportWorker(StoreFile dbPath, StoreFile playlistDbPath, QObject *parent = nullptr);
    ~PlaylistDropImportWorker() override;

    // Thread-safe: asks the run loop to stop after the current entry.
    void requestStop() { m_stop->store(true, std::memory_order_relaxed); }

    // Thread-safe: asks the run loop to stop filling just this playlist (and
    // skip it if it hasn't started yet), leaving the rest of the batch running.
    void skipPlaylist(qint64 playlistId);

    void runFiles(QStringList paths);

signals:
    void playlistsCreated(QVector<Playlist> playlists);
    void itemsCommitted(qint64 playlistId, QVector<PlaylistItem> items);
    void playlistFinished(qint64 playlistId);
    void finished(bool interrupted);
    void error(QString message);

private:
    struct Job {
        qint64 playlistId;
        QVector<PlaylistImport::ImportEntry> entries;
    };

    void run(const QVector<Job> &jobs);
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
    std::mutex m_skipMutex;
    QSet<qint64> m_skip;  // playlists to stop filling individually
};

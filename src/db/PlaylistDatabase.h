#pragma once

#include "core/Playlist.h"
#include "native/SqliteDb.h"

#include <QHash>
#include <QString>
#include <QVector>

#include <optional>

// CRUD over playlists.sqlite — a standalone store for user playlists, kept apart
// from the scanned library so it survives library resets/rescans. Schema is
// versioned independently of the library (its own schema_migrations table).
class PlaylistDatabase final {
public:
    static constexpr int currentSchemaVersion = 5;

    explicit PlaylistDatabase(QString connectionName);
    ~PlaylistDatabase();

    PlaylistDatabase(const PlaylistDatabase &) = delete;
    PlaylistDatabase &operator=(const PlaylistDatabase &) = delete;

    bool open(const QString &path);
    bool openReadOnly(const QString &path);
    // Open the selected, initialized playlist store with a read-only view of
    // the selected library. Only playlist rows can be written here.
    bool openForScan(const QString &path, const QString &libraryPath);
    // Starts a write transaction, waiting through the connection's busy handler
    // before the first read or write, and a savepoint inside it. Batches from
    // several connections can overlap without failing on an upgraded read lock.
    bool beginBatch();
    bool commitBatch();
    void rollbackBatch();
    QString lastError() const { return m_lastError; }
    void releaseCacheMemory();

    // Playlists. createPlaylist returns the new row id (0 on failure).
    QVector<Playlist> playlists() const;
    Playlist playlist(qint64 id) const;
    qint64 createPlaylist(const QString &name, const QString &comment = {});
    bool renamePlaylist(qint64 id, const QString &name);
    bool setPlaylistComment(qint64 id, const QString &comment);
    bool deletePlaylist(qint64 id);

    // Items, always returned ordered by ordinal. addItem appends at the end and
    // returns the new item id; the playlist's updated_at is bumped on any change.
    QVector<PlaylistItem> items(qint64 playlistId) const;
    QHash<qint64, QVector<PlaylistItem>> itemsForPlaylists(const QVector<qint64> &playlistIds) const;
    qint64 addItem(qint64 playlistId, const PlaylistItem &item);
    QVector<qint64> appendItems(qint64 playlistId, const QVector<PlaylistItem> &items);
    QVector<PlaylistItem> appendItemsWithRows(qint64 playlistId, const QVector<PlaylistItem> &items,
                                             bool restoreIds = false);
    bool updateItem(const PlaylistItem &item);
    bool removeItem(qint64 itemId);
    int markItemsMissing(const QStringList &paths);
    int setItemsScanMissing(const QStringList &paths, bool missing);
    std::optional<QStringList> scanPresenceMismatches(const QString &after, const QString &before,
                                                      bool missing, int limit) const;
    int reconcileScanPresence(const QStringList &paths, bool missing);
    // Reassigns ordinals 0..n-1 to itemIds in the given order (full reorder).
    bool reorderItems(qint64 playlistId, const QVector<qint64> &orderedItemIds);

private:
    enum class Availability { ScanMissing, ScanPresent, Removed };
    int updateAvailability(const QStringList &paths, Availability change, bool checkLibrary = false);
    bool migrate();
    bool touchPlaylist(qint64 playlistId);

    QString m_connectionName;
    mutable muzaiten::native::SqliteDb m_db;
    mutable QString m_lastError;
    bool m_batchActive = false;
};

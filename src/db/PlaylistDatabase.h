#pragma once

#include "core/Playlist.h"
#include "native/SqliteDb.h"

#include <cstdint>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

// CRUD over playlists.sqlite: a standalone store for user playlists, kept apart
// from the scanned library so it survives library resets/rescans. Schema is
// versioned independently of the library (its own schema_migrations table).
class PlaylistDatabase final {
public:
    static constexpr int currentSchemaVersion = 5;

    explicit PlaylistDatabase(std::string connectionName);
    ~PlaylistDatabase();

    PlaylistDatabase(const PlaylistDatabase &) = delete;
    PlaylistDatabase &operator=(const PlaylistDatabase &) = delete;

    bool open(const std::string &path);
    bool openReadOnly(const std::string &path);
    // Open the selected, initialized playlist store with a read-only view of
    // the selected library. Only playlist rows can be written here.
    bool openForScan(const std::string &path, const std::string &libraryPath);
    // Starts a write transaction, waiting through the connection's busy handler
    // before the first read or write, and a savepoint inside it. Batches from
    // several connections can overlap without failing on an upgraded read lock.
    bool beginBatch();
    bool commitBatch();
    void rollbackBatch();
    std::string lastError() const { return m_lastError; }
    void releaseCacheMemory();

    // Playlists. createPlaylist returns the new row id (0 on failure).
    std::vector<Playlist> playlists() const;
    Playlist playlist(std::int64_t id) const;
    std::int64_t createPlaylist(const std::string &name, const std::string &comment = {});
    bool renamePlaylist(std::int64_t id, const std::string &name);
    bool setPlaylistComment(std::int64_t id, const std::string &comment);
    bool deletePlaylist(std::int64_t id);

    // Items, always returned ordered by ordinal. addItem appends at the end and
    // returns the new item id; the playlist's updated_at is bumped on any change.
    std::vector<PlaylistItem> items(std::int64_t playlistId) const;
    // Empty optional when the read failed, so that it cannot pass for an empty playlist.
    std::optional<std::vector<PlaylistItem>> readItems(std::int64_t playlistId) const;
    std::unordered_map<std::int64_t, std::vector<PlaylistItem>> itemsForPlaylists(const std::vector<std::int64_t> &playlistIds) const;
    std::int64_t addItem(std::int64_t playlistId, const PlaylistItem &item);
    std::vector<std::int64_t> appendItems(std::int64_t playlistId, const std::vector<PlaylistItem> &items);
    std::vector<PlaylistItem> appendItemsWithRows(std::int64_t playlistId, const std::vector<PlaylistItem> &items,
                                                  bool restoreIds = false);
    bool updateItem(const PlaylistItem &item);
    bool removeItem(std::int64_t itemId);
    int markItemsMissing(const std::vector<std::string> &paths);
    int setItemsScanMissing(const std::vector<std::string> &paths, bool missing);
    std::optional<std::vector<std::string>> scanPresenceMismatches(const std::string &after, const std::string &before,
                                                                   bool missing, int limit) const;
    int reconcileScanPresence(const std::vector<std::string> &paths, bool missing);
    // Reassigns ordinals 0..n-1 to itemIds in the given order (full reorder).
    bool reorderItems(std::int64_t playlistId, const std::vector<std::int64_t> &orderedItemIds);

private:
    enum class Availability { ScanMissing, ScanPresent, Removed };
    int updateAvailability(const std::vector<std::string> &paths, Availability change, bool checkLibrary = false);
    bool migrate();
    bool touchPlaylist(std::int64_t playlistId);

    std::string m_connectionName;
    mutable muzaiten::native::SqliteDb m_db;
    mutable std::string m_lastError;
    bool m_batchActive = false;
};

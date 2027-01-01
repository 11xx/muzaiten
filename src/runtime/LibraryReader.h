#pragma once

#include "app/StoreFile.h"
#include "scrobble/ScrobbleDeliveryStore.h"

#include "core/AsyncResult.h"
#include "core/MusicSort.h"
#include "core/Track.h"
#include "core/Album.h"
#include "core/Artist.h"
#include "core/Playlist.h"
#include "core/MetadataBlob.h"
#include "native/EventLoop.h"
#include "native/Signal.h"
#include "runtime/LocalCatalogue.h"

#include <cstddef>
#include <cstdint>
#include <expected>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>

class Database;
class PlaylistDatabase;
class ListenHistoryStore;
class FeatureStore;
class HistoryFilterCache;
class ServiceRoutingTable;
namespace muzaiten::domain { class CorePath; class HistoryPath; struct PersonalView; }

// Frontend dispatcher. Store references exist only inside a worker callback;
// callbacks return owned values and must not retain a connection.
class LibraryReader final {
public:
    struct Paths {
        StoreFile library;
        StoreFile playlists;
        StoreFile history;
        std::string features;
        std::shared_ptr<const muzaiten::domain::HistoryPath> selectedHistory = {};
        ScrobbleDeliveryPath delivery = {};
    };
    struct CoreCache;
    struct Stores {
        Database &library;
        PlaylistDatabase &playlists;
        ListenHistoryStore &history;
        FeatureStore &features;
        const muzaiten::domain::HistoryPath *selectedHistory = nullptr;
        ScrobbleDeliveryStore *delivery = nullptr;
        const muzaiten::domain::CorePath *selectedCatalogue = nullptr;
        CoreCache *coreCache = nullptr;
        std::function<ScrobbleDeliveryStore *()> ensureDelivery = {};
        HistoryFilterCache *filterCache = nullptr;
        // True once the request that owns these stores is cancelled or superseded.
        std::function<bool()> cancelled = {};

        std::int64_t mpdSourceId() const;
        std::vector<Artist> mpdAlbumArtists() const;
        std::vector<Album> mpdAlbumsForArtist(const std::string &artist, const std::string &musicDirectory) const;
        std::vector<Track> mpdTracksForArtist(const std::string &artist, const std::string &musicDirectory,
            const std::vector<std::string> &albums) const;

        std::vector<ListenHistoryStore::HistoryRow> historyRows(int limit, int offset = 0) const;
        struct FilteredHistory {
            int total = 0;
            std::vector<ListenHistoryStore::HistoryRow> rows;
        };
        // Maps a match count to the half-open range of matches to return.
        using HistorySlice = std::function<std::pair<int, int>(int total)>;
        // The historyRows listens whose title, artist or album contains the
        // filter, in the same order, answered from the shared text index and
        // hydrating only the requested slice. Returns nullopt when the index
        // cannot answer; the caller then scans historyRows.
        std::optional<FilteredHistory> filteredHistory(const std::string &filter, const HistorySlice &slice) const;
        int totalListens() const;
        struct TrackPlays {
            int count = 0;
            std::int64_t lastPlayedAtSecs = 0;
        };
        // How often and when the listener last played a track. In the Core
        // history a play belongs to its recording, so every copy counts.
        TrackPlays trackPlays(const Track &track) const;
        int deliveryCount(const std::string &destination, bool sent) const;
    };

    static std::expected<std::vector<ScrobbleDeliveryStore::Listen>, std::string> selectedListens(
        const muzaiten::domain::HistoryPath &path, const std::vector<std::string> &ids);

    explicit LibraryReader(Paths paths);
    LibraryReader(Paths paths, std::shared_ptr<const muzaiten::domain::CorePath> catalogue);
    ~LibraryReader();

    LibraryReader(const LibraryReader &) = delete;
    LibraryReader &operator=(const LibraryReader &) = delete;

    [[nodiscard]] muzaiten::native::AliveToken aliveToken() const noexcept { return m_alive.token(); }

    struct ReadBudgets {
        std::size_t browseMemoryBytes = 128 * 1024 * 1024;
        std::size_t directoryMemoryBytes = 64 * 1024 * 1024;
        std::size_t playlistMemoryBytes = 64 * 1024 * 1024;
        std::size_t trackFlagEntries = 100000;
    };
    void setReadBudgets(ReadBudgets budgets);
    ReadBudgets readBudgets() const;
    void setServiceRouting(std::shared_ptr<const ServiceRoutingTable> routing);
    std::shared_ptr<const ServiceRoutingTable> serviceRouting() const;
    void setScanRunning(bool running);
    // Called on the owner's loop when a complete list was built and stored.
    void onCatalogueStored(std::function<void()> stored);
    // Brings the catalogue projection file up to date once changes pause.
    void noteCatalogueChange();

    struct DirectoryRows {
        std::vector<std::string> directories;
        std::vector<Track> tracks;
        std::vector<std::string> rootDirectories;
        bool hasUnrepresentableNames = false;
        bool hasPendingFiles = false;
    };

    // One immediate child of a directory, with every catalogued file beneath it.
    struct DirectoryChild {
        std::string path;
        int trackCount = 0;
        std::string representativePath;
    };
    struct DirectoryCatalogue {
        DirectoryRows rows;
        std::vector<DirectoryChild> children;
        // False when the tree is too large to count within the read's row limit.
        bool childrenKnown = false;
    };

    using LocalFileDetails = std::optional<std::pair<Track, MetadataBlob::FullMetadata>>;
    struct PlaybackFile {
        Track track;
        bool pending;
    };
    bool readsLocalCatalogue() const { return bool(m_catalogue); }
    void localDirectory(muzaiten::native::AliveToken context, Async::Revision revision, std::string directory,
        std::function<void(Async::Result<DirectoryRows>)> done);
    // What the catalogue records for a directory, read without touching the
    // directory's own storage. rows is filled only when includeRows is set.
    void recordedDirectory(muzaiten::native::AliveToken context, Async::Revision revision, std::string directory,
        bool includeRows, std::function<void(Async::Result<DirectoryCatalogue>)> done);
    void localFileDetails(muzaiten::native::AliveToken context, Track track, std::function<void(Async::Result<LocalFileDetails>)> done);
    void localFileForPlayback(muzaiten::native::AliveToken context, Async::Revision revision, Track track,
        std::function<void(Async::Result<std::optional<PlaybackFile>>)> done);

    struct CatalogueQuery {
        enum class Page { Artists, Albums, Tracks, PlaylistEditions };
        Page page;
        std::string artist = {};
        std::vector<std::string> albums = {};
        bool oneFilePerSlot = false;
        std::vector<Track> selectedFiles = {};
        bool showPlaceholders = true;
        bool resolveSelectedRecordings = false;
        LocalCatalogue::BrowseGroupMode groupMode = LocalCatalogue::BrowseGroupMode::AlbumArtist;
        bool allArtists = false;
        std::optional<int> sliceOffset = std::nullopt;
        std::optional<int> sliceLimit = std::nullopt;
        std::string filter = {};
        MusicSort::SortField sortField = MusicSort::SortField::Year;
        bool sortDescending = false;
        bool reverseGroups = false;
        bool applySlice = false;
        std::string sourceFile = {};
    };

    struct CatalogueRows {
        std::vector<Artist> artists;
        std::vector<Album> albums;
        std::vector<Track> tracks;
        std::vector<std::string> albumRepresentativePaths;
        int totalCount = -1;
        std::optional<std::uint64_t> frontier = {};
    };

    void localCatalogue(muzaiten::native::AliveToken context, Async::Revision revision, CatalogueQuery query,
        std::function<void(Async::Result<CatalogueRows>)> done);

    // A context's revision is its caller-owned model/query generation. Issuing
    // a different revision supersedes its earlier outstanding requests.
    template <typename Work, typename Done>
    Async::RequestId read(muzaiten::native::AliveToken context, Async::Revision revision, Work work, Done done)
    {
        using T = std::invoke_result_t<Work, Stores &>;
        static_assert(!std::is_void_v<T> && !std::is_reference_v<T> && !std::is_pointer_v<T>);
        auto value = std::make_shared<std::optional<T>>();
        return enqueue(std::move(context), revision,
            [value, work = std::move(work)](Stores &stores) mutable {
                value->emplace(std::invoke(work, stores));
            },
            [value, done = std::move(done)](Async::RequestId request, Async::Revision current,
                                           Async::Status status, Async::Error error) mutable {
                Async::Result<T> result;
                result.request = request;
                result.revision = current;
                result.status = status;
                if (status == Async::Status::Ok) result.value = std::move(*value);
                result.error = std::move(error);
                std::invoke(done, std::move(result));
            });
    }

    Async::RequestId tracksForPaths(muzaiten::native::AliveToken context, Async::Revision revision, std::vector<std::string> paths,
        std::function<void(Async::Result<std::vector<Track>>)> done);
    void localPlaylistCandidates(muzaiten::native::AliveToken context, Async::Revision revision, std::vector<std::string> paths,
        std::function<void(Async::Result<std::vector<Track>>)> done);
    enum class PlaylistLookup { Candidates, Occurrences };
    void localPlaylistFiles(muzaiten::native::AliveToken context, Async::Revision revision, std::vector<std::string> paths, PlaylistLookup lookup,
        std::function<void(Async::Result<std::vector<Track>>, std::uint64_t)> done);
    struct TrackFlags {
        bool neverRadio = false;
        bool noLearn = false;
    };
    using TrackFlagBatch = std::unordered_map<std::string, TrackFlags>;
    void trackFlags(muzaiten::native::AliveToken context, Async::Revision revision, std::vector<Track> tracks,
        std::function<void(Async::Result<TrackFlagBatch>)> done);
    Async::RequestId playlistItems(muzaiten::native::AliveToken context, Async::Revision revision, std::int64_t playlistId,
        std::function<void(Async::Result<std::vector<PlaylistItem>>)> done);
    struct FileStatStamp {
        bool exists = false;
        std::uint64_t dev = 0;
        std::uint64_t ino = 0;
        std::int64_t size = 0;
        std::int64_t mtimeSec = 0;
        std::int64_t mtimeNsec = 0;
        bool operator==(const FileStatStamp &) const = default;
    };
    struct CoreFileStamp {
        FileStatStamp mainFile;
        FileStatStamp walFile;
        bool operator==(const CoreFileStamp &) const = default;
    };
    static CoreFileStamp statCoreFileStamp(const std::string &coreFilePath);

    struct PlaylistSnapshot {
        std::optional<std::uint64_t> frontier;
        std::optional<CoreFileStamp> fileStamp;
        std::vector<Playlist> playlists;
        std::unordered_map<std::int64_t, std::vector<PlaylistItem>> items;
        std::unordered_map<std::string, Track> tracks;
    };
    void corePlaylists(muzaiten::native::AliveToken context, Async::Revision revision, std::optional<std::string> playlist, bool includeItems,
        std::function<void(Async::Result<PlaylistSnapshot>)> done);
    struct PersonalAnnotations {
        std::shared_ptr<const muzaiten::domain::PersonalView> view;
    };
    void personalAnnotations(muzaiten::native::AliveToken context, Async::Revision revision, std::string subject, Track file,
        std::function<void(Async::Result<PersonalAnnotations>)> done);
    void supersede(muzaiten::native::AliveToken context, Async::Revision revision);
    void cancel(Async::RequestId request);
    void releaseIdleMemory(bool dropBrowseIndex = true);
    void stop();

    muzaiten::native::Signal<std::uint64_t, std::string> readFailed;
    muzaiten::native::Signal<> stopped;

private:
    using Completion = std::function<void(Async::RequestId, Async::Revision, Async::Status, Async::Error)>;
    Async::RequestId enqueue(muzaiten::native::AliveToken context, Async::Revision revision,
                            std::function<void(Stores &)> work, Completion done);
    std::shared_ptr<const muzaiten::domain::CorePath> m_catalogue;
    muzaiten::native::AliveGuard m_alive;
    class Impl;
    std::unique_ptr<Impl> m_impl;
};

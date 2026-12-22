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

#include <QHash>
#include <QString>
#include <QStringList>
#include <expected>
#include <functional>
#include <memory>
#include <optional>
#include <type_traits>
#include <utility>

class Database;
class PlaylistDatabase;
class ListenHistoryStore;
class FeatureStore;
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
        QString features;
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

        qint64 mpdSourceId() const;
        QVector<Artist> mpdAlbumArtists() const;
        QVector<Album> mpdAlbumsForArtist(const QString &artist, const QString &musicDirectory) const;
        QVector<Track> mpdTracksForArtist(const QString &artist, const QString &musicDirectory,
            const QStringList &albums) const;

        QList<ListenHistoryStore::HistoryRow> historyRows(int limit, int offset = 0) const;
        int totalListens() const;
        int deliveryCount(const QString &destination, bool sent) const;
    };

    static std::expected<QList<ScrobbleDeliveryStore::Listen>, QString> selectedListens(
        const muzaiten::domain::HistoryPath &path, const QStringList &ids);

    explicit LibraryReader(Paths paths);
    LibraryReader(Paths paths, std::shared_ptr<const muzaiten::domain::CorePath> catalogue);
    ~LibraryReader();

    LibraryReader(const LibraryReader &) = delete;
    LibraryReader &operator=(const LibraryReader &) = delete;

    [[nodiscard]] muzaiten::native::AliveToken aliveToken() const noexcept { return m_alive.token(); }

    struct ReadBudgets {
        qsizetype browseMemoryBytes = 128 * 1024 * 1024;
        qsizetype directoryMemoryBytes = 64 * 1024 * 1024;
        qsizetype playlistMemoryBytes = 64 * 1024 * 1024;
        qsizetype trackFlagEntries = 100000;
    };
    void setReadBudgets(ReadBudgets budgets);
    ReadBudgets readBudgets() const;
    void setServiceRouting(std::shared_ptr<const ServiceRoutingTable> routing);
    std::shared_ptr<const ServiceRoutingTable> serviceRouting() const;
    void setScanRunning(bool running);

    struct DirectoryRows {
        QStringList directories;
        QVector<Track> tracks;
        QStringList rootDirectories;
        bool hasUnrepresentableNames = false;
        bool hasPendingFiles = false;
    };

    using LocalFileDetails = std::optional<std::pair<Track, MetadataBlob::FullMetadata>>;
    struct PlaybackFile {
        Track track;
        bool pending;
    };
    bool readsLocalCatalogue() const { return bool(m_catalogue); }
    void localDirectory(muzaiten::native::AliveToken context, Async::Revision revision, QString directory,
        std::function<void(Async::Result<DirectoryRows>)> done);
    void localFileDetails(muzaiten::native::AliveToken context, Track track, std::function<void(Async::Result<LocalFileDetails>)> done);
    void localFileForPlayback(muzaiten::native::AliveToken context, Async::Revision revision, Track track,
        std::function<void(Async::Result<std::optional<PlaybackFile>>)> done);

    struct CatalogueQuery {
        enum class Page { Artists, Albums, Tracks, PlaylistEditions };
        Page page;
        QString artist = {};
        QStringList albums = {};
        bool oneFilePerSlot = false;
        QVector<Track> selectedFiles = {};
        bool showPlaceholders = true;
        bool resolveSelectedRecordings = false;
        LocalCatalogue::BrowseGroupMode groupMode = LocalCatalogue::BrowseGroupMode::AlbumArtist;
        bool allArtists = false;
        std::optional<int> sliceOffset = std::nullopt;
        std::optional<int> sliceLimit = std::nullopt;
        QString filter = {};
        MusicSort::SortField sortField = MusicSort::SortField::Year;
        bool sortDescending = false;
        bool reverseGroups = false;
        bool applySlice = false;
        QByteArray sourceFile = {};
    };

    struct CatalogueRows {
        QVector<Artist> artists;
        QVector<Album> albums;
        QVector<Track> tracks;
        QVector<QString> albumRepresentativePaths;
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

    Async::RequestId tracksForPaths(muzaiten::native::AliveToken context, Async::Revision revision, QStringList paths,
        std::function<void(Async::Result<QVector<Track>>)> done);
    void localPlaylistCandidates(muzaiten::native::AliveToken context, Async::Revision revision, QStringList paths,
        std::function<void(Async::Result<QVector<Track>>)> done);
    enum class PlaylistLookup { Candidates, Occurrences };
    void localPlaylistFiles(muzaiten::native::AliveToken context, Async::Revision revision, QStringList paths, PlaylistLookup lookup,
        std::function<void(Async::Result<QVector<Track>>, std::uint64_t)> done);
    struct TrackFlags {
        bool neverRadio = false;
        bool noLearn = false;
    };
    using TrackFlagBatch = QHash<QString, TrackFlags>;
    void trackFlags(muzaiten::native::AliveToken context, Async::Revision revision, QVector<Track> tracks,
        std::function<void(Async::Result<TrackFlagBatch>)> done);
    Async::RequestId playlistItems(muzaiten::native::AliveToken context, Async::Revision revision, qint64 playlistId,
        std::function<void(Async::Result<QVector<PlaylistItem>>)> done);
    struct PlaylistSnapshot {
        std::optional<std::uint64_t> frontier;
        QVector<Playlist> playlists;
        QHash<qint64, QVector<PlaylistItem>> items;
        QHash<QString, Track> tracks;
    };
    void corePlaylists(muzaiten::native::AliveToken context, Async::Revision revision, std::optional<QString> playlist, bool includeItems,
        std::function<void(Async::Result<PlaylistSnapshot>)> done);
    struct PersonalAnnotations {
        std::shared_ptr<const muzaiten::domain::PersonalView> view;
    };
    void personalAnnotations(muzaiten::native::AliveToken context, Async::Revision revision, QString subject, Track file,
        std::function<void(Async::Result<PersonalAnnotations>)> done);
    void supersede(muzaiten::native::AliveToken context, Async::Revision revision);
    void cancel(Async::RequestId request);
    void releaseIdleMemory(bool dropBrowseIndex = true);
    void stop();

    muzaiten::native::Signal<quint64, QString> readFailed;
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

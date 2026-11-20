#include "runtime/LibraryReader.h"

#include "db/AsyncStoreWorker.h"
#include "db/Database.h"
#include "db/PlaylistDatabase.h"
#include "db/SqlUtil.h"

#include <stdexcept>
#include "features/FeatureStore.h"
#include "scrobble/ListenHistoryStore.h"

#include <QFileInfo>
#include <QUuid>

namespace {
class ReadStores final {
public:
    explicit ReadStores(LibraryReader::Paths storePaths)
        : paths(std::move(storePaths)), library(QUuid::createUuid().toString()),
          playlists(QUuid::createUuid().toString()),
          history(this->paths.history.path(), ListenHistoryStore::Access::ReadOnly),
          m_featuresStamp(featureStamp(this->paths.features))
    {
    }
    bool open(QString &error)
    {
        refreshFeatures();
        if (ready) return true;
        if (!library.openReadOnly(paths.library.path())) {
            error = library.lastError();
            return false;
        }
        if (!paths.playlists.isEmpty() && !playlists.openReadOnly(paths.playlists.path())) {
            error = playlists.lastError();
            return false;
        }
        if (!paths.history.isEmpty() && !history.isOpen()) {
            error = history.lastError();
            return false;
        }
        ready = true;
        return true;
    }
    // features.sqlite appears only after the first analysis run. A lane keeps
    // its stores across requests, so the feature store reopens when the file
    // arrives (or is replaced) instead of staying closed for the session.
    FeatureStore &featureStore()
    {
        refreshFeatures();
        return *m_features;
    }
    LibraryReader::Paths paths;
    Database library;
    PlaylistDatabase playlists;
    ListenHistoryStore history;
    bool ready = false;
private:
    static qint64 featureStamp(const QString &path)
    {
        const QFileInfo info(path);
        return info.exists() ? info.lastModified().toMSecsSinceEpoch() ^ info.size() : 0;
    }
    void refreshFeatures()
    {
        const qint64 stamp = featureStamp(paths.features);
        if (!m_features || (!m_features->isOpen() && stamp != m_featuresStamp)) {
            m_features = std::make_unique<FeatureStore>(paths.features);
            m_featuresStamp = stamp;
        }
    }
    std::unique_ptr<FeatureStore> m_features;
    qint64 m_featuresStamp = 0;
};
}

class LibraryReader::Impl final {
public:
    Impl(LibraryReader *owner, Paths paths)
        : workers(owner, 2, [paths = std::move(paths)] { return std::make_unique<ReadStores>(paths); }) {}
    AsyncStoreWorker<ReadStores> workers;
};

LibraryReader::LibraryReader(Paths paths, QObject *parent)
    : QObject(parent), m_impl(std::make_unique<Impl>(this, std::move(paths)))
{
}

LibraryReader::~LibraryReader() = default;

Async::RequestId LibraryReader::enqueue(QObject *context, Async::Revision revision,
                                       std::function<void(Stores &)> work, Completion done)
{
    return m_impl->workers.submit(context, revision,
        [work = std::move(work)](ReadStores &owned) {
            SqlUtil::ErrorCapture failures;
            Stores stores{owned.library, owned.playlists, owned.history, owned.featureStore()};
            work(stores);
            if (!failures.error().isEmpty())
                throw std::runtime_error(failures.error().toStdString());
        }, [this, done = std::move(done)](Async::RequestId id, Async::Revision rev,
                                          Async::Status status, Async::Error error) mutable {
            if (status == Async::Status::Failed) emit readFailed(id, error.message);
            done(id, rev, status, std::move(error));
        });
}

Async::RequestId LibraryReader::tracksForPaths(QObject *context, Async::Revision revision,
    QStringList paths, std::function<void(Async::Result<QVector<Track>>)> done)
{
    return read(context, revision, [paths = std::move(paths)](Stores &stores) {
        return stores.library.tracksForPaths(paths);
    }, std::move(done));
}

Async::RequestId LibraryReader::playlistItems(QObject *context, Async::Revision revision,
    qint64 playlistId, std::function<void(Async::Result<QVector<PlaylistItem>>)> done)
{
    return read(context, revision, [playlistId](Stores &stores) {
        auto items = stores.playlists.items(playlistId);
        QStringList paths;
        paths.reserve(items.size());
        for (const auto &item : items) paths.push_back(item.trackPath);
        const auto tracks = stores.library.tracksForPaths(paths);
        if (tracks.size() != items.size())
            throw std::runtime_error("Playlist track lookup returned an incomplete result");
        for (qsizetype i = 0; i < items.size(); ++i)
            items[i].effectiveRating0To100 = tracks.at(i).effectiveRating0To100;
        return items;
    }, std::move(done));
}

void LibraryReader::supersede(QObject *context, Async::Revision revision) { m_impl->workers.supersede(context, revision); }
void LibraryReader::cancel(Async::RequestId request) { m_impl->workers.cancel(request); }
void LibraryReader::stop() { m_impl->workers.stop([this] { emit stopped(); }); }

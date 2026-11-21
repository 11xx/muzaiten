#include "runtime/LibraryReader.h"

#include "core/ScanReadWitness.h"
#include "db/AsyncStoreWorker.h"
#include "db/Database.h"
#include "db/PlaylistDatabase.h"
#include "db/SqlUtil.h"
#include "domain/CoreStore.h"
#include "features/FeatureStore.h"
#include "scanner/TagReader.h"
#include "scrobble/ListenHistoryStore.h"

#include <QFileInfo>
#include <QSet>
#include <QUuid>
#include <algorithm>
#include <stdexcept>
#include <tuple>

namespace {
class ReadStores final {
public:
    explicit ReadStores(LibraryReader::Paths storePaths)
        : paths(std::move(storePaths)), library(QUuid::createUuid().toString()),
          playlists(QUuid::createUuid().toString()), m_featuresStamp(featureStamp(this->paths.features))
    {
    }
    bool open(QString &error)
    {
        if (libraryReady) return true;
        if (!library.openReadOnly(paths.library.path())) {
            error = library.lastError();
            return false;
        }
        libraryReady = true;
        return true;
    }

    void openLegacy()
    {
        refreshFeatures();
        if (ready) return;
        if (!paths.playlists.isEmpty() && !playlists.openReadOnly(paths.playlists.path())) {
            throw std::runtime_error(playlists.lastError().toStdString());
        }
        history = std::make_unique<ListenHistoryStore>(paths.history.path(), ListenHistoryStore::Access::ReadOnly);
        if (!paths.history.isEmpty() && !history->isOpen()) {
            throw std::runtime_error(history->lastError().toStdString());
        }
        ready = true;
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
    std::unique_ptr<ListenHistoryStore> history;
    bool ready = false;
    bool libraryReady = false;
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
    : LibraryReader(std::move(paths), {}, parent)
{
}

LibraryReader::LibraryReader(Paths paths, std::shared_ptr<const muzaiten::domain::CorePath> catalogue, QObject *parent)
    : QObject(parent), m_catalogue(std::move(catalogue)), m_impl(std::make_unique<Impl>(this, std::move(paths)))
{
}

LibraryReader::~LibraryReader() = default;

Async::RequestId LibraryReader::enqueue(QObject *context, Async::Revision revision,
                                       std::function<void(Stores &)> work, Completion done)
{
    return m_impl->workers.submit(context, revision,
        [work = std::move(work)](ReadStores &owned) {
            owned.openLegacy();
            SqlUtil::ErrorCapture failures;
            Stores stores{owned.library, owned.playlists, *owned.history, owned.featureStore()};
            work(stores);
            if (!failures.error().isEmpty())
                throw std::runtime_error(failures.error().toStdString());
        }, [this, done = std::move(done)](Async::RequestId id, Async::Revision rev,
                                          Async::Status status, Async::Error error) mutable {
            if (status == Async::Status::Failed) emit readFailed(id, error.message);
            done(id, rev, status, std::move(error));
        });
}

namespace {

using namespace muzaiten::domain;

template<class T>
T requireRead(CoreResult<T> result)
{
    if (!result) throw AsyncStoreRejection(result.error().detail);
    if constexpr (!std::is_void_v<T>) return std::move(*result);
}

QString representablePath(std::string_view native)
{
    const QByteArrayView bytes(native.data(), static_cast<qsizetype>(native.size()));
    const auto path = QFile::decodeName(bytes.toByteArray());
    return QFile::encodeName(path) == bytes ? path : QString{};
}

std::optional<std::vector<std::string>> configuredLocalRoots(ReadStores &owned, const QString &directory)
{
    SqlUtil::ErrorCapture failures;
    const auto configured = owned.library.localExplorerScope(directory);
    if (!failures.error().isEmpty())
        throw AsyncStoreRejection(failures.error().toStdString());
    if (!configured) return std::nullopt;

    std::vector<std::string> enabled;
    enabled.reserve(configured->size());
    for (const auto &root : *configured) enabled.push_back(QFile::encodeName(root).toStdString());
    // A containing enabled root covers any nested enabled source.
    std::ranges::sort(enabled, {}, &std::string::size);
    std::vector<std::string> visible;
    for (auto &root : enabled) {
        if (std::ranges::none_of(visible, [&root](const auto &parent) {
            return root == parent || root.starts_with(parent == "/" ? parent : parent + '/');
        })) visible.push_back(std::move(root));
    }
    return visible;
}

bool isCurrentFile(const LocalDirectoryFile &file)
{
    const auto observed = scanPathWitness(std::string(file.path));
    return observed && observed->signature.size == file.signature.size
        && observed->signature.mtimeSeconds == file.signature.mtimeSeconds
        && (!file.signature.mtimeNanoseconds || observed->signature.mtimeNanoseconds == file.signature.mtimeNanoseconds);
}

LibraryReader::LocalFileDetails projectLocalFile(const LocalDirectoryFile &file, const QString &path)
{
    if (!isCurrentFile(file)) return std::nullopt;
    const QFileInfo info(path);
    Track track;
    track.path = path;
    track.filename = info.fileName();
    track.parentDir = info.absolutePath();
    track.fileSize = file.signature.size;
    track.fileMtime = file.signature.mtimeSeconds;
    track.codec = info.suffix().toLower();
    track.durationMs = file.durationMs;
    track.localFile = LocalFileIdentity{QString::fromUtf8(file.id.data(), file.id.size()), file.placementVersion};
    MetadataBlob::FullMetadata tags;
    if (!file.archive.empty()) {
        const auto archive = QByteArray::fromRawData(reinterpret_cast<const char *>(file.archive.data()), file.archive.size());
        constexpr qint64 maxCaptureBytes = 256 * 1024;
        auto captured = MetadataBlob::decodeChecked(archive, file.archiveSize, maxCaptureBytes);
        if (!captured) throw AsyncStoreRejection("Invalid local file capture");
        tags = std::move(*captured);
        TagReader::applyCapturedTags(track, tags);
    }
    return std::make_pair(std::move(track), std::move(tags));
}

struct DirectoryBudget {
    void accept(qsizetype bytes)
    {
        remaining -= bytes;
        if (remaining < 0) throw AsyncStoreRejection("The local directory exceeds the explorer's memory limit");
    }
    qsizetype remaining = 64 * 1024 * 1024;
};

LibraryReader::DirectoryRows selectedDirectory(const CorePath &path, ReadStores &owned,
    const QString &directory, const std::function<bool()> &cancelled)
{
    const auto scope = configuredLocalRoots(owned, directory);
    if (cancelled()) return {};
    auto core = requireRead(CoreStore::open(path));
    LibraryReader::DirectoryRows rows;
    QSet<QString> directories, files;
    DirectoryBudget budget;
    const auto addDirectory = [&](std::string_view native) {
        const auto display = representablePath(native);
        if (display.isEmpty()) {
            budget.accept(sizeof(QString) + static_cast<qsizetype>(native.size()));
            rows.hasUnrepresentableNames = true;
            return;
        }
        if (directories.contains(display)) return;
        const QFileInfo info(display);
        if (info.isSymLink() || !info.isDir()) return;
        budget.accept(sizeof(QString) + display.size() * sizeof(QChar));
        directories.insert(display);
    };
    const auto name = QFile::encodeName(directory);
    const QFileInfo parent(directory);
    const bool canOpen = directory.isEmpty() || (parent.isDir() && !parent.isSymLink());
    if (canOpen) requireRead(core.visitLocalDirectory(name.toStdString(), scope, {addDirectory, [&](const LocalDirectoryFile &file) {
        const auto display = representablePath(file.path);
        if (display.isEmpty()) {
            rows.hasUnrepresentableNames = true;
            return;
        }
        if (files.contains(display)) return;
        auto projected = projectLocalFile(file, display);
        if (!projected) return;
        auto &track = projected->first;
        budget.accept(sizeof(Track) + display.size() * sizeof(QChar) * 3
            + std::max<qint64>(file.archiveSize, 0));
        files.insert(display);
        rows.hasPendingFiles = rows.hasPendingFiles || file.pending;
        rows.tracks.push_back(std::move(track));
    }}, cancelled));
    const auto directoryLess = [](const QString &a, const QString &b) {
        const auto order = QString::localeAwareCompare(a, b);
        return order == 0 ? a < b : order < 0;
    };
    const auto sortDirectories = [&] {
        auto result = directories.values();
        std::sort(result.begin(), result.end(), directoryLess);
        return result;
    };
    rows.directories = sortDirectories();
    if (!directory.isEmpty() && rows.directories.isEmpty() && rows.tracks.isEmpty()) {
        requireRead(core.visitLocalDirectory({}, configuredLocalRoots(owned, {}), {addDirectory, {}}, cancelled));
        rows.rootDirectories = sortDirectories();
    }
    std::sort(rows.tracks.begin(), rows.tracks.end(), [](const Track &a, const Track &b) {
        return std::tuple(a.discNumber, a.trackNumber, a.filename.toLower(), a.path)
            < std::tuple(b.discNumber, b.trackNumber, b.filename.toLower(), b.path);
    });
    return rows;
}

template<class T>
Async::Result<T> localResult(Async::RequestId id, Async::Revision revision, Async::Status status, Async::Error error, T value)
{
    return {id, revision, status, status == Async::Status::Ok ? std::make_optional(std::move(value)) : std::nullopt,
        std::move(error)};
}

} // namespace

void LibraryReader::localDirectory(QObject *context, Async::Revision revision, QString directory,
    std::function<void(Async::Result<DirectoryRows>)> done)
{
    if (!m_catalogue) {
        read(context, revision, [directory](Stores &stores) {
            DirectoryRows rows;
            rows.directories = stores.library.localLibraryDirectories(directory);
            if (!directory.isEmpty()) {
                rows.tracks = stores.library.tracksForDirectory(directory);
                if (rows.directories.isEmpty() && rows.tracks.isEmpty())
                    rows.rootDirectories = stores.library.localLibraryDirectories();
            }
            return rows;
        }, std::move(done));
        return;
    }
    auto value = std::make_shared<DirectoryRows>();
    m_impl->workers.submitCancellable(context, revision,
        [path = m_catalogue, value, directory = std::move(directory)](ReadStores &owned, const auto &cancelled) {
            *value = selectedDirectory(*path, owned, directory, cancelled);
        }, [value, done = std::move(done)](auto id, auto completedRevision, auto status, auto error) {
            done(localResult(id, completedRevision, status, std::move(error), std::move(*value)));
        });
}

void LibraryReader::localFileDetails(QObject *context, Track track,
    std::function<void(Async::Result<LocalFileDetails>)> done)
{
    Q_ASSERT(m_catalogue && track.localFile);
    auto value = std::make_shared<LocalFileDetails>();
    m_impl->workers.submitCancellable(context, 1,
        [path = m_catalogue, value, track = std::move(track)](ReadStores &owned, const auto &cancelled) {
            const auto native = QFile::encodeName(track.path).toStdString();
            if (representablePath(native) != track.path) return;
            const auto parentPath = QFileInfo(track.path).absolutePath();
            const QFileInfo parent(parentPath);
            if (!parent.isDir() || parent.isSymLink()) return;
            const auto scope = configuredLocalRoots(owned, parentPath);
            if (scope && std::ranges::none_of(*scope, [&](const auto &root) {
                return native.starts_with(root == "/" ? root : root + '/');
            })) return;
            if (cancelled()) return;
            auto core = requireRead(CoreStore::open(*path));
            requireRead(core.visitLocalFile(native, {track.localFile->id.toStdString(), track.localFile->placementVersion},
                [&](const LocalDirectoryFile &file) { *value = projectLocalFile(file, track.path); }));
        }, [value, done = std::move(done)](auto id, auto completedRevision, auto status, auto error) {
            done(localResult(id, completedRevision, status, std::move(error), std::move(*value)));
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

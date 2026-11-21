#include "runtime/LibraryReader.h"

#include "db/AsyncStoreWorker.h"
#include "db/Database.h"
#include "db/PlaylistDatabase.h"
#include "db/SqlUtil.h"
#include "domain/CoreStore.h"
#include "musicdata/ReaderRules.h"
#include "features/FeatureStore.h"
#include "scanner/TagReader.h"
#include "scrobble/ListenHistoryStore.h"

#include <QFileInfo>
#include <QHash>
#include <QMap>
#include <QSet>
#include <QUuid>
#include <algorithm>
#include <stdexcept>
#include <tuple>

namespace {
struct BrowseFile {
    QString path;
    QString file;
    qint64 version;
    int medium, position;
    QString title;
    LocalCatalogueIdentity identity;
};

struct BrowseAlbum {
    Album display;
    QVector<BrowseFile> sources;
};

struct BrowseArtist {
    Artist display;
    QMap<QString, BrowseAlbum> albums;
};

struct BrowseIndex {
    std::string stamp;
    std::optional<std::vector<std::string>> roots;
    bool showPlaceholders = true;
    QMap<QString, BrowseArtist> artists;
};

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
    BrowseIndex browse;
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
    Impl(LibraryReader *owner, Paths paths, bool selected)
        : workers(owner, 2, [paths] { return std::make_unique<ReadStores>(paths); })
    {
        if (selected) catalogue = std::make_unique<AsyncStoreWorker<ReadStores>>(owner, 1,
            [paths = std::move(paths)] { return std::make_unique<ReadStores>(paths); });
    }
    AsyncStoreWorker<ReadStores> workers;
    std::unique_ptr<AsyncStoreWorker<ReadStores>> catalogue;
};

LibraryReader::LibraryReader(Paths paths, QObject *parent)
    : LibraryReader(std::move(paths), {}, parent)
{
}

LibraryReader::LibraryReader(Paths paths, std::shared_ptr<const muzaiten::domain::CorePath> catalogue, QObject *parent)
    : QObject(parent), m_catalogue(std::move(catalogue)), m_impl(std::make_unique<Impl>(this, std::move(paths), bool(m_catalogue)))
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

std::pair<Track, MetadataBlob::FullMetadata> projectLocalFile(const LocalDirectoryFile &file, const QString &path)
{
    const QFileInfo info(path);
    Track track;
    track.path = path;
    track.filename = info.fileName();
    track.parentDir = info.absolutePath();
    track.fileSize = file.signature.size;
    track.fileMtime = file.signature.mtimeSeconds;
    track.codec = info.suffix().toLower();
    track.durationMs = file.durationMs;
    track.localFile = LocalFileIdentity{QString::fromUtf8(file.id.data(), file.id.size()), file.placementVersion, file.observed};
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
        auto &track = projected.first;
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

QString displayText(std::string_view text)
{
    return QString::fromUtf8(text.data(), static_cast<qsizetype>(text.size()));
}

QStringList displayIds(const std::vector<std::string> &ids)
{
    QStringList result;
    for (const auto &id : ids) result.push_back(displayText(id));
    return result;
}

namespace musicdata = muzaiten::musicdata;
using musicdata::Value;
using musicdata::member;
using musicdata::textMember;

const Value *editionField(const LocalEdition &edition, std::string_view name)
{
    // A concrete held edition supplies its own layout and credits. Where the
    // body has no value, use the installation-trusted metadata projection.
    if (const auto *held = member(edition.layout, name); held && !std::holds_alternative<std::monostate>(held->data))
        return held;
    const auto found = std::ranges::find(edition.metadata.fields, name, &MetadataField::name);
    return found == edition.metadata.fields.end() || !found->conflicts.empty() ? nullptr : &found->value;
}

int slotPosition(const Value &body)
{
    const auto *position = musicdata::get<std::uint64_t>(member(body, "position"));
    return position && std::in_range<int>(*position) ? static_cast<int>(*position) : 0;
}

struct BrowseCredits {
    QString label;
    QStringList ids;
    QStringList canonical;
};

BrowseCredits browseCredits(const Value *value, CoreStore &core, QHash<QString, QString> &aliases)
{
    BrowseCredits result;
    QString join;
    for (const auto &credit : musicdata::items(value)) {
        const auto id = displayText(textMember(credit, "artist"));
        auto name = displayText(textMember(credit, "name"));
        if (id.isEmpty()) continue;
        if (name.isEmpty()) {
            const auto held = requireRead(core.find(id.toStdString()));
            if (held) name = displayText(textMember(musicdata::decodeRecord(held->body), "name"));
        }
        auto canonical = aliases.constFind(id);
        if (canonical == aliases.cend())
            canonical = aliases.insert(id, displayText(requireRead(core.localArtistCanonical(id.toStdString()))));
        result.label += join + name;
        const auto *separator = musicdata::get<std::string>(member(credit, "join"));
        join = separator ? displayText(*separator) : QStringLiteral(" / ");
        result.ids.push_back(id);
        result.canonical.push_back(*canonical);
    }
    return result;
}

struct EditionSummary {
    struct Slot {
        int medium = 0, position = 0;
        QString title;
    };

    QString title, released, originalReleased;
    BrowseCredits credits;
    QHash<QString, Slot> layout;
};

QString browseText(const Value *field)
{
    const auto *text = musicdata::get<std::string>(field);
    return text ? displayText(*text) : QString{};
}

void spendBrowseBytes(qsizetype &remaining, qsizetype bytes)
{
    remaining -= bytes;
    if (remaining < 0) throw AsyncStoreRejection("The local catalogue exceeds the browse memory limit");
}

EditionSummary summarizeEdition(CoreStore &core, std::string_view release, QHash<QString, QString> &aliases,
    qsizetype &budget, const std::function<bool()> &cancelled)
{
    const auto edition = requireRead(core.localEdition(release, {{}, cancelled}));
    EditionSummary summary;
    summary.title = browseText(editionField(edition, "title"));
    summary.released = browseText(editionField(edition, "released"));
    summary.originalReleased = browseText(editionField(edition, "original_released"));
    summary.credits = browseCredits(editionField(edition, "credits"), core, aliases);
    spendBrowseBytes(budget, sizeof(EditionSummary)
        + 2 * (summary.title.size() + summary.credits.label.size() + 96 * summary.credits.ids.size()));
    for (const auto &medium : musicdata::items(member(edition.layout, "media"))) {
        for (const auto &track : musicdata::items(member(medium, "tracks"))) {
            const auto id = displayText(textMember(track, "id"));
            const auto title = displayText(textMember(track, "title"));
            spendBrowseBytes(budget, sizeof(EditionSummary::Slot) + 2 * (id.size() + title.size()));
            summary.layout.insert(id, {slotPosition(medium), slotPosition(track), title});
        }
    }
    return summary;
}

BrowseIndex makeBrowseIndex(CoreStore &core, std::string stamp,
    std::optional<std::vector<std::string>> roots, bool showPlaceholders, const std::function<bool()> &cancelled)
{
    BrowseIndex result{std::move(stamp), std::move(roots), showPlaceholders, {}};
    QHash<QString, QString> aliases;
    QHash<QString, EditionSummary> editions;
    qsizetype budget = 128 * 1024 * 1024;
    requireRead(core.visitLocalCatalogue(result.roots, [&](LocalCatalogueFile file) {
        if (!showPlaceholders && file.observedRecording.empty()) return;
        const auto path = representablePath(file.path);
        if (path.isEmpty()) return;
        const auto fileId = displayText(file.file);
        const auto dir = QFileInfo(path).absolutePath();
        bool hasEdition = false;
        const auto add = [&](const LocalCatalogueFile::Membership *membership) {
            LocalCatalogueIdentity identity;
            identity.observedRecording = displayText(file.observedRecording);
            identity.recording = displayText(membership ? membership->recording : file.observedRecording);
            const EditionSummary *edition = nullptr;
            EditionSummary::Slot slot;
            if (membership) {
                const auto &source = membership->source;
                identity.canonicalRecording = displayText(membership->canonicalRecording);
                identity.sourceLinks = displayIds(source.links);
                identity.playLinks = displayIds(source.playsRecording);
                if (source.release) {
                    identity.release = displayText(*source.release);
                    identity.slot = displayText(source.target);
                    auto held = editions.constFind(identity.release);
                    if (held == editions.cend())
                        held = editions.insert(identity.release, summarizeEdition(core, *source.release, aliases, budget, cancelled));
                    edition = &*held;
                    slot = edition->layout.value(identity.slot);
                }
            }
            const auto observedRelease = displayText(file.observedRelease);
            if (!edition) identity.release = observedRelease;
            const bool sameObservation = identity.release == observedRelease;
            const auto releaseField = [&](std::string_view name) -> const Value * {
                return sameObservation ? member(file.releaseFields, name) : nullptr;
            };
            auto credits = edition ? edition->credits : BrowseCredits{};
            if (credits.ids.isEmpty()) credits = browseCredits(releaseField("credits"), core, aliases);
            identity.albumArtists = credits.ids;
            if (credits.ids.isEmpty() && sameObservation)
                credits = browseCredits(member(file.performerFields, "credits"), core, aliases);
            identity.artistKey = credits.canonical.isEmpty()
                ? QStringLiteral("core-file-artist/") + fileId
                : QStringLiteral("core-artist/") + credits.canonical.join(u'/');
            identity.albumKey = edition ? identity.release : QStringLiteral("core-file-album/") + fileId;
            spendBrowseBytes(budget, sizeof(BrowseFile) + sizeof(BrowseAlbum) + sizeof(BrowseArtist)
                + 2 * (path.size() + identity.artistKey.size() + identity.albumKey.size() + credits.label.size()
                    + (identity.sourceLinks.size() + identity.playLinks.size()) * 48));

            auto &artist = result.artists[identity.artistKey];
            if (artist.display.browseId.isEmpty()) {
                artist.display.browseId = identity.artistKey;
                artist.display.name = credits.label.isEmpty() ? QStringLiteral("Unknown artist") : credits.label;
                artist.display.browseDetail = dir;
                if (!credits.ids.isEmpty()) artist.display.browseDetail += u'\n' + credits.ids.join(QStringLiteral(", "));
            }
            auto &album = artist.albums[identity.albumKey];
            if (album.display.browseId.isEmpty()) {
                album.display.browseId = identity.albumKey;
                album.display.albumArtistName = artist.display.name;
                album.display.title = edition && !edition->title.isEmpty() ? edition->title : browseText(releaseField("title"));
                if (album.display.title.isEmpty()) album.display.title = QStringLiteral("Unknown release");
                album.display.date = edition && !edition->released.isEmpty() ? edition->released : browseText(releaseField("released"));
                album.display.originalDate = edition && !edition->originalReleased.isEmpty()
                    ? edition->originalReleased : browseText(releaseField("original_released"));
                album.display.representativeDir = dir;
                album.display.browseDetail = edition ? dir + u'\n' + identity.release
                                                     : QStringLiteral("File observation: %1").arg(path);
            }
            album.display.addedMtime = std::max(album.display.addedMtime, static_cast<qint64>(file.modified));
            album.sources.push_back({path, fileId, file.placementVersion, slot.medium, slot.position, std::move(slot.title), std::move(identity)});
        };
        QHash<QString, const LocalCatalogueFile::Membership *> slotsById;
        for (const auto &membership : file.memberships) {
            if (!membership.source.release) continue;
            const auto slot = displayText(membership.source.target);
            const auto entry = slotsById.find(slot);
            if (entry == slotsById.end()) slotsById.insert(slot, &membership);
            else entry.value() = nullptr;
        }
        for (const auto *membership : slotsById) {
            if (!membership) continue;
            hasEdition = true;
            add(membership);
        }
        if (!hasEdition) {
            // Recording-only evidence stays scoped to this file. Competing
            // accepted recordings cannot pick a shared release or recording.
            add(file.memberships.size() == 1 && !file.memberships.front().source.release
                ? &file.memberships.front() : nullptr);
        }
    }, cancelled));
    for (auto &artist : result.artists) {
        if (cancelled()) return {};
        artist.display.albumCount = static_cast<int>(artist.albums.size());
        for (auto &album : artist.albums) {
            QSet<QString> slotsSeen;
            std::ranges::sort(album.sources, [](const BrowseFile &a, const BrowseFile &b) {
                return std::tie(a.medium, a.position, a.path, a.file, a.identity.slot, a.identity.recording)
                    < std::tie(b.medium, b.position, b.path, b.file, b.identity.slot, b.identity.recording);
            });
            for (const auto &source : album.sources)
                slotsSeen.insert(source.identity.slot.isEmpty() ? source.file : source.identity.slot);
            album.display.trackCount = static_cast<int>(slotsSeen.size());
        }
    }
    return result;
}

LibraryReader::CatalogueRows selectedCatalogue(const CorePath &path, ReadStores &owned,
    const LibraryReader::CatalogueQuery &query, const std::function<bool()> &cancelled)
{
    using Page = LibraryReader::CatalogueQuery::Page;
    auto roots = configuredLocalRoots(owned, {});
    if (roots) std::ranges::sort(*roots);
    auto core = requireRead(CoreStore::open(path));
    auto stamp = requireRead(core.committedWriteStamp());
    if (owned.browse.stamp != stamp || owned.browse.roots != roots || owned.browse.showPlaceholders != query.showPlaceholders)
        owned.browse = makeBrowseIndex(core, std::move(stamp), std::move(roots), query.showPlaceholders, cancelled);

    LibraryReader::CatalogueRows result;
    if (query.page == Page::Artists) {
        for (const auto &artist : owned.browse.artists) result.artists.push_back(artist.display);
        std::stable_sort(result.artists.begin(), result.artists.end(), [](const Artist &a, const Artist &b) {
            return QString::localeAwareCompare(a.name, b.name) < 0;
        });
        return result;
    }
    DirectoryBudget budget;
    QSet<QString> acceptedKeys;
    const auto append = [&](const BrowseAlbum &album, const Track *expected) {
        QSet<QString> acceptedSlots;
        for (const auto &source : album.sources) {
            if (cancelled()) return;
            const auto &identity = source.identity;
            if (query.oneFilePerSlot && !identity.slot.isEmpty() && acceptedSlots.contains(identity.slot)) continue;
            if (expected && (!expected->localFile || expected->localFile->id != source.file
                || expected->path != source.path || expected->localCatalogue != identity)) continue;
            requireRead(core.visitLocalFile(QFile::encodeName(source.path).toStdString(),
                {source.file.toStdString(), source.version}, [&](const LocalDirectoryFile &file) {
                    if (file.pending && query.oneFilePerSlot) return;
                    if (expected
                        && (expected->localFile->observed != file.observed || expected->localFile->placementVersion != file.placementVersion))
                        return;
                    auto projected = projectLocalFile(file, source.path);
                    auto &track = projected.first;
                    track.localCatalogue = identity;
                    track.albumArtistName = album.display.albumArtistName;
                    track.albumTitle = album.display.title;
                    if (source.position > 0) track.trackNumber = source.position;
                    if (source.medium > 0) track.discNumber = source.medium;
                    if (!source.title.isEmpty()) track.title = source.title;
                    if (track.title.isEmpty()) track.title = track.filename;
                    if (acceptedKeys.contains(track.selectionKey())) return;
                    budget.accept(sizeof(Track) + 6 * source.path.size() + std::max<qint64>(file.archiveSize, 0));
                    acceptedKeys.insert(track.selectionKey());
                    if (!identity.slot.isEmpty()) acceptedSlots.insert(identity.slot);
                    result.tracks.push_back(std::move(track));
                }));
        }
    };
    if (!query.selectedFiles.isEmpty()) {
        for (const auto &track : query.selectedFiles) {
            if (!track.localCatalogue) continue;
            const auto artist = owned.browse.artists.constFind(track.localCatalogue->artistKey);
            if (artist == owned.browse.artists.cend()) continue;
            const auto album = artist->albums.constFind(track.localCatalogue->albumKey);
            if (album != artist->albums.cend()) append(*album, &track);
        }
        return result;
    }
    const auto artist = owned.browse.artists.constFind(query.artist);
    if (artist == owned.browse.artists.cend()) return result;
    if (query.page == Page::Albums) {
        for (const auto &album : artist->albums) result.albums.push_back(album.display);
        return result;
    }
    if (query.albums.isEmpty()) {
        for (const auto &album : artist->albums) append(album, nullptr);
    } else {
        for (const auto &key : query.albums) {
            const auto album = artist->albums.constFind(key);
            if (album != artist->albums.cend()) append(*album, nullptr);
        }
    }
    return result;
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
                [&](const LocalDirectoryFile &file) {
                    if (file.observed == track.localFile->observed) *value = projectLocalFile(file, track.path);
                }));
        }, [value, done = std::move(done)](auto id, auto completedRevision, auto status, auto error) {
            done(localResult(id, completedRevision, status, std::move(error), std::move(*value)));
        });
}

void LibraryReader::localCatalogue(QObject *context, Async::Revision revision, CatalogueQuery query,
    std::function<void(Async::Result<CatalogueRows>)> done)
{
    Q_ASSERT(m_catalogue);
    auto value = std::make_shared<CatalogueRows>();
    m_impl->catalogue->submitCancellable(context, revision,
        [path = m_catalogue, value, query = std::move(query)](ReadStores &owned, const auto &cancelled) {
            *value = selectedCatalogue(*path, owned, query, cancelled);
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

void LibraryReader::supersede(QObject *context, Async::Revision revision)
{
    m_impl->workers.supersede(context, revision);
    if (m_impl->catalogue) m_impl->catalogue->supersede(context, revision);
}
void LibraryReader::cancel(Async::RequestId request) { m_impl->workers.cancel(request); }
void LibraryReader::stop()
{
    auto remaining = std::make_shared<int>(m_impl->catalogue ? 2 : 1);
    const auto drained = [this, remaining] { if (--*remaining == 0) emit stopped(); };
    m_impl->workers.stop(drained);
    if (m_impl->catalogue) m_impl->catalogue->stop(drained);
}

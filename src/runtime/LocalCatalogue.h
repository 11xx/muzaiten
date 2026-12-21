#pragma once

#include "core/Album.h"
#include "core/Artist.h"
#include "core/Track.h"
#include "core/Playlist.h"
#include "domain/CoreStore.h"

#include <QMap>

class Database;
namespace muzaiten::domain { struct PlaylistOccurrenceInput; }

namespace LocalCatalogue {
using ::BrowseGroupMode;
using ::browseGroupModeKey;
using ::browseGroupModeFromKey;
using ::browseGroupModeLabel;
using ::isArtistBrowseGroupMode;

struct BrowseFile {
    QString path;
    QByteArray file, slot;
    qint64 version;
    int medium, position;
    QString title;
    QByteArray evidence;
};

struct BrowseAlbum {
    Album display;
    QString artistKey;
    QStringList commonAlbumArtists;
    QVector<BrowseFile> sources;

    LocalCatalogueIdentity identity(const BrowseFile &source) const;
    std::string recordingId(const BrowseFile &source) const;
};

struct BrowseArtist {
    Artist display;
    // Maps albumKey -> sorted matching source indices in BrowseIndex::albums[albumKey].sources.
    // An empty index vector selects all sources of that album.
    QMap<QString, QVector<qsizetype>> albums;
};

struct BrowseIndex {
    muzaiten::domain::LocalCatalogueRevision revision;
    std::optional<std::vector<std::string>> roots;
    bool showPlaceholders = true;
    BrowseGroupMode groupMode = BrowseGroupMode::AlbumArtist;
    QMap<QString, BrowseAlbum> albums;
    QMap<QString, BrowseArtist> artists;
};

muzaiten::domain::PlaylistOccurrenceInput playlistInput(const PlaylistItem &item, bool replaceMatch = false, bool queryChanged = true);
QString representablePath(std::string_view native);
std::optional<std::vector<std::string>> configuredLocalRoots(const Database &library, const QString &directory);
std::pair<Track, MetadataBlob::FullMetadata> projectLocalFile(const muzaiten::domain::LocalDirectoryFile &file, const QString &path);
Track projectLocalSummary(const muzaiten::domain::CoreStore::LocalFileSummaryRow &file, const QString &path);
int capturedFileRating(muzaiten::musicdata::ByteView rawArchive, qint64 archiveSize);
BrowseIndex makeBrowseIndex(muzaiten::domain::CoreStore &core, muzaiten::domain::LocalCatalogueRevision revision,
    std::optional<std::vector<std::string>> roots, bool showPlaceholders, const std::function<bool()> &cancelled,
    qsizetype browseBudgetBytes = 128 * 1024 * 1024,
    BrowseGroupMode groupMode = BrowseGroupMode::AlbumArtist);
Track projectBrowseFile(const muzaiten::domain::LocalDirectoryFile &file, const BrowseFile &source,
    const BrowseAlbum &album);
void applyActiveRating(Track &track, const muzaiten::domain::ActiveRating &rating);
void applyActivePreference(Track &track, const muzaiten::domain::ActivePreference &preference);
void applyLocalRating(const muzaiten::domain::CoreStore &core, Track &track, const QString &recording,
    const std::function<bool()> &cancelled);

} // namespace LocalCatalogue

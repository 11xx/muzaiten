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
    QMap<QString, BrowseAlbum> albums;
};

struct BrowseIndex {
    muzaiten::domain::LocalCatalogueRevision revision;
    std::optional<std::vector<std::string>> roots;
    bool showPlaceholders = true;
    QMap<QString, BrowseArtist> artists;
};

muzaiten::domain::PlaylistOccurrenceInput playlistInput(const PlaylistItem &item, bool replaceMatch = false, bool queryChanged = true);
QString representablePath(std::string_view native);
std::optional<std::vector<std::string>> configuredLocalRoots(const Database &library, const QString &directory);
std::pair<Track, MetadataBlob::FullMetadata> projectLocalFile(const muzaiten::domain::LocalDirectoryFile &file, const QString &path);
int capturedFileRating(muzaiten::musicdata::ByteView rawArchive, qint64 archiveSize);
BrowseIndex makeBrowseIndex(muzaiten::domain::CoreStore &core, muzaiten::domain::LocalCatalogueRevision revision,
    std::optional<std::vector<std::string>> roots, bool showPlaceholders, const std::function<bool()> &cancelled,
    qsizetype browseBudgetBytes = 128 * 1024 * 1024);
Track projectBrowseFile(const muzaiten::domain::LocalDirectoryFile &file, const BrowseFile &source,
    const BrowseAlbum &album);
void applyLocalRating(const muzaiten::domain::CoreStore &core, Track &track, const QString &recording,
    const std::function<bool()> &cancelled);

} // namespace LocalCatalogue

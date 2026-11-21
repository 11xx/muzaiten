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
    muzaiten::domain::LocalCatalogueRevision revision;
    std::optional<std::vector<std::string>> roots;
    bool showPlaceholders = true;
    QMap<QString, BrowseArtist> artists;
};

muzaiten::domain::PlaylistOccurrenceInput playlistInput(const PlaylistItem &item, bool replaceMatch = false);
QString representablePath(std::string_view native);
std::optional<std::vector<std::string>> configuredLocalRoots(const Database &library, const QString &directory);
std::pair<Track, MetadataBlob::FullMetadata> projectLocalFile(const muzaiten::domain::LocalDirectoryFile &file, const QString &path);
BrowseIndex makeBrowseIndex(muzaiten::domain::CoreStore &core, muzaiten::domain::LocalCatalogueRevision revision,
    std::optional<std::vector<std::string>> roots, bool showPlaceholders, const std::function<bool()> &cancelled);
Track projectBrowseFile(const muzaiten::domain::LocalDirectoryFile &file, const BrowseFile &source, const Album &album);
void applyLocalRating(const muzaiten::domain::CoreStore &core, Track &track, const QString &recording,
    const std::function<bool()> &cancelled);

} // namespace LocalCatalogue

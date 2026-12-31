#pragma once

#include "core/Album.h"
#include "core/Artist.h"
#include "core/Playlist.h"
#include "core/Track.h"
#include "domain/CoreStore.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

class Database;
namespace muzaiten::domain { struct PlaylistOccurrenceInput; }

namespace LocalCatalogue {
using ::BrowseGroupMode;
using ::browseGroupModeKey;
using ::browseGroupModeFromKey;
using ::browseGroupModeLabel;
using ::isArtistBrowseGroupMode;

struct BrowseFile {
    std::string path;
    std::string file, slot;
    std::int64_t version;
    int medium, position;
    std::string title;
    std::vector<std::uint8_t> evidence;
};

struct BrowseAlbum {
    Album display;
    std::string artistKey;
    std::vector<std::string> commonAlbumArtists;
    std::vector<BrowseFile> sources;

    LocalCatalogueIdentity identity(const BrowseFile &source) const;
    std::string recordingId(const BrowseFile &source) const;
    std::string releaseId(const BrowseFile &source) const;
};

struct BrowseArtist {
    Artist display;
    // Maps albumKey -> sorted matching source indices in BrowseIndex::albums[albumKey].sources.
    // An empty index vector selects all sources of that album.
    std::map<std::string, std::vector<std::size_t>> albums;
    // The file that names the artist: the first by path and then by ID.
    std::string firstPath, firstFile;
};

struct BrowseIndex {
    muzaiten::domain::LocalCatalogueRevision revision;
    std::optional<std::vector<std::string>> roots;
    bool showPlaceholders = true;
    BrowseGroupMode groupMode = BrowseGroupMode::AlbumArtist;
    std::map<std::string, BrowseAlbum> albums;
    std::map<std::string, BrowseArtist> artists;
};

muzaiten::domain::PlaylistOccurrenceInput playlistInput(const PlaylistItem &item, bool replaceMatch = false, bool queryChanged = true);
std::string representablePath(std::string_view native);
std::optional<std::vector<std::string>> configuredLocalRoots(const Database &library, const std::string &directory);
std::pair<Track, MetadataBlob::FullMetadata> projectLocalFile(const muzaiten::domain::LocalDirectoryFile &file, const std::string &path);
Track projectLocalSummary(const muzaiten::domain::CoreStore::LocalFileSummaryRow &file, const std::string &path);
int capturedFileRating(muzaiten::musicdata::ByteView rawArchive, std::int64_t archiveSize);
BrowseIndex makeBrowseIndex(muzaiten::domain::CoreStore &core, muzaiten::domain::LocalCatalogueRevision revision,
    std::optional<std::vector<std::string>> roots, bool showPlaceholders, const std::function<bool()> &cancelled,
    std::ptrdiff_t browseBudgetBytes = 128 * 1024 * 1024,
    BrowseGroupMode groupMode = BrowseGroupMode::AlbumArtist,
    // Limits the index to these files. Albums hold no other file.
    const std::vector<std::string> *files = nullptr);
Track projectBrowseFile(const muzaiten::domain::LocalDirectoryFile &file, const BrowseFile &source,
    const BrowseAlbum &album);
void applyActiveRating(Track &track, const muzaiten::domain::ActiveRating &rating);
void applyActivePreference(Track &track, const muzaiten::domain::ActivePreference &preference);
void applyLocalRating(const muzaiten::domain::CoreStore &core, Track &track, const std::string &recording,
    const std::function<bool()> &cancelled);

} // namespace LocalCatalogue

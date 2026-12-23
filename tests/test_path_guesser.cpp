#include "NativeTest.h"
#include "scanner/PathMetadataGuesser.h"

#include <string>

class PathGuesserTest final {
public:
    NT_SUITE(PathGuesserTest)
        NT_CASE(artistAlbumTrackFromHierarchy)
        NT_CASE(singleFolderIsArtist)
        NT_CASE(flatFileSplitsArtistTitle)
        NT_CASE(stripsTrackNumberVariants)
        NT_CASE(doesNotStripThreeDigitTitle)
        NT_CASE(cleansSeparatorsAndUnderscores)
        NT_CASE(initialArtistAlbumHierarchyUsesLastDirs)
        NT_CASE(albumFolderCanCarryArtistPrefix)
        NT_CASE(utilityDirectoriesStayOutOfBrowseGuesses)
        NT_CASE(emptyWhenNoStructure)
    NT_END_SUITE()

    void artistAlbumTrackFromHierarchy()
    {
        const GuessedMetadata g = PathMetadataGuesser::guess(
            "/music/Miles Davis/Kind of Blue/01 - So What.flac", "/music");
        NT_COMPARE(g.artist, std::string("Miles Davis"));
        NT_COMPARE(g.albumArtist, std::string("Miles Davis"));
        NT_COMPARE(g.album, std::string("Kind of Blue"));
        NT_COMPARE(g.title, std::string("So What"));
        NT_COMPARE(g.trackNumber, 1);
    }

    void singleFolderIsArtist()
    {
        const GuessedMetadata g = PathMetadataGuesser::guess(
            "/music/Aphex Twin/07. Xtal.flac", "/music");
        NT_COMPARE(g.artist, std::string("Aphex Twin"));
        NT_VERIFY(g.album.empty());
        NT_COMPARE(g.title, std::string("Xtal"));
        NT_COMPARE(g.trackNumber, 7);
    }

    void flatFileSplitsArtistTitle()
    {
        const GuessedMetadata g = PathMetadataGuesser::guess(
            "/music/Boards of Canada - Roygbiv.mp3", "/music");
        NT_COMPARE(g.artist, std::string("Boards of Canada"));
        NT_COMPARE(g.title, std::string("Roygbiv"));
    }

    void stripsTrackNumberVariants()
    {
        NT_COMPARE(PathMetadataGuesser::guess("/m/A/B/3. Song.flac", "/m").trackNumber, 3);
        NT_COMPARE(PathMetadataGuesser::guess("/m/A/B/04) Song.flac", "/m").trackNumber, 4);
        NT_COMPARE(PathMetadataGuesser::guess("/m/A/B/12 Song.flac", "/m").trackNumber, 12);
        const GuessedMetadata g = PathMetadataGuesser::guess("/m/A/B/05 - Song.flac", "/m");
        NT_COMPARE(g.trackNumber, 5);
        NT_COMPARE(g.title, std::string("Song"));
    }

    void doesNotStripThreeDigitTitle()
    {
        // "100 Years" is a title, not "track 100": a 3-digit run with only a space is
        // left intact.
        const GuessedMetadata g = PathMetadataGuesser::guess(
            "/m/Artist/Album/100 Years.flac", "/m");
        NT_COMPARE(g.trackNumber, 0);
        NT_COMPARE(g.title, std::string("100 Years"));
    }

    void cleansSeparatorsAndUnderscores()
    {
        const GuessedMetadata g = PathMetadataGuesser::guess(
            "/m/@The_Artist/[2020] The_Album [24bit 96kHz FLAC]/02_-_The_Track.flac", "/m");
        NT_COMPARE(g.artist, std::string("The Artist"));
        NT_COMPARE(g.album, std::string("The Album"));
        NT_COMPARE(g.title, std::string("The Track"));
        NT_COMPARE(g.trackNumber, 2);
    }

    void initialArtistAlbumHierarchyUsesLastDirs()
    {
        const GuessedMetadata g = PathMetadataGuesser::guess(
            "/music/D/Disturbed/[2010] Asylum (deluxe edition) [16bit 44.1kHz FLAC]/12. Innocence.flac",
            "/music");
        NT_COMPARE(g.artist, std::string("Disturbed"));
        NT_COMPARE(g.album, std::string("Asylum (deluxe edition)"));
        NT_COMPARE(g.title, std::string("Innocence"));
        NT_COMPARE(g.trackNumber, 12);
    }

    void albumFolderCanCarryArtistPrefix()
    {
        const GuessedMetadata g = PathMetadataGuesser::guess(
            "/music/dumps/FLAC Library/@Radiohead/Radiohead - Amnesiac (2001) [FLAC 24-192]/03. Pulk.flac",
            "/music");
        NT_COMPARE(g.artist, std::string("Radiohead"));
        NT_COMPARE(g.album, std::string("Amnesiac (2001)"));
        NT_COMPARE(g.title, std::string("Pulk"));
        NT_COMPARE(g.trackNumber, 3);
    }

    void utilityDirectoriesStayOutOfBrowseGuesses()
    {
        const GuessedMetadata g = PathMetadataGuesser::guess(
            "/music/Artist/Album/Covers/cover.flac", "/music");
        NT_VERIFY(g.artist.empty());
        NT_VERIFY(g.album.empty());
        NT_COMPARE(g.title, std::string("cover"));
    }

    void emptyWhenNoStructure()
    {
        // A bare file at the library root with no separators yields just a title.
        const GuessedMetadata g = PathMetadataGuesser::guess(
            "/music/loose.flac", "/music");
        NT_VERIFY(g.artist.empty());
        NT_VERIFY(g.album.empty());
        NT_COMPARE(g.title, std::string("loose"));
    }
};

NT_MAIN(PathGuesserTest)

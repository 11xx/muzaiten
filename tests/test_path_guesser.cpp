#include "scanner/PathMetadataGuesser.h"

#include <QTest>

class PathGuesserTest final : public QObject {
    Q_OBJECT

private slots:
    void artistAlbumTrackFromHierarchy();
    void singleFolderIsArtist();
    void flatFileSplitsArtistTitle();
    void stripsTrackNumberVariants();
    void doesNotStripThreeDigitTitle();
    void cleansSeparatorsAndUnderscores();
    void initialArtistAlbumHierarchyUsesLastDirs();
    void albumFolderCanCarryArtistPrefix();
    void utilityDirectoriesStayOutOfBrowseGuesses();
    void emptyWhenNoStructure();
};

void PathGuesserTest::artistAlbumTrackFromHierarchy()
{
    const GuessedMetadata g = PathMetadataGuesser::guess(
        "/music/Miles Davis/Kind of Blue/01 - So What.flac", "/music");
    QCOMPARE(g.artist, std::string("Miles Davis"));
    QCOMPARE(g.albumArtist, std::string("Miles Davis"));
    QCOMPARE(g.album, std::string("Kind of Blue"));
    QCOMPARE(g.title, std::string("So What"));
    QCOMPARE(g.trackNumber, 1);
}

void PathGuesserTest::singleFolderIsArtist()
{
    const GuessedMetadata g = PathMetadataGuesser::guess(
        "/music/Aphex Twin/07. Xtal.flac", "/music");
    QCOMPARE(g.artist, std::string("Aphex Twin"));
    QVERIFY(g.album.empty());
    QCOMPARE(g.title, std::string("Xtal"));
    QCOMPARE(g.trackNumber, 7);
}

void PathGuesserTest::flatFileSplitsArtistTitle()
{
    const GuessedMetadata g = PathMetadataGuesser::guess(
        "/music/Boards of Canada - Roygbiv.mp3", "/music");
    QCOMPARE(g.artist, std::string("Boards of Canada"));
    QCOMPARE(g.title, std::string("Roygbiv"));
}

void PathGuesserTest::stripsTrackNumberVariants()
{
    QCOMPARE(PathMetadataGuesser::guess("/m/A/B/3. Song.flac", "/m").trackNumber, 3);
    QCOMPARE(PathMetadataGuesser::guess("/m/A/B/04) Song.flac", "/m").trackNumber, 4);
    QCOMPARE(PathMetadataGuesser::guess("/m/A/B/12 Song.flac", "/m").trackNumber, 12);
    const GuessedMetadata g = PathMetadataGuesser::guess("/m/A/B/05 - Song.flac", "/m");
    QCOMPARE(g.trackNumber, 5);
    QCOMPARE(g.title, std::string("Song"));
}

void PathGuesserTest::doesNotStripThreeDigitTitle()
{
    // "100 Years" is a title, not "track 100" — a 3-digit run with only a space is
    // left intact.
    const GuessedMetadata g = PathMetadataGuesser::guess(
        "/m/Artist/Album/100 Years.flac", "/m");
    QCOMPARE(g.trackNumber, 0);
    QCOMPARE(g.title, std::string("100 Years"));
}

void PathGuesserTest::cleansSeparatorsAndUnderscores()
{
    const GuessedMetadata g = PathMetadataGuesser::guess(
        "/m/@The_Artist/[2020] The_Album [24bit 96kHz FLAC]/02_-_The_Track.flac", "/m");
    QCOMPARE(g.artist, std::string("The Artist"));
    QCOMPARE(g.album, std::string("The Album"));
    QCOMPARE(g.title, std::string("The Track"));
    QCOMPARE(g.trackNumber, 2);
}

void PathGuesserTest::initialArtistAlbumHierarchyUsesLastDirs()
{
    const GuessedMetadata g = PathMetadataGuesser::guess(
        "/music/D/Disturbed/[2010] Asylum (deluxe edition) [16bit 44.1kHz FLAC]/12. Innocence.flac",
        "/music");
    QCOMPARE(g.artist, std::string("Disturbed"));
    QCOMPARE(g.album, std::string("Asylum (deluxe edition)"));
    QCOMPARE(g.title, std::string("Innocence"));
    QCOMPARE(g.trackNumber, 12);
}

void PathGuesserTest::albumFolderCanCarryArtistPrefix()
{
    const GuessedMetadata g = PathMetadataGuesser::guess(
        "/music/dumps/FLAC Library/@Radiohead/Radiohead - Amnesiac (2001) [FLAC 24-192]/03. Pulk.flac",
        "/music");
    QCOMPARE(g.artist, std::string("Radiohead"));
    QCOMPARE(g.album, std::string("Amnesiac (2001)"));
    QCOMPARE(g.title, std::string("Pulk"));
    QCOMPARE(g.trackNumber, 3);
}

void PathGuesserTest::utilityDirectoriesStayOutOfBrowseGuesses()
{
    const GuessedMetadata g = PathMetadataGuesser::guess(
        "/music/Artist/Album/Covers/cover.flac", "/music");
    QVERIFY(g.artist.empty());
    QVERIFY(g.album.empty());
    QCOMPARE(g.title, std::string("cover"));
}

void PathGuesserTest::emptyWhenNoStructure()
{
    // A bare file at the library root with no separators yields just a title.
    const GuessedMetadata g = PathMetadataGuesser::guess(
        "/music/loose.flac", "/music");
    QVERIFY(g.artist.empty());
    QVERIFY(g.album.empty());
    QCOMPARE(g.title, std::string("loose"));
}

QTEST_MAIN(PathGuesserTest)
#include "test_path_guesser.moc"

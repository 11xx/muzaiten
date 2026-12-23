#include "mpd/MpdConfig.h"

#include <QTest>

class MpdConfigTest final : public QObject {
    Q_OBJECT

private slots:
    void parsesCommonPaths();
    void ignoresCommentsOutsideQuotes();
    void exposesDefaultCandidates();
};

void MpdConfigTest::parsesCommonPaths()
{
    const std::string text = R"(
music_directory        "/srv/music"
playlist_directory      "/home/example/.local/share/mpd/playlists"
db_file                "/home/example/.local/share/mpd/database"
sticker_file           "/home/example/.local/share/mpd/sticker.sql"
metadata_to_use        "artist,album,title,musicbrainz_trackid"

audio_output {
    type "alsa"
    name "FiiO K5 Pro"
}
)";

    const MpdConfig config = MpdConfigParser::parseText(text, "/tmp/mpd.conf");
    QCOMPARE(QString::fromStdString(config.path), QStringLiteral("/tmp/mpd.conf"));
    QCOMPARE(QString::fromStdString(config.musicDirectory), QStringLiteral("/srv/music"));
    QCOMPARE(QString::fromStdString(config.playlistDirectory), QStringLiteral("/home/example/.local/share/mpd/playlists"));
    QCOMPARE(QString::fromStdString(config.dbFile), QStringLiteral("/home/example/.local/share/mpd/database"));
    QCOMPARE(QString::fromStdString(config.stickerFile), QStringLiteral("/home/example/.local/share/mpd/sticker.sql"));
    QCOMPARE(QString::fromStdString(config.metadataToUse), QStringLiteral("artist,album,title,musicbrainz_trackid"));
}

void MpdConfigTest::ignoresCommentsOutsideQuotes()
{
    const std::string text = R"(
music_directory "/music/#kept" # trailing comment
# playlist_directory "/ignored"
playlist_directory '/playlists'
)";

    const MpdConfig config = MpdConfigParser::parseText(text);
    QCOMPARE(QString::fromStdString(config.musicDirectory), QStringLiteral("/music/#kept"));
    QCOMPARE(QString::fromStdString(config.playlistDirectory), QStringLiteral("/playlists"));
}

void MpdConfigTest::exposesDefaultCandidates()
{
    const std::vector<std::string> candidates = MpdConfigParser::defaultConfigCandidates();
    QVERIFY(std::find(candidates.begin(), candidates.end(), "/etc/mpd.conf") != candidates.end());
    QVERIFY(!candidates.empty());
}

QTEST_MAIN(MpdConfigTest)
#include "test_mpd_config.moc"

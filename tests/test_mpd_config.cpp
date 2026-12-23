#include "NativeTest.h"
#include "mpd/MpdConfig.h"

#include <algorithm>
#include <string>
#include <vector>

class MpdConfigTest final {
public:
    NT_SUITE(MpdConfigTest)
        NT_CASE(parsesCommonPaths)
        NT_CASE(ignoresCommentsOutsideQuotes)
        NT_CASE(exposesDefaultCandidates)
    NT_END_SUITE()

    void parsesCommonPaths()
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
        NT_COMPARE(config.path, std::string("/tmp/mpd.conf"));
        NT_COMPARE(config.musicDirectory, std::string("/srv/music"));
        NT_COMPARE(config.playlistDirectory, std::string("/home/example/.local/share/mpd/playlists"));
        NT_COMPARE(config.dbFile, std::string("/home/example/.local/share/mpd/database"));
        NT_COMPARE(config.stickerFile, std::string("/home/example/.local/share/mpd/sticker.sql"));
        NT_COMPARE(config.metadataToUse, std::string("artist,album,title,musicbrainz_trackid"));
    }

    void ignoresCommentsOutsideQuotes()
    {
        const std::string text = R"(
music_directory "/music/#kept" # trailing comment
# playlist_directory "/ignored"
playlist_directory '/playlists'
)";

        const MpdConfig config = MpdConfigParser::parseText(text);
        NT_COMPARE(config.musicDirectory, std::string("/music/#kept"));
        NT_COMPARE(config.playlistDirectory, std::string("/playlists"));
    }

    void exposesDefaultCandidates()
    {
        const std::vector<std::string> candidates = MpdConfigParser::defaultConfigCandidates();
        NT_VERIFY(std::find(candidates.begin(), candidates.end(), "/etc/mpd.conf") != candidates.end());
        NT_VERIFY(!candidates.empty());
    }
};

NT_MAIN(MpdConfigTest)

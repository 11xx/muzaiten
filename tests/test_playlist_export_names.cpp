#include "NativeTest.h"
#include "NativeTestSupport.h"
#include "playlist/PlaylistExport.h"
#include "playlist/PlaylistImport.h"

#include <filesystem>
#include <string>

class PlaylistExportNamesTest final {
public:
    NT_SUITE(PlaylistExportNamesTest)
        NT_CASE(songWithoutArtistKeepsItsTitle)
    NT_END_SUITE()

    void songWithoutArtistKeepsItsTitle()
    {
        const nt::TempDir temp{"playlist-export-"};
        NT_VERIFY(temp.isValid());
        PlaylistItem untagged;
        untagged.trackPath = "/music/invented/untagged.flac";
        untagged.titleSnapshot = "Invented Title";
        PlaylistItem tagged = untagged;
        tagged.artistSnapshot = "Nobody Real";

        const auto file = std::filesystem::path(temp.pathString()) / "list.m3u8";
        NT_COMPARE(PlaylistExport::write(file.string(), {untagged, tagged}, PlaylistExport::Format::M3u8),
                   std::string{});
        const auto text = nt::readFile(file);
        NT_VERIFY(text.has_value());
        const auto entries = PlaylistImport::parse(*text);
        NT_COMPARE(entries.size(), std::size_t{2});
        NT_COMPARE(entries.at(0).title, std::string("Invented Title"));
        NT_COMPARE(entries.at(0).artist, std::string{});
        NT_COMPARE(entries.at(1).title, std::string("Invented Title"));
        NT_COMPARE(entries.at(1).artist, std::string("Nobody Real"));
    }
};

NT_MAIN(PlaylistExportNamesTest)

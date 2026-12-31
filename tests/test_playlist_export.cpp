#include "NativeTest.h"
#include "NativeTestSupport.h"
#include "playlist/PlaylistExport.h"

#include <filesystem>
#include <iterator>
#include <string>
#include <vector>

namespace {

std::vector<PlaylistItem> oneSong()
{
    PlaylistItem item;
    item.trackPath = "/music/invented/first.flac";
    item.titleSnapshot = "First Invented Song";
    item.artistSnapshot = "Nobody Real";
    item.durationMs = 61'000;
    return {item};
}

std::string contents(const std::filesystem::path &path)
{
    auto read = nt::readFile(path);
    return read.has_value() ? std::move(*read) : std::string{};
}

} // namespace

class PlaylistExportTest final {
public:
    NT_SUITE(PlaylistExportTest)
        NT_CASE(existingFileIsKept)
        NT_CASE(newFileIsWritten)
    NT_END_SUITE()

    void existingFileIsKept()
    {
        const nt::TempDir temp{"playlist-export-"};
        NT_VERIFY(temp.isValid());
        const auto song = std::filesystem::path(temp.pathString()) / "song.flac";
        const std::string audio = "fLaC invented audio";
        NT_VERIFY(nt::writeFile(song, audio));

        for (const auto format : {PlaylistExport::Format::M3u8, PlaylistExport::Format::Csv}) {
            NT_VERIFY(!PlaylistExport::write(song.string(), oneSong(), format).empty());
            NT_COMPARE(contents(song), audio);
        }
        const std::filesystem::directory_iterator left(song.parent_path());
        NT_COMPARE(std::distance(begin(left), end(left)), std::ptrdiff_t{1});
    }

    void newFileIsWritten()
    {
        const nt::TempDir temp{"playlist-export-"};
        NT_VERIFY(temp.isValid());
        const auto file = std::filesystem::path(temp.pathString()) / "list.m3u8";
        NT_COMPARE(PlaylistExport::write(file.string(), oneSong(), PlaylistExport::Format::M3u8), std::string{});
        NT_COMPARE(contents(file), std::string(
            "#EXTM3U\n#EXTINF:61,Nobody Real - First Invented Song\n/music/invented/first.flac\n"));
        NT_VERIFY(!PlaylistExport::write((file.parent_path() / "missing" / "list.m3u8").string(),
            oneSong(), PlaylistExport::Format::M3u8).empty());
    }
};

NT_MAIN(PlaylistExportTest)

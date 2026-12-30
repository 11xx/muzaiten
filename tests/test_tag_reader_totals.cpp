#include "NativeTest.h"
#include "NativeTestSupport.h"
#include "scanner/TagReader.h"

#include <string>
#include <string_view>

namespace {

using namespace std::string_literals;

std::string id3Frame(std::string_view id, std::string_view text)
{
    std::string out(id);
    out += "\0\0\0"s;
    out.push_back(static_cast<char>(text.size() + 1));
    return out + "\0\0\0"s + std::string(text);
}

std::string mp3(std::string_view frames)
{
    std::string out = "ID3\x03\0\0\0\0\0"s;
    out.push_back(static_cast<char>(frames.size()));
    out += frames;
    // Silent MPEG-1 Layer III frames at 128 kbit/s and 44.1 kHz.
    for (int i = 0; i < 8; ++i) out += "\xff\xfb\x90\x64"s + std::string(413, '\0');
    return out;
}

} // namespace

class TagReaderTotalsTest final {
public:
    NT_SUITE(TagReaderTotalsTest)
        NT_CASE(readsTotalsFromTheNumberFields)
        NT_CASE(aFieldOfItsOwnWins)
    NT_END_SUITE()

    void readsTotalsFromTheNumberFields()
    {
        nt::TempDir dir;
        NT_VERIFY(dir.writeFile("song.mp3", mp3(id3Frame("TRCK", "3/12") + id3Frame("TPOS", "1/2"))));
        const Track track = TagReader().read((dir.path() / "song.mp3").string());
        NT_COMPARE(track.trackNumber, 3);
        NT_COMPARE(track.trackTotal, 12);
        NT_COMPARE(track.discNumber, 1);
        NT_COMPARE(track.discTotal, 2);
    }

    void aFieldOfItsOwnWins()
    {
        nt::TempDir dir;
        NT_VERIFY(dir.writeFile("song.mp3", mp3(id3Frame("TRCK", "3/12") + id3Frame("TXXX", "TRACKTOTAL\0"s "14"))));
        const Track track = TagReader().read((dir.path() / "song.mp3").string());
        NT_COMPARE(track.trackTotal, 14);
        NT_COMPARE(track.discTotal, 0);
    }
};

NT_MAIN(TagReaderTotalsTest)

#include "NativeTest.h"
#include "NativeTestSupport.h"
#include "scanner/TagRatingWriter.h"

#include <cstdint>
#include <string>
#include <string_view>

namespace {

using namespace std::string_literals;

std::string little(std::uint64_t value, int bytes)
{
    std::string out;
    for (int i = 0; i < bytes; ++i) out.push_back(static_cast<char>((value >> (8 * i)) & 0xffu));
    return out;
}

std::string object(std::string_view guid, std::string_view data)
{
    return std::string(guid) + little(24 + data.size(), 8) + std::string(data);
}

// The smallest header TagLib reads as Windows Media Audio, then audio bytes.
std::string wma()
{
    const std::string headerId = "\x30\x26\xb2\x75\x8e\x66\xcf\x11\xa6\xd9\x00\xaa\x00\x62\xce\x6c"s;
    const std::string fileId = "\xa1\xdc\xab\x8c\x47\xa9\xcf\x11\x8e\xe4\x00\xc0\x0c\x20\x53\x65"s;
    const std::string streamId = "\x91\x07\xdc\xb7\xb7\xa9\xcf\x11\x8e\xe6\x00\xc0\x0c\x20\x53\x65"s;
    const std::string audioId = "\x40\x9e\x69\xf8\x4d\x5b\xcf\x11\xa8\xfd\x00\x80\x5f\x5c\x44\x2b"s;
    const std::string format = little(0x161, 2) + little(2, 2) + little(44100, 4) + little(16000, 4)
        + little(1486, 2) + little(16, 2) + little(0, 2);
    const std::string objects = object(fileId, std::string(80, '\0'))
        + object(streamId, audioId + std::string(16, '\0') + std::string(8, '\0')
            + little(format.size(), 4) + little(0, 4) + little(1, 2) + little(0, 4) + format);
    return object(headerId, little(2, 4) + "\x01\x02"s + objects) + std::string(4000, '\x5a');
}

} // namespace

class TagRatingRefusalTest final {
public:
    NT_SUITE(TagRatingRefusalTest)
        NT_CASE(unsupportedTypeIsLeftAlone)
    NT_END_SUITE()

    void unsupportedTypeIsLeftAlone()
    {
        nt::TempDir dir;
        const std::string original = wma();
        NT_VERIFY(dir.writeFile("song.wma", original));

        const auto written = TagRatingWriter().writeRating(dir.filePathString("song.wma"), 80);

        NT_VERIFY(dir.readFile("song.wma") == original);
        NT_VERIFY(!written.ok);
        NT_COMPARE(written.error, std::string("This file type cannot hold a rating"));
    }
};

NT_MAIN(TagRatingRefusalTest)

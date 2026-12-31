#include "NativeTest.h"
#include "NativeTestSupport.h"
#include "scanner/TagRatingWriter.h"

#include <array>
#include <cerrno>
#include <string>
#include <string_view>
#include <vector>

#include <sys/stat.h>
#include <sys/xattr.h>
#include <unistd.h>

namespace {

using namespace std::string_literals;

std::string attribute(const std::string &path, const char *name)
{
    std::array<char, 256> value{};
    const auto size = ::getxattr(path.c_str(), name, value.data(), value.size());
    return size < 0 ? std::string("<missing>") : std::string(value.data(), static_cast<std::size_t>(size));
}

// Silent MPEG-1 Layer III frames at 128 kbit/s and 44.1 kHz.
std::string mp3()
{
    std::string out;
    for (int i = 0; i < 8; ++i) out += "\xff\xfb\x90\x64"s + std::string(413, '\0');
    return out;
}

} // namespace

class TagRatingAttributesTest final {
public:
    NT_SUITE(TagRatingAttributesTest)
        NT_CASE(extendedAttributesSurvive)
        NT_CASE(groupAndPermissionsSurvive)
    NT_END_SUITE()

    void extendedAttributesSurvive()
    {
        NT_VERIFY(dir.writeFile("noted.mp3", mp3()));
        const std::string song = dir.filePathString("noted.mp3");
        if (::setxattr(song.c_str(), "user.xdg.comment", "from the attic", 14, 0) != 0 && errno == ENOTSUP)
            NT_SKIP("The test filesystem has no extended attributes");

        const auto written = TagRatingWriter().writeRating(song, 80);
        NT_COMPARE(written.error, std::string());

        NT_COMPARE(attribute(song, "user.xdg.comment"), std::string("from the attic"));
    }

    void groupAndPermissionsSurvive()
    {
        NT_VERIFY(dir.writeFile("shared.mp3", mp3()));
        const std::string song = dir.filePathString("shared.mp3");
        // Any group of this process other than the one new files receive.
        std::vector<gid_t> groups(256);
        const int count = ::getgroups(static_cast<int>(groups.size()), groups.data());
        gid_t other = ::getegid();
        for (int i = 0; i < count; ++i)
            if (groups[static_cast<std::size_t>(i)] != ::getegid()) other = groups[static_cast<std::size_t>(i)];
        if (other == ::getegid() && ::geteuid() == 0) other = ::getegid() + 1;
        if (other == ::getegid() || ::chown(song.c_str(), static_cast<uid_t>(-1), other) != 0)
            NT_SKIP("This account has only one group");
        NT_COMPARE(::chmod(song.c_str(), 0664), 0);

        const auto written = TagRatingWriter().writeRating(song, 80);
        NT_COMPARE(written.error, std::string());

        struct stat info {};
        NT_COMPARE(::stat(song.c_str(), &info), 0);
        NT_COMPARE(info.st_gid, other);
        NT_COMPARE(info.st_mode & 0777u, 0664u);
    }

private:
    nt::TempDir dir;
};

NT_MAIN(TagRatingAttributesTest)

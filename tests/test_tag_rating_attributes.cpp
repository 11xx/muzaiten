#include "NativeTest.h"
#include "NativeTestSupport.h"
#include "scanner/TagRatingWriter.h"

#include <array>
#include <cerrno>
#include <cstdint>
#include <filesystem>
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
        NT_CASE(folderAccessListStaysOffTheSong)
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

    void folderAccessListStaysOffTheSong()
    {
        NT_VERIFY(std::filesystem::create_directory(dir.path() / "open"));
        NT_VERIFY(dir.writeFile("open/plain.mp3", mp3()));
        const std::string song = dir.filePathString("open/plain.mp3");
        NT_COMPARE(::chmod(song.c_str(), 0640), 0);
        // A default access list that names an account for new files. It has to
        // exist in the session, so it is the one that runs the test.
        struct Entry { std::uint16_t tag, permissions; std::uint32_t id; };
        constexpr std::uint32_t nobody = 0xffffffffu;
        const std::array<Entry, 5> entries{{{0x01, 6, nobody}, {0x02, 4, ::getuid()}, {0x04, 4, nobody},
                                            {0x10, 4, nobody}, {0x20, 0, nobody}}};
        const std::uint32_t version = 2;
        std::string list(reinterpret_cast<const char *>(&version), sizeof(version));
        list.append(reinterpret_cast<const char *>(entries.data()), sizeof(entries));
        const std::string folder = dir.filePathString("open");
        if (::setxattr(folder.c_str(), "system.posix_acl_default", list.data(), list.size(), 0) != 0)
            NT_SKIP("The test filesystem has no access lists");

        const auto written = TagRatingWriter().writeRating(song, 80);
        NT_COMPARE(written.error, std::string());

        NT_COMPARE(attribute(song, "system.posix_acl_access"), std::string("<missing>"));
        struct stat info {};
        NT_COMPARE(::stat(song.c_str(), &info), 0);
        NT_COMPARE(info.st_mode & 07777u, 0640u);
    }

private:
    nt::TempDir dir;
};

NT_MAIN(TagRatingAttributesTest)

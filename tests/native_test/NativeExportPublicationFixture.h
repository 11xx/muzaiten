#pragma once

#include "NativeTestSupport.h"
#include "fs/FilePublish.h"

#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <filesystem>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

// Helpers for publication tests. They report failures through their results
// and leave the assertions to the calling test.
namespace nt::ExportPublicationFixture {

inline constexpr std::string_view foreignContent = "FOREIGN OWNER CONTENT\n";
inline constexpr std::string_view exportContent = "{\"exported\": true}\n";

inline FilePublish::Outcome publishBytes(
    const std::filesystem::path &path,
    std::string_view bytes,
    bool replaceExisting)
{
    return FilePublish::publish(
        path.string(),
        std::span<const std::uint8_t>(
            reinterpret_cast<const std::uint8_t *>(bytes.data()),
            bytes.size()),
        replaceExisting);
}

inline bool writeFile(const std::filesystem::path &path, std::string_view bytes)
{
    return nt::writeFile(path, bytes);
}

inline bool writeFile(const std::filesystem::path &path, std::span<const std::uint8_t> bytes)
{
    return nt::writeFile(path, bytes);
}

inline std::string contents(const std::filesystem::path &path)
{
    auto res = nt::readFile(path);
    return res.has_value() ? std::move(*res) : std::string{};
}

inline std::vector<std::string> entries(const std::filesystem::path &directory)
{
    std::vector<std::string> names;
    std::error_code ec;
    for (const auto &entry : std::filesystem::directory_iterator(directory, ec)) {
        names.push_back(entry.path().filename().string());
    }
    std::sort(names.begin(), names.end());
    return names;
}

inline bool makeSymlink(const std::filesystem::path &target, const std::filesystem::path &path)
{
    return ::symlink(target.c_str(), path.c_str()) == 0;
}

inline mode_t permissionBits(const std::filesystem::path &path)
{
    struct stat st{};
    if (::stat(path.c_str(), &st) != 0) {
        return 0;
    }
    return st.st_mode & 0777;
}

// Permission bits of a newly created regular file under the process umask
// (0666 & ~umask), matching the mode FilePublish assigns to new files.
// The scratch directory must not be the directory under test.
inline mode_t referencePermissionBits(const std::filesystem::path &scratchDirectory)
{
    std::error_code ec;
    std::filesystem::create_directories(scratchDirectory, ec);
    const auto path = scratchDirectory / "reference.bin";
    (void)::unlink(path.c_str());
    const int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0666);
    if (fd >= 0) {
        (void)::write(fd, exportContent.data(), exportContent.size());
        (void)::close(fd);
    }
    return permissionBits(path);
}

inline int linkWithoutHardLinks(const char *, const char *)
{
    errno = EPERM;
    return -1;
}

inline int linkFailingUnexpectedly(const char *, const char *)
{
    errno = EIO;
    return -1;
}

// Clears the publication seams when a test ends, so later tests start clean.
class SeamReset final {
public:
    SeamReset() = default;
    SeamReset(const SeamReset &) = delete;
    SeamReset &operator=(const SeamReset &) = delete;
    ~SeamReset()
    {
        FilePublish::setBeforePublishHookForTesting(nullptr);
        FilePublish::setLinkFunctionForTesting(nullptr);
        FilePublish::setFallbackSyncForTesting(nullptr);
    }
};

} // namespace nt::ExportPublicationFixture

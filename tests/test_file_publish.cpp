#include "NativeTest.h"
#include "NativeTestSupport.h"
#include "fs/FilePublish.h"
#include "native/Fs.h"

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace {

constexpr std::string_view kForeignContent = "FOREIGN OWNER CONTENT\n";
constexpr std::string_view kExportContent = "{\"exported\": true}\n";

FilePublish::Outcome publishBytes(const std::filesystem::path &path, std::string_view bytes, bool replaceExisting)
{
    return FilePublish::publish(
        path.string(),
        std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t *>(bytes.data()), bytes.size()),
        replaceExisting);
}

void writeFile(const std::filesystem::path &path, std::string_view bytes)
{
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (out.is_open() && !bytes.empty()) {
        out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    }
}

std::string contents(const std::filesystem::path &path)
{
    auto res = muzaiten::native::readFileText(path);
    return res.has_value() ? std::move(*res) : std::string{};
}

std::vector<std::string> entries(const std::filesystem::path &directory)
{
    std::vector<std::string> names;
    std::error_code ec;
    for (const auto &entry : std::filesystem::directory_iterator(directory, ec)) {
        names.push_back(entry.path().filename().string());
    }
    std::sort(names.begin(), names.end());
    return names;
}

bool makeSymlink(const std::filesystem::path &target, const std::filesystem::path &path)
{
    return ::symlink(target.c_str(), path.c_str()) == 0;
}

mode_t permissionBits(const std::filesystem::path &path)
{
    struct stat st {};
    if (::stat(path.c_str(), &st) != 0) {
        return 0;
    }
    return st.st_mode & 0777;
}

// Permission bits of a newly created regular file under the process umask
// (0666 & ~umask), matching the mode FilePublish assigns to new files.
mode_t referencePermissionBits(const std::filesystem::path &scratchDirectory)
{
    std::error_code ec;
    std::filesystem::create_directories(scratchDirectory, ec);
    const auto path = scratchDirectory / "reference.bin";
    const int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0666);
    if (fd >= 0) {
        (void)::write(fd, kExportContent.data(), kExportContent.size());
        (void)::close(fd);
    }
    return permissionBits(path);
}

int linkWithoutHardLinks(const char *, const char *)
{
    errno = EPERM;
    return -1;
}

int linkNotImplemented(const char *, const char *)
{
    errno = ENOSYS;
    return -1;
}

int linkFailingUnexpectedly(const char *, const char *)
{
    errno = EIO;
    return -1;
}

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

} // namespace

class FilePublishTest final {
public:
    NT_SUITE(FilePublishTest)
        NT_CASE(publishesCompleteFile)
        NT_CASE(refusesExistingFile)
        NT_CASE(refusesDestinationAppearingBeforePublication)
        NT_CASE(refusesSymlinkAppearingBeforePublication)
        NT_CASE(replacesExplicitlyAfterDestinationAppeared)
        NT_CASE(replacementKeepsExistingPermissions)
        NT_CASE(publishesLongestFileName)
        NT_CASE(fallbackPublishesWithoutHardLinks)
        NT_CASE(fallbackPublishesWhereLinkIsNotImplemented)
        NT_CASE(fallbackRefusesDestinationAppearingBeforePublication)
        NT_CASE(fallbackFailureKeepsForeignReplacement)
        NT_CASE(fallbackFailureLeavesOwnEntry)
        NT_CASE(unexpectedLinkFailureRemovesTemporary)
    NT_END_SUITE()

    void init()
    {
        NT_VERIFY(m_temp.isValid());
    }

    void publishesCompleteFile()
    {
        const auto directory = freshDirectory("publish");
        const auto path = directory / "export.json";
        NT_COMPARE(publishBytes(path, kExportContent, false), FilePublish::Outcome::Published);
        NT_COMPARE(contents(path), kExportContent);
        NT_COMPARE(permissionBits(path), referencePermissionBits(freshDirectory("reference")));
        NT_COMPARE(entries(directory), (std::vector<std::string>{"export.json"}));
    }

    void refusesExistingFile()
    {
        const auto directory = freshDirectory("existing");
        const auto path = directory / "export.json";
        writeFile(path, kForeignContent);
        NT_COMPARE(publishBytes(path, kExportContent, false), FilePublish::Outcome::Exists);
        NT_COMPARE(contents(path), kForeignContent);
        NT_COMPARE(entries(directory), (std::vector<std::string>{"export.json"}));
    }

    void refusesDestinationAppearingBeforePublication()
    {
        const auto directory = freshDirectory("late-file");
        const auto path = directory / "export.json";
        SeamReset reset;
        FilePublish::setBeforePublishHookForTesting([path] { writeFile(path, kForeignContent); });
        NT_COMPARE(publishBytes(path, kExportContent, false), FilePublish::Outcome::Exists);
        NT_COMPARE(contents(path), kForeignContent);
        NT_COMPARE(entries(directory), (std::vector<std::string>{"export.json"}));
    }

    void refusesSymlinkAppearingBeforePublication()
    {
        const auto directory = freshDirectory("late-symlink");
        const auto path = directory / "export.json";
        const auto target = directory / "target.bin";
        writeFile(target, kForeignContent);
        SeamReset reset;
        FilePublish::setBeforePublishHookForTesting([path, target] { NT_VERIFY(makeSymlink(target, path)); });
        NT_COMPARE(publishBytes(path, kExportContent, false), FilePublish::Outcome::Exists);
        std::error_code ec;
        NT_VERIFY(std::filesystem::is_symlink(path, ec));
        NT_COMPARE(contents(target), kForeignContent);
        NT_COMPARE(entries(directory), (std::vector<std::string>{"export.json", "target.bin"}));
    }

    void replacesExplicitlyAfterDestinationAppeared()
    {
        const auto directory = freshDirectory("late-replace");
        const auto path = directory / "export.json";
        SeamReset reset;
        FilePublish::setBeforePublishHookForTesting([path] { writeFile(path, kForeignContent); });
        NT_COMPARE(publishBytes(path, kExportContent, true), FilePublish::Outcome::Published);
        NT_COMPARE(contents(path), kExportContent);
        NT_COMPARE(entries(directory), (std::vector<std::string>{"export.json"}));
    }

    void replacementKeepsExistingPermissions()
    {
        const auto directory = freshDirectory("replace-permissions");
        const auto path = directory / "export.json";
        writeFile(path, kForeignContent);
        NT_COMPARE(::chmod(path.c_str(), 0640), 0);
        const mode_t before = permissionBits(path);
        NT_COMPARE(publishBytes(path, kExportContent, true), FilePublish::Outcome::Published);
        NT_COMPARE(contents(path), kExportContent);
        NT_COMPARE(permissionBits(path), before);
    }

    void publishesLongestFileName()
    {
        const auto directory = freshDirectory("long-name");
        const std::string name = std::string(250, 'n') + ".json";
        const auto path = directory / name;
        NT_COMPARE(publishBytes(path, kExportContent, false), FilePublish::Outcome::Published);
        NT_COMPARE(publishBytes(path, kForeignContent, false), FilePublish::Outcome::Exists);
        NT_COMPARE(contents(path), kExportContent);
        NT_COMPARE(publishBytes(path, kForeignContent, true), FilePublish::Outcome::Published);
        NT_COMPARE(contents(path), kForeignContent);
        NT_COMPARE(entries(directory), std::vector<std::string>{name});
    }

    void fallbackPublishesWithoutHardLinks()
    {
        const auto directory = freshDirectory("fallback");
        const auto path = directory / "export.json";
        SeamReset reset;
        FilePublish::setLinkFunctionForTesting(linkWithoutHardLinks);
        NT_COMPARE(publishBytes(path, kExportContent, false), FilePublish::Outcome::Published);
        NT_COMPARE(contents(path), kExportContent);
        NT_COMPARE(permissionBits(path), referencePermissionBits(freshDirectory("reference-fallback")));
        NT_COMPARE(entries(directory), (std::vector<std::string>{"export.json"}));
    }

    void fallbackPublishesWhereLinkIsNotImplemented()
    {
        const SeamReset reset;
        const auto directory = freshDirectory("fallback-enosys");
        const auto path = directory / "export.json";
        FilePublish::setLinkFunctionForTesting(linkNotImplemented);
        NT_COMPARE(publishBytes(path, kExportContent, false), FilePublish::Outcome::Published);
        NT_COMPARE(contents(path), kExportContent);
        NT_COMPARE(entries(directory), std::vector<std::string>{"export.json"});
    }

    void fallbackRefusesDestinationAppearingBeforePublication()
    {
        const auto directory = freshDirectory("fallback-late");
        const auto path = directory / "export.json";
        SeamReset reset;
        FilePublish::setLinkFunctionForTesting(linkWithoutHardLinks);
        FilePublish::setBeforePublishHookForTesting([path] { writeFile(path, kForeignContent); });
        NT_COMPARE(publishBytes(path, kExportContent, false), FilePublish::Outcome::Exists);
        NT_COMPARE(contents(path), kForeignContent);
        NT_COMPARE(entries(directory), (std::vector<std::string>{"export.json"}));
    }

    // The destination is replaced by a completed foreign file while its final sync
    // fails. The failed publication must not unlink whatever occupies the name.
    void fallbackFailureKeepsForeignReplacement()
    {
        const auto directory = freshDirectory("fallback-foreign-sync");
        const auto path = directory / "export.json";
        const auto foreign = directory / "foreign.part";
        writeFile(foreign, kForeignContent);
        SeamReset reset;
        FilePublish::setLinkFunctionForTesting(linkWithoutHardLinks);
        FilePublish::setFallbackSyncForTesting([path, foreign](int) {
            std::rename(foreign.c_str(), path.c_str());
            errno = EIO;
            return -1;
        });
        NT_COMPARE(publishBytes(path, kExportContent, false), FilePublish::Outcome::Failed);
        NT_COMPARE(contents(path), kForeignContent);
        NT_COMPARE(entries(directory), (std::vector<std::string>{"export.json"}));
    }

    // The final sync fails with nothing else touching the name. The failed create
    // keeps its own entry, and a later publication without replacement refuses it.
    void fallbackFailureLeavesOwnEntry()
    {
        const auto directory = freshDirectory("fallback-own-sync");
        const auto path = directory / "export.json";
        SeamReset reset;
        FilePublish::setLinkFunctionForTesting(linkWithoutHardLinks);
        FilePublish::setFallbackSyncForTesting([](int) {
            errno = EIO;
            return -1;
        });
        NT_COMPARE(publishBytes(path, kExportContent, false), FilePublish::Outcome::Failed);
        NT_COMPARE(contents(path), kExportContent);
        NT_COMPARE(entries(directory), (std::vector<std::string>{"export.json"}));
        FilePublish::setFallbackSyncForTesting(nullptr);
        NT_COMPARE(publishBytes(path, kExportContent, false), FilePublish::Outcome::Exists);
        NT_COMPARE(contents(path), kExportContent);
    }

    void unexpectedLinkFailureRemovesTemporary()
    {
        const auto directory = freshDirectory("link-failure");
        const auto path = directory / "export.json";
        SeamReset reset;
        FilePublish::setLinkFunctionForTesting(linkFailingUnexpectedly);
        NT_COMPARE(publishBytes(path, kExportContent, false), FilePublish::Outcome::Failed);
        std::error_code ec;
        NT_VERIFY(!std::filesystem::exists(path, ec));
        NT_COMPARE(entries(directory), std::vector<std::string>{});
    }

private:
    std::filesystem::path freshDirectory(std::string_view name) const
    {
        NT_VERIFY(m_temp.mkpath(name));
        return m_temp.filePath(name);
    }

    nt::TempDir m_temp{"file-publish-"};
};

NT_MAIN(FilePublishTest)

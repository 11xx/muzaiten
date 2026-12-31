#include "native/FileAccessLimit.h"

#include <cerrno>
#include <cstdint>
#include <cstring>
#include <fcntl.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

namespace muzaiten::native {
namespace {

// The kernel interface, spelled out so that the build does not depend on the
// age of the installed kernel headers.
constexpr long createRulesetCall = 444;
constexpr long addRuleCall = 445;
constexpr long restrictSelfCall = 446;
constexpr std::uint32_t versionFlag = 1U;
constexpr int pathBeneathRule = 1;

struct RulesetAttributes {
    std::uint64_t files = 0;
    std::uint64_t network = 0;
    std::uint64_t scoped = 0;
};

struct [[gnu::packed]] PathBeneathAttributes {
    std::uint64_t allowed = 0;
    std::int32_t parent = -1;
};

constexpr std::uint64_t mayExecute = 1ULL << 0U;
constexpr std::uint64_t mayWrite = 1ULL << 1U;
constexpr std::uint64_t mayRead = 1ULL << 2U;
constexpr std::uint64_t mayList = 1ULL << 3U;
constexpr std::uint64_t firstVersionRights = (1ULL << 13U) - 1U;
constexpr std::uint64_t mayMove = 1ULL << 13U; // version 2
constexpr std::uint64_t mayTruncate = 1ULL << 14U;           // version 3
constexpr std::uint64_t mayControlDevice = 1ULL << 15U;          // version 5
constexpr std::uint64_t signalScope = 1ULL << 1U;             // version 6
constexpr std::uint64_t rightsOfAFile = mayExecute | mayWrite | mayRead | mayTruncate | mayControlDevice;

long kernelVersion() noexcept
{
    return ::syscall(createRulesetCall, nullptr, std::size_t{0}, versionFlag);
}

std::uint64_t handledRights(long version) noexcept
{
    std::uint64_t rights = firstVersionRights;
    if (version >= 2) rights |= mayMove;
    if (version >= 3) rights |= mayTruncate;
    if (version >= 5) rights |= mayControlDevice;
    return rights;
}

bool allow(int ruleset, const std::filesystem::path &path, std::uint64_t rights)
{
    const int fd = ::open(path.c_str(), O_PATH | O_CLOEXEC);
    if (fd < 0) return errno == ENOENT || errno == ENOTDIR || errno == EACCES;
    struct stat info {};
    if (::fstat(fd, &info) == 0 && !S_ISDIR(info.st_mode)) rights &= rightsOfAFile;
    const PathBeneathAttributes rule{rights, fd};
    const bool added = ::syscall(addRuleCall, ruleset, pathBeneathRule, &rule, 0U) == 0;
    ::close(fd);
    return added;
}

} // namespace

std::expected<std::shared_ptr<const FileAccessLimit>, std::string> FileAccessLimit::create(const Paths &paths)
{
    const long version = kernelVersion();
    if (version < 1) return std::unexpected(std::string("this kernel cannot limit file access"));
    RulesetAttributes attributes;
    attributes.files = handledRights(version);
    // An older kernel refuses attributes that it does not know.
    std::size_t size = sizeof(attributes.files);
    if (version >= 6) {
        attributes.scoped = signalScope;
        size = sizeof(attributes);
    }
    const auto created = static_cast<int>(::syscall(createRulesetCall, &attributes, size, 0U));
    if (created < 0) return std::unexpected(std::string("cannot prepare the file limit: ") + std::strerror(errno));
    std::shared_ptr<const FileAccessLimit> limit(new FileAccessLimit(created));
    for (const auto &path : paths.readOnly) {
        if (!allow(created, path, mayExecute | mayRead | mayList))
            return std::unexpected("cannot allow reading " + path.string());
    }
    for (const auto &path : paths.readWrite) {
        if (!allow(created, path, attributes.files)) return std::unexpected("cannot allow writing " + path.string());
    }
    return limit;
}

std::vector<std::filesystem::path> FileAccessLimit::systemPaths()
{
    return {"/usr", "/bin", "/sbin", "/lib", "/lib64", "/opt", "/etc", "/nix/store", "/gnu/store", "/proc", "/sys/devices/system/cpu",
            "/run/systemd/resolve", "/run/NetworkManager/resolv.conf", "/run/resolvconf"};
}

bool FileAccessLimit::available() noexcept { return kernelVersion() >= 1; }

FileAccessLimit::~FileAccessLimit() { ::close(m_ruleset); }

int FileAccessLimit::apply() const noexcept
{
    if (::prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) != 0) return errno;
    if (::syscall(restrictSelfCall, m_ruleset, 0U) != 0) return errno;
    return 0;
}

} // namespace muzaiten::native

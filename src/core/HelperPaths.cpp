#include "core/HelperPaths.h"

#include <array>
#include <climits>
#include <cstdlib>
#include <limits>
#include <sys/stat.h>
#include <unistd.h>

#ifndef MUZAITEN_INSTALL_LIBEXECDIR
#define MUZAITEN_INSTALL_LIBEXECDIR "/usr/local/libexec/muzaiten"
#endif

#ifndef MUZAITEN_INSTALL_LIBEXEC_REL
#define MUZAITEN_INSTALL_LIBEXEC_REL "libexec/muzaiten"
#endif

namespace muzaiten::helper_paths {
namespace {

std::filesystem::path normalizePreservingLeafSymlink(const std::filesystem::path &path)
{
    if (path.empty()) return {};
    std::error_code ec;
    const std::filesystem::path absPath = path.is_absolute()
        ? path
        : std::filesystem::absolute(path, ec);
    if (ec || absPath.empty()) return {};
    return absPath.lexically_normal();
}

std::filesystem::path currentExecutableDir(const std::filesystem::path &selfOverride)
{
    if (!selfOverride.empty()) {
        const std::filesystem::path norm = normalizePreservingLeafSymlink(selfOverride);
        return norm.empty() ? std::filesystem::path{} : norm.parent_path();
    }

    std::array<char, PATH_MAX> exeBuf{};
    const ssize_t exeLen = ::readlink("/proc/self/exe", exeBuf.data(), exeBuf.size() - 1);
    if (exeLen <= 0) return {};
    exeBuf[static_cast<std::size_t>(exeLen)] = '\0';

    std::array<char, PATH_MAX> realBuf{};
    const char *resolved = ::realpath(exeBuf.data(), realBuf.data());
    const std::filesystem::path selfPath(resolved != nullptr ? resolved : exeBuf.data());
    return selfPath.parent_path();
}

std::string acceptCandidate(const std::filesystem::path &candidate)
{
    const std::filesystem::path normalized = normalizePreservingLeafSymlink(candidate);
    if (normalized.empty() || !normalized.is_absolute()) return {};
    if (!isExecutableRegularFile(normalized)) return {};
    return normalized.string();
}

} // namespace

bool isExecutableRegularFile(const std::filesystem::path &path) noexcept
{
    if (path.empty()) return false;
    struct stat st{};
    if (::stat(path.c_str(), &st) != 0) return false;
    if (!S_ISREG(st.st_mode)) return false;
    return ::access(path.c_str(), X_OK) == 0;
}

std::string resolveHelperExecutable(std::string_view helperName, const ResolveOptions &options)
{
    if (helperName.empty() || helperName.find('/') != std::string_view::npos) {
        return {};
    }

    // 1a. Caller-supplied explicit path override (never searches $PATH).
    if (!options.explicitOverride.empty()) {
        if (options.explicitOverride.find('/') == std::string_view::npos) {
            return {};
        }
        return acceptCandidate(std::filesystem::path(options.explicitOverride));
    }

    // 1b. Explicit environment override (must contain a path separator; never searches $PATH).
    if (options.envVar != nullptr && options.envVar[0] != '\0') {
        if (const char *envBin = std::getenv(options.envVar); envBin != nullptr && envBin[0] != '\0') {
            const std::string_view envView(envBin);
            if (envView.find('/') != std::string_view::npos) {
                if (const std::string match = acceptCandidate(std::filesystem::path(envView)); !match.empty()) {
                    return match;
                }
            }
        }
    }

    const std::filesystem::path exeDir = currentExecutableDir(options.selfExecutableOverride);
    if (!exeDir.empty()) {
        // 2. Same directory as current executable (build/ trees and libexec/muzaiten/ siblings).
        if (const std::string match = acceptCandidate(exeDir / helperName); !match.empty()) {
            return match;
        }

        // 3. Sibling libexec/muzaiten relative to bin/ (also honors custom CMAKE_INSTALL_LIBEXECDIR).
        const std::filesystem::path relLibexec(MUZAITEN_INSTALL_LIBEXEC_REL);
        if (!relLibexec.empty()) {
            if (const std::string match = acceptCandidate(exeDir / ".." / relLibexec / helperName); !match.empty()) {
                return match;
            }
        }
        const std::filesystem::path defaultRelLibexec("libexec/muzaiten");
        if (relLibexec != defaultRelLibexec) {
            if (const std::string match = acceptCandidate(exeDir / ".." / defaultRelLibexec / helperName); !match.empty()) {
                return match;
            }
        }

        // 4. Sibling bin relative to libexec/muzaiten/.
        if (const std::string match = acceptCandidate(exeDir / ".." / ".." / "bin" / helperName); !match.empty()) {
            return match;
        }
    }

    // 5. Configured install MUZAITEN_INSTALL_LIBEXECDIR fallback.
    const std::filesystem::path installDir = !options.installLibexecDirOverride.empty()
        ? options.installLibexecDirOverride
        : std::filesystem::path(MUZAITEN_INSTALL_LIBEXECDIR);
    if (!installDir.empty()) {
        if (const std::string match = acceptCandidate(installDir / helperName); !match.empty()) {
            return match;
        }
    }

    // 6. Optional $PATH fallback (disabled by default; never enabled for muzaiten-artwork-signer).
    if (options.allowPathFallback) {
        if (const char *pathEnv = std::getenv("PATH"); pathEnv != nullptr && pathEnv[0] != '\0') {
            std::string_view remaining(pathEnv);
            while (!remaining.empty()) {
                const std::size_t sep = remaining.find(':');
                const std::string_view dir = sep == std::string_view::npos ? remaining : remaining.substr(0, sep);
                if (!dir.empty()) {
                    if (const std::string match = acceptCandidate(std::filesystem::path(dir) / helperName); !match.empty()) {
                        return match;
                    }
                }
                if (sep == std::string_view::npos) break;
                remaining.remove_prefix(sep + 1);
            }
        }
    }

    return {};
}

} // namespace muzaiten::helper_paths

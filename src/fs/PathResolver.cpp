#include "fs/LinkRoot.h"

#include "native/Utf8.h"

#include <algorithm>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

#include <sys/stat.h>
#include <unistd.h>

namespace {

std::string normalizedPosixPath(std::string_view raw)
{
    if (raw.empty()) {
        return {};
    }
    std::string out = std::filesystem::path(raw).lexically_normal().string();
    while (out.size() > 1 && out.back() == '/') {
        out.pop_back();
    }
    return out;
}

bool prefixMatches(std::string_view path, std::string_view prefix) noexcept
{
    if (prefix.empty()) {
        return false;
    }
    if (path == prefix) {
        return true;
    }
    if (prefix == "/") {
        return !path.empty() && path.front() == '/';
    }
    return path.size() > prefix.size() && path.starts_with(prefix) && path[prefix.size()] == '/';
}

std::string replacePrefix(std::string_view path, std::string_view sourcePrefix, std::string_view targetPrefix)
{
    if (path == sourcePrefix) {
        return std::string(targetPrefix);
    }

    const std::string_view suffix = path.substr(sourcePrefix.size());
    std::string combined(targetPrefix);
    if (sourcePrefix == "/") {
        combined.push_back('/');
    }
    combined.append(suffix);
    return normalizedPosixPath(combined);
}

struct FileAccessInfo {
    bool isRegularFile = false;
    bool readable = false;
    bool writable = false;
};

FileAccessInfo probeFile(const std::string &path) noexcept
{
    FileAccessInfo info;
    struct stat st{};
    if (::stat(path.c_str(), &st) != 0 || !S_ISREG(st.st_mode)) {
        return info;
    }
    info.isRegularFile = true;
    info.readable = (::access(path.c_str(), R_OK) == 0);
    info.writable = (::access(path.c_str(), W_OK) == 0);
    return info;
}

bool isUsableFor(const FileAccessInfo &info, PathUse use) noexcept
{
    if (!info.isRegularFile) {
        return false;
    }
    return use == PathUse::Read ? info.readable : info.writable;
}

} // namespace

PathResolver::PathResolver(std::vector<LinkRoot> linkRoots)
    : m_linkRoots(std::move(linkRoots))
{
    std::stable_sort(m_linkRoots.begin(), m_linkRoots.end(), [](const LinkRoot &left, const LinkRoot &right) {
        return left.priority > right.priority;
    });
}

void PathResolver::setLinkRoots(std::vector<LinkRoot> linkRoots)
{
    m_linkRoots = std::move(linkRoots);
    std::stable_sort(m_linkRoots.begin(), m_linkRoots.end(), [](const LinkRoot &left, const LinkRoot &right) {
        return left.priority > right.priority;
    });
}

PathResolution PathResolver::resolveLocalPath(std::string_view path, PathUse use) const
{
    const std::string cleanPath = normalizedPosixPath(path);
    return resolveSourcePath(cleanPath, cleanPath, use);
}

std::vector<std::string> PathResolver::candidates(std::string_view path, PathUse use) const
{
    return candidatesForSourcePath(normalizedPosixPath(path), use);
}

PathResolution PathResolver::resolveMpdUri(std::string_view uri, std::string_view musicDirectory, PathUse use) const
{
    if (uri.empty()) {
        PathResolution resolution;
        resolution.sourceUri = std::string(uri);
        resolution.failureReason = "MPD URI is empty";
        return resolution;
    }
    if (uri.front() == '/') {
        return resolveSourcePath(uri, normalizedPosixPath(uri), use);
    }
    if (muzaiten::native::trim(musicDirectory).empty()) {
        PathResolution resolution;
        resolution.sourceUri = std::string(uri);
        resolution.failureReason = "MPD music_directory is unknown";
        return resolution;
    }

    const std::string cleanMusicDir = normalizedPosixPath(musicDirectory);
    const std::string joined = cleanMusicDir == "/" ? ("/" + std::string(uri)) : (cleanMusicDir + "/" + std::string(uri));
    const std::string sourcePath = normalizedPosixPath(joined);
    if (!prefixMatches(sourcePath, cleanMusicDir)) {
        PathResolution resolution;
        resolution.sourceUri = std::string(uri);
        resolution.failureReason = "MPD URI escapes music_directory";
        return resolution;
    }
    return resolveSourcePath(uri, sourcePath, use);
}

PathResolution PathResolver::resolveSourcePath(std::string_view sourceUri, std::string_view sourcePath, PathUse use) const
{
    PathResolution resolution;
    resolution.sourceUri = std::string(sourceUri);
    resolution.candidates = candidatesForSourcePath(sourcePath, use);

    for (const std::string &candidate : resolution.candidates) {
        const FileAccessInfo info = probeFile(candidate);
        if (!isUsableFor(info, use)) {
            continue;
        }

        resolution.preferredPath = candidate;
        resolution.exists = true;
        resolution.readable = info.readable;
        resolution.writable = info.writable;
        return resolution;
    }

    resolution.failureReason = use == PathUse::Read
        ? "No readable file candidate exists"
        : "No writable file candidate exists";
    return resolution;
}

std::vector<std::string> PathResolver::candidatesForSourcePath(std::string_view sourcePath, PathUse use) const
{
    std::vector<std::string> nativeCandidates;
    auto addCandidate = [&nativeCandidates](std::string_view path) {
        const std::string cleanPath = normalizedPosixPath(path);
        if (!cleanPath.empty()
            && std::find(nativeCandidates.begin(), nativeCandidates.end(), cleanPath) == nativeCandidates.end()) {
            nativeCandidates.push_back(cleanPath);
        }
    };

    for (const LinkRoot &root : m_linkRoots) {
        if (!root.enabled) {
            continue;
        }
        if (use == PathUse::Read && !root.readable) {
            continue;
        }
        if (use == PathUse::Write && !root.writable) {
            continue;
        }
        const std::string sourcePrefix = normalizedPosixPath(root.sourcePrefix);
        const std::string targetPrefix = normalizedPosixPath(root.targetPrefix);
        if (!prefixMatches(sourcePath, sourcePrefix)) {
            continue;
        }
        addCandidate(replacePrefix(sourcePath, sourcePrefix, targetPrefix));
    }

    addCandidate(sourcePath);
    return nativeCandidates;
}

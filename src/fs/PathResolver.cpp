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

QString toQString(std::string_view text)
{
    return QString::fromUtf8(text.data(), static_cast<qsizetype>(text.size()));
}

} // namespace

PathResolver::PathResolver(QVector<LinkRoot> linkRoots)
    : m_linkRoots(std::move(linkRoots))
{
    std::stable_sort(m_linkRoots.begin(), m_linkRoots.end(), [](const LinkRoot &left, const LinkRoot &right) {
        return left.priority > right.priority;
    });
}

void PathResolver::setLinkRoots(QVector<LinkRoot> linkRoots)
{
    m_linkRoots = std::move(linkRoots);
    std::stable_sort(m_linkRoots.begin(), m_linkRoots.end(), [](const LinkRoot &left, const LinkRoot &right) {
        return left.priority > right.priority;
    });
}

PathResolution PathResolver::resolveLocalPath(const QString &path, PathUse use) const
{
    const QString cleanPath = toQString(normalizedPosixPath(path.toUtf8().toStdString()));
    return resolveSourcePath(cleanPath, cleanPath, use);
}

PathResolution PathResolver::resolveMpdUri(const QString &uri, const QString &musicDirectory, PathUse use) const
{
    const std::string uriUtf8 = uri.toUtf8().toStdString();
    if (uriUtf8.empty()) {
        PathResolution resolution;
        resolution.sourceUri = uri;
        resolution.failureReason = QStringLiteral("MPD URI is empty");
        return resolution;
    }
    if (uriUtf8.front() == '/') {
        return resolveSourcePath(uri, toQString(normalizedPosixPath(uriUtf8)), use);
    }
    const std::string musicDirUtf8 = musicDirectory.toUtf8().toStdString();
    if (muzaiten::native::trim(musicDirUtf8).empty()) {
        PathResolution resolution;
        resolution.sourceUri = uri;
        resolution.failureReason = QStringLiteral("MPD music_directory is unknown");
        return resolution;
    }

    const std::string cleanMusicDir = normalizedPosixPath(musicDirUtf8);
    const std::string joined = cleanMusicDir == "/" ? ("/" + uriUtf8) : (cleanMusicDir + "/" + uriUtf8);
    const std::string sourcePath = normalizedPosixPath(joined);
    if (!prefixMatches(sourcePath, cleanMusicDir)) {
        PathResolution resolution;
        resolution.sourceUri = uri;
        resolution.failureReason = QStringLiteral("MPD URI escapes music_directory");
        return resolution;
    }
    return resolveSourcePath(uri, toQString(sourcePath), use);
}

PathResolution PathResolver::resolveSourcePath(const QString &sourceUri, const QString &sourcePath, PathUse use) const
{
    PathResolution resolution;
    resolution.sourceUri = sourceUri;
    resolution.candidates = candidatesForSourcePath(sourcePath, use);

    for (const QString &candidate : resolution.candidates) {
        const FileAccessInfo info = probeFile(candidate.toUtf8().toStdString());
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
        ? QStringLiteral("No readable file candidate exists")
        : QStringLiteral("No writable file candidate exists");
    return resolution;
}

QStringList PathResolver::candidatesForSourcePath(const QString &sourcePath, PathUse use) const
{
    const std::string sourcePathUtf8 = sourcePath.toUtf8().toStdString();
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
        const std::string sourcePrefix = normalizedPosixPath(root.sourcePrefix.toUtf8().toStdString());
        const std::string targetPrefix = normalizedPosixPath(root.targetPrefix.toUtf8().toStdString());
        if (!prefixMatches(sourcePathUtf8, sourcePrefix)) {
            continue;
        }
        addCandidate(replacePrefix(sourcePathUtf8, sourcePrefix, targetPrefix));
    }

    addCandidate(sourcePathUtf8);

    QStringList candidates;
    candidates.reserve(static_cast<qsizetype>(nativeCandidates.size()));
    for (const std::string &candidate : nativeCandidates) {
        candidates.push_back(toQString(candidate));
    }
    return candidates;
}

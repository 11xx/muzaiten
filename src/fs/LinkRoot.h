#pragma once

#include <string>
#include <string_view>
#include <vector>

enum class PathUse {
    Read,
    Write
};

struct LinkRoot {
    int id = 0;
    std::string name;
    std::string sourcePrefix;
    std::string targetPrefix;
    int priority = 0;
    bool readable = true;
    bool writable = false;
    bool enabled = true;
};

struct PathResolution {
    std::string sourceUri;
    std::string preferredPath;
    std::vector<std::string> candidates;
    std::string failureReason;
    bool exists = false;
    bool readable = false;
    bool writable = false;
};

class PathResolver final {
public:
    explicit PathResolver(std::vector<LinkRoot> linkRoots = {});

    void setLinkRoots(std::vector<LinkRoot> linkRoots);
    PathResolution resolveLocalPath(std::string_view path, PathUse use) const;
    // Where the file may be, best first, without asking storage.
    std::vector<std::string> candidates(std::string_view path, PathUse use) const;
    PathResolution resolveMpdUri(std::string_view uri, std::string_view musicDirectory, PathUse use) const;

private:
    PathResolution resolveSourcePath(std::string_view sourceUri, std::string_view sourcePath, PathUse use) const;
    std::vector<std::string> candidatesForSourcePath(std::string_view sourcePath, PathUse use) const;

    std::vector<LinkRoot> m_linkRoots;
};

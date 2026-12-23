#include "NativeTest.h"
#include "NativeTestSupport.h"
#include "fs/LinkRoot.h"

#include <algorithm>
#include <filesystem>
#include <string>
#include <vector>

#include <sys/stat.h>
#include <unistd.h>

namespace {

std::filesystem::path touchFile(const std::filesystem::path &path)
{
    std::error_code ec;
    std::filesystem::create_directories(path.parent_path(), ec);
    if (ec || !nt::writeFile(path, "x")) {
        return {};
    }
    return path;
}

std::string cleanPath(const std::filesystem::path &path)
{
    return path.lexically_normal().string();
}

} // namespace

class PathResolverTest final {
public:
    NT_SUITE(PathResolverTest)
        NT_CASE(localPathResolvesToItself)
        NT_CASE(higherPriorityLinkRootWins)
        NT_CASE(mpdRelativeUriUsesMusicDirectory)
        NT_CASE(writeResolutionPrefersWritableMirror)
        NT_CASE(writeResolutionFailsWithoutWritableCandidate)
        NT_CASE(writeResolutionHonorsLinkRootWritableFlag)
        NT_CASE(readResolutionHonorsLinkRootReadableFlag)
        NT_CASE(rootPrefixMatchesAndReplaces)
        NT_CASE(mpdUriRejectsParentDirectoryTraversal)
        NT_CASE(disabledLinkRootIsIgnored)
    NT_END_SUITE()

    void localPathResolvesToItself()
    {
        nt::TempDir temp("path-resolver-");
        NT_VERIFY(temp.isValid());
        const auto path = touchFile(temp.filePath("Artist/Album/01.flac"));
        NT_VERIFY(!path.empty());

        const PathResolution resolution = PathResolver().resolveLocalPath(path.string(), PathUse::Read);
        NT_COMPARE(resolution.preferredPath, cleanPath(path));
        NT_VERIFY(resolution.exists);
        NT_VERIFY(resolution.readable);
    }

    void higherPriorityLinkRootWins()
    {
        nt::TempDir temp("path-resolver-");
        NT_VERIFY(temp.isValid());
        const auto low = touchFile(temp.filePath("low/Artist/Album/01.flac"));
        const auto high = touchFile(temp.filePath("high/Artist/Album/01.flac"));
        NT_VERIFY(!low.empty());
        NT_VERIFY(!high.empty());

        std::vector<LinkRoot> roots;
        roots.push_back({0, "low", "/gak/music", temp.filePathString("low"), 10, true, false, true});
        roots.push_back({0, "high", "/gak/music", temp.filePathString("high"), 100, true, false, true});

        const PathResolution resolution = PathResolver(roots).resolveLocalPath("/gak/music/Artist/Album/01.flac", PathUse::Read);
        NT_COMPARE(resolution.preferredPath, cleanPath(high));
    }

    void mpdRelativeUriUsesMusicDirectory()
    {
        nt::TempDir temp("path-resolver-");
        NT_VERIFY(temp.isValid());
        const auto path = touchFile(temp.filePath("music/Artist/Album/02.flac"));
        NT_VERIFY(!path.empty());

        const PathResolution resolution = PathResolver().resolveMpdUri(
            "Artist/Album/02.flac", temp.filePathString("music"), PathUse::Read);
        NT_COMPARE(resolution.preferredPath, cleanPath(path));
    }

    void writeResolutionPrefersWritableMirror()
    {
        nt::TempDir temp("path-resolver-");
        NT_VERIFY(temp.isValid());
        const auto readOnlyPath = touchFile(temp.filePath("readonly/Artist/Album/03.flac"));
        const auto writablePath = touchFile(temp.filePath("writable/Artist/Album/03.flac"));
        NT_VERIFY(!readOnlyPath.empty());
        NT_VERIFY(!writablePath.empty());

        NT_COMPARE(::chmod(readOnlyPath.c_str(), 0444), 0);

        std::vector<LinkRoot> roots;
        roots.push_back({0, "writable", "/gak/music", temp.filePathString("writable"), 100, true, true, true});
        roots.push_back({0, "readonly", "/gak/music", temp.filePathString("readonly"), 50, true, false, true});

        const PathResolution resolution = PathResolver(roots).resolveMpdUri("Artist/Album/03.flac", "/gak/music", PathUse::Write);
        NT_COMPARE(resolution.preferredPath, cleanPath(writablePath));
        NT_VERIFY(resolution.writable);
    }

    void writeResolutionFailsWithoutWritableCandidate()
    {
        nt::TempDir temp("path-resolver-");
        NT_VERIFY(temp.isValid());
        const auto path = touchFile(temp.filePath("readonly/Artist/Album/04.flac"));
        NT_VERIFY(!path.empty());
        NT_COMPARE(::chmod(path.c_str(), 0444), 0);

        std::vector<LinkRoot> roots;
        roots.push_back({0, "readonly", "/gak/music", temp.filePathString("readonly"), 100, true, false, true});

        const PathResolution resolution = PathResolver(roots).resolveMpdUri("Artist/Album/04.flac", "/gak/music", PathUse::Write);
        NT_VERIFY(resolution.preferredPath.empty());
        NT_VERIFY(!resolution.failureReason.empty());
    }

    void writeResolutionHonorsLinkRootWritableFlag()
    {
        nt::TempDir temp("path-resolver-");
        NT_VERIFY(temp.isValid());
        // File has OS write permissions, but its LinkRoot marks writable = false.
        const auto mirrorPath = touchFile(temp.filePath("ro-root/Artist/Album/06.flac"));
        NT_VERIFY(!mirrorPath.empty());
        NT_VERIFY(::access(mirrorPath.c_str(), W_OK) == 0);

        std::vector<LinkRoot> roots;
        roots.push_back({0, "ro-root", "/gak/music",
                         temp.filePathString("ro-root"), 100, true, false, true});

        const PathResolution resolution = PathResolver(roots).resolveMpdUri(
            "Artist/Album/06.flac", "/gak/music", PathUse::Write);
        NT_VERIFY(resolution.preferredPath.empty());
        const std::string cleanMirror = cleanPath(mirrorPath);
        NT_VERIFY(std::find(resolution.candidates.begin(), resolution.candidates.end(), cleanMirror) == resolution.candidates.end());
    }

    void readResolutionHonorsLinkRootReadableFlag()
    {
        nt::TempDir temp("path-resolver-");
        NT_VERIFY(temp.isValid());
        // File has OS read permissions, but its LinkRoot marks readable = false.
        const auto writeOnlyMirror = touchFile(temp.filePath("wo-root/Artist/Album/07.flac"));
        NT_VERIFY(!writeOnlyMirror.empty());
        NT_VERIFY(::access(writeOnlyMirror.c_str(), R_OK) == 0);

        std::vector<LinkRoot> roots;
        roots.push_back({0, "wo-root", "/gak/music",
                         temp.filePathString("wo-root"), 100, false, true, true});

        const PathResolution readRes = PathResolver(roots).resolveMpdUri(
            "Artist/Album/07.flac", "/gak/music", PathUse::Read);
        NT_VERIFY(readRes.preferredPath.empty());
        const std::string cleanMirror = cleanPath(writeOnlyMirror);
        NT_VERIFY(std::find(readRes.candidates.begin(), readRes.candidates.end(), cleanMirror) == readRes.candidates.end());

        const PathResolution writeRes = PathResolver(roots).resolveMpdUri(
            "Artist/Album/07.flac", "/gak/music", PathUse::Write);
        NT_COMPARE(writeRes.preferredPath, cleanPath(writeOnlyMirror));
    }

    void rootPrefixMatchesAndReplaces()
    {
        nt::TempDir temp("path-resolver-");
        NT_VERIFY(temp.isValid());
        const auto mirror = touchFile(temp.filePath("mirror/music/song.flac"));
        NT_VERIFY(!mirror.empty());

        std::vector<LinkRoot> roots;
        roots.push_back({0, "root", "/",
                         temp.filePathString("mirror"), 100, true, false, true});

        const PathResolution res = PathResolver(roots).resolveLocalPath(
            "/music/song.flac", PathUse::Read);
        NT_COMPARE(res.preferredPath, cleanPath(mirror));
    }

    void mpdUriRejectsParentDirectoryTraversal()
    {
        nt::TempDir temp("path-resolver-");
        NT_VERIFY(temp.isValid());
        const auto secret = touchFile(temp.filePath("secret.flac"));
        NT_VERIFY(!secret.empty());
        NT_VERIFY(temp.mkpath("music"));

        const PathResolution res = PathResolver().resolveMpdUri(
            "../secret.flac", temp.filePathString("music"), PathUse::Read);
        NT_VERIFY(res.preferredPath.empty());
        NT_VERIFY(!res.failureReason.empty());
    }

    void disabledLinkRootIsIgnored()
    {
        nt::TempDir temp("path-resolver-");
        NT_VERIFY(temp.isValid());
        const auto disabledPath = touchFile(temp.filePath("disabled/Artist/Album/05.flac"));
        NT_VERIFY(!disabledPath.empty());

        std::vector<LinkRoot> roots;
        roots.push_back({0, "disabled", "/gak/music", temp.filePathString("disabled"), 100, true, false, false});

        const PathResolution resolution = PathResolver(roots).resolveMpdUri("Artist/Album/05.flac", "/gak/music", PathUse::Read);
        NT_VERIFY(resolution.preferredPath.empty());
        NT_VERIFY(!resolution.failureReason.empty());
    }
};

NT_MAIN(PathResolverTest)

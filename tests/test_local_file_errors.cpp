#include "native_test/NativeTest.h"
#include "native_test/NativeTestSupport.h"
#include "runtime/LocalFileError.h"

#include <cerrno>
#include <optional>
#include <string>
#include <vector>

class LocalFileErrorTest final {
public:
    NT_SUITE(LocalFileErrorTest)
        NT_CASE(unmountedLibraryRootEnoent)
        NT_CASE(mountedLibraryRootEnoent)
        NT_CASE(permissionDenied)
        NT_CASE(symbolicLinksUnsupported)
        NT_CASE(storageOrNetworkUnresponsive)
        NT_CASE(fallbackAndUnreadableRegularFile)
        NT_CASE(singularVsPluralFormatting)
        NT_CASE(filesystemRootAvailabilityAndProbe)
    NT_END_SUITE()

private:
    void unmountedLibraryRootEnoent()
    {
        const std::optional<std::vector<std::string>> roots = std::vector<std::string>{"/gak/music"};
        const auto unavailable = [](std::string_view root) {
            return root != "/gak/music";
        };
        const std::string expected = "library folder isn't available (check if the drive or network share is mounted).";
        NT_COMPARE(LocalFileError::classifyOpenError(ENOENT, "/gak/music/album/01.flac", roots, unavailable), expected);
        NT_COMPARE(LocalFileError::classifyOpenError(ENOTDIR, "/gak/music/album/01.flac", roots, unavailable), expected);
        NT_COMPARE(LocalFileError::formatPlaybackError(1, expected),
                   std::string("Can't play track: library folder isn't available (check if the drive or network share is mounted)."));
    }

    void mountedLibraryRootEnoent()
    {
        const std::optional<std::vector<std::string>> roots = std::vector<std::string>{"/gak/music"};
        const auto mounted = [](std::string_view) { return true; };
        const std::string expected = "file not found on disk (moved or deleted).";
        NT_COMPARE(LocalFileError::classifyOpenError(ENOENT, "/gak/music/album/01.flac", roots, mounted), expected);
        NT_COMPARE(LocalFileError::classifyOpenError(ENOTDIR, "/gak/music/album/01.flac", roots, mounted), expected);

        // Path outside configured roots (including sibling prefix "/gak/music2") must not blame the root.
        const auto unavailable = [](std::string_view) { return false; };
        NT_COMPARE(LocalFileError::classifyOpenError(ENOENT, "/gak/music2/01.flac", roots, unavailable), expected);
        NT_COMPARE(LocalFileError::classifyOpenError(ENOENT, "/tmp/01.flac", roots, unavailable), expected);
        NT_COMPARE(LocalFileError::classifyOpenError(ENOENT, "/gak/music/01.flac", std::nullopt, unavailable), expected);
    }

    void permissionDenied()
    {
        const std::optional<std::vector<std::string>> roots = std::vector<std::string>{"/gak/music"};
        const auto unavailable = [](std::string_view) { return false; };
        const std::string expected = "permission denied.";
        NT_COMPARE(LocalFileError::classifyOpenError(EACCES, "/gak/music/01.flac", roots, unavailable), expected);
        NT_COMPARE(LocalFileError::classifyOpenError(EPERM, "/gak/music/01.flac", roots, unavailable), expected);
    }

    void symbolicLinksUnsupported()
    {
        const std::optional<std::vector<std::string>> roots = std::vector<std::string>{"/gak/music"};
        NT_COMPARE(LocalFileError::classifyOpenError(ELOOP, "/gak/music/link.flac", roots),
                   std::string("symbolic links aren't supported."));
    }

    void storageOrNetworkUnresponsive()
    {
        const std::optional<std::vector<std::string>> roots = std::vector<std::string>{"/gak/music"};
        const std::string expected = "storage or network share isn't responding.";
        for (const int err : {ESTALE, EHOSTUNREACH, ENETUNREACH, ETIMEDOUT, EIO}) {
            NT_COMPARE(LocalFileError::classifyOpenError(err, "/gak/music/01.flac", roots), expected);
        }
    }

    void fallbackAndUnreadableRegularFile()
    {
        const std::optional<std::vector<std::string>> roots = std::vector<std::string>{"/gak/music"};
        NT_COMPARE(LocalFileError::classifyOpenError(EINVAL, "/gak/music/01.flac", roots),
                   std::string("file couldn't be opened."));
        NT_COMPARE(LocalFileError::unreadableRegularFileReason(),
                   std::string("path isn't a readable audio file."));
    }

    void singularVsPluralFormatting()
    {
        const std::string reason = "permission denied.";
        NT_COMPARE(LocalFileError::formatPlaybackError(0, reason), std::string("Can't play track: permission denied."));
        NT_COMPARE(LocalFileError::formatPlaybackError(1, reason), std::string("Can't play track: permission denied."));
        NT_COMPARE(LocalFileError::formatPlaybackError(2, reason), std::string("Can't play tracks: permission denied."));
        NT_COMPARE(LocalFileError::formatPlaybackError(5, reason), std::string("Can't play tracks: permission denied."));

        NT_COMPARE(LocalFileError::formatPlaybackError(1, {}), std::string("Can't play track: file isn't available."));
        NT_COMPARE(LocalFileError::formatPlaybackError(3, {}),
                   std::string("Can't play tracks: none of the selected files are available."));
    }

    void filesystemRootAvailabilityAndProbe()
    {
        nt::TempDir temp;
        NT_VERIFY(temp.isValid());

        const std::filesystem::path absentRoot = temp.filePath("absent");
        const std::filesystem::path emptyRoot = temp.filePath("empty");
        const std::filesystem::path populatedRoot = temp.filePath("populated");
        NT_VERIFY(temp.mkpath("empty"));
        NT_VERIFY(temp.mkpath("populated"));
        NT_VERIFY(nt::writeFile(populatedRoot / "existing.flac", "fLaC"));

        const std::string absentNative = absentRoot.string();
        const std::string emptyNative = emptyRoot.string();
        const std::string populatedNative = populatedRoot.string();

        NT_VERIFY(!LocalFileError::isLocalRootAvailable(absentNative));
        NT_VERIFY(!LocalFileError::isLocalRootAvailable(emptyNative));
        NT_VERIFY(LocalFileError::isLocalRootAvailable(populatedNative));

        const std::optional<std::vector<std::string>> roots = std::vector<std::string>{
            absentNative, emptyNative, populatedNative
        };
        NT_COMPARE(LocalFileError::probePathReason((emptyRoot / "missing.flac").string(), roots),
                   std::string("library folder isn't available (check if the drive or network share is mounted)."));
        NT_COMPARE(LocalFileError::probePathReason((absentRoot / "missing.flac").string(), roots),
                   std::string("library folder isn't available (check if the drive or network share is mounted)."));
        NT_COMPARE(LocalFileError::probePathReason((populatedRoot / "missing.flac").string(), roots),
                   std::string("file not found on disk (moved or deleted)."));
        NT_COMPARE(LocalFileError::probePathReason(populatedNative, roots),
                   std::string("path isn't a readable audio file."));
        NT_COMPARE(LocalFileError::probePathReason((populatedRoot / "existing.flac").string(), roots),
                   std::string{});
    }
};

NT_MAIN(LocalFileErrorTest)

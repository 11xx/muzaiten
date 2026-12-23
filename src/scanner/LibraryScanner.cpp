#include "scanner/LibraryScanner.h"

#include "core/AudioExtensions.h"
#include "core/MediaRef.h"
#include "native/Utf8.h"
#include "scanner/TagReader.h"

#include <filesystem>
#include <string>
#include <unistd.h>

namespace {

std::string lowerSuffix(std::string_view path)
{
    const std::string name = std::filesystem::path(path).filename().string();
    const std::size_t dot = name.rfind('.');
    if (dot == std::string::npos) {
        return {};
    }
    return muzaiten::native::toLowerAscii(std::string_view(name).substr(dot + 1));
}

} // namespace

std::vector<Track> LibraryScanner::scan(const std::string &rootPath) const
{
    std::vector<Track> tracks;
    if (isExtensionMedia(rootPath)) return tracks;
    const std::filesystem::path rawRoot(rootPath);
    std::error_code ec;
    const std::filesystem::file_status rootStatus = std::filesystem::symlink_status(rawRoot, ec);
    if (ec || !std::filesystem::is_directory(rootStatus) || std::filesystem::is_symlink(rootStatus)) {
        return tracks;
    }
    const std::filesystem::path absRoot = std::filesystem::absolute(rawRoot, ec);
    if (ec) {
        return tracks;
    }

    TagReader reader;
    std::filesystem::recursive_directory_iterator it(
        absRoot, std::filesystem::directory_options::skip_permission_denied, ec);
    const std::filesystem::recursive_directory_iterator end;
    for (; !ec && it != end; it.increment(ec)) {
        std::error_code entryEc;
        const std::filesystem::file_status st = it->symlink_status(entryEc);
        if (entryEc || std::filesystem::is_symlink(st) || !std::filesystem::is_regular_file(st)) {
            continue;
        }
        const std::string nativePath = it->path().string();
        if (::access(nativePath.c_str(), R_OK) != 0) {
            continue;
        }
        if (!isSupportedAudioFile(nativePath)) {
            continue;
        }
        tracks.push_back(reader.read(nativePath));
    }
    return tracks;
}

// Audio-only extensions. MP4-family audio enters through m4a/m4b; bare .mp4 is
// excluded because nothing downstream tells an audio stream from a video one,
// so admitting it would file movies as library tracks.
const std::unordered_set<std::string> &LibraryScanner::supportedAudioExtensions()
{
    static const std::unordered_set<std::string> extensions = [] {
        std::unordered_set<std::string> result;
        result.reserve(muzaiten::kSupportedAudioExtensions.size());
        for (const auto ext : muzaiten::kSupportedAudioExtensions) {
            result.emplace(ext);
        }
        return result;
    }();
    return extensions;
}

bool LibraryScanner::isSupportedAudioFile(std::string_view path)
{
    return !isExtensionMedia(path) && supportedAudioExtensions().contains(lowerSuffix(path));
}

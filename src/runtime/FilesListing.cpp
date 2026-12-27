#include "runtime/FilesListing.h"

#include "core/MusicSort.h"
#include "native/Crypto.h"
#include "native/Utf8.h"
#include "runtime/RuntimeIpcV2Internal.h"
#include "scanner/LibraryScanner.h"

#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <iterator>
#include <string_view>
#include <system_error>
#include <type_traits>
#include <unordered_map>
#include <utility>

namespace {

using muzaiten::runtime_ipc_detail::cleanAbsolutePath;
using muzaiten::runtime_ipc_detail::completeBaseName;
using muzaiten::runtime_ipc_detail::fileName;
using muzaiten::runtime_ipc_detail::pathIsDir;
using muzaiten::runtime_ipc_detail::suffixLower;
using muzaiten::runtime_ipc_detail::toFsPath;

struct DiskEntry {
    std::string name;
    std::string path;
    bool isDirectory = false;
    std::int64_t size = 0;
    std::int64_t mtime = 0;
    int mtimeNanoseconds = 0;
};

struct DiskRead {
    std::vector<DiskEntry> entries;
    bool isDirectory = false;
    bool complete = false;
};

// Compares size and modification time only. A network drive can renumber its
// files on every mount, which says nothing about their contents.
bool unchangedSinceScan(const Track &recorded, const DiskEntry &entry)
{
    if (recorded.fileSize != entry.size || recorded.fileMtime != entry.mtime) return false;
    if (!recorded.localFile) return true;
    const auto &nanoseconds = recorded.localFile->observed.signature.mtimeNanoseconds;
    return !nanoseconds || *nanoseconds == entry.mtimeNanoseconds;
}

DiskRead readDirectory(const std::string &directory)
{
    DiskRead result;
    result.isDirectory = pathIsDir(directory);
    if (!result.isDirectory) return result;
    // Names alone are no listing: entering the directory takes search permission.
    if (::access(directory.c_str(), R_OK | X_OK) != 0) return result;
    std::error_code error;
    for (std::filesystem::directory_iterator it(toFsPath(directory), error), end;
         !error && it != end; it.increment(error)) {
        const std::string raw = it->path().string();
        struct stat info{};
        if (::lstat(raw.c_str(), &info) != 0) continue;
        if (!S_ISDIR(info.st_mode) && !S_ISREG(info.st_mode)) continue;
        if (::access(raw.c_str(), R_OK) != 0) continue;
        std::string path = cleanAbsolutePath(raw);
        std::string name = fileName(path);
        result.entries.push_back(DiskEntry{
            std::move(name),
            std::move(path),
            S_ISDIR(info.st_mode),
            static_cast<std::int64_t>(info.st_size),
            static_cast<std::int64_t>(info.st_mtime),
            static_cast<int>(info.st_mtim.tv_nsec),
        });
    }
    result.complete = !error;
    std::sort(result.entries.begin(), result.entries.end(), [](const DiskEntry &a, const DiskEntry &b) {
        if (a.isDirectory != b.isDirectory) return a.isDirectory;
        return a.name < b.name;
    });
    return result;
}

MusicSort::SortField sortFieldFor(const std::string &key)
{
    if (key == "title") return MusicSort::SortField::Title;
    if (key == "artist") return MusicSort::SortField::Artist;
    if (key == "album") return MusicSort::SortField::AlbumTitle;
    if (key == "duration") return MusicSort::SortField::Duration;
    if (key == "rating") return MusicSort::SortField::Rating;
    if (key == "size") return MusicSort::SortField::FileSize;
    if (key == "track") return MusicSort::SortField::TrackNumber;
    return MusicSort::SortField::FileName;
}

void sortRows(std::vector<FilesListing::Row> &rows, const FilesListingRequest &request)
{
    if (request.sortKey.empty() || request.sortKey == "name") {
        std::stable_sort(rows.begin(), rows.end(),
            [descending = request.descending](const FilesListing::Row &a, const FilesListing::Row &b) {
                const int order = muzaiten::native::compareCollate(a.track.filename, b.track.filename);
                if (order != 0) return descending ? order > 0 : order < 0;
                return a.track.path < b.track.path;
            });
        return;
    }
    const auto less = MusicSort::makeComparator<Track>(sortFieldFor(request.sortKey),
        request.descending ? MusicSort::SortDirection::Descending : MusicSort::SortDirection::Ascending, false);
    std::stable_sort(rows.begin(), rows.end(), [&less](const FilesListing::Row &a, const FilesListing::Row &b) {
        return less(a.track, b.track);
    });
}

int yearOf(const Track &track)
{
    for (const std::string *date : {&track.originalDate, &track.date}) {
        if (date->size() < 4) continue;
        int year = 0;
        for (std::size_t i = 0; i < 4; ++i) {
            const char ch = (*date)[i];
            if (ch < '0' || ch > '9') {
                year = 0;
                break;
            }
            year = year * 10 + (ch - '0');
        }
        if (year > 0) return year;
    }
    return 0;
}

// The value every row shares, or a default-constructed one when any row differs.
template <class Get>
auto agreedValue(const std::vector<FilesListing::Row> &rows, Get get)
{
    using Value = std::remove_cvref_t<decltype(get(rows.front().track))>;
    if (rows.empty()) return Value{};
    const Value first = get(rows.front().track);
    const bool agreed = std::ranges::all_of(rows, [&](const FilesListing::Row &row) {
        return get(row.track) == first;
    });
    if (!agreed) return Value{};
    return first;
}

FilesListing::Summary summarize(const FilesListing &listing)
{
    FilesListing::Summary summary;
    const auto &rows = listing.tracks;
    std::int64_t ratingTotal = 0;
    std::int64_t rated = 0;
    for (const auto &row : rows) {
        summary.durationMs += std::max<std::int64_t>(row.track.durationMs, 0);
        summary.sizeBytes += std::max<std::int64_t>(row.track.fileSize, 0);
        if (row.inLibrary) ++summary.inLibraryCount;
        if (row.track.effectiveRating0To100 >= 0) {
            ratingTotal += row.track.effectiveRating0To100;
            ++rated;
        }
    }
    if (rated > 0) {
        summary.averageRating =
            std::round(static_cast<double>(ratingTotal) * 10.0 / static_cast<double>(rated)) / 10.0;
    }
    if (!rows.empty()) {
        summary.representativePath = rows.front().track.path;
    } else {
        for (const auto &directory : listing.directories) {
            if (directory.representativePath.empty()) continue;
            summary.representativePath = directory.representativePath;
            break;
        }
    }
    summary.title = agreedValue(rows, [](const Track &t) { return t.albumTitle; });
    summary.artist = agreedValue(rows, [](const Track &t) { return t.albumArtistName; });
    if (summary.artist.empty()) summary.artist = agreedValue(rows, [](const Track &t) { return t.artistName; });
    summary.codec = agreedValue(rows, [](const Track &t) { return t.codec; });
    summary.year = agreedValue(rows, yearOf);
    summary.sampleRateHz = agreedValue(rows, [](const Track &t) { return t.sampleRateHz; });
    summary.bitDepth = agreedValue(rows, [](const Track &t) { return t.bitDepth; });
    return summary;
}

// Digests fields in batches. Each field ends in a separator that cannot occur in
// a path or a number, so adjacent fields never run together.
class ListingDigest {
public:
    ListingDigest() { m_buffer.reserve(kBatch + 4096); }

    void text(std::string_view value)
    {
        m_buffer.append(value);
        m_buffer.push_back('\0');
        if (m_buffer.size() >= kBatch) flush();
    }

    void number(std::int64_t value) { text(std::to_string(value)); }

    std::string finish()
    {
        flush();
        return m_hash.finalizeHex();
    }

private:
    static constexpr std::size_t kBatch = 64 * 1024;

    void flush()
    {
        m_hash.update(std::string_view(m_buffer));
        m_buffer.clear();
    }

    std::string m_buffer;
    muzaiten::native::Sha256Hasher m_hash;
};

std::string listingKey(const FilesListingRequest &request, const FilesListing &listing)
{
    ListingDigest digest;
    digest.text(request.cacheKey());
    digest.number(listing.offline);
    digest.number(listing.catalogueKnown);
    for (const auto &directory : listing.directories) {
        digest.text("d");
        digest.text(directory.path);
        digest.number(directory.trackCount.value_or(-1));
        digest.text(directory.representativePath);
    }
    for (const auto &file : listing.otherFiles) {
        digest.text("f");
        digest.text(file.path);
        digest.number(file.size);
        digest.number(file.mtime);
    }
    for (const auto &row : listing.tracks) {
        const Track &track = row.track;
        digest.text("t");
        digest.text(track.path);
        digest.number(track.fileSize);
        digest.number(track.fileMtime);
        digest.number(track.durationMs);
        digest.number(track.effectiveRating0To100);
        digest.number(track.hasUserRating);
        digest.number(row.inLibrary);
        digest.number(track.localFile ? track.localFile->placementVersion : 0);
        digest.number(track.trackNumber);
        digest.number(track.discNumber);
        digest.number(track.sampleRateHz);
        digest.number(track.bitrateKbps);
        digest.number(track.bitDepth);
        for (const std::string *field : {&track.title, &track.artistName, &track.albumArtistName,
                                         &track.albumTitle, &track.date, &track.originalDate, &track.codec}) {
            digest.text(*field);
        }
    }
    return digest.finish();
}

std::size_t approximateBytes(const FilesListing &listing)
{
    std::size_t bytes = sizeof(FilesListing) + listing.key.size();
    for (const auto &directory : listing.directories) {
        bytes += sizeof(directory) + directory.name.size() + directory.path.size()
            + directory.representativePath.size();
    }
    for (const auto &file : listing.otherFiles) bytes += sizeof(file) + file.name.size() + file.path.size();
    for (const auto &row : listing.tracks) {
        const Track &t = row.track;
        bytes += sizeof(row) + t.path.size() + t.parentDir.size() + t.filename.size() + t.title.size()
            + t.artistName.size() + t.albumArtistName.size() + t.albumTitle.size() + t.titleSort.size()
            + t.artistSort.size() + t.albumArtistSort.size() + t.albumSort.size() + t.date.size()
            + t.originalDate.size() + t.codec.size() + t.fullMetadataBlob.size();
    }
    for (const auto &root : listing.rootDirectories) bytes += sizeof(root) + root.size();
    return bytes;
}

using ChildIndex = std::unordered_map<std::string, LibraryReader::DirectoryChild>;

ChildIndex indexChildren(LibraryReader::DirectoryCatalogue &catalogue)
{
    ChildIndex children;
    if (!catalogue.childrenKnown) return children;
    children.reserve(catalogue.children.size());
    for (auto &child : catalogue.children) {
        std::string path = child.path;
        children.insert_or_assign(std::move(path), std::move(child));
    }
    return children;
}

FilesListing::Directory directoryRow(std::string name, std::string path, const ChildIndex &children, bool known)
{
    FilesListing::Directory row;
    if (known) {
        const auto child = children.find(path);
        row.trackCount = child != children.end() ? child->second.trackCount : 0;
        if (child != children.end()) row.representativePath = child->second.representativePath;
    }
    row.name = std::move(name);
    row.path = std::move(path);
    return row;
}

FilesListingPtr finish(const FilesListingRequest &request, FilesListing listing)
{
    sortRows(listing.tracks, request);
    listing.summary = summarize(listing);
    listing.key = listingKey(request, listing);
    listing.approximateBytes = approximateBytes(listing);
    return std::make_shared<const FilesListing>(std::move(listing));
}

bool hasRows(const LibraryReader::DirectoryCatalogue &catalogue)
{
    return !catalogue.rows.tracks.empty() || !catalogue.rows.directories.empty();
}

} // namespace

std::string FilesListingRequest::cacheKey() const
{
    std::string key = mode;
    key.push_back('\0');
    key += sortKey;
    key.push_back('\0');
    key += descending ? "desc" : "asc";
    key.push_back('\0');
    key += showUnsupported ? "all" : "audio";
    key.push_back('\0');
    key += directory;
    return key;
}

FilesListingPtr listFilesInCatalogue(const FilesListingRequest &request,
                                     LibraryReader::DirectoryCatalogue catalogue, bool offline)
{
    FilesListing listing;
    listing.catalogueKnown = true;
    listing.offline = offline;
    const ChildIndex children = indexChildren(catalogue);
    listing.directories.reserve(catalogue.rows.directories.size());
    for (auto &path : catalogue.rows.directories) {
        std::string name = fileName(path);
        if (name.empty()) name = path;
        listing.directories.push_back(
            directoryRow(std::move(name), std::move(path), children, catalogue.childrenKnown));
    }
    listing.tracks.reserve(catalogue.rows.tracks.size());
    for (auto &track : catalogue.rows.tracks) listing.tracks.push_back({std::move(track), true});
    listing.rootDirectories = std::move(catalogue.rows.rootDirectories);
    return finish(request, std::move(listing));
}

FilesListingPtr listFilesOnDisk(const FilesListingRequest &request,
                                LibraryReader::DirectoryCatalogue catalogue, bool catalogueKnown)
{
    DiskRead disk = readDirectory(request.directory);
    if (!disk.isDirectory || !disk.complete) {
        if (catalogueKnown && hasRows(catalogue))
            return listFilesInCatalogue(request, std::move(catalogue), /*offline=*/true);
        FilesListing none;
        (disk.isDirectory ? none.unreadable : none.missing) = true;
        return std::make_shared<const FilesListing>(std::move(none));
    }

    FilesListing listing;
    listing.catalogueKnown = catalogueKnown;
    const ChildIndex children = indexChildren(catalogue);
    std::unordered_map<std::string, Track> known;
    known.reserve(catalogue.rows.tracks.size());
    for (auto &track : catalogue.rows.tracks) {
        std::string path = track.path;
        known.insert_or_assign(std::move(path), std::move(track));
    }
    for (DiskEntry &entry : disk.entries) {
        if (entry.isDirectory) {
            listing.directories.push_back(directoryRow(
                std::move(entry.name), std::move(entry.path), children, catalogue.childrenKnown));
            continue;
        }
        if (!LibraryScanner::isSupportedAudioFile(entry.path)) {
            if (request.showUnsupported) {
                listing.otherFiles.push_back(
                    {std::move(entry.name), std::move(entry.path), entry.size, entry.mtime});
            }
            continue;
        }
        FilesListing::Row row;
        const auto recorded = known.find(entry.path);
        row.inLibrary = recorded != known.end();
        // A file that changed since its scan may hold another recording, so only
        // its place in the library is known until the next one.
        if (row.inLibrary && unchangedSinceScan(recorded->second, entry)) {
            row.track = std::move(recorded->second);
        } else {
            row.track.parentDir = request.directory;
            row.track.title = completeBaseName(entry.path);
            row.track.codec = suffixLower(entry.path);
            row.track.filename = std::move(entry.name);
            row.track.path = std::move(entry.path);
        }
        row.track.fileSize = entry.size;
        row.track.fileMtime = entry.mtime;
        listing.tracks.push_back(std::move(row));
    }
    return finish(request, std::move(listing));
}

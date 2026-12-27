#pragma once

#include "core/Track.h"
#include "runtime/LibraryReader.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

// What a files-list request asks for, apart from its page.
struct FilesListingRequest {
    std::string mode;
    std::string directory;
    std::string sortKey;
    bool descending = false;
    bool showUnsupported = false;

    // Identifies the request among held snapshots.
    std::string cacheKey() const;
};

// One complete, sorted directory listing. Immutable once built, so pages can be
// cut from it while another thread builds the next one.
struct FilesListing {
    struct Directory {
        std::string name;
        std::string path;
        // Unset when the catalogue has no answer for this directory.
        std::optional<int> trackCount;
        std::string representativePath;
    };
    struct OtherFile {
        std::string name;
        std::string path;
        std::int64_t size = 0;
        std::int64_t mtime = 0;
    };
    struct Row {
        Track track;
        bool inLibrary = false;
    };
    // Album fields are set only when every audio file in the directory agrees.
    struct Summary {
        std::int64_t durationMs = 0;
        std::int64_t sizeBytes = 0;
        int inLibraryCount = 0;
        std::string representativePath;
        std::string title;
        std::string artist;
        std::string codec;
        int year = 0;
        int sampleRateHz = 0;
        int bitDepth = 0;
        std::optional<double> averageRating;
    };

    // Covers membership, order and every row field a client shows, so equal keys
    // mean an unchanged listing.
    std::string key;
    std::vector<Directory> directories;
    std::vector<OtherFile> otherFiles;
    std::vector<Row> tracks;
    std::vector<std::string> rootDirectories;
    Summary summary;
    // False when the catalogue could not be read, so membership is unknown.
    bool catalogueKnown = false;
    // The rows come from the catalogue because storage could not be read.
    bool offline = false;
    // Neither storage nor the catalogue has the directory.
    bool missing = false;
    // Storage has the directory but did not list it, and the catalogue has no rows.
    bool unreadable = false;
    std::size_t approximateBytes = 0;
};

using FilesListingPtr = std::shared_ptr<const FilesListing>;

// Reads the directory from disk and merges the catalogue's record of it by path.
// Falls back to that record when the directory cannot be read. Blocks for as long
// as the storage does.
FilesListingPtr listFilesOnDisk(const FilesListingRequest &request,
                                LibraryReader::DirectoryCatalogue catalogue, bool catalogueKnown);

// Lists what the catalogue records, without touching storage.
FilesListingPtr listFilesInCatalogue(const FilesListingRequest &request,
                                     LibraryReader::DirectoryCatalogue catalogue, bool offline);

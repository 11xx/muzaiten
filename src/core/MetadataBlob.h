#pragma once

#include "core/Rating.h"

#include <cstdint>
#include <expected>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

// Complete, format-agnostic metadata captured from an audio file: every text
// tag (including Picard/MusicBrainz and custom tags) plus the technical audio
// properties. Serialized to JSON and zstd-compressed for per-track archival
// storage. Images are intentionally excluded.
namespace MetadataBlob {

struct FullMetadata {
    std::map<std::string, std::vector<std::string>> tags;
    int bitrateKbps = 0;
    int sampleRateHz = 0;
    int channels = 0;
    int bitDepth = 0;  // lossless sample bit depth; 0 = unknown / lossy
    std::string codec;
    bool rawRatingFields = false;  // both rating fields inspected in their native header
    std::optional<std::uint32_t> ratingStream;
    bool ratingWholeStreamFile = false;

    bool operator==(const FullMetadata &) const = default;
};

struct Encoded {
    std::vector<std::uint8_t> data;  // zstd frame of the compact JSON
    std::int64_t rawSize = 0;        // uncompressed JSON length
};

bool isEmpty(const FullMetadata &metadata);

// Compact JSON of the metadata, zstd-compressed (level 3).
Encoded encode(const FullMetadata &metadata);

// Inverse of encode(). rawSize is a hint/fallback; the zstd frame carries its
// own content size and is preferred when available.
FullMetadata decode(std::span<const std::uint8_t> blob, std::int64_t rawSize = 0);

enum class DecodeError { InvalidArchive, TooLarge };

// For consumers that need to distinguish an unreadable archive from empty tags.
std::expected<FullMetadata, DecodeError> decodeChecked(std::span<const std::uint8_t> blob, std::int64_t rawSize,
                                                       std::int64_t maxDecodedBytes);

struct CapturedSummary {
    std::string title;
    std::string artistName;
    std::string albumArtistName;
    std::string albumTitle;
    std::string titleSort;
    std::string artistSort;
    std::string albumArtistSort;
    std::string albumSort;
    std::string date;
    std::string originalDate;
    int trackNumber = 0;
    int trackTotal = 0;
    int discNumber = 0;
    int discTotal = 0;
    int sampleRateHz = 0;
    int bitrateKbps = 0;
    int channels = 0;
    int bitDepth = 0;
    std::string codec;
    int rating0To100 = Rating::unset;
    Rating::Source ratingSource = Rating::Source::None;
    std::string mbArtistId;
    std::string mbAlbumArtistId;
    std::string mbReleaseId;
    std::string mbReleaseGroupId;
    std::string mbRecordingId;
    std::string mbTrackId;
    std::string mbWorkId;
    std::vector<std::string> foldedGenres;
    std::vector<std::string> mediaTags;
};

// Projects display, sort, rating, technical, and MusicBrainz fields directly
// from a decoded MetadataBlob capture without constructing a TagLib PropertyMap.
CapturedSummary summarizeCaptured(const FullMetadata &capture, std::string_view filename);

} // namespace MetadataBlob

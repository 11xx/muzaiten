#include "core/MetadataBlob.h"

#include "core/FileRatingObservation.h"
#include "core/GenreTags.h"
#include "native/Json.h"
#include "native/Utf8.h"

#include <zstd.h>

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstdlib>
#include <initializer_list>
#include <limits>
#include <memory>
#include <string>
#include <string_view>

namespace {

constexpr int kCompressionLevel = 3;

constexpr auto kTagsKey = "tags";
constexpr auto kRawRatingsKey = "rawRatingFields";
constexpr auto kTechKey = "tech";
constexpr auto kBitrateKey = "bitrate";
constexpr auto kSampleRateKey = "sampleRate";
constexpr auto kChannelsKey = "channels";
constexpr auto kBitDepthKey = "bitDepth";
constexpr auto kCodecKey = "codec";

bool equalsAsciiCaseInsensitive(std::string_view a, std::string_view b) noexcept
{
    if (a.size() != b.size()) {
        return false;
    }
    for (std::size_t i = 0; i < a.size(); ++i) {
        unsigned char ca = static_cast<unsigned char>(a[i]);
        unsigned char cb = static_cast<unsigned char>(b[i]);
        if (ca >= 'A' && ca <= 'Z') ca = static_cast<unsigned char>(ca - 'A' + 'a');
        if (cb >= 'A' && cb <= 'Z') cb = static_cast<unsigned char>(cb - 'A' + 'a');
        if (ca != cb) {
            return false;
        }
    }
    return true;
}

bool parseStrictInt(std::string_view sv, int &out) noexcept
{
    sv = muzaiten::native::trim(sv);
    if (sv.empty()) {
        return false;
    }
    int parsed = 0;
    const auto [ptr, ec] = std::from_chars(sv.data(), sv.data() + sv.size(), parsed);
    if (ec != std::errc{} || ptr != sv.data() + sv.size()) {
        return false;
    }
    out = parsed;
    return true;
}

bool parseStrictDouble(std::string_view sv, double &out)
{
    sv = muzaiten::native::trim(sv);
    if (sv.empty()) {
        return false;
    }
    std::string copy(sv);
    char *end = nullptr;
    errno = 0;
    const double parsed = std::strtod(copy.c_str(), &end);
    if (errno != 0 || end != copy.c_str() + copy.size() || !std::isfinite(parsed)) {
        return false;
    }
    out = parsed;
    return true;
}

std::string toJson(const MetadataBlob::FullMetadata &metadata)
{
    using muzaiten::native::Json;

    Json tags = Json::object();
    for (const auto &[key, list] : metadata.tags) {
        Json values = Json::array();
        for (const std::string &value : list) {
            values.push_back(value);
        }
        tags[key] = std::move(values);
    }

    Json tech = Json::object();
    tech[kBitrateKey] = metadata.bitrateKbps;
    tech[kSampleRateKey] = metadata.sampleRateHz;
    tech[kChannelsKey] = metadata.channels;
    tech[kBitDepthKey] = metadata.bitDepth;
    tech[kCodecKey] = metadata.codec;

    Json root = Json::object();
    root[kTagsKey] = std::move(tags);
    root[kTechKey] = std::move(tech);
    if (metadata.rawRatingFields)
        root[kRawRatingsKey] = true;
    if (metadata.ratingStream) {
        root["ratingStream"] = static_cast<std::int64_t>(*metadata.ratingStream);
        root["ratingWholeStreamFile"] = metadata.ratingWholeStreamFile;
    }
    return muzaiten::native::dumpJson(root);
}

MetadataBlob::FullMetadata fromJson(const muzaiten::native::Json &root)
{
    MetadataBlob::FullMetadata metadata;
    if (!root.is_object()) {
        return metadata;
    }

    if (const auto *tags = muzaiten::native::getObject(root, kTagsKey)) {
        for (auto it = tags->begin(); it != tags->end(); ++it) {
            std::vector<std::string> values;
            if (it.value().is_array()) {
                values.reserve(it.value().size());
                for (const auto &value : it.value()) {
                    if (value.is_string()) {
                        values.push_back(value.get<std::string>());
                    } else {
                        values.emplace_back();
                    }
                }
            }
            metadata.tags.emplace(it.key(), std::move(values));
        }
    }

    if (const auto *tech = muzaiten::native::getObject(root, kTechKey)) {
        metadata.bitrateKbps = static_cast<int>(muzaiten::native::getInt64(*tech, kBitrateKey, 0));
        metadata.sampleRateHz = static_cast<int>(muzaiten::native::getInt64(*tech, kSampleRateKey, 0));
        metadata.channels = static_cast<int>(muzaiten::native::getInt64(*tech, kChannelsKey, 0));
        metadata.bitDepth = static_cast<int>(muzaiten::native::getInt64(*tech, kBitDepthKey, 0));
        metadata.codec = muzaiten::native::getString(*tech, kCodecKey);
    }
    metadata.rawRatingFields = muzaiten::native::getBool(root, kRawRatingsKey, false);
    const std::int64_t stream = muzaiten::native::getInt64(root, "ratingStream", -1);
    if (stream >= 0 && stream <= static_cast<std::int64_t>(std::numeric_limits<std::uint32_t>::max())) {
        metadata.ratingStream = static_cast<std::uint32_t>(stream);
        metadata.ratingWholeStreamFile = muzaiten::native::getBool(root, "ratingWholeStreamFile", false);
    }
    return metadata;
}

} // namespace

namespace MetadataBlob {

bool isEmpty(const FullMetadata &metadata)
{
    return metadata.tags.empty() && metadata.bitrateKbps == 0 && metadata.sampleRateHz == 0
        && metadata.channels == 0 && metadata.bitDepth == 0 && metadata.codec.empty();
}

namespace {
ZSTD_CCtx *threadCCtx()
{
    thread_local std::unique_ptr<ZSTD_CCtx, decltype(&ZSTD_freeCCtx)> ctx(ZSTD_createCCtx(), &ZSTD_freeCCtx);
    return ctx.get();
}

ZSTD_DCtx *threadDCtx()
{
    thread_local std::unique_ptr<ZSTD_DCtx, decltype(&ZSTD_freeDCtx)> ctx(ZSTD_createDCtx(), &ZSTD_freeDCtx);
    return ctx.get();
}
} // namespace

Encoded encode(const FullMetadata &metadata)
{
    const std::string json = toJson(metadata);

    Encoded encoded;
    encoded.rawSize = static_cast<std::int64_t>(json.size());

    const size_t bound = ZSTD_compressBound(json.size());
    if (bound == 0 || bound > static_cast<size_t>(std::numeric_limits<int>::max())) {
        return {};
    }
    std::vector<std::uint8_t> compressed(bound);
    ZSTD_CCtx *cctx = threadCCtx();
    const size_t written = cctx
        ? ZSTD_compressCCtx(cctx, compressed.data(), bound, json.data(),
                            json.size(), kCompressionLevel)
        : ZSTD_compress(compressed.data(), bound, json.data(),
                        json.size(), kCompressionLevel);
    if (ZSTD_isError(written)) {
        return {};
    }
    compressed.resize(written);
    encoded.data = std::move(compressed);
    return encoded;
}

namespace {

std::expected<std::string, DecodeError> decompress(std::span<const std::uint8_t> blob, std::int64_t rawSize,
                                                   std::int64_t maxDecodedBytes)
{
    if (blob.empty())
        return std::unexpected(DecodeError::InvalidArchive);

    unsigned long long contentSize = ZSTD_getFrameContentSize(blob.data(), blob.size());
    if (contentSize == ZSTD_CONTENTSIZE_ERROR)
        return std::unexpected(DecodeError::InvalidArchive);
    if (contentSize == ZSTD_CONTENTSIZE_UNKNOWN) {
        contentSize = rawSize > 0 ? static_cast<unsigned long long>(rawSize) : 0;
    }
    if (contentSize == 0)
        return std::unexpected(DecodeError::InvalidArchive);
    if (maxDecodedBytes < 0 || contentSize > static_cast<unsigned long long>(maxDecodedBytes)
        || contentSize > static_cast<unsigned long long>(std::numeric_limits<int>::max()))
        return std::unexpected(DecodeError::TooLarge);

    const std::size_t dstSize = static_cast<std::size_t>(contentSize);
    std::string json(dstSize, '\0');
    ZSTD_DCtx *dctx = threadDCtx();
    const size_t written = dctx
        ? ZSTD_decompressDCtx(dctx, json.data(), dstSize, blob.data(), blob.size())
        : ZSTD_decompress(json.data(), dstSize, blob.data(), blob.size());
    if (ZSTD_isError(written))
        return std::unexpected(DecodeError::InvalidArchive);
    json.resize(written);
    return json;
}

} // namespace

FullMetadata decode(std::span<const std::uint8_t> blob, std::int64_t rawSize)
{
    constexpr std::int64_t maxDecodedBytes = 64 * 1024 * 1024;
    const auto json = decompress(blob, rawSize, maxDecodedBytes);
    if (!json) {
        return FullMetadata{};
    }
    const auto parsed = muzaiten::native::parseJson(*json, static_cast<size_t>(maxDecodedBytes));
    return (parsed && parsed->is_object()) ? fromJson(*parsed) : FullMetadata{};
}

std::expected<FullMetadata, DecodeError> decodeChecked(std::span<const std::uint8_t> blob, std::int64_t rawSize,
                                                       std::int64_t maxDecodedBytes)
{
    if (maxDecodedBytes <= 0 || maxDecodedBytes > std::numeric_limits<int>::max()
        || rawSize > maxDecodedBytes
        || blob.size() > ZSTD_compressBound(static_cast<size_t>(maxDecodedBytes)))
        return std::unexpected(DecodeError::TooLarge);
    if (rawSize < 0 || ZSTD_findFrameCompressedSize(blob.data(), blob.size()) != blob.size())
        return std::unexpected(DecodeError::InvalidArchive);
    const auto json = decompress(blob, rawSize, maxDecodedBytes);
    if (!json)
        return std::unexpected(json.error());
    if (rawSize > 0 && static_cast<std::size_t>(rawSize) != json->size())
        return std::unexpected(DecodeError::InvalidArchive);

    const auto parsed = muzaiten::native::parseJson(*json, static_cast<size_t>(maxDecodedBytes));
    if (!parsed || !parsed->is_object())
        return std::unexpected(DecodeError::InvalidArchive);
    const auto &root = *parsed;
    const auto *tags = muzaiten::native::getObject(root, kTagsKey);
    const auto *rawRatings = muzaiten::native::findField(root, kRawRatingsKey);
    if (!tags || (rawRatings != nullptr && !rawRatings->is_boolean()))
        return std::unexpected(DecodeError::InvalidArchive);
    const auto *stream = muzaiten::native::findField(root, "ratingStream");
    const auto *whole = muzaiten::native::findField(root, "ratingWholeStreamFile");
    if (stream != nullptr || whole != nullptr) {
        const auto serial = stream != nullptr ? muzaiten::native::getInt64(*stream) : std::nullopt;
        const bool hasRawRatings = rawRatings != nullptr && rawRatings->is_boolean() && rawRatings->get<bool>();
        if (!hasRawRatings || !serial.has_value() || *serial < 0
            || *serial > static_cast<std::int64_t>(std::numeric_limits<std::uint32_t>::max())
            || whole == nullptr || !whole->is_boolean())
            return std::unexpected(DecodeError::InvalidArchive);
    }
    for (auto it = tags->begin(); it != tags->end(); ++it) {
        if (it.key().empty() || !it.value().is_array())
            return std::unexpected(DecodeError::InvalidArchive);
        for (const auto &value : it.value())
            if (!value.is_string())
                return std::unexpected(DecodeError::InvalidArchive);
    }
    return fromJson(root);
}

CapturedSummary summarizeCaptured(const FullMetadata &capture, std::string_view filename)
{
    const auto findValues = [&](std::string_view key) -> const std::vector<std::string> * {
        const auto exact = capture.tags.find(std::string(key));
        if (exact != capture.tags.end()) return &exact->second;
        for (const auto &[tagKey, list] : capture.tags) {
            if (equalsAsciiCaseInsensitive(tagKey, key)) return &list;
        }
        return nullptr;
    };
    const auto firstOf = [&](std::initializer_list<std::string_view> keys) -> std::string {
        for (const auto key : keys) {
            if (const auto *values = findValues(key); values && !values->empty()) {
                const std::string_view trimmed = muzaiten::native::trim(values->front());
                if (!trimmed.empty()) return std::string(trimmed);
            }
        }
        return {};
    };
    const auto joinList = [](const std::vector<std::string> &values, std::string_view separator) -> std::string {
        std::string out;
        for (const std::string &entry : values) {
            const std::string_view trimmed = muzaiten::native::trim(entry);
            if (trimmed.empty()) continue;
            if (!out.empty()) out.append(separator);
            out.append(trimmed);
        }
        return out;
    };
    const auto joinOf = [&](std::initializer_list<std::string_view> keys, std::string_view separator) -> std::string {
        for (const auto key : keys) {
            if (const auto *values = findValues(key)) {
                std::string joined = joinList(*values, separator);
                if (!joined.empty()) return joined;
            }
        }
        return {};
    };
    const auto rawExact = [&](std::string_view key, std::string_view separator) -> std::string {
        const auto it = capture.tags.find(std::string(key));
        if (it == capture.tags.end()) return {};
        return joinList(it->second, separator);
    };
    const auto firstInt = [&](std::initializer_list<std::string_view> keys) -> int {
        const std::string value = firstOf(keys);
        int parsed = 0;
        return parseStrictInt(value, parsed) ? parsed : 0;
    };
    const auto firstTrackPart = [&](std::initializer_list<std::string_view> keys) -> int {
        const std::string value = firstOf(keys);
        const std::size_t slash = value.find('/');
        const std::string_view first = slash != std::string::npos ? std::string_view(value).substr(0, slash)
                                                                  : std::string_view(value);
        int parsed = 0;
        return parseStrictInt(first, parsed) ? parsed : 0;
    };
    // ID3 and MP4 hold the total in the same field as the number, as in "3/12".
    const auto totalPart = [&](std::initializer_list<std::string_view> totals,
                               std::initializer_list<std::string_view> numbers) -> int {
        if (const int total = firstInt(totals)) return total;
        const std::string value = firstOf(numbers);
        const std::size_t slash = value.find('/');
        int parsed = 0;
        return slash != std::string::npos
                && parseStrictInt(muzaiten::native::trim(std::string_view(value).substr(slash + 1)), parsed)
            ? parsed : 0;
    };
    const auto sortName = [&](std::string_view primaryKey, std::string_view latinKey) -> std::string {
        const std::string primary = firstOf({primaryKey});
        const std::string latin = firstOf({latinKey});
        if (latin.empty() || latin == primary) return primary;
        return primary.empty() ? latin : (primary + ' ' + latin);
    };

    const std::size_t lastDot = filename.rfind('.');
    const std::string suffix = (lastDot != std::string_view::npos && lastDot > 0)
        ? muzaiten::native::toLowerAscii(filename.substr(lastDot + 1))
        : std::string{};
    const std::string baseName = (lastDot != std::string_view::npos)
        ? std::string(filename.substr(0, lastDot))
        : std::string(filename);

    const bool mp4 = capture.codec == "alac" || capture.codec == "aac"
        || suffix == "mp4" || suffix == "m4a" || suffix == "m4b";
    const std::string_view separator = mp4 ? ", " : "; ";

    CapturedSummary out;
    out.title = rawExact("TITLE", separator);
    out.artistName = rawExact("ARTIST", "; ");
    out.albumTitle = rawExact("ALBUM", separator);
    out.date = firstOf({"DATE"});
    out.sampleRateHz = capture.sampleRateHz;
    out.bitrateKbps = capture.bitrateKbps;
    out.channels = capture.channels;
    out.bitDepth = capture.bitDepth;
    out.codec = !capture.codec.empty() ? capture.codec : suffix;

    out.albumArtistName = joinOf({"ALBUMARTIST", "ALBUM ARTIST", "ALBUM_ARTIST"}, "; ");
    if (out.albumArtistName.empty()) out.albumArtistName = out.artistName;

    out.titleSort = sortName("TITLESORT", "TITLESORTEN");
    out.artistSort = sortName("ARTISTSORT", "ARTISTSORTEN");
    out.albumArtistSort = sortName("ALBUMARTISTSORT", "ALBUMARTISTSORTEN");
    out.albumSort = sortName("ALBUMSORT", "ALBUMSORTEN");

    if (const auto exact = muzaiten::observeFileRating(capture).value) {
        out.rating0To100 = *exact;
        out.ratingSource = Rating::Source::MusicBeeCompatible;
    } else {
        const std::string rating = firstOf({"RATING"});
        int parsedVal = 0;
        const bool parsedRating = !rating.empty() && parseStrictInt(rating, parsedVal);
        if (parsedRating) {
            out.rating0To100 = Rating::normalized0To100(parsedVal);
            out.ratingSource = Rating::Source::MusicBeeCompatible;
        }
        if (!parsedRating) {
            const std::string fmps = firstOf({"FMPS_RATING"});
            double fmpsVal = 0.0;
            if (!fmps.empty() && parseStrictDouble(fmps, fmpsVal)) {
                out.rating0To100 = Rating::normalized0To100(static_cast<int>(std::lround(fmpsVal * 100.0)));
                out.ratingSource = Rating::Source::VorbisRating;
            }
        }
    }

    out.trackNumber = firstTrackPart({"TRACKNUMBER", "TRACK"});
    out.trackTotal = totalPart({"TRACKTOTAL", "TOTALTRACKS"}, {"TRACKNUMBER", "TRACK"});
    out.discNumber = firstTrackPart({"DISCNUMBER", "DISC"});
    out.discTotal = totalPart({"DISCTOTAL", "TOTALDISCS"}, {"DISCNUMBER", "DISC"});
    out.originalDate = firstOf({"ORIGINALDATE", "ORIGINALYEAR"});

    out.mbArtistId = firstOf({"MUSICBRAINZ_ARTISTID"});
    out.mbAlbumArtistId = firstOf({"MUSICBRAINZ_ALBUMARTISTID"});
    out.mbReleaseId = firstOf({"MUSICBRAINZ_ALBUMID", "MUSICBRAINZ_RELEASEID"});
    out.mbReleaseGroupId = firstOf({"MUSICBRAINZ_RELEASEGROUPID"});
    out.mbRecordingId = firstOf({"MUSICBRAINZ_TRACKID", "MUSICBRAINZ_RECORDINGID"});
    out.mbTrackId = firstOf({"MUSICBRAINZ_RELEASETRACKID"});
    out.mbWorkId = firstOf({"MUSICBRAINZ_WORKID"});

    const std::vector<std::string> displayGenres = GenreTags::fromMetadata(capture);
    out.foldedGenres.reserve(displayGenres.size());
    for (const std::string &genre : displayGenres) {
        const std::string folded = GenreTags::folded(genre);
        if (!folded.empty() && std::ranges::find(out.foldedGenres, folded) == out.foldedGenres.end()) {
            out.foldedGenres.push_back(folded);
        }
    }
    for (const auto &[tagKey, list] : capture.tags) {
        if (equalsAsciiCaseInsensitive(tagKey, "MEDIA")) {
            for (const std::string &entry : list) {
                const std::string_view trimmed = muzaiten::native::trim(entry);
                if (!trimmed.empty()) out.mediaTags.emplace_back(trimmed);
            }
        }
    }

    if (out.title.empty()) out.title = baseName;
    if (out.albumTitle.empty()) out.albumTitle = "[unknown album]";
    if (out.artistName.empty()) out.artistName = "[unknown artist]";
    if (out.albumArtistName.empty()) out.albumArtistName = out.artistName;
    return out;
}

} // namespace MetadataBlob

#include "search/SearchRecord.h"

#include <algorithm>
#include <atomic>
#include <system_error>
#include <thread>
#include <vector>

namespace Search {

SearchRecord recordFromTrack(const Track &track)
{
    SearchRecord record;
    record.path = track.path;
    record.filename = track.filename;
    record.title = track.title;
    record.artistName = track.artistName;
    record.albumArtistName = track.albumArtistName;
    record.albumTitle = track.albumTitle;
    record.date = track.date;
    record.durationMs = track.durationMs;
    record.sampleRateHz = track.sampleRateHz;
    record.bitrateKbps = track.bitrateKbps;
    record.channels = track.channels;
    record.codec = track.codec;
    record.bitDepth = track.bitDepth;
    record.trackNumber = track.trackNumber;
    record.discNumber = track.discNumber;
    record.fileSize = track.fileSize;
    record.fileMtime = track.fileMtime;
    record.localFile = track.localFile;
    record.localCatalogue = track.localCatalogue;
    record.titleSort = track.titleSort;
    record.artistSort = track.artistSort;
    record.albumArtistSort = track.albumArtistSort;
    record.albumSort = track.albumSort;
    record.rating0To100 = track.effectiveRating0To100;
    return record;
}

Track trackFromRecord(const SearchRecord &record)
{
    Track track;
    track.path = record.path;
    track.filename = record.filename;
    track.title = record.title;
    track.artistName = record.artistName;
    track.albumArtistName = record.albumArtistName;
    track.albumTitle = record.albumTitle;
    track.date = record.date;
    track.durationMs = record.durationMs;
    track.sampleRateHz = record.sampleRateHz;
    track.bitrateKbps = record.bitrateKbps;
    track.channels = record.channels;
    track.codec = record.codec;
    track.bitDepth = record.bitDepth;
    track.trackNumber = record.trackNumber;
    track.discNumber = record.discNumber;
    track.fileSize = record.fileSize;
    track.fileMtime = record.fileMtime;
    track.localFile = record.localFile;
    track.localCatalogue = record.localCatalogue;
    track.mpdCatalogue = (record.source == TrackSource::Mpd);
    const std::size_t separator = record.path.rfind('/');
    if (separator != std::string::npos) track.parentDir = record.path.substr(0, separator);
    track.effectiveRating0To100 = track.rating0To100 = record.rating0To100;
    return track;
}

std::string foldGenres(std::string_view genres)
{
    std::string out;
    for (std::size_t start = 0; start < genres.size();) {
        const std::size_t end = std::min(genres.find(Fold::kSegmentSeparator, start), genres.size());
        if (end > start) {
            if (!out.empty()) out.push_back(Fold::kSegmentSeparator);
            out += Fold::foldSegments(genres.substr(start, end - start));
        }
        start = end + 1;
    }
    return out;
}

void foldRecordBatch(std::vector<SearchRecord> &records, StringInternPool *pool)
{
    constexpr std::size_t kClaim = 32;
    constexpr std::size_t kMinPerThread = 128;
    const std::size_t count = records.size();
    const int hwThreads = static_cast<int>(std::max(1u, std::thread::hardware_concurrency()));
    const std::size_t cores = static_cast<std::size_t>(std::clamp(hwThreads - 1, 1, 12));
    const std::size_t workers = std::clamp<std::size_t>(count / kMinPerThread, 1, cores);

    SearchRecord *const data = records.data();
    std::atomic<std::size_t> next{0};
    const auto foldClaims = [data, count, &next] {
        for (std::size_t lo = next.fetch_add(kClaim, std::memory_order_relaxed); lo < count;
             lo = next.fetch_add(kClaim, std::memory_order_relaxed)) {
            const std::size_t hi = std::min(count, lo + kClaim);
            for (std::size_t i = lo; i < hi; ++i) foldRecordFields(data[i]);
        }
    };
    {
        std::vector<std::jthread> threads;
        threads.reserve(workers - 1);
        for (std::size_t w = 1; w < workers; ++w) {
            try {
                threads.emplace_back(foldClaims);
            } catch (const std::system_error &) {
                break;
            }
        }
        foldClaims();
    }

    if (pool) {
        for (std::size_t i = 0; i < count; ++i) internRecordNorms(data[i], *pool);
    }
}

} // namespace Search

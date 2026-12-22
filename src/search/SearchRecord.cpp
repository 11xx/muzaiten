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
    const auto separator = record.path.lastIndexOf(u'/');
    if (separator >= 0) track.parentDir = record.path.left(separator);
    track.effectiveRating0To100 = track.rating0To100 = record.rating0To100;
    return track;
}


void foldRecordBatch(QVector<SearchRecord> &records, QHash<QString, QString> *pool)
{
    // Workers claim short runs of records in turn, so a stretch of costly
    // scripts (Han readings, say) cannot leave one worker behind while the
    // others idle. Leave a core for the GUI and audio threads, as the index
    // scan does, and stay serial where spawning would not pay off.
    constexpr qsizetype kClaim = 32;
    constexpr qsizetype kMinPerThread = 128;
    const qsizetype count = records.size();
    const int hwThreads = static_cast<int>(std::max(1u, std::thread::hardware_concurrency()));
    const qsizetype cores = std::clamp(hwThreads - 1, 1, 12);
    const qsizetype workers = std::clamp<qsizetype>(count / kMinPerThread, 1, cores);

    SearchRecord *const data = records.data(); // detaches before any worker reads
    std::atomic<qsizetype> next{0};
    const auto foldClaims = [data, count, &next] {
        for (qsizetype lo = next.fetch_add(kClaim, std::memory_order_relaxed); lo < count;
             lo = next.fetch_add(kClaim, std::memory_order_relaxed)) {
            const qsizetype hi = std::min(count, lo + kClaim);
            for (qsizetype i = lo; i < hi; ++i) foldRecordFields(data[i]);
        }
    };
    {
        // jthread joins started workers on scope exit; if spawning fails,
        // keep started workers running and drain the remaining claims here.
        std::vector<std::jthread> threads;
        threads.reserve(static_cast<std::size_t>(workers - 1));
        for (qsizetype w = 1; w < workers; ++w) {
            try {
                threads.emplace_back(foldClaims);
            } catch (const std::system_error &) {
                break;
            }
        }
        foldClaims();
    }

    if (pool) {
        for (qsizetype i = 0; i < count; ++i) internRecordNorms(data[i], *pool);
    }
}

} // namespace Search

#pragma once

// Lightweight per-track record held in the in-memory search index.

#include "core/Track.h"
#include "search/fold/Fold.h"

#include <cstdint>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace Search {

enum class TrackSource { Local, Mpd };

struct SearchRecord {
    // display (original case)
    std::string title;
    std::string artistName;
    std::string albumArtistName;
    std::string albumTitle;
    std::string date;        // year string, e.g. "2024" or "2024-03-15"
    std::string filename;    // basename only, e.g. "01 So What.flac"
    std::string path;        // full path or MPD URI

    // sort/reading names (raw; folded into the norms below)
    std::string titleSort;
    std::string artistSort;
    std::string albumArtistSort;
    std::string albumSort;
    std::string genres;      // separated by Fold::kSegmentSeparator

    // normalized for case-insensitive matching (folded)
    std::string normTitle;
    std::string normArtist;
    std::string normAlbumArtist;
    std::string normAlbum;
    std::string normFilename;
    std::string normPath;

    // folded genres, each followed by its readings (Fold::kSegmentSeparator)
    std::string normGenres;

    // numeric / short-string tokens
    std::int64_t durationMs = 0;
    int rating0To100 = -1;   // effective rating; -1 = unset
    int sampleRateHz = 0;
    int bitrateKbps = 0;
    int channels = 0;
    int bitDepth = 0;
    std::string codec;

    // ordering helpers (used by the ranking layer / MusicSort)
    int trackNumber = 0;
    int discNumber = 0;
    std::int64_t fileMtime = 0;
    std::int64_t fileSize = 0;

    TrackSource source = TrackSource::Local;
    std::optional<LocalFileIdentity> localFile;
    std::optional<LocalCatalogueIdentity> localCatalogue;
};

SearchRecord recordFromTrack(const Track &track);
Track trackFromRecord(const SearchRecord &record);

// Folds a list of genres whose members and result share kSegmentSeparator.
std::string foldGenres(std::string_view genres);

inline void foldRecordFields(SearchRecord &rec)
{
    const auto foldField = [](std::string_view text, std::string_view reading) {
        std::string f = Fold::foldSegments(text);
        if (!reading.empty()) {
            const std::string fr = Fold::foldSegments(reading);
            if (!fr.empty() && fr != f) {
                f.push_back(Fold::kSegmentSeparator);
                f += fr;
            }
        }
        return f;
    };
    rec.normTitle       = foldField(rec.title, rec.titleSort);
    rec.normArtist      = foldField(rec.artistName, rec.artistSort);
    rec.normAlbumArtist = foldField(rec.albumArtistName, rec.albumArtistSort);
    rec.normAlbum       = foldField(rec.albumTitle, rec.albumSort);
    rec.normFilename    = Fold::foldSegments(rec.filename);
    rec.normPath        = Fold::foldSegments(rec.path);
    rec.normGenres      = foldGenres(rec.genres);
    rec.titleSort.clear();
    rec.artistSort.clear();
    rec.albumArtistSort.clear();
    rec.albumSort.clear();
    rec.genres.clear();
}

// Note: std::string is not copy-on-write, so interning is a lightweight no-op
// kept for API parity (interning of deduplicated strings happens in
// CatalogueSnapshot's string pool).
using StringInternPool = std::unordered_map<std::string, std::string>;

inline void internRecordNorms(SearchRecord &rec, StringInternPool &pool)
{
    (void)rec;
    (void)pool;
}

inline void foldRecordNorms(SearchRecord &rec, StringInternPool *pool = nullptr)
{
    foldRecordFields(rec);
    if (pool) {
        internRecordNorms(rec, *pool);
    }
}

void foldRecordBatch(std::vector<SearchRecord> &records, StringInternPool *pool = nullptr);

} // namespace Search

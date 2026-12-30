#pragma once

// Playlist import: turns external playlist text into neutral ImportEntry rows
// that the matcher (PlaylistMatcher) resolves against the library. Pure
// parsing, no I/O beyond reading the given file, offline-testable.
//
// Accepted inputs:
//  - Plain text: one entry per line. Tolerates "Artist - Title",
//    "NN. Artist - Title", "Title - Artist" (en/em dashes), stray whitespace.
//  - M3U/M3U8: "#EXTINF:secs,Artist - Title" + path lines. The path is kept as
//    directPath so the matcher can resolve by path before falling back to text.
//  - CSV: our own export columns (ordinal,title,artist,album,duration_ms,path,
//    status,query,comment) or any csv with a header naming title/artist columns.
//  - JSONL: the canonical interchange format (docs/internals/playlist-import-jsonl.md), one
//    JSON object per line, with an optional leading {"playlist":{...}} header.

#include <atomic>
#include <cstdint>
#include <string>
#include <vector>

namespace PlaylistImport {

struct ImportEntry {
    std::string rawLine;     // original input line (trimmed), kept for display/debug
    std::string title;       // guessed title (may be the whole line)
    std::string artist;      // guessed artist; empty when the line had no separator
    std::string album;       // only from csv/jsonl
    std::string directPath;  // m3u/csv/jsonl path; matcher tries this before text matching
    std::int64_t durationMs = 0;  // from EXTINF/csv/jsonl; tiebreaker for matching
    std::int64_t addedAt = 0;     // JSONL source playlist-add time, epoch seconds; 0 when unknown
    std::string externalId;  // service id/url (e.g. YouTube video id); not matched on yet
    std::string comment;     // jsonl free-form note; carried onto the playlist item
};

// Optional playlist-level metadata from a JSONL leading header line. When
// `present`, the import can create/name the target playlist from it.
struct ImportHeader {
    bool present = false;
    std::string name;
    std::string comment;
};

enum class Format { Auto, PlainText, M3U, Csv, Jsonl };

// Parse pasted/loaded text. Auto detection: leading "#EXTM3U"/"#EXTINF" -> M3U; a
// first content line starting with "{" -> JSONL; a first line that looks like a csv
// header with title/artist columns -> Csv; otherwise plain text. When `outHeader`
// is non-null and a JSONL playlist header is present, it is reported there.
// A set cancellation flag stops parsing between lines and returns no entries.
std::vector<ImportEntry> parse(const std::string &text, Format format = Format::Auto,
                               ImportHeader *outHeader = nullptr,
                               const std::atomic_bool *cancelled = nullptr);

Format detectFormat(const std::string &text);

// The format a file's extension selects (.m3u/.m3u8, .csv, .jsonl/.ndjson);
// Auto for any other extension, which leaves the choice to content detection.
Format formatForPath(const std::string &filePath);

// Reads the file (utf-8) and parses it in the format formatForPath() selects.
std::vector<ImportEntry> parseFile(const std::string &filePath, std::string *errorOut = nullptr,
                                   ImportHeader *outHeader = nullptr);

// Split one free-text line into artist/title guesses. Exposed for tests.
ImportEntry parseLine(const std::string &line);

// Lowercase, strip diacritics and punctuation, collapse whitespace: the
// normal form used to build match queries.
std::string normalizeForMatch(const std::string &text);

// normalizeForMatch + noise removal: parenthesized/bracketed segments that are
// just packaging ("(Official Video)", "[Remastered 2011]", "(feat. X)" ...) and
// a trailing "feat./ft. ..." tail.
std::string stripTitleNoise(const std::string &title);

} // namespace PlaylistImport

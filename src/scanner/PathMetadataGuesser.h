#pragma once

#include <string>
#include <string_view>

// Transient, best-effort guesser that derives artist/album/title/track from a
// file's path while its real tags are still pending the background metadata fill.
// It is deliberately a separate, self-contained module (no DB, no UI) that the
// scanner only opts into: removing it and its one call site reverts to plain,
// directory-view-only placeholders.
//
// The string-splitting and clean-up heuristics are adapted from the MIT-licensed
// Web Scrobbler (separator list + first-separator split) and Metadata Filter
// (trim/clean-up filter rules) projects, the same parsers credited by Pano
// Scrobbler. See https://github.com/web-scrobbler/web-scrobbler and
// https://github.com/web-scrobbler/metadata-filter.
struct GuessedMetadata {
    std::string artist;
    std::string albumArtist;
    std::string album;
    std::string title;
    int trackNumber = 0;

    bool isEmpty() const { return artist.empty() && album.empty() && title.empty(); }
};

namespace PathMetadataGuesser {

// Guess metadata for filePath relative to libraryRoot (used to scope how many of
// the parent directories are "Artist"/"Album"). Both should be absolute paths.
GuessedMetadata guess(std::string_view filePath, std::string_view libraryRoot);

} // namespace PathMetadataGuesser

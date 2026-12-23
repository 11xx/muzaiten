#pragma once

#include <string>
#include <string_view>

struct Track;

// Display-string helpers coupled to Track: the title/artist/year fallbacks the
// track-list views (queue, library table, file explorer) all need. Kept in one
// place so every view resolves them identically.
namespace trackdisplay {

// Track title, falling back to the filename's base name (then the raw filename or
// path) when the title tag is blank.
std::string title(const Track &track);

// The artist to show: album artist when set, otherwise the track artist.
std::string artist(const Track &track);

// Four-character display year, taken from originalDate, then date. Empty if both
// are blank.
std::string year(const Track &track);

// Normalizes a raw date string to ISO-8601 form (YYYY-MM-DD, falling back to
// YYYY-MM or YYYY when only partial precision is available).
std::string isoDate(std::string_view raw);

// Full display date in ISO-8601 form (YYYY-MM-DD, YYYY-MM, or YYYY), preferring
// originalDate over date and upgrading a year-only originalDate when date has
// fuller precision in the same year.
std::string displayDate(std::string_view originalDate, std::string_view date);

// Full display date in ISO-8601 form (YYYY-MM-DD, YYYY-MM, or YYYY), taken from
// the same originalDate -> date preference as year().
std::string date(const Track &track);

} // namespace trackdisplay

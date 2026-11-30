#pragma once

#include <QString>

struct Track;

// Display-string helpers coupled to Track: the title/artist/year fallbacks the
// track-list views (queue, library table, file explorer) all need. Kept in one
// place so every view resolves them identically — e.g. a blank title always
// falls back to the filename base, never to an empty cell in one view and the
// path in another.
namespace trackdisplay {

// Track title, falling back to the filename's base name (then the raw filename or
// path) when the title tag is blank.
QString title(const Track &track);

// The artist to show: album artist when set, otherwise the track artist.
QString artist(const Track &track);

// Four-character display year, taken from originalDate, then date. Empty if both
// are blank. Returned as a string so callers can render it or .toInt() it.
QString year(const Track &track);

// Normalizes a raw date string to ISO-8601 form (YYYY-MM-DD, falling back to
// YYYY-MM or YYYY when only partial precision is available).
QString isoDate(const QString &raw);

// Full display date in ISO-8601 form (YYYY-MM-DD, YYYY-MM, or YYYY), preferring
// originalDate over date and upgrading a year-only originalDate when date has
// fuller precision in the same year.
QString displayDate(const QString &originalDate, const QString &date);

// Full display date in ISO-8601 form (YYYY-MM-DD, YYYY-MM, or YYYY), taken from
// the same originalDate -> date preference as year().
QString date(const Track &track);

} // namespace trackdisplay

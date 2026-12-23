#pragma once

#include <cstdint>
#include <string>
#include <string_view>

// Small, dependency-free helpers for turning machine quantities into the compact
// human strings the UI shows, and back. Kept generic (no Track/widget coupling)
// so any view or settings dialog can reuse them.
namespace humanquantity {

// Compact track duration for display: "m:ss" (minutes are not capped at 59, to
// preserve the long-standing display). Empty string for non-positive input.
std::string formatDuration(std::int64_t ms);

// Clock form that rolls into hours: "m:ss" under an hour, "h:mm:ss" at/over one.
// For long items (history listens, podcasts) this reads better than uncapped
// minutes. Empty string for non-positive input.
std::string formatClock(std::int64_t ms);

// Parse a colon-separated clock string ("ss", "m:ss", "h:mm:ss") to
// milliseconds. Blank components count as zero; returns 0 for empty input.
std::int64_t parseDuration(std::string_view text);

// Human file size with binary units (e.g. "4.3 MB"). Empty for non-positive input.
std::string formatSize(std::int64_t bytes);

} // namespace humanquantity

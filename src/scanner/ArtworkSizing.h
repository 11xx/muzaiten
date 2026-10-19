#pragma once

#include <QtTypes>

#include <algorithm>
#include <array>
#include <cmath>

// Cover sizes and the artwork cache budget, as pure functions of their inputs.
namespace ArtworkSizing {

// Square pixel sizes covers are rendered at for views that draw them at a
// variable size. Neighbouring zoom steps round to the same size, so they
// share cache entries.
inline constexpr std::array<int, 11> kLadder{128, 192, 256, 384, 512, 768, 1024, 1536, 2048, 3072, 4096};

inline constexpr int kMinCoverSize = 128;
inline constexpr int kMaxCoverSize = 4096;
inline constexpr int kDefaultNowPlayingSize = 1024;

// The smallest ladder size that draws a cover of logicalPixels at
// devicePixelRatio, upscaling it by at most 1/16.
inline int ladderSize(double logicalPixels, double devicePixelRatio)
{
    const double ratio = devicePixelRatio > 0.0 ? devicePixelRatio : 1.0;
    const double device = logicalPixels * ratio;
    for (const int size : kLadder) {
        if (size * 17.0 >= device * 16.0) return size;
    }
    return kLadder.back();
}

// Mean PNG bytes per pixel assumed for a size the cache holds too few covers
// of: real covers rendered at 1024 px measured 1.24, and the same photographs
// encode 10-40% denser per pixel at 128-256 px.
inline constexpr double kEstimatedPngBytesPerPixel = 1.5;
// Covers at one size the cache must hold before their mean replaces the estimate.
inline constexpr qint64 kMeasuredSampleMinimum = 50;
// Now-playing covers kept besides the grid: about a week of listening at
// nine albums a day, so returning to a recent album shows its art at once.
inline constexpr qint64 kRecentNowPlayingCovers = 64;
// Room above the library's grid covers for superseded source revisions, a
// view drawing at a neighbouring ladder size, and covers larger than the mean.
inline constexpr double kHeadroom = 1.25;
// The budget never exceeds this fraction of the space available to the cache.
inline constexpr qint64 kFreeSpaceDivisor = 4;
inline constexpr qint64 kMinimumBudgetBytes = 64LL * 1024 * 1024;
inline constexpr qint64 kMiB = 1024LL * 1024;

struct SizeSample {
    qint64 covers = 0;
    qint64 bytes = 0;
};

struct BudgetInputs {
    qint64 albumCount = 0;
    int gridSize = 256;
    SizeSample grid;          // covers the cache holds at gridSize
    int nowPlayingSize = kDefaultNowPlayingSize;
    SizeSample nowPlaying;    // covers the cache holds at nowPlayingSize
    // Free space on the cache volume plus the cache's own payload; negative when unknown.
    qint64 availableBytes = -1;
};

struct Recommendation {
    qint64 bytes = 0;
    qint64 gridCoverBytes = 0;
    bool gridMeasured = false;
    qint64 unboundedBytes = 0;
    bool limitedByFreeSpace = false;
};

// Mean PNG bytes of one cover at size: measured from sample when it is large
// enough, otherwise estimated from the pixel area.
inline qint64 coverBytes(int size, const SizeSample &sample, bool *measured = nullptr)
{
    const bool enough = sample.covers >= kMeasuredSampleMinimum && sample.bytes > 0;
    if (measured != nullptr) *measured = enough;
    if (enough) return (sample.bytes + sample.covers - 1) / sample.covers;
    return static_cast<qint64>(std::ceil(kEstimatedPngBytesPerPixel * size * size));
}

inline qint64 roundUpToMiB(qint64 bytes)
{
    return (bytes + kMiB - 1) / kMiB * kMiB;
}

// Every album's grid cover, plus recent now-playing art, plus headroom; at
// least kMinimumBudgetBytes, and never above 1/kFreeSpaceDivisor of the
// available space.
inline Recommendation recommendBudget(const BudgetInputs &inputs)
{
    Recommendation result;
    result.gridCoverBytes = coverBytes(inputs.gridSize, inputs.grid, &result.gridMeasured);
    const qint64 nowPlayingBytes = coverBytes(inputs.nowPlayingSize, inputs.nowPlaying);
    const double albums = static_cast<double>(std::max<qint64>(0, inputs.albumCount));
    const double grid = albums * static_cast<double>(result.gridCoverBytes) * kHeadroom;
    const double total = grid + static_cast<double>(kRecentNowPlayingCovers * nowPlayingBytes);
    result.unboundedBytes = std::max(kMinimumBudgetBytes, roundUpToMiB(static_cast<qint64>(std::ceil(total))));
    result.bytes = result.unboundedBytes;
    if (inputs.availableBytes >= 0) {
        const qint64 bound = inputs.availableBytes / kFreeSpaceDivisor / kMiB * kMiB;
        if (result.bytes > bound) {
            result.bytes = bound;
            result.limitedByFreeSpace = true;
        }
    }
    return result;
}

} // namespace ArtworkSizing

#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>

// Cover sizes, canonical rendition tiers, and artwork cache budgets,
// as pure functions of their inputs (Qt-free).
namespace ArtworkSizing {

// Use long long (64-bit signed, matching Qt's qint64 on all LP64/LLP64 ABIs)
// so this header stays Qt-free while remaining type-identical to qint64 callers.
using Int64 = long long;
static_assert(sizeof(Int64) == 8);

// Canonical display-cache rendition tiers plus the Now-Playing hero tier.
inline constexpr std::array<int, 4> kCanonicalTiers{64, 128, 256, 512};
inline constexpr std::array<int, 5> kAllCanonicalTiers{64, 128, 256, 512, 1024};
inline constexpr int kNowPlayingTier = 1024;

// Single shared tier selector: maps any requested pixel size onto the canonical
// rendition tiers {64, 128, 256, 512}, plus 1024 when Now-Playing hero art is
// explicitly allowed.
inline constexpr int canonicalTier(int requestedPx, bool allowNowPlaying1024 = false) noexcept
{
    if (requestedPx <= 64) return 64;
    if (requestedPx <= 128) return 128;
    if (requestedPx <= 256) return 256;
    if (requestedPx <= 512) return 512;
    return allowNowPlaying1024 ? kNowPlayingTier : 512;
}

// Square pixel sizes covers are rendered at for views that draw them at a
// variable size. Neighbouring zoom steps round to the same size, so they
// share cache entries.
inline constexpr std::array<int, 11> kLadder{128, 192, 256, 384, 512, 768, 1024, 1536, 2048, 3072, 4096};

inline constexpr int kMinCoverSize = 64;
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

// Measured average JPEG q90 rendition sizes per canonical tier.
inline constexpr Int64 estimatedTierBytes(int tier) noexcept
{
    switch (canonicalTier(tier, true)) {
    case 64:   return 3LL * 1024;    // ~3 KiB (JPEG q90 4:4:4)
    case 128:  return 7LL * 1024;    // ~7 KiB (JPEG q90 4:4:4)
    case 256:  return 22LL * 1024;   // ~22 KiB (JPEG q90 4:2:0)
    case 512:  return 80LL * 1024;   // ~80 KiB (JPEG q90 4:2:0)
    case 1024: return 192LL * 1024;  // ~192 KiB (~12 MiB for 64 hero covers)
    default:   return 22LL * 1024;
    }
}

// Mean PNG bytes per pixel assumed for a size the cache holds too few covers
// of: real covers rendered at 1024 px measured 1.24, and the same photographs
// encode 10-40% denser per pixel at 128-256 px.
inline constexpr double kEstimatedPngBytesPerPixel = 1.5;
// Covers at one size the cache must hold before their mean replaces the estimate.
inline constexpr Int64 kMeasuredSampleMinimum = 50;
// Now-playing covers kept besides the grid: about a week of listening at
// nine albums a day, so returning to a recent album shows its art at once.
inline constexpr Int64 kRecentNowPlayingCovers = 64;
// Room above the library's grid covers for superseded source revisions, a
// view drawing at a neighbouring ladder size, and covers larger than the mean.
inline constexpr double kHeadroom = 1.25;
// The budget never exceeds this fraction of the space available to the cache.
inline constexpr Int64 kFreeSpaceDivisor = 4;
inline constexpr Int64 kMinimumBudgetBytes = 64LL * 1024 * 1024;
inline constexpr Int64 kAutoBudgetFloorBytes = 128LL * 1024 * 1024;
inline constexpr Int64 kMinFixedBudgetBytes = 64LL * 1024 * 1024;
inline constexpr Int64 kMinVolumeFreeReserveBytes = 1024LL * 1024 * 1024; // 1 GiB
inline constexpr Int64 kMiB = 1024LL * 1024;

inline Int64 roundUpToMiB(Int64 bytes) noexcept
{
    if (bytes <= 0) return 0;
    return (bytes + kMiB - 1) / kMiB * kMiB;
}

// One-dial unified pool budget inputs for ArtworkStore (local + extension pool).
struct PoolBudgetInputs {
    Int64 localAlbumCount = 0;
    int gridTier = 256;
    Int64 recentExtensionBytes30d = 0; // sum of bytes of extension renditions accessed in last 30 days
    Int64 poolBytes = 0;               // current bytes held in the artwork pool
    Int64 volumeFreeBytes = -1;        // free bytes on cache volume; negative when unknown
    Int64 volumeTotalBytes = -1;       // total bytes on cache volume; negative when unknown
    Int64 fixedBudgetBytes = 0;        // 0 = auto mode; >0 = opt-in fixed cap
    Int64 autoFloorBytes = kAutoBudgetFloorBytes;
    Int64 minFixedBudgetBytes = kMinFixedBudgetBytes;
    Int64 minFreeReserveBytes = kMinVolumeFreeReserveBytes;
};

struct PoolBudgetResult {
    bool isFixed = false;
    Int64 autoCeilingBytes = 0;
    Int64 fixedBudgetBytes = 0;
    Int64 effectiveBudgetBytes = 0;
    bool limitedByFreeSpace = false;
};

// Computes the one-dial unified pool ceiling:
// - Auto mode (fixedBudgetBytes == 0):
//     clamp(1.25 * (L + E) + N, autoFloorBytes, (volumeFree + poolBytes) / 4)
//   where L = localAlbumCount * (estBytes(gridTier) + estBytes(64)),
//         E = recentExtensionBytes30d,
//         N = 64 * estBytes(1024).
// - Fixed mode (fixedBudgetBytes > 0):
//     max(fixedBudgetBytes, minFixedBudgetBytes).
// Both modes respect the free-space guard: free >= max(minFreeReserveBytes, 1% of volume).
inline PoolBudgetResult computePoolBudget(const PoolBudgetInputs &in) noexcept
{
    PoolBudgetResult out;
    const Int64 albums = std::max<Int64>(0, in.localAlbumCount);
    const int grid = canonicalTier(in.gridTier, false);
    const Int64 localBytes = albums * (estimatedTierBytes(grid) + estimatedTierBytes(64));
    const Int64 extBytes = std::max<Int64>(0, in.recentExtensionBytes30d);
    const Int64 nowPlayingBytes = kRecentNowPlayingCovers * estimatedTierBytes(kNowPlayingTier);
    const double rawDouble = kHeadroom * static_cast<double>(localBytes + extBytes)
        + static_cast<double>(nowPlayingBytes);
    const Int64 rawRounded = roundUpToMiB(static_cast<Int64>(std::ceil(rawDouble)));

    Int64 autoCeiling = std::max(in.autoFloorBytes, rawRounded);
    const Int64 pool = std::max<Int64>(0, in.poolBytes);

    Int64 freeGuardCap = -1;
    if (in.volumeFreeBytes >= 0) {
        const Int64 quarterCap = (in.volumeFreeBytes + pool) / kFreeSpaceDivisor;
        if (autoCeiling > quarterCap) {
            autoCeiling = quarterCap;
            out.limitedByFreeSpace = true;
        }
        Int64 reserve = std::max<Int64>(0, in.minFreeReserveBytes);
        if (in.volumeTotalBytes > 0) {
            reserve = std::max(reserve, in.volumeTotalBytes / 100);
        }
        freeGuardCap = std::max<Int64>(0, in.volumeFreeBytes + pool - reserve);
        if (autoCeiling > freeGuardCap) {
            autoCeiling = freeGuardCap;
            out.limitedByFreeSpace = true;
        }
    }

    out.autoCeilingBytes = std::max<Int64>(0, autoCeiling);
    if (in.fixedBudgetBytes > 0) {
        out.isFixed = true;
        out.fixedBudgetBytes = std::max(in.fixedBudgetBytes, in.minFixedBudgetBytes);
        out.effectiveBudgetBytes = out.fixedBudgetBytes;
        out.limitedByFreeSpace = false;
        if (freeGuardCap >= 0 && out.effectiveBudgetBytes > freeGuardCap) {
            out.effectiveBudgetBytes = freeGuardCap;
            out.limitedByFreeSpace = true;
        }
    } else {
        out.isFixed = false;
        out.fixedBudgetBytes = 0;
        out.effectiveBudgetBytes = out.autoCeilingBytes;
    }
    return out;
}

struct SizeSample {
    Int64 covers = 0;
    Int64 bytes = 0;
};

struct BudgetInputs {
    Int64 albumCount = 0;
    int gridSize = 256;
    SizeSample grid;          // covers the cache holds at gridSize
    int nowPlayingSize = kDefaultNowPlayingSize;
    SizeSample nowPlaying;    // covers the cache holds at nowPlayingSize
    // Free space on the cache volume plus the cache's own payload; negative when unknown.
    Int64 availableBytes = -1;
};

struct Recommendation {
    Int64 bytes = 0;
    Int64 gridCoverBytes = 0;
    bool gridMeasured = false;
    Int64 unboundedBytes = 0;
    bool limitedByFreeSpace = false;
};

// Mean PNG bytes of one cover at size: measured from sample when it is large
// enough, otherwise estimated from the pixel area.
inline Int64 coverBytes(int size, const SizeSample &sample, bool *measured = nullptr)
{
    const bool enough = sample.covers >= kMeasuredSampleMinimum && sample.bytes > 0;
    if (measured != nullptr) *measured = enough;
    if (enough) return (sample.bytes + sample.covers - 1) / sample.covers;
    return static_cast<Int64>(std::ceil(kEstimatedPngBytesPerPixel * size * size));
}

// Every album's grid cover, plus recent now-playing art, plus headroom; at
// least kMinimumBudgetBytes, and never above 1/kFreeSpaceDivisor of the
// available space.
inline Recommendation recommendBudget(const BudgetInputs &inputs)
{
    Recommendation result;
    result.gridCoverBytes = coverBytes(inputs.gridSize, inputs.grid, &result.gridMeasured);
    const Int64 nowPlayingBytes = coverBytes(inputs.nowPlayingSize, inputs.nowPlaying);
    const double albums = static_cast<double>(std::max<Int64>(0, inputs.albumCount));
    const double grid = albums * static_cast<double>(result.gridCoverBytes) * kHeadroom;
    const double total = grid + static_cast<double>(kRecentNowPlayingCovers * nowPlayingBytes);
    result.unboundedBytes = std::max(kMinimumBudgetBytes, roundUpToMiB(static_cast<Int64>(std::ceil(total))));
    result.bytes = result.unboundedBytes;
    if (inputs.availableBytes >= 0) {
        const Int64 bound = inputs.availableBytes / kFreeSpaceDivisor / kMiB * kMiB;
        if (result.bytes > bound) {
            result.bytes = bound;
            result.limitedByFreeSpace = true;
        }
    }
    return result;
}

} // namespace ArtworkSizing

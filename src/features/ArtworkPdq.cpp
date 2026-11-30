#include "features/ArtworkPdq.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdlib>
#include <vector>

namespace muzaiten::features {
namespace {

constexpr std::int64_t kEdgeStep = 48;
constexpr std::int64_t kDetailPerPixel = 8;
constexpr std::int64_t kStepsPerPixel = 256;
constexpr std::int64_t kSoftStep = 12;

constexpr int kPdq2Grid = 256;
constexpr int kPdq2Window = 4;

constexpr std::array<std::int32_t, 65> kCosQuarter{
    16384, 16379, 16364, 16340, 16305, 16261, 16207, 16143, 16069, 15986, 15893, 15791, 15679,
    15557, 15426, 15286, 15137, 14978, 14811, 14635, 14449, 14256, 14053, 13842, 13623, 13395,
    13160, 12916, 12665, 12406, 12140, 11866, 11585, 11297, 11003, 10702, 10394, 10080, 9760,  9434,
    9102,  8765,  8423,  8076,  7723,  7366,  7005,  6639,  6270,  5897,  5520,  5139,  4756,  4370,
    3981,  3590,  3196,  2801,  2404,  2006,  1606,  1205,  804,   402,   0,
};

inline std::int64_t cosQ14(int k0) noexcept
{
    int k1 = k0 % 256;
    if (k1 < 0) k1 += 256;
    const int k = k1 > 128 ? 256 - k1 : k1;
    return k > 64 ? -static_cast<std::int64_t>(kCosQuarter[static_cast<std::size_t>(128 - k)])
                  : static_cast<std::int64_t>(kCosQuarter[static_cast<std::size_t>(k)]);
}

inline std::int64_t pixelDist(std::span<const std::uint8_t> rgb, int i, int j) noexcept
{
    const std::size_t a = static_cast<std::size_t>(i) * 3;
    const std::size_t b = static_cast<std::size_t>(j) * 3;
    return std::llabs(static_cast<std::int64_t>(rgb[a]) - static_cast<std::int64_t>(rgb[b]))
        + std::llabs(static_cast<std::int64_t>(rgb[a + 1]) - static_cast<std::int64_t>(rgb[b + 1]))
        + std::llabs(static_cast<std::int64_t>(rgb[a + 2]) - static_cast<std::int64_t>(rgb[b + 2]));
}

struct LineStats {
    std::vector<std::int64_t> rows;
    std::vector<std::int64_t> cols;
};

LineStats computeLineStats(int imgWidth, std::span<const std::uint8_t> rgb, const ArtworkRect &r)
{
    LineStats stats;
    stats.rows.assign(static_cast<std::size_t>(r.height) * 4, 0);
    stats.cols.assign(static_cast<std::size_t>(r.width) * 4, 0);

    const auto addWithin = [](std::vector<std::int64_t> &arr, int line, std::int64_t d) {
        const std::size_t base = static_cast<std::size_t>(line) * 4;
        arr[base] += d;
        if (d >= kEdgeStep) arr[base + 3] += 1;
    };
    const auto addStep = [](std::vector<std::int64_t> &arr, int line, std::int64_t d) {
        const std::size_t base = static_cast<std::size_t>(line) * 4;
        arr[base + 1] += d;
        if (d >= kEdgeStep) arr[base + 2] += 1;
    };

    for (int row = 0; row < r.height; ++row) {
        const int base = (r.y + row) * imgWidth + r.x;
        for (int col = 0; col < r.width; ++col) {
            const int idx = base + col;
            if (col + 1 < r.width) {
                const std::int64_t d = pixelDist(rgb, idx, idx + 1);
                addWithin(stats.rows, row, d);
                addStep(stats.cols, col, d);
            }
            if (row + 1 < r.height) {
                const std::int64_t d = pixelDist(rgb, idx, idx + imgWidth);
                addStep(stats.rows, row, d);
                addWithin(stats.cols, col, d);
            }
        }
    }
    return stats;
}

std::pair<int, int> detectBars(const std::vector<std::int64_t> &stats, int n, int m)
{
    if (n <= 0 || m <= 0) return {0, 0};
    const int maxBar = (3 * n) / 8;
    const int minBar = std::max(2, n / 64);
    const int tolerance = std::max(2, n / 32);

    std::vector<std::int64_t> prefixes(static_cast<std::size_t>(n + 1) * 4, 0);
    for (int i = 0; i < n; ++i) {
        for (int k = 0; k < 4; ++k) {
            prefixes[static_cast<std::size_t>(i + 1) * 4 + static_cast<std::size_t>(k)] =
                prefixes[static_cast<std::size_t>(i) * 4 + static_cast<std::size_t>(k)]
                + stats[static_cast<std::size_t>(i) * 4 + static_cast<std::size_t>(k)];
        }
    }

    const auto stat = [&](int k, int i) -> std::int64_t {
        return stats[static_cast<std::size_t>(i) * 4 + static_cast<std::size_t>(k)];
    };
    const auto range = [&](int k, int lo, int hi) -> std::int64_t {
        return prefixes[static_cast<std::size_t>(hi) * 4 + static_cast<std::size_t>(k)]
            - prefixes[static_cast<std::size_t>(lo) * 4 + static_cast<std::size_t>(k)];
    };
    const auto boundary = [&](int i) -> bool {
        return 2 * stat(2, i) >= static_cast<std::int64_t>(m);
    };
    const auto quiet = [&](int lo, int hi) -> bool {
        const std::int64_t pixels = static_cast<std::int64_t>(hi - lo) * static_cast<std::int64_t>(m);
        const std::int64_t detail = range(0, lo, hi) + range(1, lo, hi - 1);
        const std::int64_t steps = range(3, lo, hi) + range(2, lo, hi - 1);
        return detail <= kDetailPerPixel * pixels && steps * kStepsPerPixel <= pixels;
    };

    int lead = -1;
    for (int b = 1; b <= maxBar; ++b) {
        if (boundary(b - 1) && quiet(0, b)) {
            if (b >= minBar && b <= maxBar) lead = b;
            break;
        }
    }
    int trail = -1;
    for (int b = 1; b <= maxBar; ++b) {
        if (boundary(n - b - 1) && quiet(n - b, n)) {
            if (b >= minBar && b <= maxBar) trail = b;
            break;
        }
    }

    if (lead >= 0 && trail >= 0 && std::abs(lead - trail) <= tolerance) {
        return {lead, trail};
    }

    const auto softAt = [&](auto afterFn, auto quietFn, int b) -> int {
        const int lo = std::max(minBar, b - tolerance);
        const int hi = std::min(maxBar, b + tolerance);
        int bestK = -1;
        std::int64_t bestStep = -1;
        const std::int64_t minStep = kSoftStep * static_cast<std::int64_t>(m);
        for (int k = lo; k <= hi; ++k) {
            const std::int64_t st = stat(1, afterFn(k));
            if (st >= minStep && quietFn(k)) {
                if (bestK < 0 || st > bestStep) {
                    bestStep = st;
                    bestK = k;
                }
            }
        }
        return bestK;
    };

    if (lead >= 0) {
        const int softTrail = softAt([n](int k) { return n - k - 1; },
                                     [&](int k) { return quiet(n - k, n); },
                                     lead);
        if (softTrail >= 0) return {lead, softTrail};
    }
    if (trail >= 0) {
        const int softLead = softAt([](int k) { return k - 1; },
                                    [&](int k) { return quiet(0, k); },
                                    trail);
        if (softLead >= 0) return {softLead, trail};
    }
    return {0, 0};
}

std::vector<std::int64_t> areaLuma(int imgWidth, std::span<const std::uint8_t> rgb, const ArtworkRect &r)
{
    constexpr int k = kPdq2Grid;
    const int rows = r.height;
    const int cols = r.width;
    const std::int64_t total = 256LL * static_cast<std::int64_t>(rows) * static_cast<std::int64_t>(cols);

    std::vector<std::int64_t> out(static_cast<std::size_t>(k * k), 0);
    std::vector<std::int64_t> across(static_cast<std::size_t>(k), 0);

    const auto lumaAt = [&](int idx) -> std::int64_t {
        const std::size_t p = static_cast<std::size_t>(idx) * 3;
        return 19595LL * rgb[p] + 38470LL * rgb[p + 1] + 7471LL * rgb[p + 2];
    };
    const auto cellStart = [](int n, int i) { return (i * n) / k; };
    const auto cellEnd = [](int n, int i) { return ((i + 1) * n + k - 1) / k; };
    const auto cellOf = [](int n, int x) { return (x * k) / n; };
    const auto cellAfter = [](int n, int x) { return ((x + 1) * k + n - 1) / n; };
    const auto weight = [](int n, int i, int x) -> std::int64_t {
        const int hi = std::min((i + 1) * n, (x + 1) * k);
        const int lo = std::max(i * n, x * k);
        return static_cast<std::int64_t>(std::max(0, hi - lo));
    };

    for (int row = 0; row < rows; ++row) {
        const int base = (r.y + row) * imgWidth + r.x;
        for (int i = 0; i < k; ++i) {
            std::int64_t acc = 0;
            const int xEnd = cellEnd(cols, i);
            for (int x = cellStart(cols, i); x < xEnd; ++x) {
                acc += weight(cols, i, x) * lumaAt(base + x);
            }
            across[static_cast<std::size_t>(i)] = acc;
        }
        const int jEnd = cellAfter(rows, row);
        for (int j = cellOf(rows, row); j < jEnd; ++j) {
            const std::int64_t wy = weight(rows, j, row);
            const std::size_t rowOff = static_cast<std::size_t>(j * k);
            for (int i = 0; i < k; ++i) {
                out[rowOff + static_cast<std::size_t>(i)] += wy * across[static_cast<std::size_t>(i)];
            }
        }
    }

    for (std::int64_t &cell : out) {
        cell = (2 * cell + total) / (2 * total);
    }
    return out;
}

std::vector<std::int64_t> boxAlong(int rows, int cols, bool down, int s, const std::vector<std::int64_t> &input)
{
    std::vector<std::int64_t> out(static_cast<std::size_t>(rows * cols), 0);
    const int lineCount = down ? cols : rows;
    const int n = down ? rows : cols;
    const int lineStride = down ? 1 : cols;
    const int stepSize = down ? cols : 1;
    const int h = (s + 2) / 2;

    std::vector<std::int64_t> prefix(static_cast<std::size_t>(n + 1), 0);
    for (int line = 0; line < lineCount; ++line) {
        const int origin = line * lineStride;
        prefix[0] = 0;
        for (int i = 0; i < n; ++i) {
            prefix[static_cast<std::size_t>(i + 1)] =
                prefix[static_cast<std::size_t>(i)] + input[static_cast<std::size_t>(origin + i * stepSize)];
        }
        for (int i = 0; i < n; ++i) {
            const int lo = std::max(0, i - (s - h));
            const int hi = std::min(n - 1, i + h - 1);
            const std::int64_t count = static_cast<std::int64_t>(hi - lo + 1);
            const std::int64_t sum =
                prefix[static_cast<std::size_t>(hi + 1)] - prefix[static_cast<std::size_t>(lo)];
            out[static_cast<std::size_t>(origin + i * stepSize)] = (2 * sum + count) / (2 * count);
        }
    }
    return out;
}

std::vector<std::int64_t> jarosz(int rows, int cols, int downWin, int acrossWin, std::vector<std::int64_t> data)
{
    for (int round = 0; round < 2; ++round) {
        data = boxAlong(rows, cols, false, acrossWin, data);
        data = boxAlong(rows, cols, true, downWin, data);
    }
    return data;
}

} // namespace

ArtworkRect cropArtworkBarsRgb888(int width, int height, std::span<const std::uint8_t> rgb)
{
    if (width <= 0 || height <= 0
        || rgb.size() < static_cast<std::size_t>(width) * static_cast<std::size_t>(height) * 3) {
        return {};
    }
    ArtworkRect rect{0, 0, width, height};
    LineStats stats = computeLineStats(width, rgb, rect);
    for (int round = 0; round < 4; ++round) {
        const auto [rLead, rTrail] = detectBars(stats.rows, rect.height, rect.width);
        ArtworkRect r1{rect.x, rect.y + rLead, rect.width, rect.height - (rLead + rTrail)};
        if (r1 != rect) {
            stats = computeLineStats(width, rgb, r1);
        }
        const auto [cLead, cTrail] = detectBars(stats.cols, r1.width, r1.height);
        ArtworkRect r2{r1.x + cLead, r1.y, r1.width - (cLead + cTrail), r1.height};
        if (r2 == rect) break;
        rect = r2;
        if (round + 1 < 4) {
            stats = computeLineStats(width, rgb, rect);
        }
    }
    return rect;
}

ArtworkPdqResult computeArtworkPdq2Rgb888(int width, int height, std::span<const std::uint8_t> rgb)
{
    ArtworkPdqResult result;
    if (width <= 0 || height <= 0
        || rgb.size() < static_cast<std::size_t>(width) * static_cast<std::size_t>(height) * 3) {
        return result;
    }

    result.crop = cropArtworkBarsRgb888(width, height, rgb);
    if (result.crop.width < 5 || result.crop.height < 5) {
        return result;
    }

    const auto blurred = jarosz(kPdq2Grid, kPdq2Grid, kPdq2Window, kPdq2Window,
                                areaLuma(width, rgb, result.crop));

    std::array<std::int64_t, 64 * 64> samples{};
    for (int i = 0; i < 64; ++i) {
        const int srcRow = ((2 * i + 1) * kPdq2Grid) / 128;
        for (int j = 0; j < 64; ++j) {
            const int srcCol = ((2 * j + 1) * kPdq2Grid) / 128;
            samples[static_cast<std::size_t>(i * 64 + j)] =
                blurred[static_cast<std::size_t>(srcRow * kPdq2Grid + srcCol)];
        }
    }

    std::int64_t gradientSum = 0;
    for (int i = 0; i < 63; ++i) {
        for (int j = 0; j < 64; ++j) {
            const std::int64_t d = std::llabs(samples[static_cast<std::size_t>(i * 64 + j)]
                                              - samples[static_cast<std::size_t>((i + 1) * 64 + j)]);
            gradientSum += (d * 100) / 65280;
        }
    }
    for (int i = 0; i < 64; ++i) {
        for (int j = 0; j < 63; ++j) {
            const std::int64_t d = std::llabs(samples[static_cast<std::size_t>(i * 64 + j)]
                                              - samples[static_cast<std::size_t>(i * 64 + j + 1)]);
            gradientSum += (d * 100) / 65280;
        }
    }
    const std::uint8_t quality = static_cast<std::uint8_t>(std::min<std::int64_t>(100, gradientSum / 90));

    std::array<std::int64_t, 16 * 64> temp{};
    for (int i = 0; i < 16; ++i) {
        for (int j = 0; j < 64; ++j) {
            std::int64_t acc = 0;
            for (int k = 0; k < 64; ++k) {
                acc += cosQ14((i + 1) * (2 * k + 1)) * samples[static_cast<std::size_t>(k * 64 + j)];
            }
            temp[static_cast<std::size_t>(i * 64 + j)] = acc;
        }
    }

    std::array<std::int64_t, 256> dct{};
    for (int i = 0; i < 16; ++i) {
        for (int j = 0; j < 16; ++j) {
            std::int64_t acc = 0;
            for (int k = 0; k < 64; ++k) {
                acc += temp[static_cast<std::size_t>(i * 64 + k)] * cosQ14((j + 1) * (2 * k + 1));
            }
            dct[static_cast<std::size_t>(i * 16 + j)] = acc;
        }
    }

    std::array<std::int64_t, 256> sorted = dct;
    std::nth_element(sorted.begin(), sorted.begin() + 127, sorted.end());
    const std::int64_t median = sorted[127];

    for (int w = 15; w >= 0; --w) {
        std::uint16_t word = 0;
        for (int j = 0; j < 16; ++j) {
            if (dct[static_cast<std::size_t>(16 * w + j)] > median) {
                word = static_cast<std::uint16_t>(word | (1U << j));
            }
        }
        const std::size_t outIdx = static_cast<std::size_t>(15 - w) * 2;
        result.encoded[outIdx] = static_cast<std::uint8_t>(word >> 8);
        result.encoded[outIdx + 1] = static_cast<std::uint8_t>(word & 0xFFU);
    }
    result.encoded[32] = quality;
    return result;
}

ArtworkPdqResult computeArtworkPdq2Rgba8888(int width, int height, std::span<const std::uint8_t> rgba)
{
    if (width <= 0 || height <= 0
        || rgba.size() < static_cast<std::size_t>(width) * static_cast<std::size_t>(height) * 4) {
        return {};
    }
    const std::size_t pixels = static_cast<std::size_t>(width) * static_cast<std::size_t>(height);
    std::vector<std::uint8_t> rgb(pixels * 3);
    for (std::size_t i = 0; i < pixels; ++i) {
        rgb[i * 3] = rgba[i * 4];
        rgb[i * 3 + 1] = rgba[i * 4 + 1];
        rgb[i * 3 + 2] = rgba[i * 4 + 2];
    }
    return computeArtworkPdq2Rgb888(width, height, rgb);
}

int pdqHammingDistance(const std::array<std::uint8_t, 33> &left,
                       const std::array<std::uint8_t, 33> &right) noexcept
{
    int distance = 0;
    for (std::size_t i = 0; i < 32; ++i) {
        distance += std::popcount(static_cast<unsigned>(left[i] ^ right[i]));
    }
    return distance;
}

bool pdqAreClose(const std::array<std::uint8_t, 33> &left,
                 const std::array<std::uint8_t, 33> &right) noexcept
{
    return left[32] >= kPdqMinimumQuality
        && right[32] >= kPdqMinimumQuality
        && pdqHammingDistance(left, right) <= kPdqCloseTolerance;
}

} // namespace muzaiten::features

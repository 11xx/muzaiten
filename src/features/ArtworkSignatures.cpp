#include "features/ArtworkSignatures.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <utility>
#include <vector>

namespace muzaiten::features {
namespace {

constexpr std::array<std::int32_t, 65> kCosQuarter{
    16384, 16379, 16364, 16340, 16305, 16261, 16207, 16143, 16069, 15986, 15893, 15791, 15679,
    15557, 15426, 15286, 15137, 14978, 14811, 14635, 14449, 14256, 14053, 13842, 13623, 13395,
    13160, 12916, 12665, 12406, 12140, 11866, 11585, 11297, 11003, 10702, 10394, 10080, 9760,  9434,
    9102,  8765,  8423,  8076,  7723,  7366,  7005,  6639,  6270,  5897,  5520,  5139,  4756,  4370,
    3981,  3590,  3196,  2801,  2404,  2006,  1606,  1205,  804,   402,   0,
};

// Exact sRGB -> linear-light 16-bit LUT (SHA-256 fdb7af3c01815a2118db8e50aac3c2304205ccc3f381f8976c588642c1aa60b6).
constexpr std::array<std::uint16_t, 256> kSrgbToLinear{
        0,    20,    40,    60,    80,    99,   119,   139,   159,   179,   199,   219,   241,   264,   288,   313,
      340,   367,   396,   427,   458,   491,   526,   562,   599,   637,   677,   718,   761,   805,   851,   898,
      947,   997,  1048,  1101,  1156,  1212,  1270,  1330,  1391,  1453,  1517,  1583,  1651,  1720,  1790,  1863,
     1937,  2013,  2090,  2170,  2250,  2333,  2418,  2504,  2592,  2681,  2773,  2866,  2961,  3058,  3157,  3258,
     3360,  3464,  3570,  3678,  3788,  3900,  4014,  4129,  4247,  4366,  4488,  4611,  4736,  4864,  4993,  5124,
     5257,  5392,  5530,  5669,  5810,  5953,  6099,  6246,  6395,  6547,  6700,  6856,  7014,  7174,  7335,  7500,
     7666,  7834,  8004,  8177,  8352,  8528,  8708,  8889,  9072,  9258,  9445,  9635,  9828, 10022, 10219, 10417,
    10619, 10822, 11028, 11235, 11446, 11658, 11873, 12090, 12309, 12530, 12754, 12980, 13209, 13440, 13673, 13909,
    14146, 14387, 14629, 14874, 15122, 15371, 15623, 15878, 16135, 16394, 16656, 16920, 17187, 17456, 17727, 18001,
    18277, 18556, 18837, 19121, 19407, 19696, 19987, 20281, 20577, 20876, 21177, 21481, 21787, 22096, 22407, 22721,
    23038, 23357, 23678, 24002, 24329, 24658, 24990, 25325, 25662, 26001, 26344, 26688, 27036, 27386, 27739, 28094,
    28452, 28813, 29176, 29542, 29911, 30282, 30656, 31033, 31412, 31794, 32179, 32567, 32957, 33350, 33745, 34143,
    34544, 34948, 35355, 35764, 36176, 36591, 37008, 37429, 37852, 38278, 38706, 39138, 39572, 40009, 40449, 40891,
    41337, 41785, 42236, 42690, 43147, 43606, 44069, 44534, 45002, 45473, 45947, 46423, 46903, 47385, 47871, 48359,
    48850, 49344, 49841, 50341, 50844, 51349, 51858, 52369, 52884, 53401, 53921, 54445, 54971, 55500, 56032, 56567,
    57105, 57646, 58190, 58737, 59287, 59840, 60396, 60955, 61517, 62082, 62650, 63221, 63795, 64372, 64952, 65535,
};

constexpr std::int64_t kChromaRange = 26214; // 0.4 in OKLab units of 1/65535
constexpr std::int64_t kPaletteSpreadSq = 4587LL * 4587LL;

struct Lab {
    std::int32_t L = 0;
    std::int32_t a = 0;
    std::int32_t b = 0;

    bool operator==(const Lab &) const = default;
};

inline std::int64_t floorDiv(std::int64_t n, std::int64_t d) noexcept
{
    const std::int64_t q = n / d;
    const std::int64_t r = n % d;
    return (r != 0 && r < 0) ? (q - 1) : q;
}

inline std::int64_t roundDiv(std::int64_t n, std::int64_t d) noexcept
{
    return floorDiv(2 * n + d, 2 * d);
}

inline std::int64_t roundDivPow2(std::int64_t n, int shift) noexcept
{
    return (n + (1LL << (shift - 1))) >> shift;
}

inline std::int64_t cosQ14(std::int64_t k0) noexcept
{
    std::int64_t k1 = k0 % 256;
    if (k1 < 0) k1 += 256;
    const std::int64_t k = k1 > 128 ? 256 - k1 : k1;
    return k > 64 ? -static_cast<std::int64_t>(kCosQuarter[static_cast<std::size_t>(128 - k)])
                  : static_cast<std::int64_t>(kCosQuarter[static_cast<std::size_t>(k)]);
}

inline std::int64_t cubeRootFloor(std::uint64_t n) noexcept
{
    std::uint64_t lo = 0;
    std::uint64_t hi = 1664511;
    while (hi - lo > 1) {
        const std::uint64_t mid = lo + (hi - lo) / 2;
        if (mid * mid * mid <= n) lo = mid;
        else hi = mid;
    }
    return static_cast<std::int64_t>(lo);
}

inline std::uint64_t isqrtFloor(std::uint64_t n) noexcept
{
    if (n == 0) return 0;
    std::uint64_t lo = 0;
    std::uint64_t hi = std::min<std::uint64_t>(n, 4294967295ULL) + 1;
    while (hi - lo > 1) {
        const std::uint64_t mid = lo + (hi - lo) / 2;
        if (mid <= n / mid) lo = mid;
        else hi = mid;
    }
    return lo;
}

inline Lab linearRgbToOklab(std::int64_t r, std::int64_t g, std::int64_t b) noexcept
{
    const std::int64_t l = floorDiv(27015 * r + 35149 * g + 3372 * b + 32768, 65536);
    const std::int64_t m = floorDiv(13887 * r + 44611 * g + 7038 * b + 32768, 65536);
    const std::int64_t s = floorDiv(5787 * r + 18463 * g + 41286 * b + 32768, 65536);
    constexpr std::uint64_t kScaleSq = 65535ULL * 65535ULL;
    const std::int64_t lp = cubeRootFloor(static_cast<std::uint64_t>(std::max<std::int64_t>(0, l)) * kScaleSq);
    const std::int64_t mp = cubeRootFloor(static_cast<std::uint64_t>(std::max<std::int64_t>(0, m)) * kScaleSq);
    const std::int64_t sp = cubeRootFloor(static_cast<std::uint64_t>(std::max<std::int64_t>(0, s)) * kScaleSq);
    return {
        static_cast<std::int32_t>(floorDiv(13792 * lp + 52011 * mp - 267 * sp + 32768, 65536)),
        static_cast<std::int32_t>(floorDiv(129630 * lp - 159160 * mp + 29530 * sp + 32768, 65536)),
        static_cast<std::int32_t>(floorDiv(1698 * lp + 51300 * mp - 52998 * sp + 32768, 65536)),
    };
}

inline std::uint8_t linearToSrgb8(std::int32_t x) noexcept
{
    const std::int32_t target = 2 * x;
    int lo = 0;
    int hi = 255;
    while (lo < hi) {
        const int mid = lo + (hi - lo + 1) / 2;
        if (static_cast<std::int32_t>(kSrgbToLinear[static_cast<std::size_t>(mid - 1)])
            + static_cast<std::int32_t>(kSrgbToLinear[static_cast<std::size_t>(mid)]) < target) {
            lo = mid;
        } else {
            hi = mid - 1;
        }
    }
    return static_cast<std::uint8_t>(lo);
}

inline std::pair<int, int> gridSpan(int n, int k, int j) noexcept
{
    const int lo = (j * n) / k;
    return {lo, std::max(lo + 1, ((j + 1) * n) / k)};
}

std::array<Lab, 1024> sampleOklabGrid(int imgWidth, std::span<const std::uint8_t> rgb, const ArtworkRect &rect)
{
    std::array<Lab, 1024> grid{};
    for (int row = 0; row < 32; ++row) {
        const auto [y0, y1] = gridSpan(rect.height, 32, row);
        for (int col = 0; col < 32; ++col) {
            const auto [x0, x1] = gridSpan(rect.width, 32, col);
            const std::int64_t count = static_cast<std::int64_t>(y1 - y0) * static_cast<std::int64_t>(x1 - x0);
            std::int64_t sumR = 0;
            std::int64_t sumG = 0;
            std::int64_t sumB = 0;
            for (int yy = rect.y + y0; yy < rect.y + y1; ++yy) {
                const std::size_t rowOff = static_cast<std::size_t>(yy) * static_cast<std::size_t>(imgWidth);
                for (int xx = rect.x + x0; xx < rect.x + x1; ++xx) {
                    const std::size_t p = (rowOff + static_cast<std::size_t>(xx)) * 3;
                    sumR += kSrgbToLinear[rgb[p]];
                    sumG += kSrgbToLinear[rgb[p + 1]];
                    sumB += kSrgbToLinear[rgb[p + 2]];
                }
            }
            grid[static_cast<std::size_t>(row * 32 + col)] = linearRgbToOklab(
                roundDiv(sumR, count), roundDiv(sumG, count), roundDiv(sumB, count));
        }
    }
    return grid;
}

std::vector<std::pair<int, int>> thumbHashTerms(int nx, int ny)
{
    std::vector<std::pair<int, int>> out;
    out.reserve(static_cast<std::size_t>(nx * ny));
    for (int cy = 0; cy < ny; ++cy) {
        for (int cx = 0; cx < nx; ++cx) {
            if (cx * ny < nx * (ny - cy)) {
                out.emplace_back(cx, cy);
            }
        }
    }
    return out;
}

std::vector<std::uint8_t> encodePlaceholder1(const std::array<Lab, 1024> &grid, int w, int h)
{
    const int m = std::max(w, h);
    const int lx = std::max<int>(1, static_cast<int>(roundDiv(7LL * w, m)));
    const int ly = std::max<int>(1, static_cast<int>(roundDiv(7LL * h, m)));

    struct Channel {
        std::int64_t dc = 0;
        std::vector<std::int64_t> ac;
        std::int64_t scale = 0;
    };

    const std::array<std::pair<int, int>, 3> dims{{
        {std::max(3, lx), std::max(3, ly)},
        {3, 3},
        {3, 3},
    }};

    std::array<std::array<std::int64_t, 32>, 8> cosTable{};
    for (int c = 0; c < 8; ++c) {
        for (int p = 0; p < 32; ++p) {
            cosTable[static_cast<std::size_t>(c)][static_cast<std::size_t>(p)] = cosQ14(2LL * c * (2 * p + 1));
        }
    }

    std::array<Channel, 3> channels{};
    for (std::size_t ch = 0; ch < 3; ++ch) {
        const auto terms = thumbHashTerms(dims[ch].first, dims[ch].second);
        std::vector<std::int64_t> values;
        values.reserve(terms.size());
        for (const auto &[cx, cy] : terms) {
            const auto &cosX = cosTable[static_cast<std::size_t>(cx)];
            const auto &cosY = cosTable[static_cast<std::size_t>(cy)];
            std::int64_t acc = 0;
            for (int y = 0; y < 32; ++y) {
                const std::int64_t cyVal = cosY[static_cast<std::size_t>(y)];
                const std::size_t rowOff = static_cast<std::size_t>(y * 32);
                std::int64_t rowSum = 0;
                for (int x = 0; x < 32; ++x) {
                    const Lab &cell = grid[rowOff + static_cast<std::size_t>(x)];
                    const std::int64_t v = ch == 0 ? cell.L : (ch == 1 ? cell.a : cell.b);
                    rowSum += v * cosX[static_cast<std::size_t>(x)];
                }
                acc += rowSum * cyVal;
            }
            values.push_back(roundDivPow2(acc, 38));
        }
        channels[ch].dc = values[0];
        channels[ch].ac.assign(values.begin() + 1, values.end());
        std::int64_t maxAbs = 0;
        for (const std::int64_t v : channels[ch].ac) {
            maxAbs = std::max(maxAbs, v < 0 ? -v : v);
        }
        channels[ch].scale = maxAbs;
    }

    const auto quantChromaDc = [](std::int64_t v) -> std::uint32_t {
        return static_cast<std::uint32_t>(
            std::clamp<std::int64_t>(floorDiv(63 * v + 64 * kChromaRange, 2 * kChromaRange), 0, 63));
    };

    const std::uint32_t lDcQ = static_cast<std::uint32_t>(
        std::clamp<std::int64_t>(roundDiv(63 * channels[0].dc, 65535), 0, 63));
    const std::uint32_t lScaleQ = static_cast<std::uint32_t>(
        std::clamp<std::int64_t>(roundDiv(31 * channels[0].scale, 65535), 0, 31));
    const std::uint32_t aScaleQ = static_cast<std::uint32_t>(
        std::clamp<std::int64_t>(roundDiv(63 * channels[1].scale, kChromaRange), 0, 63));
    const std::uint32_t bScaleQ = static_cast<std::uint32_t>(
        std::clamp<std::int64_t>(roundDiv(63 * channels[2].scale, kChromaRange), 0, 63));

    const std::uint32_t hdr24 = lDcQ | (quantChromaDc(channels[1].dc) << 6)
        | (quantChromaDc(channels[2].dc) << 12) | (lScaleQ << 18);
    const bool landscape = w > h;
    const std::uint32_t hdr16 = static_cast<std::uint32_t>(landscape ? ly : lx)
        | (aScaleQ << 3) | (bScaleQ << 9) | (landscape ? 32768U : 0U);

    std::vector<std::uint8_t> nibbles;
    nibbles.reserve(channels[0].ac.size() + channels[1].ac.size() + channels[2].ac.size());
    for (const auto &ch : channels) {
        for (const std::int64_t v : ch.ac) {
            const std::int64_t q = ch.scale == 0 ? 8 : floorDiv(15 * v + 16 * ch.scale, 2 * ch.scale);
            nibbles.push_back(static_cast<std::uint8_t>(std::clamp<std::int64_t>(q, 0, 15)));
        }
    }

    std::vector<std::uint8_t> out;
    out.reserve(6 + (nibbles.size() + 1) / 2);
    out.push_back(static_cast<std::uint8_t>(hdr24 & 0xFFU));
    out.push_back(static_cast<std::uint8_t>((hdr24 >> 8) & 0xFFU));
    out.push_back(static_cast<std::uint8_t>((hdr24 >> 16) & 0xFFU));
    out.push_back(static_cast<std::uint8_t>(hdr16 & 0xFFU));
    out.push_back(static_cast<std::uint8_t>((hdr16 >> 8) & 0xFFU));
    for (std::size_t i = 0; i < nibbles.size(); i += 2) {
        const std::uint8_t lo = nibbles[i];
        const std::uint8_t hi = (i + 1 < nibbles.size()) ? nibbles[i + 1] : 0U;
        out.push_back(static_cast<std::uint8_t>(lo | (hi << 4)));
    }
    out.push_back(static_cast<std::uint8_t>(roundDiv(255LL * std::min(w, h), m)));
    return out;
}

inline std::int64_t labDistSq(const Lab &p, const Lab &q) noexcept
{
    const std::int64_t dL = static_cast<std::int64_t>(p.L) - static_cast<std::int64_t>(q.L);
    const std::int64_t da = static_cast<std::int64_t>(p.a) - static_cast<std::int64_t>(q.a);
    const std::int64_t db = static_cast<std::int64_t>(p.b) - static_cast<std::int64_t>(q.b);
    return dL * dL + da * da + db * db;
}

Lab weightedMean(std::span<const std::pair<Lab, int>> items) noexcept
{
    std::int64_t sumL = 0;
    std::int64_t sumA = 0;
    std::int64_t sumB = 0;
    std::int64_t total = 0;
    for (const auto &[c, n] : items) {
        sumL += static_cast<std::int64_t>(c.L) * n;
        sumA += static_cast<std::int64_t>(c.a) * n;
        sumB += static_cast<std::int64_t>(c.b) * n;
        total += n;
    }
    return {
        static_cast<std::int32_t>(roundDiv(sumL, total)),
        static_cast<std::int32_t>(roundDiv(sumA, total)),
        static_cast<std::int32_t>(roundDiv(sumB, total)),
    };
}

std::vector<std::uint8_t> encodePalette1(const std::array<Lab, 1024> &grid)
{
    std::int64_t sumL = 0;
    std::int64_t sumA = 0;
    std::int64_t sumB = 0;
    for (const Lab &c : grid) {
        sumL += c.L;
        sumA += c.a;
        sumB += c.b;
    }
    const Lab average{
        static_cast<std::int32_t>(roundDiv(sumL, 1024)),
        static_cast<std::int32_t>(roundDiv(sumA, 1024)),
        static_cast<std::int32_t>(roundDiv(sumB, 1024)),
    };

    std::vector<Lab> centres;
    centres.reserve(5);
    {
        std::size_t bestIdx = 0;
        std::int64_t bestDist = labDistSq(grid[0], average);
        for (std::size_t i = 1; i < 1024; ++i) {
            const std::int64_t d = labDistSq(grid[i], average);
            if (d < bestDist) {
                bestDist = d;
                bestIdx = i;
            }
        }
        centres.push_back(grid[bestIdx]);
    }

    while (centres.size() < 5) {
        std::size_t farIdx = 0;
        std::int64_t farDist = -1;
        for (std::size_t i = 0; i < 1024; ++i) {
            std::int64_t nearest = std::numeric_limits<std::int64_t>::max();
            for (const Lab &c : centres) {
                nearest = std::min(nearest, labDistSq(grid[i], c));
            }
            if (nearest > farDist) {
                farDist = nearest;
                farIdx = i;
            }
        }
        if (farDist <= kPaletteSpreadSq) break;
        centres.push_back(grid[farIdx]);
    }

    const auto assignOwners = [&](const std::vector<Lab> &cs) {
        std::array<std::uint8_t, 1024> owners{};
        for (std::size_t i = 0; i < 1024; ++i) {
            std::uint8_t best = 0;
            std::int64_t bestDist = labDistSq(grid[i], cs[0]);
            for (std::size_t j = 1; j < cs.size(); ++j) {
                const std::int64_t d = labDistSq(grid[i], cs[j]);
                if (d < bestDist) {
                    bestDist = d;
                    best = static_cast<std::uint8_t>(j);
                }
            }
            owners[i] = best;
        }
        return owners;
    };

    auto assigned = assignOwners(centres);
    std::vector<std::pair<Lab, int>> moved;
    for (int round = 0; round < 16; ++round) {
        std::array<std::int64_t, 5> gL{};
        std::array<std::int64_t, 5> gA{};
        std::array<std::int64_t, 5> gB{};
        std::array<int, 5> gCount{};
        for (std::size_t i = 0; i < 1024; ++i) {
            const std::size_t idx = assigned[i];
            gL[idx] += grid[i].L;
            gA[idx] += grid[i].a;
            gB[idx] += grid[i].b;
            gCount[idx] += 1;
        }
        moved.clear();
        std::vector<Lab> nextCentres;
        nextCentres.reserve(centres.size());
        for (std::size_t j = 0; j < centres.size(); ++j) {
            if (gCount[j] == 0) continue;
            const Lab m{
                static_cast<std::int32_t>(roundDiv(gL[j], gCount[j])),
                static_cast<std::int32_t>(roundDiv(gA[j], gCount[j])),
                static_cast<std::int32_t>(roundDiv(gB[j], gCount[j])),
            };
            moved.emplace_back(m, gCount[j]);
            nextCentres.push_back(m);
        }
        const auto nextAssigned = assignOwners(nextCentres);
        if (nextCentres.size() == centres.size() && nextAssigned == assigned) break;
        centres = std::move(nextCentres);
        assigned = nextAssigned;
    }

    for (;;) {
        std::int64_t bestDist = kPaletteSpreadSq;
        std::size_t bestI = moved.size();
        std::size_t bestJ = moved.size();
        for (std::size_t i = 0; i < moved.size(); ++i) {
            for (std::size_t j = i + 1; j < moved.size(); ++j) {
                const std::int64_t d = labDistSq(moved[i].first, moved[j].first);
                if (d < bestDist) {
                    bestDist = d;
                    bestI = i;
                    bestJ = j;
                }
            }
        }
        if (bestI == moved.size()) break;
        const std::array<std::pair<Lab, int>, 2> pair{moved[bestI], moved[bestJ]};
        moved[bestI] = {weightedMean(pair), moved[bestI].second + moved[bestJ].second};
        moved.erase(moved.begin() + static_cast<std::ptrdiff_t>(bestJ));
    }

    std::ranges::sort(moved, [](const std::pair<Lab, int> &lhs, const std::pair<Lab, int> &rhs) {
        if (lhs.second != rhs.second) return lhs.second > rhs.second;
        if (lhs.first.L != rhs.first.L) return lhs.first.L < rhs.first.L;
        if (lhs.first.a != rhs.first.a) return lhs.first.a < rhs.first.a;
        return lhs.first.b < rhs.first.b;
    });

    std::vector<std::uint8_t> out;
    out.reserve(1 + 8 * moved.size());
    out.push_back(static_cast<std::uint8_t>(moved.size()));
    for (const auto &[c, count] : moved) {
        const std::uint16_t L = static_cast<std::uint16_t>(c.L);
        const std::uint16_t a = static_cast<std::uint16_t>(static_cast<std::int16_t>(c.a));
        const std::uint16_t b = static_cast<std::uint16_t>(static_cast<std::int16_t>(c.b));
        const std::uint16_t n = static_cast<std::uint16_t>(count);
        out.push_back(static_cast<std::uint8_t>(L >> 8));
        out.push_back(static_cast<std::uint8_t>(L & 0xFFU));
        out.push_back(static_cast<std::uint8_t>(a >> 8));
        out.push_back(static_cast<std::uint8_t>(a & 0xFFU));
        out.push_back(static_cast<std::uint8_t>(b >> 8));
        out.push_back(static_cast<std::uint8_t>(b & 0xFFU));
        out.push_back(static_cast<std::uint8_t>(n >> 8));
        out.push_back(static_cast<std::uint8_t>(n & 0xFFU));
    }
    return out;
}

} // namespace

ArtworkSignatures computeArtworkSignaturesRgb888(const std::uint8_t *rgb, int width, int height)
{
    if (!rgb || width <= 0 || height <= 0) return {};
    const std::size_t bytes = static_cast<std::size_t>(width) * static_cast<std::size_t>(height) * 3;
    return computeArtworkSignaturesRgb888(width, height, std::span<const std::uint8_t>(rgb, bytes));
}

ArtworkSignatures computeArtworkSignaturesRgb888(int width, int height, std::span<const std::uint8_t> rgb)
{
    ArtworkSignatures out;
    if (width <= 0 || height <= 0
        || rgb.size() < static_cast<std::size_t>(width) * static_cast<std::size_t>(height) * 3) {
        return out;
    }
    const auto pdq = computeArtworkPdq2Rgb888(width, height, rgb);
    out.crop = pdq.crop;
    out.pdq2 = pdq.encoded;
    if (out.crop.width <= 0 || out.crop.height <= 0) {
        return out;
    }
    const auto grid = sampleOklabGrid(width, rgb, out.crop);
    out.placeholder = encodePlaceholder1(grid, out.crop.width, out.crop.height);
    out.palette = encodePalette1(grid);
    return out;
}

ArtworkSignatures computeArtworkSignaturesRgba8888(int width, int height, std::span<const std::uint8_t> rgba)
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
    return computeArtworkSignaturesRgb888(width, height, rgb);
}

std::uint32_t oklabToSrgb24(std::int32_t L, std::int32_t a, std::int32_t b) noexcept
{
    const auto clampPrime = [](std::int64_t v) -> std::int64_t {
        return std::clamp<std::int64_t>(v, -1600000, 1600000);
    };
    const std::int64_t lp = clampPrime(floorDiv(65536LL * L + 25974LL * a + 14143LL * b + 32768, 65536));
    const std::int64_t mp = clampPrime(floorDiv(65536LL * L - 6918LL * a - 4185LL * b + 32768, 65536));
    const std::int64_t sp = clampPrime(floorDiv(65536LL * L - 5864LL * a - 84639LL * b + 32768, 65536));
    constexpr std::int64_t kScaleSq = 65535LL * 65535LL;
    const std::int64_t l = roundDiv(lp * lp * lp, kScaleSq);
    const std::int64_t m = roundDiv(mp * mp * mp, kScaleSq);
    const std::int64_t s = roundDiv(sp * sp * sp, kScaleSq);
    const auto clampLinear = [](std::int64_t v) -> std::int32_t {
        return static_cast<std::int32_t>(std::clamp<std::int64_t>(v, 0, 65535));
    };
    const std::uint8_t r = linearToSrgb8(clampLinear(floorDiv(267173 * l - 216774 * m + 15137 * s + 32768, 65536)));
    const std::uint8_t g = linearToSrgb8(clampLinear(floorDiv(-83128 * l + 171033 * m - 22369 * s + 32768, 65536)));
    const std::uint8_t bl = linearToSrgb8(clampLinear(floorDiv(-275 * l - 46099 * m + 111910 * s + 32768, 65536)));
    return (static_cast<std::uint32_t>(r) << 16) | (static_cast<std::uint32_t>(g) << 8)
        | static_cast<std::uint32_t>(bl);
}

std::vector<std::uint8_t> decodePlaceholderThumbHashRgba(std::span<const std::uint8_t> placeholder,
                                                         int &outW, int &outH)
{
    outW = 0;
    outH = 0;
    if (placeholder.size() < 6) return {};
    const std::uint32_t hdr24 = static_cast<std::uint32_t>(placeholder[0])
        | (static_cast<std::uint32_t>(placeholder[1]) << 8)
        | (static_cast<std::uint32_t>(placeholder[2]) << 16);
    if ((hdr24 & (1U << 23)) != 0) return {};

    const std::uint32_t hdr16 = static_cast<std::uint32_t>(placeholder[3])
        | (static_cast<std::uint32_t>(placeholder[4]) << 8);
    const bool landscape = (hdr16 & 0x8000U) != 0;
    const int side = std::max<int>(3, static_cast<int>(hdr16 & 7U));
    const int lx = landscape ? 7 : side;
    const int ly = landscape ? side : 7;

    const auto lTerms = thumbHashTerms(lx, ly);
    const auto cTerms = thumbHashTerms(3, 3);
    const std::size_t lAcCount = lTerms.size() - 1;
    const std::size_t cAcCount = cTerms.size() - 1;
    const std::size_t totalAc = lAcCount + 2 * cAcCount;
    const std::size_t expectedBytes = 6 + (totalAc + 1) / 2;
    if (placeholder.size() != expectedBytes) return {};

    const std::int64_t lDc = roundDiv(static_cast<std::int64_t>(hdr24 & 63U) * 65535, 63);
    const std::int64_t aDc = roundDiv((2 * static_cast<std::int64_t>((hdr24 >> 6) & 63U) - 63) * kChromaRange, 63);
    const std::int64_t bDc = roundDiv((2 * static_cast<std::int64_t>((hdr24 >> 12) & 63U) - 63) * kChromaRange, 63);
    const std::int64_t lScale = roundDiv(static_cast<std::int64_t>((hdr24 >> 18) & 31U) * 65535, 31);
    const std::int64_t aScale = roundDiv(5 * static_cast<std::int64_t>((hdr16 >> 3) & 63U) * kChromaRange, 252);
    const std::int64_t bScale = roundDiv(5 * static_cast<std::int64_t>((hdr16 >> 9) & 63U) * kChromaRange, 252);

    const auto readNibble = [&](std::size_t idx) -> std::int64_t {
        const std::uint8_t byte = placeholder[5 + idx / 2];
        return static_cast<std::int64_t>((idx & 1U) == 0 ? (byte & 0x0FU) : ((byte >> 4) & 0x0FU));
    };

    std::size_t cursor = 0;
    std::vector<std::int64_t> lAc(lAcCount);
    for (std::size_t i = 0; i < lAcCount; ++i) {
        lAc[i] = roundDiv((2 * readNibble(cursor++) - 15) * lScale, 15);
    }
    std::vector<std::int64_t> aAc(cAcCount);
    for (std::size_t i = 0; i < cAcCount; ++i) {
        aAc[i] = roundDiv((2 * readNibble(cursor++) - 15) * aScale, 15);
    }
    std::vector<std::int64_t> bAc(cAcCount);
    for (std::size_t i = 0; i < cAcCount; ++i) {
        bAc[i] = roundDiv((2 * readNibble(cursor++) - 15) * bScale, 15);
    }

    const int aspectByte = static_cast<int>(placeholder.back());
    const int shortSide = std::max<int>(1, static_cast<int>(roundDiv(32LL * aspectByte, 255)));
    outW = landscape ? 32 : shortSide;
    outH = landscape ? shortSide : 32;

    std::vector<std::uint8_t> rgba(static_cast<std::size_t>(outW) * static_cast<std::size_t>(outH) * 4);
    for (int y = 0; y < outH; ++y) {
        for (int x = 0; x < outW; ++x) {
            std::int64_t sumL = 0;
            for (std::size_t i = 0; i < lAcCount; ++i) {
                const auto [cx, cy] = lTerms[i + 1];
                const std::int64_t fx = cosQ14(roundDiv(128LL * cx * (2 * x + 1), 2LL * outW));
                const std::int64_t fy = cosQ14(roundDiv(128LL * cy * (2 * y + 1), 2LL * outH));
                sumL += 2 * lAc[i] * fx * fy;
            }
            std::int64_t sumA = 0;
            std::int64_t sumB = 0;
            for (std::size_t i = 0; i < cAcCount; ++i) {
                const auto [cx, cy] = cTerms[i + 1];
                const std::int64_t fx = cosQ14(roundDiv(128LL * cx * (2 * x + 1), 2LL * outW));
                const std::int64_t fy = cosQ14(roundDiv(128LL * cy * (2 * y + 1), 2LL * outH));
                const std::int64_t basis = 2 * fx * fy;
                sumA += aAc[i] * basis;
                sumB += bAc[i] * basis;
            }
            const std::int32_t L = static_cast<std::int32_t>(lDc + roundDivPow2(sumL, 28));
            const std::int32_t a = static_cast<std::int32_t>(aDc + roundDivPow2(sumA, 28));
            const std::int32_t b = static_cast<std::int32_t>(bDc + roundDivPow2(sumB, 28));
            const std::uint32_t rgb24 = oklabToSrgb24(L, a, b);
            const std::size_t off = (static_cast<std::size_t>(y) * static_cast<std::size_t>(outW)
                                     + static_cast<std::size_t>(x)) * 4;
            rgba[off] = static_cast<std::uint8_t>((rgb24 >> 16) & 0xFFU);
            rgba[off + 1] = static_cast<std::uint8_t>((rgb24 >> 8) & 0xFFU);
            rgba[off + 2] = static_cast<std::uint8_t>(rgb24 & 0xFFU);
            rgba[off + 3] = 255;
        }
    }
    return rgba;
}

std::optional<std::vector<PaletteSwatch>> decodePaletteSwatches(std::span<const std::uint8_t> palette)
{
    if (palette.empty()) return std::nullopt;
    const std::size_t count = palette[0];
    if (count < 1 || count > 5 || palette.size() != 1 + 8 * count) return std::nullopt;

    std::vector<PaletteSwatch> swatches;
    swatches.reserve(count);
    std::uint32_t cellSum = 0;
    for (std::size_t i = 0; i < count; ++i) {
        const std::size_t off = 1 + 8 * i;
        const std::uint16_t L = static_cast<std::uint16_t>((palette[off] << 8) | palette[off + 1]);
        const std::int16_t a = static_cast<std::int16_t>((palette[off + 2] << 8) | palette[off + 3]);
        const std::int16_t b = static_cast<std::int16_t>((palette[off + 4] << 8) | palette[off + 5]);
        const std::uint16_t cells = static_cast<std::uint16_t>((palette[off + 6] << 8) | palette[off + 7]);
        cellSum += cells;
        swatches.push_back({L, a, b, cells});
    }
    if (cellSum != 1024) return std::nullopt;
    return swatches;
}

std::optional<std::uint32_t> palettePrimaryRgb(std::span<const std::uint8_t> palette) noexcept
{
    if (palette.empty()) return std::nullopt;
    const std::size_t count = palette[0];
    if (count < 1 || count > 5 || palette.size() != 1 + 8 * count) return std::nullopt;
    std::uint32_t cellSum = 0;
    for (std::size_t i = 0; i < count; ++i) {
        const std::size_t off = 1 + 8 * i;
        cellSum += static_cast<std::uint32_t>((palette[off + 6] << 8) | palette[off + 7]);
    }
    if (cellSum != 1024) return std::nullopt;
    const std::uint16_t L = static_cast<std::uint16_t>((palette[1] << 8) | palette[2]);
    const std::int16_t a = static_cast<std::int16_t>((palette[3] << 8) | palette[4]);
    const std::int16_t b = static_cast<std::int16_t>((palette[5] << 8) | palette[6]);
    return oklabToSrgb24(static_cast<std::int32_t>(L), static_cast<std::int32_t>(a), static_cast<std::int32_t>(b));
}

int paletteSimilarityScore(std::span<const std::uint8_t> left,
                           std::span<const std::uint8_t> right) noexcept
{
    const auto lhs = decodePaletteSwatches(left);
    const auto rhs = decodePaletteSwatches(right);
    if (!lhs || !rhs) return -1;

    const auto oneWay = [](const std::vector<PaletteSwatch> &from,
                           const std::vector<PaletteSwatch> &to) -> std::int64_t {
        std::int64_t weighted = 0;
        for (const auto &s : from) {
            const Lab p{static_cast<std::int32_t>(s.L), static_cast<std::int32_t>(s.a), static_cast<std::int32_t>(s.b)};
            std::int64_t bestSq = std::numeric_limits<std::int64_t>::max();
            for (const auto &t : to) {
                const Lab q{static_cast<std::int32_t>(t.L), static_cast<std::int32_t>(t.a), static_cast<std::int32_t>(t.b)};
                bestSq = std::min(bestSq, labDistSq(p, q));
            }
            const std::int64_t dist = static_cast<std::int64_t>(isqrtFloor(static_cast<std::uint64_t>(bestSq)));
            weighted += static_cast<std::int64_t>(s.cells) * dist;
        }
        return weighted;
    };

    const std::int64_t totalWeighted = oneWay(*lhs, *rhs) + oneWay(*rhs, *lhs);
    const std::int64_t avgDist = roundDiv(totalWeighted, 2048);
    return static_cast<int>(std::max<std::int64_t>(0, 1000 - roundDiv(1000 * avgDist, 13107)));
}

} // namespace muzaiten::features

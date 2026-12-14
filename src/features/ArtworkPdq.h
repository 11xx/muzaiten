#pragma once

#include <algorithm>
#include <array>
#include <bit>
#include <cstdint>
#include <span>

namespace muzaiten::features {

struct ArtworkRect {
    int x = 0;
    int y = 0;
    int width = 0;
    int height = 0;

    bool operator==(const ArtworkRect &) const = default;
};

struct ArtworkPdqResult {
    ArtworkRect crop;
    // 32-byte big-endian PDQ hash followed by 1-byte quality in [0, 100].
    std::array<std::uint8_t, 33> encoded{};

    std::uint8_t quality() const noexcept { return encoded[32]; }
};

inline constexpr std::uint8_t kPdqMinimumQuality = 50;
inline constexpr int kPdqCloseTolerance = 29;
inline constexpr int kPdqMinimumBits = 16;

// Detects letterbox and pillarbox bars in an RGB888 image (3 bytes per pixel,
// row-major, tight stride width * 3).
ArtworkRect cropArtworkBarsRgb888(int width, int height, std::span<const std::uint8_t> rgb);

// Computes the pdq/2 perceptual hash in exact integer arithmetic over an in-RAM
// RGB888 image after cropping letterbox and pillarbox bars.
ArtworkPdqResult computeArtworkPdq2Rgb888(int width, int height, std::span<const std::uint8_t> rgb);

// Computes the pdq/2 perceptual hash over an in-RAM RGBA8888 buffer (4 bytes
// per pixel, row-major) by discarding the alpha channel in memory.
ArtworkPdqResult computeArtworkPdq2Rgba8888(int width, int height, std::span<const std::uint8_t> rgba);

// Hamming distance between the 256-bit hashes of two encoded PDQ signatures.
inline int pdqHammingDistance(const std::array<std::uint8_t, 33> &left,
                              const std::array<std::uint8_t, 33> &right) noexcept
{
    int distance = 0;
    for (std::size_t i = 0; i < 32; ++i) {
        distance += std::popcount(static_cast<unsigned>(left[i] ^ right[i]));
    }
    return distance;
}

// True when the 256-bit hash has at least kPdqMinimumBits set bits and at least
// kPdqMinimumBits cleared bits (16 <= popcount <= 240).
inline bool pdqIsBalanced(const std::array<std::uint8_t, 33> &pdq) noexcept
{
    int ones = 0;
    for (std::size_t i = 0; i < 32; ++i) {
        ones += std::popcount(static_cast<unsigned>(pdq[i]));
    }
    return ones >= kPdqMinimumBits && ones <= (256 - kPdqMinimumBits);
}

// True when concrete image dimensions are cover-shaped under pdq-close/2:
// min(width, height) >= 100 and 4 * max(width, height) <= 5 * min(width, height).
inline bool coverIsShaped(int width, int height) noexcept
{
    if (width <= 0 || height <= 0) return false;
    const std::int64_t shorter = std::min(width, height);
    const std::int64_t longer = std::max(width, height);
    return shorter >= 100 && 4 * longer <= 5 * shorter;
}

// True when both signatures meet the minimum quality floor, are bit-balanced,
// and lie within the pdq/2 tolerance (<= 29 bits).
inline bool pdqAreClose(const std::array<std::uint8_t, 33> &left,
                        const std::array<std::uint8_t, 33> &right) noexcept
{
    return left[32] >= kPdqMinimumQuality
        && right[32] >= kPdqMinimumQuality
        && pdqIsBalanced(left)
        && pdqIsBalanced(right)
        && pdqHammingDistance(left, right) <= kPdqCloseTolerance;
}

// True when both signatures and their source image dimensions satisfy the full
// pdq-close/2 rule (quality >= 50, bit-balanced, cover-shaped, Hamming <= 29).
inline bool pdq2AreClose(const std::array<std::uint8_t, 33> &left, int leftWidth, int leftHeight,
                         const std::array<std::uint8_t, 33> &right, int rightWidth, int rightHeight) noexcept
{
    return coverIsShaped(leftWidth, leftHeight)
        && coverIsShaped(rightWidth, rightHeight)
        && pdqAreClose(left, right);
}

} // namespace muzaiten::features

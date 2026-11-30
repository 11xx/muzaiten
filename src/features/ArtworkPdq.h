#pragma once

#include <array>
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
inline constexpr int kPdqCloseTolerance = 31;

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
int pdqHammingDistance(const std::array<std::uint8_t, 33> &left,
                       const std::array<std::uint8_t, 33> &right) noexcept;

// True when both signatures meet the minimum quality floor and lie within the
// pdq-close/1 tolerance.
bool pdqAreClose(const std::array<std::uint8_t, 33> &left,
                 const std::array<std::uint8_t, 33> &right) noexcept;

} // namespace muzaiten::features

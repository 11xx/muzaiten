#pragma once

#include "features/ArtworkPdq.h"

#include <array>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

namespace muzaiten::features {

struct ArtworkSignatures {
    ArtworkRect crop;
    // pdq/2: 32-byte big-endian hash + 1-byte quality in [0, 100].
    std::array<std::uint8_t, 33> pdq2{};
    // placeholder/1: ThumbHash over the 32x32 OKLab grid plus aspect byte.
    std::vector<std::uint8_t> placeholder;
    // palette/1: 1-byte swatch count N in [1..5] + N * 8-byte big-endian (L, a, b, cells).
    std::vector<std::uint8_t> palette;

    bool valid() const noexcept { return crop.width > 0 && crop.height > 0 && !placeholder.empty() && !palette.empty(); }
};

struct PaletteSwatch {
    std::uint16_t L = 0;
    std::int16_t a = 0;
    std::int16_t b = 0;
    std::uint16_t cells = 0;

    bool operator==(const PaletteSwatch &) const = default;
};

// Computes pdq/2, placeholder/1, and palette/1 in exact integer arithmetic over
// an RGB888 buffer (row-major, tight stride width * 3) matching music-data draft 6.
ArtworkSignatures computeArtworkSignaturesRgb888(const std::uint8_t *rgb, int width, int height);
ArtworkSignatures computeArtworkSignaturesRgb888(int width, int height, std::span<const std::uint8_t> rgb);

// Computes pdq/2, placeholder/1, and palette/1 over an RGBA8888 buffer by
// dropping the alpha channel before cropping and signing.
ArtworkSignatures computeArtworkSignaturesRgba8888(int width, int height, std::span<const std::uint8_t> rgba);

// Converts exact integer OKLab (in units of 1/65535) back to sRGB 0x00RRGGBB.
std::uint32_t oklabToSrgb24(std::int32_t L, std::int32_t a, std::int32_t b) noexcept;

// Decodes a placeholder/1 payload to opaque RGBA8888 pixels (outW * outH * 4 bytes).
// On invalid input sets outW = outH = 0 and returns an empty vector.
std::vector<std::uint8_t> decodePlaceholderThumbHashRgba(std::span<const std::uint8_t> placeholder,
                                                         int &outW, int &outH);

// Parses and validates a palette/1 payload (1 <= N <= 5, exact length, cells sum to 1024).
std::optional<std::vector<PaletteSwatch>> decodePaletteSwatches(std::span<const std::uint8_t> palette);

// Converts the dominant (first) OKLab swatch of a valid palette/1 payload to sRGB 0x00RRGGBB.
std::optional<std::uint32_t> palettePrimaryRgb(std::span<const std::uint8_t> palette) noexcept;

// Bidirectional palette/1 comparator returning a score in [0, 1000] (>= 800 agrees),
// or -1 if either palette payload is invalid.
int paletteSimilarityScore(std::span<const std::uint8_t> left,
                           std::span<const std::uint8_t> right) noexcept;

} // namespace muzaiten::features

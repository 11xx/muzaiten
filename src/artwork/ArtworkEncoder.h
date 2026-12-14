#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace muzaiten::artwork {

inline constexpr int kMaxDecodeDimension = 16384;
inline constexpr std::uint64_t kMaxDecodePixelBytes = 128ULL * 1024 * 1024;
inline constexpr std::uint64_t kMaxEncodedFileBytes = 128ULL * 1024 * 1024;

enum class PixelFormat : std::uint8_t {
    Empty = 0,
    Rgb888 = 1,
    Rgba8888 = 2,
};

enum class RenditionFormat : std::uint8_t {
    Jpeg = 0,
    Png = 1,
};

struct RawImage {
    int width = 0;
    int height = 0;
    PixelFormat format = PixelFormat::Empty;
    std::vector<std::uint8_t> pixels;

    [[nodiscard]] constexpr int bytesPerPixel() const noexcept
    {
        switch (format) {
        case PixelFormat::Rgb888:   return 3;
        case PixelFormat::Rgba8888: return 4;
        case PixelFormat::Empty:    return 0;
        }
        return 0;
    }

    [[nodiscard]] bool valid() const noexcept
    {
        const int bpp = bytesPerPixel();
        if (width <= 0 || height <= 0 || bpp == 0 || pixels.empty()) return false;
        const std::uint64_t expected = static_cast<std::uint64_t>(width)
            * static_cast<std::uint64_t>(height) * static_cast<std::uint64_t>(bpp);
        return pixels.size() == expected;
    }

    [[nodiscard]] std::size_t stride() const noexcept
    {
        return static_cast<std::size_t>(width) * static_cast<std::size_t>(bytesPerPixel());
    }
};

struct EncodedRendition {
    int tier = 0;
    int width = 0;
    int height = 0;
    RenditionFormat format = RenditionFormat::Jpeg;
    bool opaque = true;
    std::uint32_t avgRgb = 0; // 0x00RRGGBB
    std::vector<std::uint8_t> bytes;
};

// Lowercase hex SHA-256 of arbitrary bytes (via libsodium).
[[nodiscard]] std::string sha256Hex(std::span<const std::uint8_t> data);

// True if `lowerExt` (without leading dot, lowercase) is a supported source image format.
[[nodiscard]] bool isSupportedImageExtension(std::string_view lowerExt) noexcept;

// Decodes untouched source image bytes using magic-byte format detection.
// Supports PNG, JPEG (DCT downscaling when maxHintDim > 0), BMP, and optional
// compiled-in source decoders (WebP, JXL, TIFF, GIF).
[[nodiscard]] RawImage decodeSourceBytes(std::span<const std::uint8_t> data, int maxHintDim = 0);

// True if image is RGBA8888 and at least one pixel has alpha < 255.
[[nodiscard]] bool hasRealAlpha(const RawImage &image) noexcept;

// Computes the average color packed as 0x00RRGGBB (alpha-weighted for RGBA).
[[nodiscard]] std::uint32_t computeAvgRgb(const RawImage &image) noexcept;

// Aspect-preserving square resize into `side x side` using fast integer
// separable area-averaging for downscaling and fixed-point bilinear for
// upscaling. Produces Rgb888 when the scaled image fills the square opaquely,
// and transparent-padded Rgba8888 otherwise.
[[nodiscard]] RawImage resizeSquare(const RawImage &source, int side);

// Encodes an opaque Rgb888 (or all-opaque Rgba8888) image as JPEG q90 via
// libjpeg-turbo, using 4:4:4 chroma at tiers <= 128 and 4:2:0 at tiers >= 256.
[[nodiscard]] std::vector<std::uint8_t> encodeJpeg(const RawImage &image, int tier, int quality = 90);

// Encodes an Rgb888 or Rgba8888 image as PNG via libpng (default level 3).
[[nodiscard]] std::vector<std::uint8_t> encodePng(const RawImage &image, int compressionLevel = 3);

// Single-decode multi-tier emission: produces encoded renditions for every
// tier in `tiers` (canonical tiers, in any order; emitted from largest down).
// Opaque covers encode as JPEG q90 (4:4:4 <= 128, 4:2:0 >= 256); covers with
// real alpha (including aspect-padded non-square covers) encode as PNG level 3.
[[nodiscard]] std::vector<EncodedRendition> encodeTiers(const RawImage &source,
                                                        std::span<const int> tiers);

} // namespace muzaiten::artwork

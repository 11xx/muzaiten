#pragma once

#include "scanner/ArtworkImage.h"

#include <cstdint>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <unordered_set>
#include <vector>

namespace ArtworkCodec {

// Optional one-shot callback invoked when an on-demand runtime codec (such as
// libjxl loaded via dlopen) is unavailable for a real decode attempt.
void setRuntimeWarningHandler(std::function<void(const std::string &)> handler);

// Header-first safety bounds rejecting decompression bombs before allocating
// full-resolution pixel buffers.
inline constexpr int kMaxDecodeDimension = 16384;
inline constexpr std::int64_t kMaxDecodePixelBytes = 128LL * 1024 * 1024;
inline constexpr std::int64_t kMaxEncodedFileBytes = 128LL * 1024 * 1024;

// Lowercase extensions supported by the compiled-in native decoders.
const std::unordered_set<std::string> &supportedImageExtensions();

// Decodes an image from disk or memory bytes using magic-byte format detection.
// Codecs with native downscaling (JPEG DCT scaling, WebP scaling) use maxDim as
// a target bound when the source exceeds it. Returns a null ArtworkImage on
// malformed, unsupported, or over-budget inputs.
ArtworkImage decodeFile(const std::string &path, int maxDim);
ArtworkImage decodeBytes(std::span<const std::uint8_t> data, int maxDim);

// Aspect-preserving smooth resize (box-filter area averaging for downscaling,
// bilinear interpolation for upscaling) centered into an artSize x artSize
// square. Produces Format::Rgb888 when the scaled image fills the square
// opaquely, and transparent-padded Format::Rgba8888 otherwise.
ArtworkImage squareArt(const ArtworkImage &source, int artSize);

// Encodes Rgb888 as PNG color type 2 (RGB) and Rgba8888 as color type 6 (RGBA).
std::vector<std::uint8_t> encodePng(const ArtworkImage &image);

// Reads PNG dimensions from the IHDR header without decoding pixel data.
std::optional<ArtworkSize> decodePngSize(std::span<const std::uint8_t> png);

// Decodes a PNG payload directly into an ArtworkImage.
ArtworkImage decodePng(std::span<const std::uint8_t> png);

} // namespace ArtworkCodec

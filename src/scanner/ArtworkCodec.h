#pragma once

#include "scanner/ArtworkImage.h"

#include <QByteArray>
#include <QByteArrayView>
#include <QSet>
#include <QSize>
#include <QString>

#include <functional>
#include <optional>

namespace ArtworkCodec {

// Optional one-shot callback invoked when an on-demand runtime codec (such as
// libjxl loaded via dlopen) is unavailable for a real decode attempt.
void setRuntimeWarningHandler(std::function<void(const QString &)> handler);

// Header-first safety bounds rejecting decompression bombs before allocating
// full-resolution pixel buffers.
inline constexpr int kMaxDecodeDimension = 16384;
inline constexpr qint64 kMaxDecodePixelBytes = 128LL * 1024 * 1024;
inline constexpr qint64 kMaxEncodedFileBytes = 128LL * 1024 * 1024;

// Lowercase extensions supported by the compiled-in native decoders.
const QSet<QString> &supportedImageExtensions();

// Decodes an image from disk or memory bytes using magic-byte format detection.
// Codecs with native downscaling (JPEG DCT scaling, WebP scaling) use maxDim as
// a target bound when the source exceeds it. Returns a null ArtworkImage on
// malformed, unsupported, or over-budget inputs.
ArtworkImage decodeFile(const QString &path, int maxDim);
ArtworkImage decodeBytes(QByteArrayView data, int maxDim);

// Aspect-preserving smooth resize (box-filter area averaging for downscaling,
// bilinear interpolation for upscaling) centered into an artSize x artSize
// square. Produces Format::Rgb888 when the scaled image fills the square
// opaquely, and transparent-padded Format::Rgba8888 otherwise.
ArtworkImage squareArt(const ArtworkImage &source, int artSize);

// Encodes Rgb888 as PNG color type 2 (RGB) and Rgba8888 as color type 6 (RGBA).
QByteArray encodePng(const ArtworkImage &image);

// Reads PNG dimensions from the IHDR header without decoding pixel data.
std::optional<QSize> decodePngSize(QByteArrayView png);

// Decodes a PNG payload directly into an ArtworkImage.
ArtworkImage decodePng(QByteArrayView png);

} // namespace ArtworkCodec

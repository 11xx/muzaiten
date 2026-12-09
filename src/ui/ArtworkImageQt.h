#pragma once

#include "scanner/ArtworkImage.h"

#include <QImage>

#include <cstring>

// Converts a headless ArtworkImage into a detached QImage.
inline QImage artworkImageToQImage(const ArtworkImage &image)
{
    if (image.isNull()) {
        return {};
    }
    const QImage::Format format = image.format == ArtworkImage::Format::Rgba8888
        ? QImage::Format_RGBA8888
        : QImage::Format_RGB888;
    return QImage(reinterpret_cast<const uchar *>(image.pixels.constData()),
                  image.width, image.height, image.stride(), format).copy();
}

// Converts a QImage into a tightly packed headless ArtworkImage.
inline ArtworkImage qImageToArtworkImage(const QImage &image)
{
    if (image.isNull()) {
        return {};
    }
    const bool hasAlpha = image.hasAlphaChannel();
    const QImage::Format targetFormat = hasAlpha ? QImage::Format_RGBA8888 : QImage::Format_RGB888;
    const QImage converted = image.format() == targetFormat ? image : image.convertToFormat(targetFormat);
    if (converted.isNull()) {
        return {};
    }
    ArtworkImage out;
    out.width = converted.width();
    out.height = converted.height();
    out.format = hasAlpha ? ArtworkImage::Format::Rgba8888 : ArtworkImage::Format::Rgb888;
    const qsizetype rowBytes = out.stride();
    out.pixels.resize(rowBytes * static_cast<qsizetype>(out.height));
    auto *dst = reinterpret_cast<uchar *>(out.pixels.data());
    for (int y = 0; y < out.height; ++y) {
        std::memcpy(dst + static_cast<qsizetype>(y) * rowBytes,
                    converted.constScanLine(y),
                    static_cast<size_t>(rowBytes));
    }
    return out;
}

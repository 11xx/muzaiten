#pragma once

#include <QByteArray>
#include <QMetaType>
#include <QtTypes>

#include <cstdint>
#include <cstring>

struct ArtworkSize {
    int width = 0;
    int height = 0;

    [[nodiscard]] constexpr bool isEmpty() const noexcept { return width <= 0 || height <= 0; }
    [[nodiscard]] constexpr bool isValid() const noexcept { return width >= 0 && height >= 0; }

    // Equivalent to QSize::scaled(maxW, maxH, Qt::KeepAspectRatio).
    [[nodiscard]] constexpr ArtworkSize scaledKeepingAspect(int maxW, int maxH) const noexcept
    {
        if (width <= 0 || height <= 0 || maxW <= 0 || maxH <= 0) {
            return {0, 0};
        }
        const int64_t rw = (static_cast<int64_t>(maxH) * width + height / 2) / height;
        if (rw <= maxW) {
            return {static_cast<int>(rw), maxH};
        }
        const int64_t rh = (static_cast<int64_t>(maxW) * height + width / 2) / width;
        return {maxW, static_cast<int>(rh)};
    }

    constexpr bool operator==(const ArtworkSize &) const noexcept = default;
};

// Tightly packed 8-bit RGB/RGBA image buffer usable in headless runtimes.
// Scanlines carry no padding: byte count is width * bytesPerPixel() * height.
struct ArtworkImage {
    enum class Format : quint8 {
        Empty = 0,
        Rgb888 = 1,
        Rgba8888 = 2,
    };

    int width = 0;
    int height = 0;
    Format format = Format::Empty;
    QByteArray pixels;

    [[nodiscard]] constexpr int bytesPerPixel() const noexcept
    {
        switch (format) {
        case Format::Rgb888:
            return 3;
        case Format::Rgba8888:
            return 4;
        case Format::Empty:
            return 0;
        }
        return 0;
    }

    [[nodiscard]] constexpr bool hasAlpha() const noexcept
    {
        return format == Format::Rgba8888;
    }

    [[nodiscard]] bool isNull() const noexcept
    {
        const int bpp = bytesPerPixel();
        if (width <= 0 || height <= 0 || bpp == 0 || pixels.isEmpty()) {
            return true;
        }
        const quint64 expected = static_cast<quint64>(width)
            * static_cast<quint64>(height)
            * static_cast<quint64>(bpp);
        return static_cast<quint64>(pixels.size()) != expected;
    }

    [[nodiscard]] ArtworkSize size() const noexcept
    {
        return {width, height};
    }

    [[nodiscard]] qsizetype stride() const noexcept
    {
        return static_cast<qsizetype>(width) * static_cast<qsizetype>(bytesPerPixel());
    }

    // Returns tightly packed straight RGBA8888 bytes for either RGB or RGBA inputs.
    [[nodiscard]] QByteArray toRgba8888() const
    {
        if (isNull()) {
            return {};
        }
        if (format == Format::Rgba8888) {
            return pixels;
        }
        const qsizetype pixelCount = static_cast<qsizetype>(width) * static_cast<qsizetype>(height);
        QByteArray rgba(pixelCount * 4, Qt::Uninitialized);
        const auto *src = reinterpret_cast<const uchar *>(pixels.constData());
        auto *dst = reinterpret_cast<uchar *>(rgba.data());
        for (qsizetype i = 0; i < pixelCount; ++i) {
            dst[i * 4 + 0] = src[i * 3 + 0];
            dst[i * 4 + 1] = src[i * 3 + 1];
            dst[i * 4 + 2] = src[i * 3 + 2];
            dst[i * 4 + 3] = 255;
        }
        return rgba;
    }

    bool operator==(const ArtworkImage &) const = default;
};

Q_DECLARE_METATYPE(ArtworkImage)

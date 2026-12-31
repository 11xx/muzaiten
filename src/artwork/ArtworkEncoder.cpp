#include "artwork/ArtworkEncoder.h"

#include <algorithm>
#include <array>
#include <bit>
#include <csetjmp>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <mutex>
#include <utility>
#include <vector>

#include <jpeglib.h>
#include <png.h>
#include <sodium/crypto_hash_sha256.h>

#ifdef MUZAITEN_HAVE_WEBP
#include <webp/decode.h>
#endif

#ifdef MUZAITEN_HAVE_JXL
#include <dlfcn.h>
#include <jxl/decode.h>
#endif

#ifdef MUZAITEN_HAVE_TIFF
#include <tiffio.h>
#endif

#ifdef MUZAITEN_HAVE_GIF
#include <gif_lib.h>
#endif

namespace muzaiten::artwork {
namespace {

template <typename Fn>
struct ScopeExit {
    Fn fn;
    bool active = true;
    explicit ScopeExit(Fn f) : fn(std::move(f)) {}
    ~ScopeExit() { if (active) fn(); }
    ScopeExit(const ScopeExit &) = delete;
    ScopeExit &operator=(const ScopeExit &) = delete;
};

template <typename Fn>
[[nodiscard]] ScopeExit<std::decay_t<Fn>> onScopeExit(Fn &&fn)
{
    return ScopeExit<std::decay_t<Fn>>(std::forward<Fn>(fn));
}

constexpr bool withinDecodeBudget(std::uint64_t width, std::uint64_t height, int bytesPerPixel) noexcept
{
    if (width == 0 || height == 0 || bytesPerPixel <= 0) return false;
    if (width > static_cast<std::uint64_t>(kMaxDecodeDimension)
        || height > static_cast<std::uint64_t>(kMaxDecodeDimension)) {
        return false;
    }
    return width * height * static_cast<std::uint64_t>(bytesPerPixel) <= kMaxDecodePixelBytes;
}

constexpr std::uint16_t readLe16(const std::uint8_t *p) noexcept
{
    return static_cast<std::uint16_t>(static_cast<std::uint16_t>(p[0])
        | (static_cast<std::uint16_t>(p[1]) << 8U));
}

constexpr std::uint32_t readLe32(const std::uint8_t *p) noexcept
{
    return static_cast<std::uint32_t>(p[0])
        | (static_cast<std::uint32_t>(p[1]) << 8U)
        | (static_cast<std::uint32_t>(p[2]) << 16U)
        | (static_cast<std::uint32_t>(p[3]) << 24U);
}

constexpr std::int32_t readLeI32(const std::uint8_t *p) noexcept
{
    return static_cast<std::int32_t>(readLe32(p));
}

std::pair<int, int> fitAspect(int srcW, int srcH, int bound) noexcept
{
    if (srcW <= 0 || srcH <= 0 || bound <= 0) return {0, 0};
    if (srcW >= srcH) {
        const std::int64_t scaledH = (static_cast<std::int64_t>(srcH) * bound + srcW / 2) / srcW;
        return {bound, static_cast<int>(std::max<std::int64_t>(1, scaledH))};
    }
    const std::int64_t scaledW = (static_cast<std::int64_t>(srcW) * bound + srcH / 2) / srcH;
    return {static_cast<int>(std::max<std::int64_t>(1, scaledW)), bound};
}

RawImage packRgbaToRgb(const RawImage &rgba)
{
    RawImage rgb;
    rgb.width = rgba.width;
    rgb.height = rgba.height;
    rgb.format = PixelFormat::Rgb888;
    const std::size_t count = static_cast<std::size_t>(rgba.width) * static_cast<std::size_t>(rgba.height);
    rgb.pixels.resize(count * 3U);
    const std::uint8_t *src = rgba.pixels.data();
    std::uint8_t *dst = rgb.pixels.data();
    for (std::size_t i = 0; i < count; ++i) {
        dst[i * 3U + 0U] = src[i * 4U + 0U];
        dst[i * 3U + 1U] = src[i * 4U + 1U];
        dst[i * 3U + 2U] = src[i * 4U + 2U];
    }
    return rgb;
}

// ---------------------------------------------------------------------------
// PNG (libpng)
// ---------------------------------------------------------------------------

struct PngReadState {
    std::span<const std::uint8_t> bytes;
    std::size_t offset = 0;
};

void pngErrorFn(png_structp png, png_const_charp)
{
    png_longjmp(png, 1);
}

void pngWarnFn(png_structp, png_const_charp) {}

void pngReadFn(png_structp png, png_bytep out, png_size_t size)
{
    auto &state = *static_cast<PngReadState *>(png_get_io_ptr(png));
    if (size > state.bytes.size() - state.offset) {
        png_error(png, "Unexpected end of PNG stream");
    }
    std::memcpy(out, state.bytes.data() + state.offset, size);
    state.offset += size;
}

void pngWriteFn(png_structp png, png_bytep data, png_size_t length)
{
    auto *out = static_cast<std::vector<std::uint8_t> *>(png_get_io_ptr(png));
    const std::size_t prev = out->size();
    out->resize(prev + length);
    std::memcpy(out->data() + prev, data, length);
}

void pngFlushFn(png_structp) {}

bool readPngPixels(png_structp png, png_infop info, RawImage &out)
{
    if (setjmp(png_jmpbuf(png))) {
        return false;
    }
    png_read_info(png, info);
    const png_uint_32 w = png_get_image_width(png, info);
    const png_uint_32 h = png_get_image_height(png, info);
    const png_byte colorType = png_get_color_type(png, info);
    const png_byte bitDepth = png_get_bit_depth(png, info);
    const bool hasTrns = png_get_valid(png, info, PNG_INFO_tRNS) != 0;
    const bool hasAlpha = ((colorType & PNG_COLOR_MASK_ALPHA) != 0) || hasTrns;
    const int bpp = hasAlpha ? 4 : 3;

    if (!withinDecodeBudget(w, h, bpp)) return false;

    if (bitDepth == 16) png_set_strip_16(png);
    if (colorType == PNG_COLOR_TYPE_PALETTE) png_set_palette_to_rgb(png);
    if (colorType == PNG_COLOR_TYPE_GRAY && bitDepth < 8) png_set_expand_gray_1_2_4_to_8(png);
    if (hasTrns) png_set_tRNS_to_alpha(png);
    if (colorType == PNG_COLOR_TYPE_GRAY || colorType == PNG_COLOR_TYPE_GRAY_ALPHA) png_set_gray_to_rgb(png);

    const int passes = png_set_interlace_handling(png);
    png_read_update_info(png, info);

    const std::size_t expectedStride = static_cast<std::size_t>(w) * static_cast<std::size_t>(bpp);
    if (png_get_bit_depth(png, info) != 8
        || png_get_channels(png, info) != bpp
        || png_get_rowbytes(png, info) != expectedStride) {
        return false;
    }

    out.width = static_cast<int>(w);
    out.height = static_cast<int>(h);
    out.format = hasAlpha ? PixelFormat::Rgba8888 : PixelFormat::Rgb888;
    out.pixels.resize(expectedStride * static_cast<std::size_t>(h));

    png_bytep pixels = out.pixels.data();
    if (passes > 1) {
        std::memset(pixels, 0, out.pixels.size());
    }
    for (int pass = 0; pass < passes; ++pass) {
        for (png_uint_32 y = 0; y < h; ++y) {
            png_read_row(png, pixels + static_cast<std::size_t>(y) * expectedStride, nullptr);
        }
    }
    png_read_end(png, nullptr);
    return true;
}

RawImage decodePng(std::span<const std::uint8_t> data)
{
    if (data.size() < 8 || png_sig_cmp(data.data(), 0, 8) != 0) return {};
    png_structp png = png_create_read_struct(PNG_LIBPNG_VER_STRING, nullptr, pngErrorFn, pngWarnFn);
    if (!png) return {};
    png_infop info = png_create_info_struct(png);
    auto cleanup = onScopeExit([&] { png_destroy_read_struct(&png, &info, nullptr); });
    if (!info) return {};

    png_set_user_limits(png, static_cast<png_uint_32>(kMaxDecodeDimension),
                        static_cast<png_uint_32>(kMaxDecodeDimension));
    png_set_chunk_malloc_max(png, 8 * 1024 * 1024);

    PngReadState state{data, 0};
    png_set_read_fn(png, &state, pngReadFn);

    RawImage out;
    if (!readPngPixels(png, info, out)) return {};
    return out;
}

bool writePngPixels(png_structp png, png_infop info, const RawImage &image, int colorType, int compressionLevel)
{
    if (setjmp(png_jmpbuf(png))) {
        return false;
    }
    png_set_compression_level(png, std::clamp(compressionLevel, 0, 9));
    png_set_IHDR(png, info,
                 static_cast<png_uint_32>(image.width),
                 static_cast<png_uint_32>(image.height),
                 8, colorType, PNG_INTERLACE_NONE,
                 PNG_COMPRESSION_TYPE_DEFAULT, PNG_FILTER_TYPE_DEFAULT);
    png_write_info(png, info);

    const std::size_t stride = image.stride();
    const std::uint8_t *pixels = image.pixels.data();
    for (int y = 0; y < image.height; ++y) {
        png_write_row(png, pixels + static_cast<std::size_t>(y) * stride);
    }
    png_write_end(png, nullptr);
    return true;
}

// ---------------------------------------------------------------------------
// JPEG (libjpeg-turbo)
// ---------------------------------------------------------------------------

struct JpegErrorMgr {
    jpeg_error_mgr pub{};
    std::jmp_buf jump;
};

void jpegErrorExit(j_common_ptr cinfo)
{
    auto *err = reinterpret_cast<JpegErrorMgr *>(cinfo->err);
    std::longjmp(err->jump, 1);
}

void jpegOutputMessage(j_common_ptr) {}

// The Exif orientation (1 to 8) of a JPEG, or 1 when it has none.
int exifOrientation(std::span<const std::uint8_t> app1) noexcept
{
    static constexpr std::uint8_t kExif[6] = {'E', 'x', 'i', 'f', 0, 0};
    if (app1.size() < sizeof(kExif) + 8 || std::memcmp(app1.data(), kExif, sizeof(kExif)) != 0) return 1;
    const auto tiff = app1.subspan(sizeof(kExif));
    const bool little = tiff[0] == 'I' && tiff[1] == 'I';
    if (!little && !(tiff[0] == 'M' && tiff[1] == 'M')) return 1;
    const auto u16 = [&](std::size_t at) {
        return little ? static_cast<std::uint32_t>(tiff[at] | (tiff[at + 1] << 8))
                      : static_cast<std::uint32_t>((tiff[at] << 8) | tiff[at + 1]);
    };
    const auto u32 = [&](std::size_t at) {
        return little ? u16(at) | (u16(at + 2) << 16U) : (u16(at) << 16U) | u16(at + 2);
    };
    const std::size_t directory = u32(4);
    if (u16(2) != 42U || directory > tiff.size() - 2) return 1;
    const std::size_t entries = u16(directory);
    for (std::size_t i = 0; i < entries; ++i) {
        const std::size_t at = directory + 2 + i * 12;
        if (at + 12 > tiff.size()) return 1;
        if (u16(at) != 0x0112U) continue;
        const std::uint32_t value = u16(at + 8);
        const bool isShort = u16(at + 2) == 3U && u32(at + 4) == 1U;
        return isShort && value >= 1U && value <= 8U ? static_cast<int>(value) : 1;
    }
    return 1;
}

// Turns stored RGB pixels the way the Exif orientation says to show them.
RawImage applyOrientation(RawImage image, int orientation)
{
    if (orientation <= 1 || orientation > 8) return image;
    const bool swapped = orientation >= 5;
    const int w = image.width;
    const int h = image.height;
    RawImage out;
    out.width = swapped ? h : w;
    out.height = swapped ? w : h;
    out.format = image.format;
    out.pixels.resize(image.pixels.size());
    std::uint8_t *dst = out.pixels.data();
    for (int y = 0; y < out.height; ++y) {
        for (int x = 0; x < out.width; ++x) {
            const int alongX = swapped ? y : x;
            const int alongY = swapped ? x : y;
            const bool flipX = orientation == 2 || orientation == 3 || orientation == 7 || orientation == 8;
            const bool flipY = orientation == 3 || orientation == 4 || orientation == 6 || orientation == 7;
            const auto sx = static_cast<std::size_t>(flipX ? w - 1 - alongX : alongX);
            const auto sy = static_cast<std::size_t>(flipY ? h - 1 - alongY : alongY);
            std::memcpy(dst, image.pixels.data() + (sy * static_cast<std::size_t>(w) + sx) * 3U, 3);
            dst += 3;
        }
    }
    return out;
}

bool decodeJpegPixels(jpeg_decompress_struct &cinfo, JpegErrorMgr &jerr,
                      std::span<const std::uint8_t> data, int maxHintDim,
                      RawImage &out, std::vector<std::uint8_t> &cmykRow, int &orientation)
{
    if (setjmp(jerr.jump)) {
        return false;
    }
    jpeg_create_decompress(&cinfo);
    jpeg_mem_src(&cinfo, data.data(), static_cast<unsigned long>(data.size()));
    jpeg_save_markers(&cinfo, JPEG_APP0 + 1, 0xFFFF);
    if (jpeg_read_header(&cinfo, TRUE) != JPEG_HEADER_OK) return false;
    for (auto *marker = cinfo.marker_list; marker != nullptr && orientation == 1; marker = marker->next) {
        orientation = exifOrientation({marker->data, marker->data_length});
    }
    if (cinfo.image_width == 0 || cinfo.image_height == 0
        || cinfo.image_width > static_cast<JDIMENSION>(kMaxDecodeDimension)
        || cinfo.image_height > static_cast<JDIMENSION>(kMaxDecodeDimension)) {
        return false;
    }

    if (maxHintDim > 0) {
        const unsigned int nativeMax = std::max(cinfo.image_width, cinfo.image_height);
        if (nativeMax > static_cast<unsigned int>(maxHintDim)) {
            cinfo.scale_denom = 8;
            unsigned int num = 8;
            for (unsigned int candidate = 1; candidate <= 8; ++candidate) {
                if ((nativeMax * candidate) / 8 >= static_cast<unsigned int>(maxHintDim)) {
                    num = candidate;
                    break;
                }
            }
            cinfo.scale_num = num;
        }
    }

    const bool isCmyk = (cinfo.jpeg_color_space == JCS_CMYK || cinfo.jpeg_color_space == JCS_YCCK);
    cinfo.out_color_space = isCmyk ? JCS_CMYK : JCS_RGB;
    jpeg_calc_output_dimensions(&cinfo);

    if (!withinDecodeBudget(cinfo.output_width, cinfo.output_height, 3)) return false;
    if (!jpeg_start_decompress(&cinfo)) return false;
    if (!withinDecodeBudget(cinfo.output_width, cinfo.output_height, 3)
        || cinfo.output_components != (isCmyk ? 4 : 3)) {
        return false;
    }

    out.width = static_cast<int>(cinfo.output_width);
    out.height = static_cast<int>(cinfo.output_height);
    out.format = PixelFormat::Rgb888;
    const std::size_t dstStride = static_cast<std::size_t>(out.width) * 3U;
    out.pixels.resize(dstStride * static_cast<std::size_t>(out.height));

    std::uint8_t *dstPixels = out.pixels.data();
    if (isCmyk) {
        cmykRow.resize(static_cast<std::size_t>(out.width) * 4U);
        JSAMPLE *srcRow = cmykRow.data();
        while (cinfo.output_scanline < cinfo.output_height) {
            const JDIMENSION y = cinfo.output_scanline;
            if (jpeg_read_scanlines(&cinfo, &srcRow, 1) != 1) return false;
            std::uint8_t *dst = dstPixels + static_cast<std::size_t>(y) * dstStride;
            for (int x = 0; x < out.width; ++x) {
                const unsigned int c = srcRow[x * 4 + 0];
                const unsigned int m = srcRow[x * 4 + 1];
                const unsigned int yComp = srcRow[x * 4 + 2];
                const unsigned int k = srcRow[x * 4 + 3];
                dst[x * 3 + 0] = static_cast<std::uint8_t>((c * k + 127U) / 255U);
                dst[x * 3 + 1] = static_cast<std::uint8_t>((m * k + 127U) / 255U);
                dst[x * 3 + 2] = static_cast<std::uint8_t>((yComp * k + 127U) / 255U);
            }
        }
    } else {
        while (cinfo.output_scanline < cinfo.output_height) {
            JSAMPLE *row = dstPixels + static_cast<std::size_t>(cinfo.output_scanline) * dstStride;
            if (jpeg_read_scanlines(&cinfo, &row, 1) != 1) return false;
        }
    }

    jpeg_finish_decompress(&cinfo);
    return true;
}

RawImage decodeJpeg(std::span<const std::uint8_t> data, int maxHintDim)
{
    jpeg_decompress_struct cinfo{};
    JpegErrorMgr jerr{};
    cinfo.err = jpeg_std_error(&jerr.pub);
    jerr.pub.error_exit = jpegErrorExit;
    jerr.pub.output_message = jpegOutputMessage;
    auto cleanup = onScopeExit([&] { jpeg_destroy_decompress(&cinfo); });

    RawImage out;
    std::vector<std::uint8_t> cmykRow;
    int orientation = 1;
    if (!decodeJpegPixels(cinfo, jerr, data, maxHintDim, out, cmykRow, orientation)) return {};
    return applyOrientation(std::move(out), orientation);
}

bool encodeJpegPixels(jpeg_compress_struct &cinfo, JpegErrorMgr &jerr,
                      const RawImage &rgb, int tier, int quality,
                      unsigned char *&memBuf, unsigned long &memSize)
{
    if (setjmp(jerr.jump)) {
        return false;
    }
    jpeg_create_compress(&cinfo);
    jpeg_mem_dest(&cinfo, &memBuf, &memSize);

    cinfo.image_width = static_cast<JDIMENSION>(rgb.width);
    cinfo.image_height = static_cast<JDIMENSION>(rgb.height);
    cinfo.input_components = 3;
    cinfo.in_color_space = JCS_RGB;

    jpeg_set_defaults(&cinfo);
    jpeg_set_quality(&cinfo, std::clamp(quality, 1, 100), TRUE);

    // 4:4:4 chroma at 64/128 px for crisp small covers; 4:2:0 at 256+ px.
    if (tier <= 128) {
        cinfo.comp_info[0].h_samp_factor = 1;
        cinfo.comp_info[0].v_samp_factor = 1;
    } else {
        cinfo.comp_info[0].h_samp_factor = 2;
        cinfo.comp_info[0].v_samp_factor = 2;
    }
    cinfo.comp_info[1].h_samp_factor = 1;
    cinfo.comp_info[1].v_samp_factor = 1;
    cinfo.comp_info[2].h_samp_factor = 1;
    cinfo.comp_info[2].v_samp_factor = 1;

    jpeg_start_compress(&cinfo, TRUE);
    const std::size_t stride = rgb.stride();
    const std::uint8_t *pixels = rgb.pixels.data();
    while (cinfo.next_scanline < cinfo.image_height) {
        JSAMPROW row = const_cast<JSAMPROW>(pixels + static_cast<std::size_t>(cinfo.next_scanline) * stride);
        jpeg_write_scanlines(&cinfo, &row, 1);
    }
    jpeg_finish_compress(&cinfo);
    return true;
}

// ---------------------------------------------------------------------------
// BMP (uncompressed 24-bit and 32-bit DIB)
// ---------------------------------------------------------------------------

std::uint8_t extractMaskedChannel(std::uint32_t pixel, std::uint32_t mask) noexcept
{
    if (mask == 0) return 0;
    const int shift = std::countr_zero(mask);
    const std::uint32_t shifted = (pixel & mask) >> shift;
    const std::uint32_t maxVal = mask >> shift;
    if (maxVal == 255U) return static_cast<std::uint8_t>(shifted);
    return static_cast<std::uint8_t>((shifted * 255U + maxVal / 2U) / maxVal);
}

RawImage decodeBmp(std::span<const std::uint8_t> data)
{
    if (data.size() < 54 || data[0] != 'B' || data[1] != 'M') return {};
    const std::uint8_t *raw = data.data();
    const std::uint32_t pixelOffset = readLe32(raw + 10);
    const std::uint32_t dibSize = readLe32(raw + 14);
    if (dibSize < 40U || static_cast<std::uint64_t>(dibSize) + 14ULL > data.size()) return {};

    const std::int32_t rawWidth = readLeI32(raw + 18);
    const std::int32_t rawHeight = readLeI32(raw + 22);
    const std::uint16_t planes = readLe16(raw + 26);
    const std::uint16_t bitCount = readLe16(raw + 28);
    const std::uint32_t compression = readLe32(raw + 30);

    if (planes != 1 || rawWidth <= 0 || rawHeight == 0
        || rawHeight == std::numeric_limits<std::int32_t>::min()) {
        return {};
    }
    if (bitCount != 24 && bitCount != 32) return {};
    const bool bitfields = (compression == 3U);
    if (compression != 0U && !(bitCount == 32 && bitfields)) return {};

    const bool topDown = rawHeight < 0;
    const int width = static_cast<int>(rawWidth);
    const int height = static_cast<int>(topDown ? -rawHeight : rawHeight);
    const int bpp = (bitCount == 32) ? 4 : 3;
    if (!withinDecodeBudget(static_cast<std::uint64_t>(width), static_cast<std::uint64_t>(height), bpp)) {
        return {};
    }

    const std::uint64_t srcStride = (bitCount == 24)
        ? ((static_cast<std::uint64_t>(width) * 3ULL + 3ULL) & ~3ULL)
        : (static_cast<std::uint64_t>(width) * 4ULL);
    const std::uint64_t minHeaderEnd = 14ULL + static_cast<std::uint64_t>(dibSize);
    if (pixelOffset < minHeaderEnd || pixelOffset > data.size()) return {};
    if (static_cast<std::uint64_t>(pixelOffset) + srcStride * static_cast<std::uint64_t>(height) > data.size()) {
        return {};
    }

    const std::uint8_t *srcBase = raw + pixelOffset;
    if (bitCount == 24) {
        RawImage out;
        out.width = width;
        out.height = height;
        out.format = PixelFormat::Rgb888;
        const std::size_t dstStride = static_cast<std::size_t>(width) * 3U;
        out.pixels.resize(dstStride * static_cast<std::size_t>(height));
        for (int y = 0; y < height; ++y) {
            const int dstY = topDown ? y : (height - 1 - y);
            const std::uint8_t *src = srcBase + static_cast<std::size_t>(y) * srcStride;
            std::uint8_t *dst = out.pixels.data() + static_cast<std::size_t>(dstY) * dstStride;
            for (int x = 0; x < width; ++x) {
                dst[x * 3 + 0] = src[x * 3 + 2];
                dst[x * 3 + 1] = src[x * 3 + 1];
                dst[x * 3 + 2] = src[x * 3 + 0];
            }
        }
        return out;
    }

    std::uint32_t rMask = 0x00ff0000U;
    std::uint32_t gMask = 0x0000ff00U;
    std::uint32_t bMask = 0x000000ffU;
    std::uint32_t aMask = 0xff000000U;
    bool explicitAlphaMask = false;
    if (bitfields) {
        const std::uint64_t maskEnd = (dibSize >= 56U) ? 70ULL : 66ULL;
        if (maskEnd > data.size()) return {};
        rMask = readLe32(raw + 54);
        gMask = readLe32(raw + 58);
        bMask = readLe32(raw + 62);
        aMask = (dibSize >= 56U) ? readLe32(raw + 66) : 0U;
        explicitAlphaMask = (aMask != 0U);
        if (rMask == 0U || gMask == 0U || bMask == 0U) return {};
    } else if (dibSize >= 108U) {
        aMask = readLe32(raw + 66);
        explicitAlphaMask = (aMask != 0U);
    }

    RawImage out;
    out.width = width;
    out.height = height;
    out.format = PixelFormat::Rgba8888;
    const std::size_t dstStride = static_cast<std::size_t>(width) * 4U;
    out.pixels.resize(dstStride * static_cast<std::size_t>(height));
    bool anyNonZeroAlpha = false;
    for (int y = 0; y < height; ++y) {
        const int dstY = topDown ? y : (height - 1 - y);
        const std::uint8_t *src = srcBase + static_cast<std::size_t>(y) * srcStride;
        std::uint8_t *dst = out.pixels.data() + static_cast<std::size_t>(dstY) * dstStride;
        if (!bitfields) {
            for (int x = 0; x < width; ++x) {
                const std::uint8_t a = src[x * 4 + 3];
                if (a != 0) anyNonZeroAlpha = true;
                dst[x * 4 + 0] = src[x * 4 + 2];
                dst[x * 4 + 1] = src[x * 4 + 1];
                dst[x * 4 + 2] = src[x * 4 + 0];
                dst[x * 4 + 3] = a;
            }
        } else {
            for (int x = 0; x < width; ++x) {
                const std::uint32_t px = readLe32(src + static_cast<std::size_t>(x) * 4U);
                const std::uint8_t a = explicitAlphaMask ? extractMaskedChannel(px, aMask) : 255U;
                if (a != 0) anyNonZeroAlpha = true;
                dst[x * 4 + 0] = extractMaskedChannel(px, rMask);
                dst[x * 4 + 1] = extractMaskedChannel(px, gMask);
                dst[x * 4 + 2] = extractMaskedChannel(px, bMask);
                dst[x * 4 + 3] = a;
            }
        }
    }
    if (!explicitAlphaMask && (!anyNonZeroAlpha || bitfields)) {
        return packRgbaToRgb(out);
    }
    return out;
}

// ---------------------------------------------------------------------------
// Optional source decoders (never used for cache output)
// ---------------------------------------------------------------------------

#ifdef MUZAITEN_HAVE_WEBP
RawImage decodeWebp(std::span<const std::uint8_t> data, int maxHintDim)
{
    WebPDecoderConfig config;
    if (!WebPInitDecoderConfig(&config)) return {};
    auto cleanup = onScopeExit([&] { WebPFreeDecBuffer(&config.output); });

    if (WebPGetFeatures(data.data(), data.size(), &config.input) != VP8_STATUS_OK) return {};
    if (config.input.width <= 0 || config.input.height <= 0
        || config.input.width > kMaxDecodeDimension || config.input.height > kMaxDecodeDimension) {
        return {};
    }

    int outW = config.input.width;
    int outH = config.input.height;
    if (maxHintDim > 0 && (outW > maxHintDim || outH > maxHintDim)) {
        const auto [fw, fh] = fitAspect(outW, outH, maxHintDim);
        outW = fw;
        outH = fh;
        config.options.use_scaling = 1;
        config.options.scaled_width = outW;
        config.options.scaled_height = outH;
    }

    const bool hasAlpha = config.input.has_alpha != 0;
    const int bpp = hasAlpha ? 4 : 3;
    if (!withinDecodeBudget(static_cast<std::uint64_t>(outW), static_cast<std::uint64_t>(outH), bpp)) {
        return {};
    }

    RawImage out;
    out.width = outW;
    out.height = outH;
    out.format = hasAlpha ? PixelFormat::Rgba8888 : PixelFormat::Rgb888;
    out.pixels.resize(static_cast<std::size_t>(outW) * static_cast<std::size_t>(outH) * static_cast<std::size_t>(bpp));

    config.output.colorspace = hasAlpha ? MODE_RGBA : MODE_RGB;
    config.output.is_external_memory = 1;
    config.output.u.RGBA.rgba = out.pixels.data();
    config.output.u.RGBA.stride = outW * bpp;
    config.output.u.RGBA.size = out.pixels.size();

    if (WebPDecode(data.data(), data.size(), &config) != VP8_STATUS_OK) return {};
    return out;
}
#endif

#ifdef MUZAITEN_HAVE_JXL
#ifndef MUZAITEN_JXL_SONAME
#define MUZAITEN_JXL_SONAME "libjxl.so"
#endif

bool hasJxlSignature(std::span<const std::uint8_t> data) noexcept
{
    if (data.size() >= 2 && data[0] == 0xFF && data[1] == 0x0A) return true;
    static constexpr std::uint8_t kContainer[12] = {
        0x00, 0x00, 0x00, 0x0C, 'J', 'X', 'L', ' ', 0x0D, 0x0A, 0x87, 0x0A
    };
    return data.size() >= sizeof(kContainer) && std::memcmp(data.data(), kContainer, sizeof(kContainer)) == 0;
}

struct JxlRuntimeApi {
    void *handle = nullptr;
    bool ready = false;
    JxlSignature (*signatureCheck)(const uint8_t *, size_t) = nullptr;
    JxlDecoder *(*decoderCreate)(const JxlMemoryManager *) = nullptr;
    void (*decoderDestroy)(JxlDecoder *) = nullptr;
    JxlDecoderStatus (*setUnpremultiplyAlpha)(JxlDecoder *, JXL_BOOL) = nullptr;
    JxlDecoderStatus (*subscribeEvents)(JxlDecoder *, int) = nullptr;
    JxlDecoderStatus (*setInput)(JxlDecoder *, const uint8_t *, size_t) = nullptr;
    void (*closeInput)(JxlDecoder *) = nullptr;
    JxlDecoderStatus (*processInput)(JxlDecoder *) = nullptr;
    JxlDecoderStatus (*getBasicInfo)(const JxlDecoder *, JxlBasicInfo *) = nullptr;
    JxlDecoderStatus (*imageOutBufferSize)(const JxlDecoder *, const JxlPixelFormat *, size_t *) = nullptr;
    JxlDecoderStatus (*setImageOutBuffer)(JxlDecoder *, const JxlPixelFormat *, void *, size_t) = nullptr;
};

template <typename Fn>
bool bindJxlSym(void *handle, const char *name, Fn &slot) noexcept
{
    void *sym = ::dlsym(handle, name);
    if (!sym) return false;
    std::memcpy(&slot, &sym, sizeof(slot));
    return true;
}

const JxlRuntimeApi *loadJxlRuntimeApi()
{
    static JxlRuntimeApi api;
    static std::once_flag once;
    std::call_once(once, [] {
        void *h = ::dlopen(MUZAITEN_JXL_SONAME, RTLD_LAZY | RTLD_LOCAL);
        if (!h) return;
        JxlRuntimeApi loaded;
        loaded.handle = h;
        const bool ok =
            bindJxlSym(h, "JxlSignatureCheck", loaded.signatureCheck) &&
            bindJxlSym(h, "JxlDecoderCreate", loaded.decoderCreate) &&
            bindJxlSym(h, "JxlDecoderDestroy", loaded.decoderDestroy) &&
            bindJxlSym(h, "JxlDecoderSetUnpremultiplyAlpha", loaded.setUnpremultiplyAlpha) &&
            bindJxlSym(h, "JxlDecoderSubscribeEvents", loaded.subscribeEvents) &&
            bindJxlSym(h, "JxlDecoderSetInput", loaded.setInput) &&
            bindJxlSym(h, "JxlDecoderCloseInput", loaded.closeInput) &&
            bindJxlSym(h, "JxlDecoderProcessInput", loaded.processInput) &&
            bindJxlSym(h, "JxlDecoderGetBasicInfo", loaded.getBasicInfo) &&
            bindJxlSym(h, "JxlDecoderImageOutBufferSize", loaded.imageOutBufferSize) &&
            bindJxlSym(h, "JxlDecoderSetImageOutBuffer", loaded.setImageOutBuffer);
        if (!ok) {
            ::dlclose(h);
            return;
        }
        loaded.ready = true;
        api = loaded;
    });
    return api.ready ? &api : nullptr;
}

RawImage decodeJxl(std::span<const std::uint8_t> data)
{
    const auto *jxl = loadJxlRuntimeApi();
    if (!jxl) return {};
    const JxlSignature sig = jxl->signatureCheck(data.data(), data.size());
    if (sig != JXL_SIG_CODESTREAM && sig != JXL_SIG_CONTAINER) return {};

    JxlDecoder *dec = jxl->decoderCreate(nullptr);
    if (!dec) return {};
    auto cleanup = onScopeExit([&] { jxl->decoderDestroy(dec); });

    if (jxl->setUnpremultiplyAlpha(dec, JXL_TRUE) != JXL_DEC_SUCCESS) return {};
    if (jxl->subscribeEvents(dec, JXL_DEC_BASIC_INFO | JXL_DEC_FULL_IMAGE) != JXL_DEC_SUCCESS) return {};
    if (jxl->setInput(dec, data.data(), data.size()) != JXL_DEC_SUCCESS) return {};
    jxl->closeInput(dec);

    RawImage out;
    JxlPixelFormat format{4, JXL_TYPE_UINT8, JXL_NATIVE_ENDIAN, 0};
    bool hasBasicInfo = false;
    bool decodedFrame = false;

    for (;;) {
        const JxlDecoderStatus status = jxl->processInput(dec);
        if (status == JXL_DEC_BASIC_INFO) {
            JxlBasicInfo info{};
            if (jxl->getBasicInfo(dec, &info) != JXL_DEC_SUCCESS) return {};
            const bool hasAlpha = info.alpha_bits > 0;
            const int bpp = hasAlpha ? 4 : 3;
            if (!withinDecodeBudget(info.xsize, info.ysize, bpp)) return {};
            format.num_channels = static_cast<uint32_t>(bpp);
            out.width = static_cast<int>(info.xsize);
            out.height = static_cast<int>(info.ysize);
            out.format = hasAlpha ? PixelFormat::Rgba8888 : PixelFormat::Rgb888;
            out.pixels.resize(static_cast<std::size_t>(out.width) * static_cast<std::size_t>(out.height)
                              * static_cast<std::size_t>(bpp));
            hasBasicInfo = true;
        } else if (status == JXL_DEC_NEED_IMAGE_OUT_BUFFER) {
            if (!hasBasicInfo) return {};
            size_t bufferSize = 0;
            if (jxl->imageOutBufferSize(dec, &format, &bufferSize) != JXL_DEC_SUCCESS
                || bufferSize != out.pixels.size()) {
                return {};
            }
            if (jxl->setImageOutBuffer(dec, &format, out.pixels.data(), bufferSize) != JXL_DEC_SUCCESS) {
                return {};
            }
        } else if (status == JXL_DEC_FULL_IMAGE) {
            decodedFrame = true;
            break;
        } else if (status == JXL_DEC_SUCCESS) {
            break;
        } else {
            return {};
        }
    }
    return decodedFrame ? out : RawImage{};
}
#endif

#ifdef MUZAITEN_HAVE_TIFF
struct TiffMemState {
    std::span<const std::uint8_t> bytes;
    std::size_t offset = 0;
};

tmsize_t tiffRead(thandle_t handle, void *buf, tmsize_t size)
{
    if (size < 0) return -1;
    auto &state = *static_cast<TiffMemState *>(handle);
    const std::size_t avail = state.bytes.size() - state.offset;
    const std::size_t toRead = std::min(avail, static_cast<std::size_t>(size));
    if (toRead > 0) {
        std::memcpy(buf, state.bytes.data() + state.offset, toRead);
        state.offset += toRead;
    }
    return static_cast<tmsize_t>(toRead);
}

tmsize_t tiffWrite(thandle_t, void *, tmsize_t) { return -1; }

toff_t tiffSeek(thandle_t handle, toff_t offset, int whence)
{
    auto &state = *static_cast<TiffMemState *>(handle);
    std::int64_t target = 0;
    switch (whence) {
    case SEEK_SET: target = static_cast<std::int64_t>(offset); break;
    case SEEK_CUR: target = static_cast<std::int64_t>(state.offset) + static_cast<std::int64_t>(offset); break;
    case SEEK_END: target = static_cast<std::int64_t>(state.bytes.size()) + static_cast<std::int64_t>(offset); break;
    default: return static_cast<toff_t>(-1);
    }
    if (target < 0 || static_cast<std::uint64_t>(target) > state.bytes.size()) return static_cast<toff_t>(-1);
    state.offset = static_cast<std::size_t>(target);
    return static_cast<toff_t>(state.offset);
}

int tiffClose(thandle_t) { return 0; }
toff_t tiffSize(thandle_t handle) { return static_cast<toff_t>(static_cast<TiffMemState *>(handle)->bytes.size()); }
int tiffMap(thandle_t, void **, toff_t *) { return 0; }
void tiffUnmap(thandle_t, void *, toff_t) {}

#if defined(TIFFLIB_VERSION) && TIFFLIB_VERSION >= 20221213
int tiffSilentHandler(TIFF *, void *, const char *, const char *, va_list) { return 1; }
#endif

RawImage decodeTiff(std::span<const std::uint8_t> data)
{
    TiffMemState state{data, 0};
    TIFF *tif = nullptr;
#if defined(TIFFLIB_VERSION) && TIFFLIB_VERSION >= 20221213
    TIFFOpenOptions *opts = TIFFOpenOptionsAlloc();
    if (!opts) return {};
    auto freeOpts = onScopeExit([&] { TIFFOpenOptionsFree(opts); });
    TIFFOpenOptionsSetErrorHandlerExtR(opts, tiffSilentHandler, nullptr);
    TIFFOpenOptionsSetWarningHandlerExtR(opts, tiffSilentHandler, nullptr);
    TIFFOpenOptionsSetMaxSingleMemAlloc(opts, static_cast<tmsize_t>(kMaxDecodePixelBytes));
    TIFFOpenOptionsSetMaxCumulatedMemAlloc(opts, static_cast<tmsize_t>(kMaxDecodePixelBytes));
    tif = TIFFClientOpenExt("memory", "rm", &state, tiffRead, tiffWrite, tiffSeek, tiffClose,
                            tiffSize, tiffMap, tiffUnmap, opts);
#else
    tif = TIFFClientOpen("memory", "rm", &state, tiffRead, tiffWrite, tiffSeek, tiffClose,
                         tiffSize, tiffMap, tiffUnmap);
#endif
    if (!tif) return {};
    auto closeTif = onScopeExit([&] { TIFFClose(tif); });

    uint32_t w = 0, h = 0;
    if (!TIFFGetField(tif, TIFFTAG_IMAGEWIDTH, &w) || !TIFFGetField(tif, TIFFTAG_IMAGELENGTH, &h)) return {};
    if (!withinDecodeBudget(w, h, 4)) return {};

    const std::size_t pixelCount = static_cast<std::size_t>(w) * static_cast<std::size_t>(h);
    std::vector<uint32_t> raster(pixelCount);
    if (!TIFFReadRGBAImageOriented(tif, w, h, raster.data(), ORIENTATION_TOPLEFT, 0)) return {};

    RawImage out;
    out.width = static_cast<int>(w);
    out.height = static_cast<int>(h);
    out.format = PixelFormat::Rgba8888;
    out.pixels.resize(pixelCount * 4U);
    // libtiff multiplies colors by alpha. RawImage holds them unmultiplied.
    const auto straight = [](std::uint32_t color, std::uint32_t alpha) {
        if (alpha == 0U || alpha == 255U) return static_cast<std::uint8_t>(color);
        return static_cast<std::uint8_t>(std::min(255U, (color * 255U + alpha / 2U) / alpha));
    };
    for (std::size_t i = 0; i < pixelCount; ++i) {
        const uint32_t px = raster[i];
        const uint32_t alpha = TIFFGetA(px);
        out.pixels[i * 4U + 0U] = straight(TIFFGetR(px), alpha);
        out.pixels[i * 4U + 1U] = straight(TIFFGetG(px), alpha);
        out.pixels[i * 4U + 2U] = straight(TIFFGetB(px), alpha);
        out.pixels[i * 4U + 3U] = static_cast<std::uint8_t>(alpha);
    }
    return out;
}
#endif

#ifdef MUZAITEN_HAVE_GIF
struct GifReadState {
    std::span<const std::uint8_t> bytes;
    std::size_t offset = 0;
};

int gifReadFn(GifFileType *gif, GifByteType *buf, int count)
{
    if (count < 0) return 0;
    auto &state = *static_cast<GifReadState *>(gif->UserData);
    const std::size_t avail = state.bytes.size() - state.offset;
    const int toRead = static_cast<int>(std::min(avail, static_cast<std::size_t>(count)));
    if (toRead > 0) {
        std::memcpy(buf, state.bytes.data() + state.offset, static_cast<std::size_t>(toRead));
        state.offset += static_cast<std::size_t>(toRead);
    }
    return toRead;
}

RawImage decodeGif(std::span<const std::uint8_t> data)
{
    GifReadState state{data, 0};
    int error = 0;
    GifFileType *gif = DGifOpen(&state, gifReadFn, &error);
    if (!gif) return {};
    auto cleanup = onScopeExit([&] {
        int closeError = 0;
        DGifCloseFile(gif, &closeError);
    });

    if (gif->SWidth <= 0 || gif->SHeight <= 0
        || !withinDecodeBudget(static_cast<std::uint64_t>(gif->SWidth),
                               static_cast<std::uint64_t>(gif->SHeight), 4)) {
        return {};
    }

    int transparentIndex = -1;
    GifRecordType recordType = UNDEFINED_RECORD_TYPE;
    do {
        if (DGifGetRecordType(gif, &recordType) == GIF_ERROR) return {};
        if (recordType == EXTENSION_RECORD_TYPE) {
            int extCode = 0;
            GifByteType *extData = nullptr;
            if (DGifGetExtension(gif, &extCode, &extData) == GIF_ERROR) return {};
            if (extCode == GRAPHICS_EXT_FUNC_CODE && extData != nullptr && extData[0] >= 4) {
                transparentIndex = ((extData[1] & 0x01) != 0) ? extData[4] : -1;
            }
            while (extData != nullptr) {
                if (DGifGetExtensionNext(gif, &extData) == GIF_ERROR) return {};
            }
        } else if (recordType == IMAGE_DESC_RECORD_TYPE) {
            if (DGifGetImageDesc(gif) == GIF_ERROR) return {};
            const GifImageDesc &desc = gif->Image;
            if (desc.Left < 0 || desc.Top < 0 || desc.Width <= 0 || desc.Height <= 0
                || static_cast<std::int64_t>(desc.Left) + desc.Width > gif->SWidth
                || static_cast<std::int64_t>(desc.Top) + desc.Height > gif->SHeight) {
                return {};
            }
            const ColorMapObject *cmap = desc.ColorMap ? desc.ColorMap : gif->SColorMap;
            if (!cmap || cmap->ColorCount <= 0) return {};

            RawImage out;
            out.width = gif->SWidth;
            out.height = gif->SHeight;
            out.format = PixelFormat::Rgba8888;
            out.pixels.assign(static_cast<std::size_t>(out.width) * static_cast<std::size_t>(out.height) * 4U, 0U);

            std::vector<GifPixelType> line(static_cast<std::size_t>(desc.Width));
            auto writeRow = [&](int localY) -> bool {
                if (DGifGetLine(gif, line.data(), desc.Width) == GIF_ERROR) return false;
                const int dstY = desc.Top + localY;
                std::uint8_t *dst = out.pixels.data()
                    + (static_cast<std::size_t>(dstY) * static_cast<std::size_t>(out.width)
                       + static_cast<std::size_t>(desc.Left)) * 4U;
                for (int x = 0; x < desc.Width; ++x) {
                    const int idx = line[static_cast<std::size_t>(x)];
                    if (idx == transparentIndex) {
                        dst[x * 4 + 0] = 0;
                        dst[x * 4 + 1] = 0;
                        dst[x * 4 + 2] = 0;
                        dst[x * 4 + 3] = 0;
                    } else if (idx < cmap->ColorCount) {
                        const GifColorType &c = cmap->Colors[idx];
                        dst[x * 4 + 0] = c.Red;
                        dst[x * 4 + 1] = c.Green;
                        dst[x * 4 + 2] = c.Blue;
                        dst[x * 4 + 3] = 255;
                    }
                }
                return true;
            };

            if (desc.Interlace) {
                static constexpr int kOffset[4] = {0, 4, 2, 1};
                static constexpr int kJump[4] = {8, 8, 4, 2};
                for (int pass = 0; pass < 4; ++pass) {
                    for (int y = kOffset[pass]; y < desc.Height; y += kJump[pass]) {
                        if (!writeRow(y)) return {};
                    }
                }
            } else {
                for (int y = 0; y < desc.Height; ++y) {
                    if (!writeRow(y)) return {};
                }
            }
            return out;
        }
    } while (recordType != TERMINATE_RECORD_TYPE);
    return {};
}
#endif

// ---------------------------------------------------------------------------
// Fast integer resizing (zero double / lround)
// ---------------------------------------------------------------------------

void blitCentered(const RawImage &src, RawImage &dst, int left, int top) noexcept
{
    const std::size_t srcStride = src.stride();
    const std::size_t dstStride = dst.stride();
    const std::uint8_t *srcPixels = src.pixels.data();
    std::uint8_t *dstPixels = dst.pixels.data();

    if (src.format == PixelFormat::Rgba8888) {
        for (int y = 0; y < src.height; ++y) {
            std::memcpy(dstPixels + static_cast<std::size_t>(y + top) * dstStride + static_cast<std::size_t>(left) * 4U,
                        srcPixels + static_cast<std::size_t>(y) * srcStride,
                        srcStride);
        }
    } else {
        for (int y = 0; y < src.height; ++y) {
            const std::uint8_t *srcRow = srcPixels + static_cast<std::size_t>(y) * srcStride;
            std::uint8_t *dstRow = dstPixels + static_cast<std::size_t>(y + top) * dstStride
                + static_cast<std::size_t>(left) * 4U;
            for (int x = 0; x < src.width; ++x) {
                dstRow[x * 4 + 0] = srcRow[x * 3 + 0];
                dstRow[x * 4 + 1] = srcRow[x * 3 + 1];
                dstRow[x * 4 + 2] = srcRow[x * 3 + 2];
                dstRow[x * 4 + 3] = 255;
            }
        }
    }
}

// Ultra-fast exact 2x2 integer box halving for power-of-2 opaque square RGB tiers.
RawImage halveOpaqueSquareRgb(const RawImage &src)
{
    const int dstSide = src.width / 2;
    RawImage dst;
    dst.width = dstSide;
    dst.height = dstSide;
    dst.format = PixelFormat::Rgb888;
    dst.pixels.resize(static_cast<std::size_t>(dstSide) * static_cast<std::size_t>(dstSide) * 3U);

    const std::size_t srcStride = src.stride();
    const std::size_t dstStride = dst.stride();
    const std::uint8_t *sp = src.pixels.data();
    std::uint8_t *dp = dst.pixels.data();

    for (int y = 0; y < dstSide; ++y) {
        const std::uint8_t *row0 = sp + static_cast<std::size_t>(y * 2) * srcStride;
        const std::uint8_t *row1 = row0 + srcStride;
        std::uint8_t *outRow = dp + static_cast<std::size_t>(y) * dstStride;
        for (int x = 0; x < dstSide; ++x) {
            const std::size_t sx = static_cast<std::size_t>(x * 2) * 3U;
            const std::size_t dx = static_cast<std::size_t>(x) * 3U;
            outRow[dx + 0U] = static_cast<std::uint8_t>(
                (static_cast<unsigned>(row0[sx + 0U]) + row0[sx + 3U] + row1[sx + 0U] + row1[sx + 3U] + 2U) >> 2U);
            outRow[dx + 1U] = static_cast<std::uint8_t>(
                (static_cast<unsigned>(row0[sx + 1U]) + row0[sx + 4U] + row1[sx + 1U] + row1[sx + 4U] + 2U) >> 2U);
            outRow[dx + 2U] = static_cast<std::uint8_t>(
                (static_cast<unsigned>(row0[sx + 2U]) + row0[sx + 5U] + row1[sx + 2U] + row1[sx + 5U] + 2U) >> 2U);
        }
    }
    return dst;
}

// Precomputed 1D exact rational area-averaging span for output coordinate `d`.
// In scaled coordinates multiplied by dstLen, output pixel d covers
// [d * srcLen, (d + 1) * srcLen). Sum of weights for every d equals srcLen.
struct BoxSpan {
    int start = 0;
    int end = 0; // exclusive
    std::uint32_t firstWeight = 0;
    std::uint32_t lastWeight = 0;
    std::uint32_t innerWeight = 0; // equals dstLen
};

std::vector<BoxSpan> buildBoxSpans(int srcLen, int dstLen)
{
    std::vector<BoxSpan> spans(static_cast<std::size_t>(dstLen));
    const std::int64_t sLen = srcLen;
    const std::int64_t dLen = dstLen;
    for (int d = 0; d < dstLen; ++d) {
        const std::int64_t a = static_cast<std::int64_t>(d) * sLen;
        const std::int64_t b = static_cast<std::int64_t>(d + 1) * sLen;
        const int i0 = static_cast<int>(a / dLen);
        int i1 = static_cast<int>((b + dLen - 1) / dLen);
        i1 = std::min(srcLen, std::max(i0 + 1, i1));

        BoxSpan sp;
        sp.start = i0;
        sp.end = i1;
        sp.innerWeight = static_cast<std::uint32_t>(dstLen);
        if (i0 + 1 == i1) {
            sp.firstWeight = static_cast<std::uint32_t>(b - a);
            sp.lastWeight = sp.firstWeight;
        } else {
            sp.firstWeight = static_cast<std::uint32_t>(static_cast<std::int64_t>(i0 + 1) * dLen - a);
            sp.lastWeight = static_cast<std::uint32_t>(b - static_cast<std::int64_t>(i1 - 1) * dLen);
        }
        spans[static_cast<std::size_t>(d)] = sp;
    }
    return spans;
}

// Separable 2-pass exact integer area-averaging downscale for RGB888.
void boxDownscaleRgb(const RawImage &src, RawImage &dst, int scaledW, int scaledH, int left, int top)
{
    const auto xSpans = buildBoxSpans(src.width, scaledW);
    const auto ySpans = buildBoxSpans(src.height, scaledH);

    // Horizontal pass into 16-bit fixed-point (<< 8) intermediate buffer [src.height x scaledW x 3].
    std::vector<std::uint32_t> horiz(
        static_cast<std::size_t>(src.height) * static_cast<std::size_t>(scaledW) * 3U);
    const std::size_t srcStride = src.stride();
    const std::uint64_t srcW = static_cast<std::uint64_t>(src.width);
    const std::uint64_t halfSrcW = srcW / 2U;

    for (int sy = 0; sy < src.height; ++sy) {
        const std::uint8_t *srcRow = src.pixels.data() + static_cast<std::size_t>(sy) * srcStride;
        std::uint32_t *hRow = horiz.data() + static_cast<std::size_t>(sy) * static_cast<std::size_t>(scaledW) * 3U;
        for (int dx = 0; dx < scaledW; ++dx) {
            const BoxSpan &sp = xSpans[static_cast<std::size_t>(dx)];
            std::uint64_t r = 0, g = 0, b = 0;
            for (int sx = sp.start; sx < sp.end; ++sx) {
                const std::uint64_t w = (sx == sp.start) ? sp.firstWeight
                    : (sx == sp.end - 1 ? sp.lastWeight : sp.innerWeight);
                const std::uint8_t *p = srcRow + static_cast<std::size_t>(sx) * 3U;
                r += w * p[0];
                g += w * p[1];
                b += w * p[2];
            }
            const std::size_t off = static_cast<std::size_t>(dx) * 3U;
            hRow[off + 0U] = static_cast<std::uint32_t>(((r << 8U) + halfSrcW) / srcW);
            hRow[off + 1U] = static_cast<std::uint32_t>(((g << 8U) + halfSrcW) / srcW);
            hRow[off + 2U] = static_cast<std::uint32_t>(((b << 8U) + halfSrcW) / srcW);
        }
    }

    // Vertical pass into dst.
    const int dstBpp = dst.bytesPerPixel();
    const std::size_t dstStride = dst.stride();
    const std::uint64_t denomY = static_cast<std::uint64_t>(src.height) << 8U;
    const std::uint64_t halfDenomY = denomY / 2U;

    for (int dy = 0; dy < scaledH; ++dy) {
        const BoxSpan &sp = ySpans[static_cast<std::size_t>(dy)];
        std::uint8_t *dstRow = dst.pixels.data()
            + static_cast<std::size_t>(dy + top) * dstStride
            + static_cast<std::size_t>(left) * static_cast<std::size_t>(dstBpp);
        for (int dx = 0; dx < scaledW; ++dx) {
            std::uint64_t r = 0, g = 0, b = 0;
            const std::size_t colOff = static_cast<std::size_t>(dx) * 3U;
            for (int sy = sp.start; sy < sp.end; ++sy) {
                const std::uint64_t w = (sy == sp.start) ? sp.firstWeight
                    : (sy == sp.end - 1 ? sp.lastWeight : sp.innerWeight);
                const std::uint32_t *hPx = horiz.data()
                    + static_cast<std::size_t>(sy) * static_cast<std::size_t>(scaledW) * 3U + colOff;
                r += w * hPx[0];
                g += w * hPx[1];
                b += w * hPx[2];
            }
            std::uint8_t *out = dstRow + static_cast<std::size_t>(dx) * static_cast<std::size_t>(dstBpp);
            out[0] = static_cast<std::uint8_t>(std::min<std::uint64_t>(255U, (r + halfDenomY) / denomY));
            out[1] = static_cast<std::uint8_t>(std::min<std::uint64_t>(255U, (g + halfDenomY) / denomY));
            out[2] = static_cast<std::uint8_t>(std::min<std::uint64_t>(255U, (b + halfDenomY) / denomY));
            if (dstBpp == 4) out[3] = 255;
        }
    }
}

// Separable 2-pass exact integer premultiplied area-averaging downscale for RGBA8888.
bool boxDownscaleRgba(const RawImage &src, RawImage &dst, int scaledW, int scaledH, int left, int top)
{
    const auto xSpans = buildBoxSpans(src.width, scaledW);
    const auto ySpans = buildBoxSpans(src.height, scaledH);

    // Horizontal pass stores premultiplied [R*A, G*A, B*A, A] normalized by srcW (keeping full 16-bit precision).
    std::vector<std::uint64_t> horiz(
        static_cast<std::size_t>(src.height) * static_cast<std::size_t>(scaledW) * 4U);
    const std::size_t srcStride = src.stride();
    const std::uint64_t srcW = static_cast<std::uint64_t>(src.width);
    const std::uint64_t halfSrcW = srcW / 2U;

    for (int sy = 0; sy < src.height; ++sy) {
        const std::uint8_t *srcRow = src.pixels.data() + static_cast<std::size_t>(sy) * srcStride;
        std::uint64_t *hRow = horiz.data() + static_cast<std::size_t>(sy) * static_cast<std::size_t>(scaledW) * 4U;
        for (int dx = 0; dx < scaledW; ++dx) {
            const BoxSpan &sp = xSpans[static_cast<std::size_t>(dx)];
            std::uint64_t r = 0, g = 0, b = 0, a = 0;
            for (int sx = sp.start; sx < sp.end; ++sx) {
                const std::uint64_t w = (sx == sp.start) ? sp.firstWeight
                    : (sx == sp.end - 1 ? sp.lastWeight : sp.innerWeight);
                const std::uint8_t *p = srcRow + static_cast<std::size_t>(sx) * 4U;
                const std::uint64_t wa = w * p[3];
                r += wa * p[0];
                g += wa * p[1];
                b += wa * p[2];
                a += wa;
            }
            const std::size_t off = static_cast<std::size_t>(dx) * 4U;
            hRow[off + 0U] = ((r << 8U) + halfSrcW) / srcW;
            hRow[off + 1U] = ((g << 8U) + halfSrcW) / srcW;
            hRow[off + 2U] = ((b << 8U) + halfSrcW) / srcW;
            hRow[off + 3U] = ((a << 8U) + halfSrcW) / srcW;
        }
    }

    const std::size_t dstStride = dst.stride();
    const std::uint64_t denomA = static_cast<std::uint64_t>(src.height) << 8U;
    const std::uint64_t halfDenomA = denomA / 2U;
    bool allOpaque = true;

    for (int dy = 0; dy < scaledH; ++dy) {
        const BoxSpan &sp = ySpans[static_cast<std::size_t>(dy)];
        std::uint8_t *dstRow = dst.pixels.data()
            + static_cast<std::size_t>(dy + top) * dstStride
            + static_cast<std::size_t>(left) * 4U;
        for (int dx = 0; dx < scaledW; ++dx) {
            std::uint64_t r = 0, g = 0, b = 0, a = 0;
            const std::size_t colOff = static_cast<std::size_t>(dx) * 4U;
            for (int sy = sp.start; sy < sp.end; ++sy) {
                const std::uint64_t w = (sy == sp.start) ? sp.firstWeight
                    : (sy == sp.end - 1 ? sp.lastWeight : sp.innerWeight);
                const std::uint64_t *hPx = horiz.data()
                    + static_cast<std::size_t>(sy) * static_cast<std::size_t>(scaledW) * 4U + colOff;
                r += w * hPx[0];
                g += w * hPx[1];
                b += w * hPx[2];
                a += w * hPx[3];
            }
            std::uint8_t *out = dstRow + static_cast<std::size_t>(dx) * 4U;
            const std::uint8_t outA = static_cast<std::uint8_t>(std::min<std::uint64_t>(255U, (a + halfDenomA) / denomA));
            if (outA != 255U) allOpaque = false;
            if (a > 0 && outA > 0) {
                const std::uint64_t halfA = a / 2U;
                out[0] = static_cast<std::uint8_t>(std::min<std::uint64_t>(255U, (r + halfA) / a));
                out[1] = static_cast<std::uint8_t>(std::min<std::uint64_t>(255U, (g + halfA) / a));
                out[2] = static_cast<std::uint8_t>(std::min<std::uint64_t>(255U, (b + halfA) / a));
                out[3] = outA;
            } else {
                out[0] = 0;
                out[1] = 0;
                out[2] = 0;
                out[3] = 0;
            }
        }
    }
    return allOpaque;
}

// Fixed-point (12-bit fractional) bilinear upscale for RGB888.
void bilinearUpscaleRgb(const RawImage &src, RawImage &dst, int scaledW, int scaledH, int left, int top)
{
    constexpr std::int64_t kShift = 12;
    constexpr std::int64_t kOne = 1LL << kShift;
    const int dstBpp = dst.bytesPerPixel();
    const std::size_t srcStride = src.stride();
    const std::size_t dstStride = dst.stride();
    const std::int64_t maxXFixed = static_cast<std::int64_t>(src.width - 1) << kShift;
    const std::int64_t maxYFixed = static_cast<std::int64_t>(src.height - 1) << kShift;

    std::vector<int> x0Arr(static_cast<std::size_t>(scaledW));
    std::vector<int> x1Arr(static_cast<std::size_t>(scaledW));
    std::vector<std::uint32_t> fxArr(static_cast<std::size_t>(scaledW));
    for (int dx = 0; dx < scaledW; ++dx) {
        const std::int64_t num = (2LL * dx + 1LL) * src.width * kOne;
        const std::int64_t sx = std::clamp<std::int64_t>(num / (2LL * scaledW) - (kOne / 2), 0, maxXFixed);
        const int x0 = static_cast<int>(sx >> kShift);
        x0Arr[static_cast<std::size_t>(dx)] = x0;
        x1Arr[static_cast<std::size_t>(dx)] = std::min(x0 + 1, src.width - 1);
        fxArr[static_cast<std::size_t>(dx)] = static_cast<std::uint32_t>(sx & (kOne - 1));
    }

    for (int dy = 0; dy < scaledH; ++dy) {
        const std::int64_t num = (2LL * dy + 1LL) * src.height * kOne;
        const std::int64_t sy = std::clamp<std::int64_t>(num / (2LL * scaledH) - (kOne / 2), 0, maxYFixed);
        const int y0 = static_cast<int>(sy >> kShift);
        const int y1 = std::min(y0 + 1, src.height - 1);
        const std::uint64_t fy = static_cast<std::uint64_t>(sy & (kOne - 1));
        const std::uint64_t invFy = static_cast<std::uint64_t>(kOne) - fy;

        const std::uint8_t *row0 = src.pixels.data() + static_cast<std::size_t>(y0) * srcStride;
        const std::uint8_t *row1 = src.pixels.data() + static_cast<std::size_t>(y1) * srcStride;
        std::uint8_t *dstRow = dst.pixels.data()
            + static_cast<std::size_t>(dy + top) * dstStride
            + static_cast<std::size_t>(left) * static_cast<std::size_t>(dstBpp);

        for (int dx = 0; dx < scaledW; ++dx) {
            const std::uint64_t fx = fxArr[static_cast<std::size_t>(dx)];
            const std::uint64_t invFx = static_cast<std::uint64_t>(kOne) - fx;
            const std::uint64_t w00 = invFx * invFy;
            const std::uint64_t w10 = fx * invFy;
            const std::uint64_t w01 = invFx * fy;
            const std::uint64_t w11 = fx * fy;

            const std::uint8_t *p00 = row0 + static_cast<std::size_t>(x0Arr[static_cast<std::size_t>(dx)]) * 3U;
            const std::uint8_t *p10 = row0 + static_cast<std::size_t>(x1Arr[static_cast<std::size_t>(dx)]) * 3U;
            const std::uint8_t *p01 = row1 + static_cast<std::size_t>(x0Arr[static_cast<std::size_t>(dx)]) * 3U;
            const std::uint8_t *p11 = row1 + static_cast<std::size_t>(x1Arr[static_cast<std::size_t>(dx)]) * 3U;

            std::uint8_t *out = dstRow + static_cast<std::size_t>(dx) * static_cast<std::size_t>(dstBpp);
            constexpr std::uint64_t kHalf = 1ULL << (2U * kShift - 1U);
            for (int c = 0; c < 3; ++c) {
                const std::uint64_t v = w00 * p00[c] + w10 * p10[c] + w01 * p01[c] + w11 * p11[c];
                out[c] = static_cast<std::uint8_t>((v + kHalf) >> (2U * kShift));
            }
            if (dstBpp == 4) out[3] = 255;
        }
    }
}

// Fixed-point (12-bit fractional) premultiplied bilinear upscale for RGBA8888.
bool bilinearUpscaleRgba(const RawImage &src, RawImage &dst, int scaledW, int scaledH, int left, int top)
{
    constexpr std::int64_t kShift = 12;
    constexpr std::int64_t kOne = 1LL << kShift;
    const std::size_t srcStride = src.stride();
    const std::size_t dstStride = dst.stride();
    const std::int64_t maxXFixed = static_cast<std::int64_t>(src.width - 1) << kShift;
    const std::int64_t maxYFixed = static_cast<std::int64_t>(src.height - 1) << kShift;
    bool allOpaque = true;

    std::vector<int> x0Arr(static_cast<std::size_t>(scaledW));
    std::vector<int> x1Arr(static_cast<std::size_t>(scaledW));
    std::vector<std::uint32_t> fxArr(static_cast<std::size_t>(scaledW));
    for (int dx = 0; dx < scaledW; ++dx) {
        const std::int64_t num = (2LL * dx + 1LL) * src.width * kOne;
        const std::int64_t sx = std::clamp<std::int64_t>(num / (2LL * scaledW) - (kOne / 2), 0, maxXFixed);
        const int x0 = static_cast<int>(sx >> kShift);
        x0Arr[static_cast<std::size_t>(dx)] = x0;
        x1Arr[static_cast<std::size_t>(dx)] = std::min(x0 + 1, src.width - 1);
        fxArr[static_cast<std::size_t>(dx)] = static_cast<std::uint32_t>(sx & (kOne - 1));
    }

    constexpr std::uint64_t kHalf = 1ULL << (2U * kShift - 1U);
    for (int dy = 0; dy < scaledH; ++dy) {
        const std::int64_t num = (2LL * dy + 1LL) * src.height * kOne;
        const std::int64_t sy = std::clamp<std::int64_t>(num / (2LL * scaledH) - (kOne / 2), 0, maxYFixed);
        const int y0 = static_cast<int>(sy >> kShift);
        const int y1 = std::min(y0 + 1, src.height - 1);
        const std::uint64_t fy = static_cast<std::uint64_t>(sy & (kOne - 1));
        const std::uint64_t invFy = static_cast<std::uint64_t>(kOne) - fy;

        const std::uint8_t *row0 = src.pixels.data() + static_cast<std::size_t>(y0) * srcStride;
        const std::uint8_t *row1 = src.pixels.data() + static_cast<std::size_t>(y1) * srcStride;
        std::uint8_t *dstRow = dst.pixels.data()
            + static_cast<std::size_t>(dy + top) * dstStride
            + static_cast<std::size_t>(left) * 4U;

        for (int dx = 0; dx < scaledW; ++dx) {
            const std::uint64_t fx = fxArr[static_cast<std::size_t>(dx)];
            const std::uint64_t invFx = static_cast<std::uint64_t>(kOne) - fx;
            const std::uint8_t *p00 = row0 + static_cast<std::size_t>(x0Arr[static_cast<std::size_t>(dx)]) * 4U;
            const std::uint8_t *p10 = row0 + static_cast<std::size_t>(x1Arr[static_cast<std::size_t>(dx)]) * 4U;
            const std::uint8_t *p01 = row1 + static_cast<std::size_t>(x0Arr[static_cast<std::size_t>(dx)]) * 4U;
            const std::uint8_t *p11 = row1 + static_cast<std::size_t>(x1Arr[static_cast<std::size_t>(dx)]) * 4U;

            const std::uint64_t wa00 = invFx * invFy * p00[3];
            const std::uint64_t wa10 = fx * invFy * p10[3];
            const std::uint64_t wa01 = invFx * fy * p01[3];
            const std::uint64_t wa11 = fx * fy * p11[3];
            const std::uint64_t aSum = wa00 + wa10 + wa01 + wa11;

            std::uint8_t *out = dstRow + static_cast<std::size_t>(dx) * 4U;
            const std::uint8_t outA = static_cast<std::uint8_t>((aSum + kHalf) >> (2U * kShift));
            if (outA != 255U) allOpaque = false;
            if (aSum > 0 && outA > 0) {
                const std::uint64_t halfA = aSum / 2U;
                out[0] = static_cast<std::uint8_t>(std::min<std::uint64_t>(
                    255U, (wa00 * p00[0] + wa10 * p10[0] + wa01 * p01[0] + wa11 * p11[0] + halfA) / aSum));
                out[1] = static_cast<std::uint8_t>(std::min<std::uint64_t>(
                    255U, (wa00 * p00[1] + wa10 * p10[1] + wa01 * p01[1] + wa11 * p11[1] + halfA) / aSum));
                out[2] = static_cast<std::uint8_t>(std::min<std::uint64_t>(
                    255U, (wa00 * p00[2] + wa10 * p10[2] + wa01 * p01[2] + wa11 * p11[2] + halfA) / aSum));
                out[3] = outA;
            } else {
                out[0] = 0;
                out[1] = 0;
                out[2] = 0;
                out[3] = 0;
            }
        }
    }
    return allOpaque;
}

} // namespace

std::string sha256Hex(std::span<const std::uint8_t> data)
{
    std::array<unsigned char, crypto_hash_sha256_BYTES> digest{};
    crypto_hash_sha256(digest.data(), data.data(), data.size());

    static constexpr char kHex[] = "0123456789abcdef";
    std::string out;
    out.resize(digest.size() * 2U);
    for (std::size_t i = 0; i < digest.size(); ++i) {
        out[i * 2U + 0U] = kHex[(digest[i] >> 4U) & 0x0FU];
        out[i * 2U + 1U] = kHex[digest[i] & 0x0FU];
    }
    return out;
}

bool isSupportedImageExtension(std::string_view lowerExt) noexcept
{
    if (lowerExt == "jpg" || lowerExt == "jpeg" || lowerExt == "png" || lowerExt == "bmp") {
        return true;
    }
#ifdef MUZAITEN_HAVE_WEBP
    if (lowerExt == "webp") return true;
#endif
#ifdef MUZAITEN_HAVE_JXL
    if (lowerExt == "jxl") return true;
#endif
#ifdef MUZAITEN_HAVE_GIF
    if (lowerExt == "gif") return true;
#endif
#ifdef MUZAITEN_HAVE_TIFF
    if (lowerExt == "tif" || lowerExt == "tiff") return true;
#endif
    return false;
}

RawImage decodeSourceBytes(std::span<const std::uint8_t> data, int maxHintDim)
{
    if (data.size() < 2) return {};

    // PNG
    if (data.size() >= 8 && png_sig_cmp(data.data(), 0, 8) == 0) {
        return decodePng(data);
    }

    // JPEG
    if (data[0] == 0xff && data[1] == 0xd8) {
        return decodeJpeg(data, maxHintDim);
    }

#ifdef MUZAITEN_HAVE_WEBP
    if (data.size() >= 12
        && std::memcmp(data.data(), "RIFF", 4) == 0
        && std::memcmp(data.data() + 8, "WEBP", 4) == 0) {
        return decodeWebp(data, maxHintDim);
    }
#endif

#ifdef MUZAITEN_HAVE_JXL
    if (hasJxlSignature(data)) {
        return decodeJxl(data);
    }
#endif

    // BMP
    if (data[0] == 'B' && data[1] == 'M') {
        return decodeBmp(data);
    }

#ifdef MUZAITEN_HAVE_GIF
    if (data.size() >= 6
        && (std::memcmp(data.data(), "GIF87a", 6) == 0 || std::memcmp(data.data(), "GIF89a", 6) == 0)) {
        return decodeGif(data);
    }
#endif

#ifdef MUZAITEN_HAVE_TIFF
    if (data.size() >= 4
        && (std::memcmp(data.data(), "II\x2a\x00", 4) == 0
            || std::memcmp(data.data(), "MM\x00\x2a", 4) == 0
            || std::memcmp(data.data(), "II\x2b\x00", 4) == 0
            || std::memcmp(data.data(), "MM\x00\x2b", 4) == 0)) {
        return decodeTiff(data);
    }
#endif

    return {};
}

bool hasRealAlpha(const RawImage &image) noexcept
{
    if (!image.valid() || image.format == PixelFormat::Rgb888) return false;
    const std::uint8_t *p = image.pixels.data();
    const std::size_t count = static_cast<std::size_t>(image.width) * static_cast<std::size_t>(image.height);
    for (std::size_t i = 0; i < count; ++i) {
        if (p[i * 4U + 3U] < 255U) return true;
    }
    return false;
}

std::uint32_t computeAvgRgb(const RawImage &image) noexcept
{
    if (!image.valid()) return 0;
    const std::size_t count = static_cast<std::size_t>(image.width) * static_cast<std::size_t>(image.height);
    const std::uint8_t *p = image.pixels.data();
    if (image.format == PixelFormat::Rgb888) {
        std::uint64_t r = 0, g = 0, b = 0;
        for (std::size_t i = 0; i < count; ++i) {
            r += p[i * 3U + 0U];
            g += p[i * 3U + 1U];
            b += p[i * 3U + 2U];
        }
        const std::uint64_t half = count / 2U;
        const std::uint32_t rr = static_cast<std::uint32_t>((r + half) / count);
        const std::uint32_t gg = static_cast<std::uint32_t>((g + half) / count);
        const std::uint32_t bb = static_cast<std::uint32_t>((b + half) / count);
        return (rr << 16U) | (gg << 8U) | bb;
    }

    std::uint64_t r = 0, g = 0, b = 0, aSum = 0;
    for (std::size_t i = 0; i < count; ++i) {
        const std::uint64_t a = p[i * 4U + 3U];
        r += static_cast<std::uint64_t>(p[i * 4U + 0U]) * a;
        g += static_cast<std::uint64_t>(p[i * 4U + 1U]) * a;
        b += static_cast<std::uint64_t>(p[i * 4U + 2U]) * a;
        aSum += a;
    }
    if (aSum == 0) return 0;
    const std::uint64_t half = aSum / 2U;
    const std::uint32_t rr = static_cast<std::uint32_t>((r + half) / aSum);
    const std::uint32_t gg = static_cast<std::uint32_t>((g + half) / aSum);
    const std::uint32_t bb = static_cast<std::uint32_t>((b + half) / aSum);
    return (rr << 16U) | (gg << 8U) | bb;
}

RawImage resizeSquare(const RawImage &source, int side)
{
    if (!source.valid() || side <= 0) return {};
    const auto [scaledW, scaledH] = fitAspect(source.width, source.height, side);
    const bool fillsSquare = (scaledW == side && scaledH == side);
    const int left = (side - scaledW) / 2;
    const int top = (side - scaledH) / 2;

    if (source.width == scaledW && source.height == scaledH) {
        if (fillsSquare) {
            if (source.format == PixelFormat::Rgb888) return source;
            return hasRealAlpha(source) ? source : packRgbaToRgb(source);
        }
        RawImage square;
        square.width = side;
        square.height = side;
        square.format = PixelFormat::Rgba8888;
        square.pixels.assign(static_cast<std::size_t>(side) * static_cast<std::size_t>(side) * 4U, 0U);
        blitCentered(source, square, left, top);
        return square;
    }

    const bool downscale = (scaledW <= source.width && scaledH <= source.height);
    if (source.format == PixelFormat::Rgb888) {
        RawImage out;
        out.width = side;
        out.height = side;
        if (fillsSquare) {
            out.format = PixelFormat::Rgb888;
            out.pixels.resize(static_cast<std::size_t>(side) * static_cast<std::size_t>(side) * 3U);
        } else {
            out.format = PixelFormat::Rgba8888;
            out.pixels.assign(static_cast<std::size_t>(side) * static_cast<std::size_t>(side) * 4U, 0U);
        }
        if (downscale) {
            boxDownscaleRgb(source, out, scaledW, scaledH, left, top);
        } else {
            bilinearUpscaleRgb(source, out, scaledW, scaledH, left, top);
        }
        return out;
    }

    RawImage out;
    out.width = side;
    out.height = side;
    out.format = PixelFormat::Rgba8888;
    out.pixels.assign(static_cast<std::size_t>(side) * static_cast<std::size_t>(side) * 4U, 0U);
    const bool allOpaque = downscale
        ? boxDownscaleRgba(source, out, scaledW, scaledH, left, top)
        : bilinearUpscaleRgba(source, out, scaledW, scaledH, left, top);
    if (fillsSquare && allOpaque) {
        return packRgbaToRgb(out);
    }
    return out;
}

std::vector<std::uint8_t> encodeJpeg(const RawImage &image, int tier, int quality)
{
    if (!image.valid()) return {};
    const RawImage *rgbPtr = &image;
    RawImage converted;
    if (image.format == PixelFormat::Rgba8888) {
        converted = packRgbaToRgb(image);
        rgbPtr = &converted;
    }

    jpeg_compress_struct cinfo{};
    JpegErrorMgr jerr{};
    cinfo.err = jpeg_std_error(&jerr.pub);
    jerr.pub.error_exit = jpegErrorExit;
    jerr.pub.output_message = jpegOutputMessage;

    unsigned char *memBuf = nullptr;
    unsigned long memSize = 0;
    auto cleanup = onScopeExit([&] {
        jpeg_destroy_compress(&cinfo);
        if (memBuf != nullptr) std::free(memBuf);
    });

    if (!encodeJpegPixels(cinfo, jerr, *rgbPtr, tier, quality, memBuf, memSize) || memBuf == nullptr || memSize == 0) {
        return {};
    }
    std::vector<std::uint8_t> out(memSize);
    std::memcpy(out.data(), memBuf, memSize);
    return out;
}

std::vector<std::uint8_t> encodePng(const RawImage &image, int compressionLevel)
{
    if (!image.valid()) return {};
    const int colorType = (image.format == PixelFormat::Rgba8888) ? PNG_COLOR_TYPE_RGBA : PNG_COLOR_TYPE_RGB;

    png_structp png = png_create_write_struct(PNG_LIBPNG_VER_STRING, nullptr, pngErrorFn, pngWarnFn);
    if (!png) return {};
    png_infop info = png_create_info_struct(png);
    auto cleanup = onScopeExit([&] { png_destroy_write_struct(&png, &info); });
    if (!info) return {};

    std::vector<std::uint8_t> out;
    out.reserve(4096);
    png_set_write_fn(png, &out, pngWriteFn, pngFlushFn);

    if (!writePngPixels(png, info, image, colorType, compressionLevel)) {
        return {};
    }
    return out;
}

std::vector<EncodedRendition> encodeTiers(const RawImage &source, std::span<const int> tiers)
{
    if (!source.valid() || tiers.empty()) return {};

    // Deduplicate and sort descending so we can cascade 2x2 integer halving for opaque RGB covers.
    std::vector<int> ordered(tiers.begin(), tiers.end());
    std::sort(ordered.begin(), ordered.end(), std::greater<int>());
    ordered.erase(std::unique(ordered.begin(), ordered.end()), ordered.end());

    // Build pixel buffers from largest tier down to smallest.
    std::vector<RawImage> canvases;
    canvases.reserve(ordered.size());
    for (std::size_t i = 0; i < ordered.size(); ++i) {
        const int tier = ordered[i];
        if (i > 0 && canvases.back().format == PixelFormat::Rgb888
            && canvases.back().width == tier * 2 && canvases.back().height == tier * 2) {
            canvases.push_back(halveOpaqueSquareRgb(canvases.back()));
        } else {
            canvases.push_back(resizeSquare(source, tier));
        }
    }

    // Compute avg_rgb once from the smallest canvas (cheapest and representative).
    const std::uint32_t avgRgb = canvases.empty() ? 0U : computeAvgRgb(canvases.back());

    std::vector<EncodedRendition> results;
    results.reserve(ordered.size());
    for (std::size_t i = 0; i < ordered.size(); ++i) {
        const RawImage &canvas = canvases[i];
        if (!canvas.valid()) continue;
        const int tier = ordered[i];
        const bool alpha = hasRealAlpha(canvas);
        const bool opaque = !alpha;
        EncodedRendition r;
        r.tier = tier;
        r.width = canvas.width;
        r.height = canvas.height;
        r.opaque = opaque;
        r.avgRgb = avgRgb;
        if (opaque) {
            r.format = RenditionFormat::Jpeg;
            r.bytes = encodeJpeg(canvas, tier, 90);
        } else {
            r.format = RenditionFormat::Png;
            r.bytes = encodePng(canvas, 3);
        }
        if (!r.bytes.empty()) {
            results.push_back(std::move(r));
        }
    }
    return results;
}

} // namespace muzaiten::artwork

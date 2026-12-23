#include "scanner/ArtworkCodec.h"

#include "native/BinaryStream.h"
#include "native/Fs.h"
#include "native/Log.h"
#include "native/ScopeGuard.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <csetjmp>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <limits>
#include <mutex>
#include <string>
#include <vector>

#include <jpeglib.h>
#include <png.h>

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

namespace ArtworkCodec {
namespace {

bool withinDecodeBudget(std::uint64_t width, std::uint64_t height, int bytesPerPixel)
{
    if (width == 0 || height == 0 || bytesPerPixel <= 0) {
        return false;
    }
    if (width > static_cast<std::uint64_t>(kMaxDecodeDimension)
        || height > static_cast<std::uint64_t>(kMaxDecodeDimension)) {
        return false;
    }
    const std::uint64_t bytes = width * height * static_cast<std::uint64_t>(bytesPerPixel);
    return bytes <= static_cast<std::uint64_t>(kMaxDecodePixelBytes);
}

bool isAllOpaqueRgba(const ArtworkImage &image)
{
    if (image.format == ArtworkImage::Format::Rgb888) {
        return true;
    }
    if (image.format != ArtworkImage::Format::Rgba8888) {
        return false;
    }
    const auto *data = image.pixels.data();
    const std::size_t count = static_cast<std::size_t>(image.width) * static_cast<std::size_t>(image.height);
    for (std::size_t i = 0; i < count; ++i) {
        if (data[i * 4 + 3] != 255) {
            return false;
        }
    }
    return true;
}

ArtworkImage packRgbaToRgb(const ArtworkImage &rgba)
{
    ArtworkImage rgb;
    rgb.width = rgba.width;
    rgb.height = rgba.height;
    rgb.format = ArtworkImage::Format::Rgb888;
    const std::size_t count = static_cast<std::size_t>(rgba.width) * static_cast<std::size_t>(rgba.height);
    rgb.pixels.resize(count * 3);
    const auto *src = rgba.pixels.data();
    auto *dst = rgb.pixels.data();
    for (std::size_t i = 0; i < count; ++i) {
        dst[i * 3 + 0] = src[i * 4 + 0];
        dst[i * 3 + 1] = src[i * 4 + 1];
        dst[i * 3 + 2] = src[i * 4 + 2];
    }
    return rgb;
}

inline std::uint8_t clampByte(double value) noexcept
{
    const long rounded = std::lround(value);
    if (rounded <= 0) return 0;
    if (rounded >= 255) return 255;
    return static_cast<std::uint8_t>(rounded);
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
    out->insert(out->end(), data, data + length);
}

void pngFlushFn(png_structp) {}

// Keeps setjmp isolated from automatic objects with non-trivial destructors.
bool readPngPixels(png_structp png, png_infop info, ArtworkImage &out)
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

    if (!withinDecodeBudget(w, h, bpp)) {
        return false;
    }

    if (bitDepth == 16) {
        png_set_strip_16(png);
    }
    if (colorType == PNG_COLOR_TYPE_PALETTE) {
        png_set_palette_to_rgb(png);
    }
    if (colorType == PNG_COLOR_TYPE_GRAY && bitDepth < 8) {
        png_set_expand_gray_1_2_4_to_8(png);
    }
    if (hasTrns) {
        png_set_tRNS_to_alpha(png);
    }
    if (colorType == PNG_COLOR_TYPE_GRAY || colorType == PNG_COLOR_TYPE_GRAY_ALPHA) {
        png_set_gray_to_rgb(png);
    }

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
    out.format = hasAlpha ? ArtworkImage::Format::Rgba8888 : ArtworkImage::Format::Rgb888;
    out.pixels.resize(expectedStride * static_cast<std::size_t>(h));

    auto *pixels = reinterpret_cast<png_bytep>(out.pixels.data());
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

bool writePngPixels(png_structp png, png_infop info, const ArtworkImage &image, int colorType)
{
    if (setjmp(png_jmpbuf(png))) {
        return false;
    }
    png_set_IHDR(png, info, static_cast<png_uint_32>(image.width), static_cast<png_uint_32>(image.height),
                 8, colorType, PNG_INTERLACE_NONE, PNG_COMPRESSION_TYPE_DEFAULT, PNG_FILTER_TYPE_DEFAULT);
    png_write_info(png, info);

    const std::size_t stride = image.stride();
    const auto *pixels = reinterpret_cast<png_const_bytep>(image.pixels.data());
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

bool decodeJpegPixels(jpeg_decompress_struct &cinfo, JpegErrorMgr &jerr, std::span<const std::uint8_t> data,
                      int maxDim, ArtworkImage &out, std::vector<std::uint8_t> &cmykRow)
{
    if (setjmp(jerr.jump)) {
        return false;
    }
    jpeg_create_decompress(&cinfo);
    jpeg_mem_src(&cinfo, data.data(), static_cast<unsigned long>(data.size()));
    if (jpeg_read_header(&cinfo, TRUE) != JPEG_HEADER_OK) {
        return false;
    }
    if (cinfo.image_width == 0 || cinfo.image_height == 0
        || cinfo.image_width > static_cast<JDIMENSION>(kMaxDecodeDimension)
        || cinfo.image_height > static_cast<JDIMENSION>(kMaxDecodeDimension)) {
        return false;
    }

    if (maxDim > 0) {
        const unsigned int nativeMax = std::max(cinfo.image_width, cinfo.image_height);
        if (nativeMax > static_cast<unsigned int>(maxDim)) {
            cinfo.scale_denom = 8;
            unsigned int num = 8;
            for (unsigned int candidate = 1; candidate <= 8; ++candidate) {
                if ((nativeMax * candidate) / 8 >= static_cast<unsigned int>(maxDim)) {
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

    if (!withinDecodeBudget(cinfo.output_width, cinfo.output_height, 3)) {
        return false;
    }
    if (!jpeg_start_decompress(&cinfo)) {
        return false;
    }
    if (!withinDecodeBudget(cinfo.output_width, cinfo.output_height, 3)
        || cinfo.output_components != (isCmyk ? 4 : 3)) {
        return false;
    }

    out.width = static_cast<int>(cinfo.output_width);
    out.height = static_cast<int>(cinfo.output_height);
    out.format = ArtworkImage::Format::Rgb888;
    const std::size_t dstStride = static_cast<std::size_t>(out.width) * 3;
    out.pixels.resize(dstStride * static_cast<std::size_t>(out.height));

    auto *dstPixels = out.pixels.data();
    if (isCmyk) {
        cmykRow.resize(static_cast<std::size_t>(out.width) * 4);
        auto *srcRow = reinterpret_cast<JSAMPLE *>(cmykRow.data());
        while (cinfo.output_scanline < cinfo.output_height) {
            const JDIMENSION y = cinfo.output_scanline;
            if (jpeg_read_scanlines(&cinfo, &srcRow, 1) != 1) {
                return false;
            }
            auto *dst = dstPixels + static_cast<std::size_t>(y) * dstStride;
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
            auto *row = reinterpret_cast<JSAMPLE *>(
                dstPixels + static_cast<std::size_t>(cinfo.output_scanline) * dstStride);
            if (jpeg_read_scanlines(&cinfo, &row, 1) != 1) {
                return false;
            }
        }
    }

    jpeg_finish_decompress(&cinfo);
    return true;
}

ArtworkImage decodeJpeg(std::span<const std::uint8_t> data, int maxDim)
{
    jpeg_decompress_struct cinfo{};
    JpegErrorMgr jerr{};
    cinfo.err = jpeg_std_error(&jerr.pub);
    jerr.pub.error_exit = jpegErrorExit;
    jerr.pub.output_message = jpegOutputMessage;
    const auto cleanup = muzaiten::native::makeScopeGuard([&] { jpeg_destroy_decompress(&cinfo); });

    ArtworkImage out;
    std::vector<std::uint8_t> cmykRow;
    if (!decodeJpegPixels(cinfo, jerr, data, maxDim, out, cmykRow)) {
        return {};
    }
    return out;
}

// ---------------------------------------------------------------------------
// WebP (libwebp)
// ---------------------------------------------------------------------------

#ifdef MUZAITEN_HAVE_WEBP
ArtworkImage decodeWebp(std::span<const std::uint8_t> data, int maxDim)
{
    WebPDecoderConfig config;
    if (!WebPInitDecoderConfig(&config)) {
        return {};
    }
    const auto cleanup = muzaiten::native::makeScopeGuard([&] { WebPFreeDecBuffer(&config.output); });

    const auto *bytes = data.data();
    const auto size = data.size();
    if (WebPGetFeatures(bytes, size, &config.input) != VP8_STATUS_OK) {
        return {};
    }
    if (config.input.width <= 0 || config.input.height <= 0
        || config.input.width > kMaxDecodeDimension || config.input.height > kMaxDecodeDimension) {
        return {};
    }

    int outW = config.input.width;
    int outH = config.input.height;
    if (maxDim > 0 && (outW > maxDim || outH > maxDim)) {
        const ArtworkSize scaled = ArtworkSize{outW, outH}.scaledKeepingAspect(maxDim, maxDim);
        outW = std::max(1, scaled.width);
        outH = std::max(1, scaled.height);
        config.options.use_scaling = 1;
        config.options.scaled_width = outW;
        config.options.scaled_height = outH;
    }

    const bool hasAlpha = config.input.has_alpha != 0;
    const int bpp = hasAlpha ? 4 : 3;
    if (!withinDecodeBudget(static_cast<std::uint64_t>(outW), static_cast<std::uint64_t>(outH), bpp)) {
        return {};
    }

    ArtworkImage out;
    out.width = outW;
    out.height = outH;
    out.format = hasAlpha ? ArtworkImage::Format::Rgba8888 : ArtworkImage::Format::Rgb888;
    out.pixels.resize(static_cast<std::size_t>(outW) * static_cast<std::size_t>(outH) * static_cast<std::size_t>(bpp));

    config.output.colorspace = hasAlpha ? MODE_RGBA : MODE_RGB;
    config.output.is_external_memory = 1;
    config.output.u.RGBA.rgba = out.pixels.data();
    config.output.u.RGBA.stride = outW * bpp;
    config.output.u.RGBA.size = out.pixels.size();

    if (WebPDecode(bytes, size, &config) != VP8_STATUS_OK) {
        return {};
    }
    return out;
}
#endif

// ---------------------------------------------------------------------------
// JPEG XL (libjxl)
// ---------------------------------------------------------------------------

#ifdef MUZAITEN_HAVE_JXL
#ifndef MUZAITEN_JXL_SONAME
#define MUZAITEN_JXL_SONAME "libjxl.so"
#endif

std::mutex &warningHandlerMutex()
{
    static std::mutex m;
    return m;
}

std::function<void(const std::string &)> &warningHandlerSlot()
{
    static std::function<void(const std::string &)> fn;
    return fn;
}

bool hasJxlSignature(std::span<const std::uint8_t> data)
{
    const auto *b = data.data();
    const auto n = data.size();
    if (n >= 2 && b[0] == 0xFF && b[1] == 0x0A) return true;
    static constexpr std::uint8_t kContainer[12] = {
        0x00, 0x00, 0x00, 0x0C, 'J', 'X', 'L', ' ', 0x0D, 0x0A, 0x87, 0x0A
    };
    return n >= sizeof(kContainer) && std::memcmp(b, kContainer, sizeof(kContainer)) == 0;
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
bool bindJxlSym(void *handle, const char *name, Fn &slot)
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

void warnJxlUnavailableOnce()
{
    static std::once_flag once;
    std::call_once(once, [] {
        const std::string msg =
            std::string("JPEG XL artwork could not be decoded because ") + MUZAITEN_JXL_SONAME
            + " is unavailable on this system. Rebuild Muzaiten against the installed libjxl to restore JPEG XL support.";
        muzaiten::native::logWarn(msg);
        std::function<void(const std::string &)> handler;
        {
            std::lock_guard<std::mutex> lock(warningHandlerMutex());
            handler = warningHandlerSlot();
        }
        if (handler) handler(msg);
    });
}

ArtworkImage decodeJxl(std::span<const std::uint8_t> data)
{
    const auto *jxl = loadJxlRuntimeApi();
    if (!jxl) {
        warnJxlUnavailableOnce();
        return {};
    }
    const auto *bytes = data.data();
    const auto size = data.size();
    const JxlSignature sig = jxl->signatureCheck(bytes, size);
    if (sig != JXL_SIG_CODESTREAM && sig != JXL_SIG_CONTAINER) {
        return {};
    }

    JxlDecoder *dec = jxl->decoderCreate(nullptr);
    if (!dec) {
        return {};
    }
    const auto cleanup = muzaiten::native::makeScopeGuard([&] { jxl->decoderDestroy(dec); });

    if (jxl->setUnpremultiplyAlpha(dec, JXL_TRUE) != JXL_DEC_SUCCESS) {
        return {};
    }
    if (jxl->subscribeEvents(dec, JXL_DEC_BASIC_INFO | JXL_DEC_FULL_IMAGE) != JXL_DEC_SUCCESS) {
        return {};
    }
    if (jxl->setInput(dec, bytes, size) != JXL_DEC_SUCCESS) {
        return {};
    }
    jxl->closeInput(dec);

    ArtworkImage out;
    JxlPixelFormat format{4, JXL_TYPE_UINT8, JXL_NATIVE_ENDIAN, 0};
    bool hasBasicInfo = false;
    bool decodedFrame = false;

    for (;;) {
        const JxlDecoderStatus status = jxl->processInput(dec);
        if (status == JXL_DEC_BASIC_INFO) {
            JxlBasicInfo info{};
            if (jxl->getBasicInfo(dec, &info) != JXL_DEC_SUCCESS) {
                return {};
            }
            const bool hasAlpha = info.alpha_bits > 0;
            const int bpp = hasAlpha ? 4 : 3;
            if (!withinDecodeBudget(info.xsize, info.ysize, bpp)) {
                return {};
            }
            format.num_channels = static_cast<uint32_t>(bpp);
            out.width = static_cast<int>(info.xsize);
            out.height = static_cast<int>(info.ysize);
            out.format = hasAlpha ? ArtworkImage::Format::Rgba8888 : ArtworkImage::Format::Rgb888;
            out.pixels.resize(static_cast<std::size_t>(out.width) * static_cast<std::size_t>(out.height)
                              * static_cast<std::size_t>(bpp));
            hasBasicInfo = true;
        } else if (status == JXL_DEC_NEED_IMAGE_OUT_BUFFER) {
            if (!hasBasicInfo) {
                return {};
            }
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

    return decodedFrame ? out : ArtworkImage{};
}
#endif

// ---------------------------------------------------------------------------
// BMP (uncompressed 24-bit and 32-bit DIB, bottom-up and top-down)
// ---------------------------------------------------------------------------

std::uint8_t extractMaskedChannel(std::uint32_t pixel, std::uint32_t mask) noexcept
{
    if (mask == 0) {
        return 0;
    }
    const int shift = std::countr_zero(mask);
    const std::uint32_t shifted = (pixel & mask) >> shift;
    const std::uint32_t maxVal = mask >> shift;
    if (maxVal == 255) {
        return static_cast<std::uint8_t>(shifted);
    }
    return static_cast<std::uint8_t>((shifted * 255U + maxVal / 2U) / maxVal);
}

ArtworkImage decodeBmp(std::span<const std::uint8_t> data)
{
    if (data.size() < 54) {
        return {};
    }
    if (data[0] != 'B' || data[1] != 'M') {
        return {};
    }
    const auto *raw = reinterpret_cast<const char *>(data.data());
    const std::uint32_t pixelOffset = muzaiten::native::readLe32(raw + 10);
    const std::uint32_t dibSize = muzaiten::native::readLe32(raw + 14);
    if (dibSize < 40 || static_cast<std::uint64_t>(dibSize) + 14 > static_cast<std::uint64_t>(data.size())) {
        return {};
    }
    const std::int32_t rawWidth = static_cast<std::int32_t>(muzaiten::native::readLe32(raw + 18));
    const std::int32_t rawHeight = static_cast<std::int32_t>(muzaiten::native::readLe32(raw + 22));
    const std::uint16_t planes = muzaiten::native::readLe16(raw + 26);
    const std::uint16_t bitCount = muzaiten::native::readLe16(raw + 28);
    const std::uint32_t compression = muzaiten::native::readLe32(raw + 30);

    if (planes != 1 || rawWidth <= 0 || rawHeight == 0 || rawHeight == std::numeric_limits<std::int32_t>::min()) {
        return {};
    }
    if (bitCount != 24 && bitCount != 32) {
        return {};
    }
    const bool bitfields = (compression == 3);
    if (compression != 0 && !(bitCount == 32 && bitfields)) {
        return {};
    }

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
    if (pixelOffset < minHeaderEnd || static_cast<std::uint64_t>(pixelOffset) > static_cast<std::uint64_t>(data.size())) {
        return {};
    }
    const std::uint64_t requiredBytes = static_cast<std::uint64_t>(pixelOffset) + srcStride * static_cast<std::uint64_t>(height);
    if (requiredBytes > static_cast<std::uint64_t>(data.size())) {
        return {};
    }

    const auto *srcBase = data.data() + pixelOffset;

    if (bitCount == 24) {
        ArtworkImage out;
        out.width = width;
        out.height = height;
        out.format = ArtworkImage::Format::Rgb888;
        const std::size_t dstStride = static_cast<std::size_t>(width) * 3;
        out.pixels.resize(dstStride * static_cast<std::size_t>(height));
        auto *dstBase = out.pixels.data();
        for (int y = 0; y < height; ++y) {
            const int dstY = topDown ? y : (height - 1 - y);
            const std::uint8_t *src = srcBase + static_cast<std::uint64_t>(y) * srcStride;
            std::uint8_t *dst = dstBase + static_cast<std::size_t>(dstY) * dstStride;
            for (int x = 0; x < width; ++x) {
                dst[x * 3 + 0] = src[x * 3 + 2];
                dst[x * 3 + 1] = src[x * 3 + 1];
                dst[x * 3 + 2] = src[x * 3 + 0];
            }
        }
        return out;
    }

    // 32-bit DIB
    std::uint32_t rMask = 0x00ff0000U;
    std::uint32_t gMask = 0x0000ff00U;
    std::uint32_t bMask = 0x000000ffU;
    std::uint32_t aMask = 0xff000000U;
    bool explicitAlphaMask = false;

    if (bitfields) {
        const std::uint64_t maskEnd = (dibSize >= 56) ? 70ULL : 66ULL;
        if (maskEnd > static_cast<std::uint64_t>(data.size())) {
            return {};
        }
        rMask = muzaiten::native::readLe32(raw + 54);
        gMask = muzaiten::native::readLe32(raw + 58);
        bMask = muzaiten::native::readLe32(raw + 62);
        aMask = (dibSize >= 56) ? muzaiten::native::readLe32(raw + 66) : 0U;
        explicitAlphaMask = (aMask != 0U);
        if (rMask == 0U || gMask == 0U || bMask == 0U) {
            return {};
        }
    } else if (dibSize >= 108) {
        aMask = muzaiten::native::readLe32(raw + 66);
        explicitAlphaMask = (aMask != 0U);
    }

    ArtworkImage out;
    out.width = width;
    out.height = height;
    out.format = ArtworkImage::Format::Rgba8888;
    const std::size_t dstStride = static_cast<std::size_t>(width) * 4;
    out.pixels.resize(dstStride * static_cast<std::size_t>(height));
    auto *dstBase = out.pixels.data();

    bool anyNonZeroAlpha = false;
    for (int y = 0; y < height; ++y) {
        const int dstY = topDown ? y : (height - 1 - y);
        const std::uint8_t *src = srcBase + static_cast<std::uint64_t>(y) * srcStride;
        std::uint8_t *dst = dstBase + static_cast<std::size_t>(dstY) * dstStride;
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
                const std::uint32_t pixel = muzaiten::native::readLe32(src + x * 4);
                const std::uint8_t a = explicitAlphaMask ? extractMaskedChannel(pixel, aMask) : 255;
                if (a != 0) anyNonZeroAlpha = true;
                dst[x * 4 + 0] = extractMaskedChannel(pixel, rMask);
                dst[x * 4 + 1] = extractMaskedChannel(pixel, gMask);
                dst[x * 4 + 2] = extractMaskedChannel(pixel, bMask);
                dst[x * 4 + 3] = a;
            }
        }
    }

    // Standard BI_RGB 32-bit XRGB bitmaps leave the fourth byte zeroed.
    if (!explicitAlphaMask && !anyNonZeroAlpha) {
        return packRgbaToRgb(out);
    }
    if (!explicitAlphaMask && bitfields) {
        return packRgbaToRgb(out);
    }
    return out;
}

// ---------------------------------------------------------------------------
// TIFF (libtiff)
// ---------------------------------------------------------------------------

#ifdef MUZAITEN_HAVE_TIFF
struct TiffMemState {
    std::span<const std::uint8_t> bytes;
    std::size_t offset = 0;
};

tmsize_t tiffRead(thandle_t handle, void *buf, tmsize_t size)
{
    if (size < 0) return -1;
    auto &state = *static_cast<TiffMemState *>(handle);
    const std::size_t available = state.bytes.size() - state.offset;
    const std::size_t toRead = std::min<std::size_t>(available, static_cast<std::size_t>(size));
    if (toRead > 0) {
        std::memcpy(buf, state.bytes.data() + state.offset, toRead);
        state.offset += toRead;
    }
    return static_cast<tmsize_t>(toRead);
}

tmsize_t tiffWrite(thandle_t, void *, tmsize_t)
{
    return -1;
}

toff_t tiffSeek(thandle_t handle, toff_t offset, int whence)
{
    auto &state = *static_cast<TiffMemState *>(handle);
    std::int64_t target = 0;
    switch (whence) {
    case SEEK_SET:
        target = static_cast<std::int64_t>(offset);
        break;
    case SEEK_CUR:
        target = static_cast<std::int64_t>(state.offset) + static_cast<std::int64_t>(offset);
        break;
    case SEEK_END:
        target = static_cast<std::int64_t>(state.bytes.size()) + static_cast<std::int64_t>(offset);
        break;
    default:
        return static_cast<toff_t>(-1);
    }
    if (target < 0 || target > static_cast<std::int64_t>(state.bytes.size())) {
        return static_cast<toff_t>(-1);
    }
    state.offset = static_cast<std::size_t>(target);
    return static_cast<toff_t>(state.offset);
}

int tiffClose(thandle_t)
{
    return 0;
}

toff_t tiffSize(thandle_t handle)
{
    auto &state = *static_cast<TiffMemState *>(handle);
    return static_cast<toff_t>(state.bytes.size());
}

int tiffMap(thandle_t, void **, toff_t *)
{
    return 0;
}

void tiffUnmap(thandle_t, void *, toff_t) {}

#if defined(TIFFLIB_VERSION) && TIFFLIB_VERSION >= 20221213
int tiffSilentHandler(TIFF *, void *, const char *, const char *, va_list)
{
    return 1;
}
#endif

ArtworkImage decodeTiff(std::span<const std::uint8_t> data)
{
    TiffMemState state{data, 0};
    TIFF *tif = nullptr;
#if defined(TIFFLIB_VERSION) && TIFFLIB_VERSION >= 20221213
    TIFFOpenOptions *opts = TIFFOpenOptionsAlloc();
    if (!opts) {
        return {};
    }
    const auto freeOpts = muzaiten::native::makeScopeGuard([&] { TIFFOpenOptionsFree(opts); });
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
    if (!tif) {
        return {};
    }
    const auto closeTif = muzaiten::native::makeScopeGuard([&] { TIFFClose(tif); });

    uint32_t w = 0;
    uint32_t h = 0;
    if (!TIFFGetField(tif, TIFFTAG_IMAGEWIDTH, &w) || !TIFFGetField(tif, TIFFTAG_IMAGELENGTH, &h)) {
        return {};
    }
    if (!withinDecodeBudget(w, h, 4)) {
        return {};
    }

    const std::size_t pixelCount = static_cast<std::size_t>(w) * static_cast<std::size_t>(h);
    std::vector<uint32_t> raster(pixelCount);
    if (!TIFFReadRGBAImageOriented(tif, w, h, raster.data(), ORIENTATION_TOPLEFT, 0)) {
        return {};
    }

    ArtworkImage out;
    out.width = static_cast<int>(w);
    out.height = static_cast<int>(h);
    out.format = ArtworkImage::Format::Rgba8888;
    out.pixels.resize(pixelCount * 4);
    auto *dst = out.pixels.data();
    for (std::size_t i = 0; i < pixelCount; ++i) {
        const uint32_t px = raster[i];
        dst[i * 4 + 0] = static_cast<std::uint8_t>(TIFFGetR(px));
        dst[i * 4 + 1] = static_cast<std::uint8_t>(TIFFGetG(px));
        dst[i * 4 + 2] = static_cast<std::uint8_t>(TIFFGetB(px));
        dst[i * 4 + 3] = static_cast<std::uint8_t>(TIFFGetA(px));
    }
    return out;
}
#endif

// ---------------------------------------------------------------------------
// GIF (giflib, first frame only to guard against multi-frame memory bombs)
// ---------------------------------------------------------------------------

#ifdef MUZAITEN_HAVE_GIF
struct GifReadState {
    std::span<const std::uint8_t> bytes;
    std::size_t offset = 0;
};

int gifReadFn(GifFileType *gif, GifByteType *buf, int count)
{
    if (count < 0) return 0;
    auto &state = *static_cast<GifReadState *>(gif->UserData);
    const std::size_t available = state.bytes.size() - state.offset;
    const int toRead = static_cast<int>(std::min<std::size_t>(available, static_cast<std::size_t>(count)));
    if (toRead > 0) {
        std::memcpy(buf, state.bytes.data() + state.offset, static_cast<std::size_t>(toRead));
        state.offset += static_cast<std::size_t>(toRead);
    }
    return toRead;
}

ArtworkImage decodeGif(std::span<const std::uint8_t> data)
{
    GifReadState state{data, 0};
    int error = 0;
    GifFileType *gif = DGifOpen(&state, gifReadFn, &error);
    if (!gif) {
        return {};
    }
    const auto cleanup = muzaiten::native::makeScopeGuard([&] {
        int closeError = 0;
        DGifCloseFile(gif, &closeError);
    });

    if (gif->SWidth <= 0 || gif->SHeight <= 0
        || !withinDecodeBudget(static_cast<std::uint64_t>(gif->SWidth), static_cast<std::uint64_t>(gif->SHeight), 4)) {
        return {};
    }

    int transparentIndex = -1;
    GifRecordType recordType = UNDEFINED_RECORD_TYPE;
    do {
        if (DGifGetRecordType(gif, &recordType) == GIF_ERROR) {
            return {};
        }
        if (recordType == EXTENSION_RECORD_TYPE) {
            int extCode = 0;
            GifByteType *extData = nullptr;
            if (DGifGetExtension(gif, &extCode, &extData) == GIF_ERROR) {
                return {};
            }
            if (extCode == GRAPHICS_EXT_FUNC_CODE && extData != nullptr && extData[0] >= 4) {
                if ((extData[1] & 0x01) != 0) {
                    transparentIndex = extData[4];
                } else {
                    transparentIndex = -1;
                }
            }
            while (extData != nullptr) {
                if (DGifGetExtensionNext(gif, &extData) == GIF_ERROR) {
                    return {};
                }
            }
        } else if (recordType == IMAGE_DESC_RECORD_TYPE) {
            if (DGifGetImageDesc(gif) == GIF_ERROR) {
                return {};
            }
            const GifImageDesc &desc = gif->Image;
            if (desc.Left < 0 || desc.Top < 0 || desc.Width <= 0 || desc.Height <= 0
                || static_cast<std::int64_t>(desc.Left) + desc.Width > gif->SWidth
                || static_cast<std::int64_t>(desc.Top) + desc.Height > gif->SHeight) {
                return {};
            }
            const ColorMapObject *cmap = desc.ColorMap ? desc.ColorMap : gif->SColorMap;
            if (!cmap || cmap->ColorCount <= 0) {
                return {};
            }

            ArtworkImage out;
            out.width = gif->SWidth;
            out.height = gif->SHeight;
            out.format = ArtworkImage::Format::Rgba8888;
            out.pixels.assign(static_cast<std::size_t>(out.width) * static_cast<std::size_t>(out.height) * 4, 0);
            auto *dstPixels = out.pixels.data();

            std::vector<GifPixelType> line(static_cast<std::size_t>(desc.Width));
            auto writeRow = [&](int localY) -> bool {
                if (DGifGetLine(gif, line.data(), desc.Width) == GIF_ERROR) {
                    return false;
                }
                const int dstY = desc.Top + localY;
                std::uint8_t *dst = dstPixels + (static_cast<std::size_t>(dstY) * static_cast<std::size_t>(out.width)
                                                 + static_cast<std::size_t>(desc.Left)) * 4;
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
                static constexpr int kInterlaceOffset[4] = {0, 4, 2, 1};
                static constexpr int kInterlaceJump[4] = {8, 8, 4, 2};
                for (int pass = 0; pass < 4; ++pass) {
                    for (int y = kInterlaceOffset[pass]; y < desc.Height; y += kInterlaceJump[pass]) {
                        if (!writeRow(y)) {
                            return {};
                        }
                    }
                }
            } else {
                for (int y = 0; y < desc.Height; ++y) {
                    if (!writeRow(y)) {
                        return {};
                    }
                }
            }
            return out;
        }
    } while (recordType != TERMINATE_RECORD_TYPE);

    return {};
}
#endif

// ---------------------------------------------------------------------------
// Scaling helpers
// ---------------------------------------------------------------------------

void blitCentered(const ArtworkImage &src, ArtworkImage &dst, int left, int top)
{
    const auto *srcPixels = src.pixels.data();
    auto *dstPixels = dst.pixels.data();
    const std::size_t dstStride = dst.stride();

    if (src.format == ArtworkImage::Format::Rgba8888) {
        const std::size_t srcStride = src.stride();
        for (int y = 0; y < src.height; ++y) {
            std::memcpy(dstPixels + static_cast<std::size_t>(y + top) * dstStride + static_cast<std::size_t>(left) * 4,
                        srcPixels + static_cast<std::size_t>(y) * srcStride,
                        srcStride);
        }
    } else {
        const std::size_t srcStride = src.stride();
        for (int y = 0; y < src.height; ++y) {
            const std::uint8_t *srcRow = srcPixels + static_cast<std::size_t>(y) * srcStride;
            std::uint8_t *dstRow = dstPixels + static_cast<std::size_t>(y + top) * dstStride + static_cast<std::size_t>(left) * 4;
            for (int x = 0; x < src.width; ++x) {
                dstRow[x * 4 + 0] = srcRow[x * 3 + 0];
                dstRow[x * 4 + 1] = srcRow[x * 3 + 1];
                dstRow[x * 4 + 2] = srcRow[x * 3 + 2];
                dstRow[x * 4 + 3] = 255;
            }
        }
    }
}

void boxDownscaleRgb(const ArtworkImage &src, ArtworkImage &dst, int scaledW, int scaledH, int left, int top)
{
    const auto *srcPixels = src.pixels.data();
    auto *dstPixels = dst.pixels.data();
    const int dstBpp = dst.bytesPerPixel();
    const std::size_t srcStride = src.stride();
    const std::size_t dstStride = dst.stride();
    const double scaleX = static_cast<double>(src.width) / static_cast<double>(scaledW);
    const double scaleY = static_cast<double>(src.height) / static_cast<double>(scaledH);

    for (int dy = 0; dy < scaledH; ++dy) {
        const double sy0 = static_cast<double>(dy) * scaleY;
        const double sy1 = static_cast<double>(dy + 1) * scaleY;
        const int iy0 = static_cast<int>(std::floor(sy0));
        const int iy1 = std::min(src.height, std::max(iy0 + 1, static_cast<int>(std::ceil(sy1))));
        std::uint8_t *dstRow = dstPixels + static_cast<std::size_t>(dy + top) * dstStride
            + static_cast<std::size_t>(left) * static_cast<std::size_t>(dstBpp);

        for (int dx = 0; dx < scaledW; ++dx) {
            const double sx0 = static_cast<double>(dx) * scaleX;
            const double sx1 = static_cast<double>(dx + 1) * scaleX;
            const int ix0 = static_cast<int>(std::floor(sx0));
            const int ix1 = std::min(src.width, std::max(ix0 + 1, static_cast<int>(std::ceil(sx1))));

            double r = 0.0, g = 0.0, b = 0.0, wSum = 0.0;
            for (int sy = iy0; sy < iy1; ++sy) {
                const double wy = std::min(sy1, static_cast<double>(sy + 1)) - std::max(sy0, static_cast<double>(sy));
                if (wy <= 0.0) continue;
                const std::uint8_t *srcRow = srcPixels + static_cast<std::size_t>(sy) * srcStride;
                for (int sx = ix0; sx < ix1; ++sx) {
                    const double wx = std::min(sx1, static_cast<double>(sx + 1)) - std::max(sx0, static_cast<double>(sx));
                    if (wx <= 0.0) continue;
                    const double w = wx * wy;
                    const std::uint8_t *p = srcRow + static_cast<std::size_t>(sx) * 3;
                    r += w * p[0];
                    g += w * p[1];
                    b += w * p[2];
                    wSum += w;
                }
            }
            std::uint8_t *out = dstRow + static_cast<std::size_t>(dx) * static_cast<std::size_t>(dstBpp);
            if (wSum > 0.0) {
                out[0] = clampByte(r / wSum);
                out[1] = clampByte(g / wSum);
                out[2] = clampByte(b / wSum);
            }
            if (dstBpp == 4) {
                out[3] = 255;
            }
        }
    }
}

bool boxDownscaleRgba(const ArtworkImage &src, ArtworkImage &dst, int scaledW, int scaledH, int left, int top)
{
    const auto *srcPixels = src.pixels.data();
    auto *dstPixels = dst.pixels.data();
    const std::size_t srcStride = src.stride();
    const std::size_t dstStride = dst.stride();
    const double scaleX = static_cast<double>(src.width) / static_cast<double>(scaledW);
    const double scaleY = static_cast<double>(src.height) / static_cast<double>(scaledH);
    bool allOpaque = true;

    for (int dy = 0; dy < scaledH; ++dy) {
        const double sy0 = static_cast<double>(dy) * scaleY;
        const double sy1 = static_cast<double>(dy + 1) * scaleY;
        const int iy0 = static_cast<int>(std::floor(sy0));
        const int iy1 = std::min(src.height, std::max(iy0 + 1, static_cast<int>(std::ceil(sy1))));
        std::uint8_t *dstRow = dstPixels + static_cast<std::size_t>(dy + top) * dstStride
            + static_cast<std::size_t>(left) * 4;

        for (int dx = 0; dx < scaledW; ++dx) {
            const double sx0 = static_cast<double>(dx) * scaleX;
            const double sx1 = static_cast<double>(dx + 1) * scaleX;
            const int ix0 = static_cast<int>(std::floor(sx0));
            const int ix1 = std::min(src.width, std::max(ix0 + 1, static_cast<int>(std::ceil(sx1))));

            double r = 0.0, g = 0.0, b = 0.0, a = 0.0, wSum = 0.0;
            for (int sy = iy0; sy < iy1; ++sy) {
                const double wy = std::min(sy1, static_cast<double>(sy + 1)) - std::max(sy0, static_cast<double>(sy));
                if (wy <= 0.0) continue;
                const std::uint8_t *srcRow = srcPixels + static_cast<std::size_t>(sy) * srcStride;
                for (int sx = ix0; sx < ix1; ++sx) {
                    const double wx = std::min(sx1, static_cast<double>(sx + 1)) - std::max(sx0, static_cast<double>(sx));
                    if (wx <= 0.0) continue;
                    const double w = wx * wy;
                    const std::uint8_t *p = srcRow + static_cast<std::size_t>(sx) * 4;
                    // Accumulate premultiplied RGB so transparent neighbors do not bleed dark fringes.
                    const double wa = w * p[3];
                    r += wa * p[0];
                    g += wa * p[1];
                    b += wa * p[2];
                    a += wa;
                    wSum += w;
                }
            }
            std::uint8_t *out = dstRow + static_cast<std::size_t>(dx) * 4;
            const std::uint8_t outA = wSum > 0.0 ? clampByte(a / wSum) : 0;
            if (outA != 255) {
                allOpaque = false;
            }
            if (a > 0.0 && outA > 0) {
                out[0] = clampByte(r / a);
                out[1] = clampByte(g / a);
                out[2] = clampByte(b / a);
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

void bilinearUpscaleRgb(const ArtworkImage &src, ArtworkImage &dst, int scaledW, int scaledH, int left, int top)
{
    const auto *srcPixels = src.pixels.data();
    auto *dstPixels = dst.pixels.data();
    const int dstBpp = dst.bytesPerPixel();
    const std::size_t srcStride = src.stride();
    const std::size_t dstStride = dst.stride();
    const double scaleX = static_cast<double>(src.width) / static_cast<double>(scaledW);
    const double scaleY = static_cast<double>(src.height) / static_cast<double>(scaledH);
    const double maxX = static_cast<double>(src.width - 1);
    const double maxY = static_cast<double>(src.height - 1);

    for (int dy = 0; dy < scaledH; ++dy) {
        const double sy = std::clamp((static_cast<double>(dy) + 0.5) * scaleY - 0.5, 0.0, maxY);
        const int y0 = static_cast<int>(std::floor(sy));
        const int y1 = std::min(y0 + 1, src.height - 1);
        const double fy = sy - static_cast<double>(y0);
        const std::uint8_t *row0 = srcPixels + static_cast<std::size_t>(y0) * srcStride;
        const std::uint8_t *row1 = srcPixels + static_cast<std::size_t>(y1) * srcStride;
        std::uint8_t *dstRow = dstPixels + static_cast<std::size_t>(dy + top) * dstStride
            + static_cast<std::size_t>(left) * static_cast<std::size_t>(dstBpp);

        for (int dx = 0; dx < scaledW; ++dx) {
            const double sx = std::clamp((static_cast<double>(dx) + 0.5) * scaleX - 0.5, 0.0, maxX);
            const int x0 = static_cast<int>(std::floor(sx));
            const int x1 = std::min(x0 + 1, src.width - 1);
            const double fx = sx - static_cast<double>(x0);

            const double w00 = (1.0 - fx) * (1.0 - fy);
            const double w10 = fx * (1.0 - fy);
            const double w01 = (1.0 - fx) * fy;
            const double w11 = fx * fy;

            const std::uint8_t *p00 = row0 + static_cast<std::size_t>(x0) * 3;
            const std::uint8_t *p10 = row0 + static_cast<std::size_t>(x1) * 3;
            const std::uint8_t *p01 = row1 + static_cast<std::size_t>(x0) * 3;
            const std::uint8_t *p11 = row1 + static_cast<std::size_t>(x1) * 3;

            std::uint8_t *out = dstRow + static_cast<std::size_t>(dx) * static_cast<std::size_t>(dstBpp);
            for (int c = 0; c < 3; ++c) {
                out[c] = clampByte(w00 * p00[c] + w10 * p10[c] + w01 * p01[c] + w11 * p11[c]);
            }
            if (dstBpp == 4) {
                out[3] = 255;
            }
        }
    }
}

bool bilinearUpscaleRgba(const ArtworkImage &src, ArtworkImage &dst, int scaledW, int scaledH, int left, int top)
{
    const auto *srcPixels = src.pixels.data();
    auto *dstPixels = dst.pixels.data();
    const std::size_t srcStride = src.stride();
    const std::size_t dstStride = dst.stride();
    const double scaleX = static_cast<double>(src.width) / static_cast<double>(scaledW);
    const double scaleY = static_cast<double>(src.height) / static_cast<double>(scaledH);
    const double maxX = static_cast<double>(src.width - 1);
    const double maxY = static_cast<double>(src.height - 1);
    bool allOpaque = true;

    for (int dy = 0; dy < scaledH; ++dy) {
        const double sy = std::clamp((static_cast<double>(dy) + 0.5) * scaleY - 0.5, 0.0, maxY);
        const int y0 = static_cast<int>(std::floor(sy));
        const int y1 = std::min(y0 + 1, src.height - 1);
        const double fy = sy - static_cast<double>(y0);
        const std::uint8_t *row0 = srcPixels + static_cast<std::size_t>(y0) * srcStride;
        const std::uint8_t *row1 = srcPixels + static_cast<std::size_t>(y1) * srcStride;
        std::uint8_t *dstRow = dstPixels + static_cast<std::size_t>(dy + top) * dstStride
            + static_cast<std::size_t>(left) * 4;

        for (int dx = 0; dx < scaledW; ++dx) {
            const double sx = std::clamp((static_cast<double>(dx) + 0.5) * scaleX - 0.5, 0.0, maxX);
            const int x0 = static_cast<int>(std::floor(sx));
            const int x1 = std::min(x0 + 1, src.width - 1);
            const double fx = sx - static_cast<double>(x0);

            const std::uint8_t *p00 = row0 + static_cast<std::size_t>(x0) * 4;
            const std::uint8_t *p10 = row0 + static_cast<std::size_t>(x1) * 4;
            const std::uint8_t *p01 = row1 + static_cast<std::size_t>(x0) * 4;
            const std::uint8_t *p11 = row1 + static_cast<std::size_t>(x1) * 4;

            const double wa00 = (1.0 - fx) * (1.0 - fy) * p00[3];
            const double wa10 = fx * (1.0 - fy) * p10[3];
            const double wa01 = (1.0 - fx) * fy * p01[3];
            const double wa11 = fx * fy * p11[3];
            const double aSum = wa00 + wa10 + wa01 + wa11;

            std::uint8_t *out = dstRow + static_cast<std::size_t>(dx) * 4;
            const std::uint8_t outA = clampByte(aSum);
            if (outA != 255) {
                allOpaque = false;
            }
            if (aSum > 0.0 && outA > 0) {
                out[0] = clampByte((wa00 * p00[0] + wa10 * p10[0] + wa01 * p01[0] + wa11 * p11[0]) / aSum);
                out[1] = clampByte((wa00 * p00[1] + wa10 * p10[1] + wa01 * p01[1] + wa11 * p11[1]) / aSum);
                out[2] = clampByte((wa00 * p00[2] + wa10 * p10[2] + wa01 * p01[2] + wa11 * p11[2]) / aSum);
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

void setRuntimeWarningHandler(std::function<void(const std::string &)> handler)
{
#ifdef MUZAITEN_HAVE_JXL
    std::lock_guard<std::mutex> lock(warningHandlerMutex());
    warningHandlerSlot() = std::move(handler);
#else
    (void)handler;
#endif
}

const std::unordered_set<std::string> &supportedImageExtensions()
{
    static const std::unordered_set<std::string> extensions = {
        "jpg",
        "jpeg",
        "png",
        "bmp",
#ifdef MUZAITEN_HAVE_WEBP
        "webp",
#endif
#ifdef MUZAITEN_HAVE_JXL
        "jxl",
#endif
#ifdef MUZAITEN_HAVE_GIF
        "gif",
#endif
#ifdef MUZAITEN_HAVE_TIFF
        "tif",
        "tiff",
#endif
    };
    return extensions;
}

std::optional<ArtworkSize> decodePngSize(std::span<const std::uint8_t> png)
{
    if (png.size() < 33) {
        return std::nullopt;
    }
    static constexpr std::uint8_t kPngSig[8] = {0x89, 'P', 'N', 'G', '\r', '\n', 0x1a, '\n'};
    if (std::memcmp(png.data(), kPngSig, 8) != 0) {
        return std::nullopt;
    }
    const auto *raw = reinterpret_cast<const char *>(png.data());
    const std::uint32_t ihdrLen = muzaiten::native::readBe32(raw + 8);
    if (ihdrLen != 13 || std::memcmp(raw + 12, "IHDR", 4) != 0) {
        return std::nullopt;
    }
    const std::uint32_t w = muzaiten::native::readBe32(raw + 16);
    const std::uint32_t h = muzaiten::native::readBe32(raw + 20);
    if (w == 0 || h == 0
        || w > static_cast<std::uint32_t>(std::numeric_limits<int>::max())
        || h > static_cast<std::uint32_t>(std::numeric_limits<int>::max())) {
        return std::nullopt;
    }
    return ArtworkSize{static_cast<int>(w), static_cast<int>(h)};
}

ArtworkImage decodePng(std::span<const std::uint8_t> data)
{
    if (data.size() < 8
        || png_sig_cmp(reinterpret_cast<png_const_bytep>(data.data()), 0, 8) != 0) {
        return {};
    }
    png_structp png = png_create_read_struct(PNG_LIBPNG_VER_STRING, nullptr, pngErrorFn, pngWarnFn);
    if (!png) {
        return {};
    }
    png_infop info = png_create_info_struct(png);
    const auto cleanup = muzaiten::native::makeScopeGuard([&] { png_destroy_read_struct(&png, &info, nullptr); });
    if (!info) {
        return {};
    }
    png_set_user_limits(png, static_cast<png_uint_32>(kMaxDecodeDimension),
                        static_cast<png_uint_32>(kMaxDecodeDimension));
    png_set_chunk_malloc_max(png, 8 * 1024 * 1024);

    PngReadState state{data, 0};
    png_set_read_fn(png, &state, pngReadFn);

    ArtworkImage out;
    if (!readPngPixels(png, info, out)) {
        return {};
    }
    return out;
}

std::vector<std::uint8_t> encodePng(const ArtworkImage &image)
{
    if (image.isNull()) {
        return {};
    }
    const int colorType = image.format == ArtworkImage::Format::Rgba8888
        ? PNG_COLOR_TYPE_RGBA
        : PNG_COLOR_TYPE_RGB;

    png_structp png = png_create_write_struct(PNG_LIBPNG_VER_STRING, nullptr, pngErrorFn, pngWarnFn);
    if (!png) {
        return {};
    }
    png_infop info = png_create_info_struct(png);
    const auto cleanup = muzaiten::native::makeScopeGuard([&] { png_destroy_write_struct(&png, &info); });
    if (!info) {
        return {};
    }

    std::vector<std::uint8_t> out;
    out.reserve(4096);
    png_set_write_fn(png, &out, pngWriteFn, pngFlushFn);

    if (!writePngPixels(png, info, image, colorType)) {
        return {};
    }
    return out;
}

ArtworkImage decodeBytes(std::span<const std::uint8_t> data, int maxDim)
{
    if (data.size() < 2) {
        return {};
    }

    // PNG
    if (data.size() >= 8
        && png_sig_cmp(reinterpret_cast<png_const_bytep>(data.data()), 0, 8) == 0) {
        return decodePng(data);
    }

    // JPEG
    if (data[0] == 0xff && data[1] == 0xd8) {
        return decodeJpeg(data, maxDim);
    }

#ifdef MUZAITEN_HAVE_WEBP
    // WebP (RIFF....WEBP)
    if (data.size() >= 12
        && std::memcmp(data.data(), "RIFF", 4) == 0
        && std::memcmp(data.data() + 8, "WEBP", 4) == 0) {
        return decodeWebp(data, maxDim);
    }
#endif

#ifdef MUZAITEN_HAVE_JXL
    // JPEG XL codestream or ISOBMFF container (magic-byte sniff avoids dlopen unless JXL is seen)
    if (hasJxlSignature(data)) {
        return decodeJxl(data);
    }
#endif

    // BMP
    if (data[0] == 'B' && data[1] == 'M') {
        return decodeBmp(data);
    }

#ifdef MUZAITEN_HAVE_GIF
    // GIF87a / GIF89a
    if (data.size() >= 6
        && (std::memcmp(data.data(), "GIF87a", 6) == 0 || std::memcmp(data.data(), "GIF89a", 6) == 0)) {
        return decodeGif(data);
    }
#endif

#ifdef MUZAITEN_HAVE_TIFF
    // Classic TIFF and BigTIFF (little- and big-endian)
    if (data.size() >= 4
        && ((std::memcmp(data.data(), "II\x2a\x00", 4) == 0)
            || (std::memcmp(data.data(), "MM\x00\x2a", 4) == 0)
            || (std::memcmp(data.data(), "II\x2b\x00", 4) == 0)
            || (std::memcmp(data.data(), "MM\x00\x2b", 4) == 0))) {
        return decodeTiff(data);
    }
#endif

    return {};
}

ArtworkImage decodeFile(const std::string &path, int maxDim)
{
    if (path.empty()) {
        return {};
    }
    const std::filesystem::path fsPath(path);
    const auto bytes = muzaiten::native::readFile(fsPath, static_cast<std::size_t>(kMaxEncodedFileBytes));
    if (!bytes || bytes->empty()) {
        return {};
    }
    return decodeBytes(*bytes, maxDim);
}

ArtworkImage squareArt(const ArtworkImage &source, int artSize)
{
    if (source.isNull() || artSize <= 0) {
        return {};
    }
    const ArtworkSize fit = ArtworkSize{source.width, source.height}.scaledKeepingAspect(artSize, artSize);
    const int scaledW = std::max(1, fit.width);
    const int scaledH = std::max(1, fit.height);
    const bool fillsSquare = (scaledW == artSize && scaledH == artSize);
    const int left = (artSize - scaledW) / 2;
    const int top = (artSize - scaledH) / 2;

    if (source.width == scaledW && source.height == scaledH) {
        if (fillsSquare) {
            if (source.format == ArtworkImage::Format::Rgb888) {
                return source;
            }
            return isAllOpaqueRgba(source) ? packRgbaToRgb(source) : source;
        }
        ArtworkImage square;
        square.width = artSize;
        square.height = artSize;
        square.format = ArtworkImage::Format::Rgba8888;
        square.pixels.assign(static_cast<std::size_t>(artSize) * static_cast<std::size_t>(artSize) * 4, 0);
        blitCentered(source, square, left, top);
        return square;
    }

    const bool downscale = (scaledW <= source.width && scaledH <= source.height);

    if (source.format == ArtworkImage::Format::Rgb888) {
        ArtworkImage out;
        out.width = artSize;
        out.height = artSize;
        if (fillsSquare) {
            out.format = ArtworkImage::Format::Rgb888;
            out.pixels.resize(static_cast<std::size_t>(artSize) * static_cast<std::size_t>(artSize) * 3);
        } else {
            out.format = ArtworkImage::Format::Rgba8888;
            out.pixels.assign(static_cast<std::size_t>(artSize) * static_cast<std::size_t>(artSize) * 4, 0);
        }
        if (downscale) {
            boxDownscaleRgb(source, out, scaledW, scaledH, left, top);
        } else {
            bilinearUpscaleRgb(source, out, scaledW, scaledH, left, top);
        }
        return out;
    }

    ArtworkImage out;
    out.width = artSize;
    out.height = artSize;
    out.format = ArtworkImage::Format::Rgba8888;
    out.pixels.assign(static_cast<std::size_t>(artSize) * static_cast<std::size_t>(artSize) * 4, 0);
    const bool allOpaque = downscale
        ? boxDownscaleRgba(source, out, scaledW, scaledH, left, top)
        : bilinearUpscaleRgba(source, out, scaledW, scaledH, left, top);

    // Strip the alpha channel when an opaque image fills the entire square so
    // PNG encoding writes color type 2 instead of storing a constant 0xff plane.
    if (fillsSquare && allOpaque) {
        return packRgbaToRgb(out);
    }
    return out;
}

} // namespace ArtworkCodec

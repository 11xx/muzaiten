#include "extensions/ExtensionArtworkWorker.h"
#include "native/BinaryStream.h"
#include "native/Crypto.h"
#include "native/Json.h"
#include "native/ScopeGuard.h"
#include "native/Utf8.h"
#include "scanner/ArtworkImage.h"

#include <algorithm>
#include <cerrno>
#include <csetjmp>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <jpeglib.h>
#include <linux/openat2.h>
#include <mutex>
#include <png.h>
#include <span>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <utility>
#include <zlib.h>

namespace ExtensionArtwork {
std::optional<CacheKey> cacheKey(const ExtensionCatalogue::Session &session,
                                 const ExtensionCatalogue::Artwork &descriptor, Size size)
{
    if (!descriptor.sha256) return {};
    muzaiten::native::BinaryWriter fields;
    auto writeField = [&](std::string_view sv) {
        fields.writeBe32(static_cast<uint32_t>(sv.size()));
        fields.writeBytes(sv);
    };
    writeField("extension-artwork-v1");
    writeField(session.extension);
    writeField(session.fingerprint);
    writeField(session.connection.id);
    writeField(descriptor.ref);
    writeField(std::string_view(reinterpret_cast<const char *>(descriptor.sha256->data()), descriptor.sha256->size()));
    fields.writeBe32(static_cast<uint32_t>(descriptor.width.value_or(0)));
    fields.writeBe32(static_cast<uint32_t>(descriptor.height.value_or(0)));
    fields.writeBe32(static_cast<uint32_t>(static_cast<int>(size)));
    const std::string hex = muzaiten::native::sha256Hex(fields.bytes());
    return CacheKey{hex, size};
}

namespace {

std::mutex g_decodeHookMutex;
DecodeHook g_decodeHook;
std::atomic_bool g_hasDecodeHook{false};

DecodeHook currentDecodeHook()
{
    if (!g_hasDecodeHook.load(std::memory_order_acquire)) return {};
    std::scoped_lock lock(g_decodeHookMutex);
    return g_decodeHook;
}

std::vector<std::uint8_t> squareRendition(const Image &image, Size size, const Permit &permit)
{
    const int side = static_cast<int>(size);
    const auto fit = ArtworkSize{image.width, image.height}.scaledKeepingAspect(side, side);
    // A very thin source still occupies one pixel on its short axis.
    const int width = std::max(1, fit.width), height = std::max(1, fit.height);
    const int left = (side - width) / 2, top = (side - height) / 2;
    std::vector<std::uint8_t> square(static_cast<std::size_t>(side) * static_cast<std::size_t>(side) * 4, 0);
    auto *output = square.data();
    const auto *source = image.rgba.data();
    for (int y = 0; y < height; ++y) {
        if (!permit.active()) return {};
        const int firstY = y * image.height / height;
        const int endY = std::max(firstY + 1, (y + 1) * image.height / height);
        for (int x = 0; x < width; ++x) {
            const int firstX = x * image.width / width;
            const int endX = std::max(firstX + 1, (x + 1) * image.width / width);
            const int samples = (endX - firstX) * (endY - firstY);
            std::uint64_t red = 0, green = 0, blue = 0, alpha = 0;
            for (int sy = firstY; sy < endY; ++sy) {
                const auto *pixel = source + (static_cast<std::size_t>(sy) * static_cast<std::size_t>(image.width) + static_cast<std::size_t>(firstX)) * 4;
                for (int sx = firstX; sx < endX; ++sx, pixel += 4) {
                    const std::uint64_t opacity = pixel[3];
                    red += pixel[0] * opacity;
                    green += pixel[1] * opacity;
                    blue += pixel[2] * opacity;
                    alpha += opacity;
                }
            }
            if (!alpha) continue;
            // Average premultiplied samples, then write straight RGBA8.
            auto *pixel = output + ((y + top) * side + x + left) * 4;
            pixel[0] = static_cast<std::uint8_t>((red + alpha / 2) / alpha);
            pixel[1] = static_cast<std::uint8_t>((green + alpha / 2) / alpha);
            pixel[2] = static_cast<std::uint8_t>((blue + alpha / 2) / alpha);
            pixel[3] = static_cast<std::uint8_t>((alpha + static_cast<std::uint64_t>(samples / 2)) / static_cast<std::uint64_t>(samples));
        }
    }
    return square;
}

class Fd {
    int fd;
public:
    explicit Fd(int value) : fd(value) {}
    ~Fd() { if (fd >= 0) ::close(fd); }
    Fd(const Fd &) = delete;
    Fd &operator=(const Fd &) = delete;
    int get() const { return fd; }
};

Fd openBeneath(int dir, const std::string &path, std::uint64_t flags, bool confined)
{
    const open_how how{flags | O_CLOEXEC, 0,
        RESOLVE_BENEATH | RESOLVE_NO_SYMLINKS | (confined ? RESOLVE_NO_XDEV : 0ULL)};
    return Fd(static_cast<int>(::syscall(SYS_openat2, dir, path.c_str(), &how, sizeof how)));
}

Fd openRoot(const std::string &path)
{
    const Fd slash(::open("/", O_PATH | O_DIRECTORY | O_CLOEXEC));
    return openBeneath(slash.get(), path, O_PATH | O_DIRECTORY, false);
}

bool sameInode(const struct stat &a, const struct stat &b)
{
    return a.st_dev == b.st_dev && a.st_ino == b.st_ino;
}

bool sameTime(timespec a, timespec b) { return a.tv_sec == b.tv_sec && a.tv_nsec == b.tv_nsec; }

bool sameSource(const struct stat &a, const struct stat &b)
{
    return sameInode(a, b) && a.st_size == b.st_size && a.st_nlink == b.st_nlink
        && sameTime(a.st_ctim, b.st_ctim) && sameTime(a.st_mtim, b.st_mtim);
}

bool startsWithBytes(std::span<const std::uint8_t> data, std::string_view prefix) noexcept
{
    return data.size() >= prefix.size() && std::memcmp(data.data(), prefix.data(), prefix.size()) == 0;
}

bool endsWithBytes(std::span<const std::uint8_t> data, std::string_view suffix) noexcept
{
    return data.size() >= suffix.size()
        && std::memcmp(data.data() + (data.size() - suffix.size()), suffix.data(), suffix.size()) == 0;
}

bool validateDimensions(const ExtensionCatalogue::Artwork &descriptor, std::uint32_t w, std::uint32_t h, std::string &error)
{
    if (w == 0 || h == 0) return false;
    if (w > maxDimension || h > maxDimension || static_cast<std::uint64_t>(w) * h * 4 > maxPixelsBytes) {
        error = "image_limit";
        return false;
    }
    if ((descriptor.width && *descriptor.width != static_cast<int>(w))
        || (descriptor.height && *descriptor.height != static_cast<int>(h))) {
        error = "descriptor_mismatch";
        return false;
    }
    return true;
}

bool allocate(Image &image, const ExtensionCatalogue::Artwork &descriptor, std::uint32_t w, std::uint32_t h, std::string &error)
{
    if (!validateDimensions(descriptor, w, h, error)) return false;
    image.width = static_cast<int>(w);
    image.height = static_cast<int>(h);
    image.rgba.resize(static_cast<std::size_t>(w) * static_cast<std::size_t>(h) * 4);
    return true;
}

struct PngInput {
    std::span<const std::uint8_t> bytes;
    std::size_t offset = 0;
};

void pngRead(png_structp png, png_bytep out, png_size_t size)
{
    auto &input = *static_cast<PngInput *>(png_get_io_ptr(png));
    if (size > input.bytes.size() - input.offset) png_error(png, "Incomplete PNG");
    std::memcpy(out, input.bytes.data() + input.offset, size);
    input.offset += size;
}

void pngFailure(png_structp png, png_const_charp) { png_longjmp(png, 1); }

bool pngRows(png_structp png, png_infop info, Image &image, const ExtensionCatalogue::Artwork &descriptor,
             const Permit &permit, std::string &error)
{
    if (setjmp(png_jmpbuf(png))) return false;
    png_read_info(png, info);
    const auto w = png_get_image_width(png, info), h = png_get_image_height(png, info);
    if (!permit.active() || !allocate(image, descriptor, w, h, error)) return false;
    const auto color = png_get_color_type(png, info);
    const auto depth = png_get_bit_depth(png, info);
    if (depth == 16) png_set_strip_16(png);
    if (color == PNG_COLOR_TYPE_PALETTE) png_set_palette_to_rgb(png);
    if (color == PNG_COLOR_TYPE_GRAY && depth < 8) png_set_expand_gray_1_2_4_to_8(png);
    const bool transparency = png_get_valid(png, info, PNG_INFO_tRNS);
    if (transparency) png_set_tRNS_to_alpha(png);
    if (color == PNG_COLOR_TYPE_GRAY || color == PNG_COLOR_TYPE_GRAY_ALPHA) png_set_gray_to_rgb(png);
    if (!(color & PNG_COLOR_MASK_ALPHA) && !transparency) png_set_filler(png, 255, PNG_FILLER_AFTER);
    const int passes = png_set_interlace_handling(png);
    png_read_update_info(png, info);
    const auto stride = static_cast<std::size_t>(image.width) * 4;
    if (png_get_rowbytes(png, info) != stride || png_get_bit_depth(png, info) != 8)
        return false;
    auto *pixels = reinterpret_cast<png_bytep>(image.rgba.data());
    if (passes > 1) std::memset(pixels, 0, image.rgba.size());
    if (const auto hook = currentDecodeHook()) hook(permit);
    for (int pass = 0; pass < passes; ++pass) {
        for (int row = 0; row < image.height; ++row) {
            if (!permit.active()) return false;
            png_read_row(png, pixels + static_cast<std::size_t>(row) * stride, nullptr);
        }
    }
    png_read_end(png, nullptr);
    return true;
}

bool decodePng(Image &image, const ExtensionCatalogue::Artwork &descriptor, const Permit &permit, std::string &error)
{
    if (!startsWithBytes(image.encoded, std::string_view("\x89PNG\r\n\x1a\n", 8))) return false;
    const std::span<const std::uint8_t> bytes(image.encoded);
    // Filter metadata before libpng can allocate or inflate it. Retain tRNS for indexed/translucent covers.
    std::vector<std::uint8_t> raster;
    raster.reserve(bytes.size());
    raster.insert(raster.end(), bytes.begin(), bytes.begin() + 8);
    bool ended = false;
    bool seenData = false, dataEnded = false;
    for (std::size_t offset = 8; offset + 12 <= bytes.size() && permit.active();) {
        const std::size_t length = muzaiten::native::readBe32(bytes.data() + offset);
        if (length > bytes.size() - offset - 12) return false;
        const std::string_view type(reinterpret_cast<const char *>(bytes.data() + offset + 4), 4);
        if (offset == 8 && (type != "IHDR" || length != 13)) return false;
        if (type == "IDAT") {
            if (dataEnded) return false;
            seenData = true;
        } else if (seenData) {
            dataEnded = true;
        }
        const auto letter = [](char c) { return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z'); };
        if (!std::ranges::all_of(type, letter) || (type[2] & 0x20)) return false;
        if (type == "acTL" || type == "fcTL" || type == "fdAT") {
            error = "unsupported_image";
            return false;
        }
        const bool critical = (type[0] & 0x20) == 0;
        if (critical && type != "IHDR" && type != "PLTE"
            && type != "IDAT" && type != "IEND") return false;
        if (critical || type == "tRNS") {
            raster.insert(raster.end(),
                          bytes.begin() + static_cast<std::ptrdiff_t>(offset),
                          bytes.begin() + static_cast<std::ptrdiff_t>(offset + length + 12));
        } else {
            // These chunks are absent from the decoder's input, so check their CRC here.
            const auto crc = crc32(0, reinterpret_cast<const Bytef *>(type.data()), static_cast<uInt>(length + 4));
            if (crc != muzaiten::native::readBe32(bytes.data() + offset + 4 + length + 4)) return false;
        }
        offset += length + 12;
        if (type == "IEND") {
            ended = length == 0 && offset == bytes.size();
            break;
        }
    }
    if (!ended || !seenData || raster.size() < 33) return false;
    const auto w = muzaiten::native::readBe32(raster.data() + 16);
    const auto h = muzaiten::native::readBe32(raster.data() + 20);
    if (w > maxDimension || h > maxDimension || static_cast<std::uint64_t>(w) * h * 4 > maxPixelsBytes) {
        error = "image_limit";
        return false;
    }
    auto *png = png_create_read_struct(PNG_LIBPNG_VER_STRING, nullptr, pngFailure, pngFailure);
    if (!png) return false;
    auto *info = png_create_info_struct(png);
    const auto cleanup = muzaiten::native::makeScopeGuard([&] { png_destroy_read_struct(&png, &info, nullptr); });
    if (!info) return false;
    PngInput input{raster};
    png_set_read_fn(png, &input, pngRead);
    return pngRows(png, info, image, descriptor, permit, error);
}

struct JpegError {
    jpeg_error_mgr manager{};
    std::jmp_buf jump;
};
void jpegFailure(j_common_ptr jpeg) { std::longjmp(reinterpret_cast<JpegError *>(jpeg->err)->jump, 1); }
void jpegMessage(j_common_ptr jpeg, int level) { if (level < 0) jpegFailure(jpeg); }

bool jpegRows(jpeg_decompress_struct &jpeg, JpegError &handler, Image &image,
              const ExtensionCatalogue::Artwork &descriptor, const Permit &permit, std::string &error,
              std::optional<Size> rendition)
{
    if (setjmp(handler.jump)) return false;
    jpeg_create_decompress(&jpeg);
    jpeg_mem_src(&jpeg, image.encoded.data(), static_cast<unsigned long>(image.encoded.size()));
    if (jpeg_read_header(&jpeg, TRUE) != JPEG_HEADER_OK) return false;
    if (jpeg.progressive_mode || jpeg_has_multiple_scans(&jpeg) || jpeg.arith_code
        || (jpeg.num_components != 1 && jpeg.num_components != 3) || jpeg.data_precision != 8) {
        error = "unsupported_image";
        return false;
    }
    if (!permit.active() || !validateDimensions(descriptor, jpeg.image_width, jpeg.image_height, error)) return false;
    jpeg.scale_num = 1;
    jpeg.scale_denom = 1;
    if (rendition) {
        const std::uint64_t targetSide = static_cast<std::uint64_t>(*rendition);
        const std::uint64_t longest = std::max(jpeg.image_width, jpeg.image_height);
        const std::uint64_t shortest = std::min(jpeg.image_width, jpeg.image_height);
        for (const unsigned int denom : {8U, 4U, 2U}) {
            if (longest >= targetSide * denom && shortest >= denom) {
                jpeg.scale_denom = denom;
                break;
            }
        }
    }
    jpeg.out_color_space = JCS_EXT_RGBA;
    if (!jpeg_start_decompress(&jpeg) || jpeg.output_width == 0 || jpeg.output_height == 0
        || jpeg.output_width > jpeg.image_width || jpeg.output_height > jpeg.image_height
        || jpeg.output_components != 4) return false;
    if (!rendition && (jpeg.output_width != jpeg.image_width || jpeg.output_height != jpeg.image_height)) return false;
    image.width = static_cast<int>(jpeg.output_width);
    image.height = static_cast<int>(jpeg.output_height);
    image.rgba.resize(static_cast<std::size_t>(image.width) * static_cast<std::size_t>(image.height) * 4);
    auto *pixels = reinterpret_cast<JSAMPLE *>(image.rgba.data());
    if (const auto hook = currentDecodeHook()) hook(permit);
    while (jpeg.output_scanline < jpeg.output_height) {
        if (!permit.active()) return false;
        auto *row = pixels + static_cast<std::size_t>(jpeg.output_scanline) * static_cast<std::size_t>(image.width) * 4;
        if (jpeg_read_scanlines(&jpeg, &row, 1) != 1) return false;
    }
    return jpeg_finish_decompress(&jpeg) && jpeg.src->bytes_in_buffer == 0;
}

bool decodeJpeg(Image &image, const ExtensionCatalogue::Artwork &descriptor, const Permit &permit, std::string &error,
                std::optional<Size> rendition)
{
    if (!startsWithBytes(image.encoded, std::string_view("\xff\xd8", 2))
        || !endsWithBytes(image.encoded, std::string_view("\xff\xd9", 2))) return false;
    jpeg_decompress_struct jpeg{};
    JpegError handler;
    jpeg.err = jpeg_std_error(&handler.manager);
    handler.manager.error_exit = jpegFailure;
    handler.manager.emit_message = jpegMessage;
    const auto cleanup = muzaiten::native::makeScopeGuard([&] { jpeg_destroy_decompress(&jpeg); });
    return jpegRows(jpeg, handler, image, descriptor, permit, error, rendition);
}
} // namespace

struct Root {
    explicit Root(std::string name) : path(std::move(name)), fd(openRoot(path))
    {
        if (fd.get() >= 0) {
            struct stat st{};
            if (::fstat(fd.get(), &st) == 0 && S_ISDIR(st.st_mode)) {
                dev = st.st_dev;
                ino = st.st_ino;
                valid = true;
            }
        }
    }
    std::string path;
    Fd fd;
    dev_t dev = 0;
    ino_t ino = 0;
    bool valid = false;
};

std::string canonicalRootRelative(const std::string &path)
{
    std::error_code absEc;
    const auto absPath = std::filesystem::absolute(std::filesystem::path(path), absEc);
    if (absEc) return {};
    std::string cleaned = absPath.lexically_normal().string();
    while (cleaned.size() > 1 && cleaned.back() == '/') {
        cleaned.pop_back();
    }
    if (cleaned.size() < 2 || cleaned.front() != '/') return {};
    // Reject a symlink at the extension's own cache directory leaf while allowing
    // symlinked host ancestors such as $HOME or $XDG_CACHE_HOME.
    struct stat leaf{};
    if (::lstat(cleaned.c_str(), &leaf) != 0 || !S_ISDIR(leaf.st_mode)) return {};
    std::error_code ec;
    const auto canonical = std::filesystem::canonical(std::filesystem::path(cleaned), ec);
    if (ec) return {};
    const std::string native = canonical.string();
    if (native.size() < 2 || native.front() != '/') return {};
    return native.substr(1);
}

std::shared_ptr<const Root> pinRoot(const std::string &path, const Permit &permit)
{
    if (!permit.active()) return {};
    const auto rel = canonicalRootRelative(path);
    if (rel.empty()) return {};
    auto root = std::make_shared<Root>(rel);
    return root->valid ? root : nullptr;
}

bool rootMatchesPath(const Root &root, const std::string &path)
{
    if (!root.valid) return false;
    const auto rel = canonicalRootRelative(path);
    if (rel.empty() || rel != root.path) return false;
    const auto fd = openRoot(rel);
    if (fd.get() < 0) return false;
    struct stat st{};
    return ::fstat(fd.get(), &st) == 0 && S_ISDIR(st.st_mode)
        && st.st_dev == root.dev && st.st_ino == root.ino;
}

std::optional<StagedFile> stagedFile(const muzaiten::native::Json &value, std::string_view ticket, std::string &error)
{
    error = "invalid_resource_reply";
    if (muzaiten::native::getString(value, "ticket") != ticket) return {};
    auto path = muzaiten::native::getString(value, "path");
    if (path.empty() || path.size() > 512 || !muzaiten::native::isValidUtf8(path)
        || path.find('\\') != std::string::npos
        || std::ranges::any_of(path, [](char c) {
            const auto u = static_cast<unsigned char>(c);
            return u < 32u || u == 0x7Fu;
        })) {
        error = "invalid_resource_path";
        return {};
    }
    const auto parts = muzaiten::native::split(path, '/', true);
    if (parts.size() > 16 || std::ranges::any_of(parts, [](std::string_view part) {
            return part.empty() || part == "." || part == "..";
        })) {
        error = "invalid_resource_path";
        return {};
    }
    const auto size = muzaiten::native::getInt64(value, "size", -1);
    if (size > static_cast<std::int64_t>(maxEncoded)) { error = "encoded_limit"; return {}; }
    if (size <= 0) return {};
    const auto digest = muzaiten::native::getString(value, "sha256");
    if (digest.size() != 64 || std::ranges::any_of(digest, [](char c) {
            return !(c >= '0' && c <= '9') && !(c >= 'a' && c <= 'f');
        })) return {};
    auto mime = muzaiten::native::getString(value, "mime");
    if (mime != "image/png" && mime != "image/jpeg") {
        error = "unsupported_image";
        return {};
    }
    auto shaBytes = muzaiten::native::fromHex(digest);
    if (!shaBytes) return {};
    return StagedFile{std::move(path), std::move(mime), std::move(*shaBytes), static_cast<std::size_t>(size)};
}

CheckedImage verify(const Root &root, const StagedFile &file, const ExtensionCatalogue::Artwork &descriptor,
                    const Permit &permit, std::optional<Size> rendition)
{
    Image image;
    {
        if (!permit.active()) return {{}, "canceled"};
        const auto fd = openBeneath(root.fd.get(), file.path, O_RDONLY | O_NONBLOCK | O_NOCTTY, true);
        struct stat before{}, after{}, named{}, pinned{}, current{};
        if (::fstat(fd.get(), &before) != 0 || !S_ISREG(before.st_mode) || before.st_nlink != 1)
            return {{}, "invalid_resource_source"};
        if (before.st_size > static_cast<off_t>(maxEncoded)) return {{}, "encoded_limit"};
        if (static_cast<std::size_t>(before.st_size) != file.size) return {{}, "resource_size_mismatch"};
        image.encoded.resize(file.size);
        for (std::size_t offset = 0; offset < file.size;) {
            if (!permit.active()) return {{}, "canceled"};
            const auto count = ::read(fd.get(), image.encoded.data() + offset,
                std::min<std::size_t>(file.size - offset, 64 * 1024));
            if (count < 0 && errno == EINTR) continue;
            if (count <= 0) return {{}, "resource_size_mismatch"};
            offset += static_cast<std::size_t>(count);
        }
        char extra;
        const auto slash = file.path.rfind('/');
        const std::string parentPath = slash == std::string::npos ? std::string(".") : file.path.substr(0, slash);
        const char *leafName = slash == std::string::npos ? file.path.c_str() : (file.path.c_str() + slash + 1);
        const auto parent = openBeneath(root.fd.get(), parentPath, O_PATH | O_DIRECTORY, true);
        const auto rootNow = openRoot(root.path);
        if (::read(fd.get(), &extra, 1) != 0 || ::fstat(fd.get(), &after) != 0
            || ::fstatat(parent.get(), leafName, &named, AT_SYMLINK_NOFOLLOW) != 0
            || ::fstat(root.fd.get(), &pinned) != 0 || ::fstat(rootNow.get(), &current) != 0
            || !sameInode(pinned, current) || !sameSource(before, after) || !sameSource(after, named))
            return {{}, "invalid_resource_source"};
    }
    const auto sha = muzaiten::native::sha256Bytes(image.encoded);
    image.sha256.assign(sha.begin(), sha.end());
    if (image.sha256 != file.sha256) return {{}, "resource_digest_mismatch"};
    if (descriptor.sha256 && image.sha256 != *descriptor.sha256) return {{}, "descriptor_mismatch"};
    image.mime = file.mime;
    const bool png = file.mime == "image/png";
    if ((png && startsWithBytes(image.encoded, std::string_view("\xff\xd8", 2)))
        || (!png && startsWithBytes(image.encoded, std::string_view("\x89PNG\r\n\x1a\n", 8))))
        return {{}, "resource_mime_mismatch"};
    std::string error = "invalid_image";
    const bool decoded = png ? decodePng(image, descriptor, permit, error)
                             : decodeJpeg(image, descriptor, permit, error, rendition);
    if (!decoded) return {{}, std::move(error)};
    if (rendition) {
        if (!permit.active()) return {{}, "canceled"};
        auto scaled = squareRendition(image, *rendition, permit);
        if (scaled.empty()) return {{}, "canceled"};
        std::vector<std::uint8_t> verifiedSha = std::move(image.sha256);
        image = {};
        image.sha256 = std::move(verifiedSha);
        image.rendition = std::move(scaled);
    }
    return {std::move(image), {}};
}

DecodeHook setDecodeHookForTesting(DecodeHook hook)
{
    std::scoped_lock lock(g_decodeHookMutex);
    auto previous = std::exchange(g_decodeHook, std::move(hook));
    g_hasDecodeHook.store(static_cast<bool>(g_decodeHook), std::memory_order_release);
    return previous;
}
} // namespace ExtensionArtwork

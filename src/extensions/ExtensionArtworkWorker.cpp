#include "extensions/ExtensionArtworkWorker.h"
#include "runtime/JsonQt.h"
#include "native/BinaryStream.h"
#include "native/Crypto.h"
#include "native/ScopeGuard.h"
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
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <utility>
#include <zlib.h>

using namespace Qt::StringLiterals;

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
    writeField(session.extension.toStdString());
    writeField(std::string_view(session.fingerprint.constData(), static_cast<size_t>(session.fingerprint.size())));
    writeField(session.connection.id.toStdString());
    writeField(descriptor.ref.toStdString());
    writeField(std::string_view(descriptor.sha256->constData(), static_cast<size_t>(descriptor.sha256->size())));
    fields.writeBe32(static_cast<uint32_t>(descriptor.width.value_or(0)));
    fields.writeBe32(static_cast<uint32_t>(descriptor.height.value_or(0)));
    fields.writeBe32(static_cast<uint32_t>(static_cast<int>(size)));
    const std::string hex = muzaiten::native::sha256Hex(fields.bytes());
    return CacheKey{QString::fromLatin1(hex.data(), static_cast<qsizetype>(hex.size())), size};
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

QByteArray squareRendition(const Image &image, Size size, const Permit &permit)
{
    const int side = static_cast<int>(size);
    const auto fit = ArtworkSize{image.width, image.height}.scaledKeepingAspect(side, side);
    // A very thin source still occupies one pixel on its short axis.
    const int width = std::max(1, fit.width), height = std::max(1, fit.height);
    const int left = (side - width) / 2, top = (side - height) / 2;
    QByteArray square(qsizetype(side) * side * 4, '\0');
    auto *output = reinterpret_cast<uchar *>(square.data());
    const auto *source = reinterpret_cast<const uchar *>(image.rgba.constData());
    for (int y = 0; y < height; ++y) {
        if (!permit.active()) return {};
        const int firstY = y * image.height / height;
        const int endY = std::max(firstY + 1, (y + 1) * image.height / height);
        for (int x = 0; x < width; ++x) {
            const int firstX = x * image.width / width;
            const int endX = std::max(firstX + 1, (x + 1) * image.width / width);
            const int samples = (endX - firstX) * (endY - firstY);
            quint64 red = 0, green = 0, blue = 0, alpha = 0;
            for (int sy = firstY; sy < endY; ++sy) {
                const auto *pixel = source + (qsizetype(sy) * image.width + firstX) * 4;
                for (int sx = firstX; sx < endX; ++sx, pixel += 4) {
                    const quint64 opacity = pixel[3];
                    red += pixel[0] * opacity;
                    green += pixel[1] * opacity;
                    blue += pixel[2] * opacity;
                    alpha += opacity;
                }
            }
            if (!alpha) continue;
            // Average premultiplied samples, then write straight RGBA8.
            auto *pixel = output + ((y + top) * side + x + left) * 4;
            pixel[0] = uchar((red + alpha / 2) / alpha);
            pixel[1] = uchar((green + alpha / 2) / alpha);
            pixel[2] = uchar((blue + alpha / 2) / alpha);
            pixel[3] = uchar((alpha + quint64(samples / 2)) / quint64(samples));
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

Fd openBeneath(int dir, const QByteArray &path, quint64 flags, bool confined)
{
    const open_how how{flags | O_CLOEXEC, 0,
        RESOLVE_BENEATH | RESOLVE_NO_SYMLINKS | (confined ? RESOLVE_NO_XDEV : 0ULL)};
    return Fd(static_cast<int>(::syscall(SYS_openat2, dir, path.constData(), &how, sizeof how)));
}

Fd openRoot(const QByteArray &path)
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

bool validateDimensions(const ExtensionCatalogue::Artwork &descriptor, quint32 w, quint32 h, QString &error)
{
    if (w == 0 || h == 0) return false;
    if (w > maxDimension || h > maxDimension || quint64(w) * h * 4 > maxPixelsBytes) {
        error = u"image_limit"_s;
        return false;
    }
    if ((descriptor.width && *descriptor.width != static_cast<int>(w))
        || (descriptor.height && *descriptor.height != static_cast<int>(h))) {
        error = u"descriptor_mismatch"_s;
        return false;
    }
    return true;
}

bool allocate(Image &image, const ExtensionCatalogue::Artwork &descriptor, quint32 w, quint32 h, QString &error)
{
    if (!validateDimensions(descriptor, w, h, error)) return false;
    image.width = static_cast<int>(w);
    image.height = static_cast<int>(h);
    image.rgba.resize(qsizetype(w) * h * 4);
    return true;
}

struct PngInput {
    QByteArrayView bytes;
    qsizetype offset = 0;
};

void pngRead(png_structp png, png_bytep out, png_size_t size)
{
    auto &input = *static_cast<PngInput *>(png_get_io_ptr(png));
    if (size > static_cast<size_t>(input.bytes.size() - input.offset)) png_error(png, "Incomplete PNG");
    std::memcpy(out, input.bytes.data() + input.offset, size);
    input.offset += static_cast<qsizetype>(size);
}

void pngFailure(png_structp png, png_const_charp) { png_longjmp(png, 1); }

bool pngRows(png_structp png, png_infop info, Image &image, const ExtensionCatalogue::Artwork &descriptor,
             const Permit &permit, QString &error)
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
    const auto stride = image.width * 4;
    if (png_get_rowbytes(png, info) != static_cast<size_t>(stride) || png_get_bit_depth(png, info) != 8)
        return false;
    auto *pixels = reinterpret_cast<png_bytep>(image.rgba.data());
    if (passes > 1) std::memset(pixels, 0, static_cast<size_t>(image.rgba.size()));
    if (const auto hook = currentDecodeHook()) hook(permit);
    for (int pass = 0; pass < passes; ++pass) {
        for (int row = 0; row < image.height; ++row) {
            if (!permit.active()) return false;
            png_read_row(png, pixels + qsizetype(row) * stride, nullptr);
        }
    }
    png_read_end(png, nullptr);
    return true;
}

bool decodePng(Image &image, const ExtensionCatalogue::Artwork &descriptor, const Permit &permit, QString &error)
{
    if (!image.encoded.startsWith("\x89PNG\r\n\x1a\n")) return false;
    QByteArrayView bytes(image.encoded);
    // Filter metadata before libpng can allocate or inflate it. Retain tRNS for indexed/translucent covers.
    QByteArray raster(bytes.first(8).toByteArray());
    raster.reserve(bytes.size());
    bool ended = false;
    bool seenData = false, dataEnded = false;
    for (qsizetype offset = 8; offset + 12 <= bytes.size() && permit.active();) {
        const qsizetype length = muzaiten::native::readBe32(bytes.data() + offset);
        if (length > bytes.size() - offset - 12) return false;
        const auto type = bytes.sliced(offset + 4, 4);
        if (offset == 8 && (type != QByteArrayView("IHDR") || length != 13)) return false;
        if (type == QByteArrayView("IDAT")) {
            if (dataEnded) return false;
            seenData = true;
        } else if (seenData) {
            dataEnded = true;
        }
        const auto letter = [](char c) { return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z'); };
        if (!std::ranges::all_of(type, letter) || (type[2] & 0x20)) return false;
        if (type == QByteArrayView("acTL") || type == QByteArrayView("fcTL") || type == QByteArrayView("fdAT")) {
            error = u"unsupported_image"_s;
            return false;
        }
        const bool critical = (type[0] & 0x20) == 0;
        if (critical && type != QByteArrayView("IHDR") && type != QByteArrayView("PLTE")
            && type != QByteArrayView("IDAT") && type != QByteArrayView("IEND")) return false;
        if (critical || type == QByteArrayView("tRNS")) {
            raster.append(bytes.sliced(offset, length + 12));
        } else {
            // These chunks are absent from the decoder's input, so check their CRC here.
            const auto crc = crc32(0, reinterpret_cast<const Bytef *>(type.data()), static_cast<uInt>(length + 4));
            if (crc != muzaiten::native::readBe32(type.data() + length + 4)) return false;
        }
        offset += length + 12;
        if (type == QByteArrayView("IEND")) {
            ended = length == 0 && offset == bytes.size();
            break;
        }
    }
    if (!ended || !seenData || raster.size() < 33) return false;
    const auto w = muzaiten::native::readBe32(raster.constData() + 16);
    const auto h = muzaiten::native::readBe32(raster.constData() + 20);
    if (w > maxDimension || h > maxDimension || quint64(w) * h * 4 > maxPixelsBytes) {
        error = u"image_limit"_s;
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
              const ExtensionCatalogue::Artwork &descriptor, const Permit &permit, QString &error,
              std::optional<Size> rendition)
{
    if (setjmp(handler.jump)) return false;
    jpeg_create_decompress(&jpeg);
    jpeg_mem_src(&jpeg, reinterpret_cast<const unsigned char *>(image.encoded.constData()),
                 static_cast<unsigned long>(image.encoded.size()));
    if (jpeg_read_header(&jpeg, TRUE) != JPEG_HEADER_OK) return false;
    if (jpeg.progressive_mode || jpeg_has_multiple_scans(&jpeg) || jpeg.arith_code
        || (jpeg.num_components != 1 && jpeg.num_components != 3) || jpeg.data_precision != 8) {
        error = u"unsupported_image"_s;
        return false;
    }
    if (!permit.active() || !validateDimensions(descriptor, jpeg.image_width, jpeg.image_height, error)) return false;
    jpeg.scale_num = 1;
    jpeg.scale_denom = 1;
    if (rendition) {
        const quint64 targetSide = static_cast<quint64>(*rendition);
        const quint64 longest = std::max(jpeg.image_width, jpeg.image_height);
        const quint64 shortest = std::min(jpeg.image_width, jpeg.image_height);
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
    image.rgba.resize(qsizetype(image.width) * image.height * 4);
    auto *pixels = reinterpret_cast<JSAMPLE *>(image.rgba.data());
    if (const auto hook = currentDecodeHook()) hook(permit);
    while (jpeg.output_scanline < jpeg.output_height) {
        if (!permit.active()) return false;
        auto *row = pixels + qsizetype(jpeg.output_scanline) * image.width * 4;
        if (jpeg_read_scanlines(&jpeg, &row, 1) != 1) return false;
    }
    return jpeg_finish_decompress(&jpeg) && jpeg.src->bytes_in_buffer == 0;
}

bool decodeJpeg(Image &image, const ExtensionCatalogue::Artwork &descriptor, const Permit &permit, QString &error,
                std::optional<Size> rendition)
{
    if (!image.encoded.startsWith("\xff\xd8") || !image.encoded.endsWith("\xff\xd9")) return false;
    jpeg_decompress_struct jpeg{};
    JpegError handler;
    jpeg.err = jpeg_std_error(&handler.manager);
    handler.manager.error_exit = jpegFailure;
    handler.manager.emit_message = jpegMessage;
    const auto cleanup = muzaiten::native::makeScopeGuard([&] { jpeg_destroy_decompress(&jpeg); });
    return jpegRows(jpeg, handler, image, descriptor, permit, error, rendition);
}
}

struct Root {
    explicit Root(QByteArray name) : path(std::move(name)), fd(openRoot(path))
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
    QByteArray path;
    Fd fd;
    dev_t dev = 0;
    ino_t ino = 0;
    bool valid = false;
};

QByteArray canonicalRootRelative(const QString &path)
{
    std::error_code absEc;
    const auto absPath = std::filesystem::absolute(std::filesystem::path(path.toStdString()), absEc);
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
    const auto native = QByteArray(canonical.c_str());
    if (native.size() < 2 || !native.startsWith('/')) return {};
    return native.sliced(1);
}

std::shared_ptr<const Root> pinRoot(const QString &path, const Permit &permit)
{
    if (!permit.active()) return {};
    const auto rel = canonicalRootRelative(path);
    if (rel.isEmpty()) return {};
    auto root = std::make_shared<Root>(rel);
    return root->valid ? root : nullptr;
}

bool rootMatchesPath(const Root &root, const QString &path)
{
    if (!root.valid) return false;
    const auto rel = canonicalRootRelative(path);
    if (rel.isEmpty() || rel != root.path) return false;
    const auto fd = openRoot(rel);
    if (fd.get() < 0) return false;
    struct stat st{};
    return ::fstat(fd.get(), &st) == 0 && S_ISDIR(st.st_mode)
        && st.st_dev == root.dev && st.st_ino == root.ino;
}

std::optional<StagedFile> stagedFile(const muzaiten::native::Json &value, QStringView ticket, QString &error)
{
    namespace jsonqt = muzaiten::jsonqt;
    error = u"invalid_resource_reply"_s;
    if (jsonqt::qstr(value, "ticket") != ticket) return {};
    auto path = jsonqt::qstr(value, "path");
    if (path.isEmpty() || path.size() > 512 || path.toUtf8().size() > 512
        || path.contains(u'\\') || std::ranges::any_of(path, [](QChar c) { return c.unicode() < 32 || c == u'\x7f'; })) {
        error = u"invalid_resource_path"_s;
        return {};
    }
    const auto parts = path.split(u'/');
    if (parts.size() > 16 || std::ranges::any_of(parts, [](const auto &part) {
            return part.isEmpty() || part == "."_L1 || part == ".."_L1;
        })) {
        error = u"invalid_resource_path"_s;
        return {};
    }
    const auto size = jsonqt::int64Field(value, "size", -1);
    if (size > maxEncoded) { error = u"encoded_limit"_s; return {}; }
    if (size <= 0) return {};
    const auto digest = jsonqt::qstr(value, "sha256");
    if (digest.size() != 64 || std::ranges::any_of(digest, [](QChar c) {
            return !(c >= u'0' && c <= u'9') && !(c >= u'a' && c <= u'f');
        })) return {};
    auto mime = jsonqt::qstr(value, "mime");
    if (mime != "image/png"_L1 && mime != "image/jpeg"_L1) {
        error = u"unsupported_image"_s;
        return {};
    }
    return StagedFile{std::move(path), std::move(mime), QByteArray::fromHex(digest.toLatin1()), size};
}

CheckedImage verify(const Root &root, const StagedFile &file, const ExtensionCatalogue::Artwork &descriptor,
                    const Permit &permit, std::optional<Size> rendition)
{
    Image image;
    {
        if (!permit.active()) return {{}, u"canceled"_s};
        const QByteArray path = file.path.toUtf8();
        const auto fd = openBeneath(root.fd.get(), path, O_RDONLY | O_NONBLOCK | O_NOCTTY, true);
        struct stat before{}, after{}, named{}, pinned{}, current{};
        if (::fstat(fd.get(), &before) != 0 || !S_ISREG(before.st_mode) || before.st_nlink != 1)
            return {{}, u"invalid_resource_source"_s};
        if (before.st_size > maxEncoded) return {{}, u"encoded_limit"_s};
        if (before.st_size != file.size) return {{}, u"resource_size_mismatch"_s};
        image.encoded.resize(file.size);
        for (qsizetype offset = 0; offset < file.size;) {
            if (!permit.active()) return {{}, u"canceled"_s};
            const auto count = ::read(fd.get(), image.encoded.data() + offset,
                static_cast<size_t>(std::min<qsizetype>(file.size - offset, 64 * 1024)));
            if (count < 0 && errno == EINTR) continue;
            if (count <= 0) return {{}, u"resource_size_mismatch"_s};
            offset += count;
        }
        char extra;
        const auto slash = path.lastIndexOf('/');
        const auto parent = openBeneath(root.fd.get(), slash < 0 ? QByteArray(".") : path.first(slash),
                                        O_PATH | O_DIRECTORY, true);
        const auto rootNow = openRoot(root.path);
        if (::read(fd.get(), &extra, 1) != 0 || ::fstat(fd.get(), &after) != 0
            || ::fstatat(parent.get(), path.constData() + (slash + 1), &named, AT_SYMLINK_NOFOLLOW) != 0
            || ::fstat(root.fd.get(), &pinned) != 0 || ::fstat(rootNow.get(), &current) != 0
            || !sameInode(pinned, current) || !sameSource(before, after) || !sameSource(after, named))
            return {{}, u"invalid_resource_source"_s};
    }
    const auto sha = muzaiten::native::sha256Bytes(
        std::string_view(image.encoded.constData(), static_cast<size_t>(image.encoded.size())));
    image.sha256 = QByteArray(reinterpret_cast<const char *>(sha.data()), static_cast<qsizetype>(sha.size()));
    if (image.sha256 != file.sha256) return {{}, u"resource_digest_mismatch"_s};
    if (descriptor.sha256 && image.sha256 != *descriptor.sha256) return {{}, u"descriptor_mismatch"_s};
    image.mime = file.mime;
    const bool png = file.mime == "image/png"_L1;
    if ((png && image.encoded.startsWith("\xff\xd8"))
        || (!png && image.encoded.startsWith("\x89PNG\r\n\x1a\n"))) return {{}, u"resource_mime_mismatch"_s};
    QString error = u"invalid_image"_s;
    const bool decoded = png ? decodePng(image, descriptor, permit, error)
                             : decodeJpeg(image, descriptor, permit, error, rendition);
    if (!decoded) return {{}, std::move(error)};
    if (rendition) {
        if (!permit.active()) return {{}, u"canceled"_s};
        auto scaled = squareRendition(image, *rendition, permit);
        if (scaled.isEmpty()) return {{}, u"canceled"_s};
        QByteArray verifiedSha = std::move(image.sha256);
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
}

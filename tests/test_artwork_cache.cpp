#include "NativeTest.h"
#include "NativeTestSupport.h"
#include "extensions/ExtensionArtwork.h"
#include "native/BinaryStream.h"
#include "native/SqliteDb.h"
#include "scanner/ArtworkCache.h"
#include "scanner/ArtworkCodec.h"
#include "scanner/ArtworkSizing.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <system_error>
#include <unistd.h>
#include <vector>

#include <jpeglib.h>
#include <png.h>

#ifdef MUZAITEN_HAVE_WEBP
#include <webp/encode.h>
#endif

#ifdef MUZAITEN_HAVE_JXL
#include <jxl/encode.h>
#endif

#ifdef MUZAITEN_HAVE_TIFF
#include <tiffio.h>
#endif

#ifdef MUZAITEN_HAVE_GIF
#include <gif_lib.h>
#endif

namespace {

bool mkpath(const std::filesystem::path &path)
{
    std::error_code ec;
    std::filesystem::create_directories(path, ec);
    return !ec;
}

void removeFileIfExists(const std::filesystem::path &path)
{
    std::error_code ec;
    std::filesystem::remove(path, ec);
}

std::int64_t fileSizeOrZero(const std::filesystem::path &path)
{
    return static_cast<std::int64_t>(nt::fileSize(path).value_or(0));
}

bool setFileMtime(const std::filesystem::path &path, const struct timespec &mtime)
{
    struct timespec times[2];
    times[0].tv_sec = 0;
    times[0].tv_nsec = UTIME_OMIT;
    times[1] = mtime;
    return ::utimensat(AT_FDCWD, path.c_str(), times, 0) == 0;
}

bool setFileMtimeSecs(const std::filesystem::path &path, std::time_t secs)
{
    struct timespec ts{};
    ts.tv_sec = secs;
    ts.tv_nsec = 0;
    return setFileMtime(path, ts);
}

std::optional<struct timespec> getFileMtime(const std::filesystem::path &path)
{
    struct stat st{};
    if (::stat(path.c_str(), &st) != 0) return std::nullopt;
    return st.st_mtim;
}

bool corruptHeadPreservingMtime(const std::filesystem::path &path)
{
    const auto mtime = getFileMtime(path);
    if (!mtime.has_value()) return false;
    {
        std::fstream f(path, std::ios::in | std::ios::out | std::ios::binary);
        if (!f.is_open()) return false;
        const char zeros[8]{};
        f.write(zeros, 8);
        f.flush();
        if (!f) return false;
    }
    return setFileMtime(path, *mtime);
}

class Connection {
public:
    explicit Connection(const std::filesystem::path &path)
    {
        if (auto opened = muzaiten::native::SqliteDb::open(path)) {
            db = std::move(*opened);
        }
    }
    std::int64_t scalar(std::string_view sql)
    {
        auto q = db.prepare(sql);
        if (!q) return -1;
        auto row = q->step();
        if (!row || !*row) return -1;
        return q->columnInt64(0);
    }
    bool exec(std::string_view sql) { return db.exec(sql).has_value(); }
    bool transaction() { return db.exec("BEGIN").has_value(); }
    bool commit() { return db.exec("COMMIT").has_value(); }
    muzaiten::native::SqliteDb db;
};

using Rgb32 = std::uint32_t;
constexpr Rgb32 makeRgba(int r, int g, int b, int a) noexcept
{
    return (static_cast<Rgb32>(a & 0xff) << 24) | (static_cast<Rgb32>(r & 0xff) << 16)
        | (static_cast<Rgb32>(g & 0xff) << 8) | static_cast<Rgb32>(b & 0xff);
}
constexpr Rgb32 makeRgb(int r, int g, int b) noexcept { return makeRgba(r, g, b, 255); }
constexpr int chanRed(Rgb32 rgb) noexcept { return static_cast<int>((rgb >> 16) & 0xff); }
constexpr int chanGreen(Rgb32 rgb) noexcept { return static_cast<int>((rgb >> 8) & 0xff); }
constexpr int chanBlue(Rgb32 rgb) noexcept { return static_cast<int>(rgb & 0xff); }
constexpr int chanAlpha(Rgb32 rgb) noexcept { return static_cast<int>((rgb >> 24) & 0xff); }

struct TestColor {
    int r = 0, g = 0, b = 0, a = 255;
    constexpr TestColor(int red, int green, int blue, int alpha = 255) noexcept
        : r(red), g(green), b(blue), a(alpha) {}
    constexpr int red() const noexcept { return r; }
    constexpr int green() const noexcept { return g; }
    constexpr int blue() const noexcept { return b; }
    constexpr int alpha() const noexcept { return a; }
};

struct TestImage {
    ArtworkImage img;

    TestImage() = default;
    explicit TestImage(ArtworkImage value) : img(std::move(value)) {}
    TestImage(int w, int h, bool alpha = false)
    {
        img.width = w;
        img.height = h;
        img.format = alpha ? ArtworkImage::Format::Rgba8888 : ArtworkImage::Format::Rgb888;
        img.pixels.resize(static_cast<std::size_t>(w) * static_cast<std::size_t>(h) * static_cast<std::size_t>(img.bytesPerPixel()));
    }

    bool isNull() const { return img.isNull(); }
    ArtworkSize size() const { return img.size(); }
    bool hasAlphaChannel() const { return img.format == ArtworkImage::Format::Rgba8888; }

    void fill(Rgb32 color)
    {
        const int bpp = img.bytesPerPixel();
        auto *dst = img.pixels.data();
        for (int i = 0; i < img.width * img.height; ++i) {
            const std::size_t base = static_cast<std::size_t>(i) * static_cast<std::size_t>(bpp);
            dst[base + 0] = static_cast<std::uint8_t>(chanRed(color));
            dst[base + 1] = static_cast<std::uint8_t>(chanGreen(color));
            dst[base + 2] = static_cast<std::uint8_t>(chanBlue(color));
            if (bpp == 4) dst[base + 3] = static_cast<std::uint8_t>(chanAlpha(color));
        }
    }

    Rgb32 pixel(int x, int y) const
    {
        if (img.isNull() || x < 0 || y < 0 || x >= img.width || y >= img.height) return 0;
        const int bpp = img.bytesPerPixel();
        const auto *src = img.pixels.data()
            + static_cast<std::size_t>(y) * static_cast<std::size_t>(img.stride())
            + static_cast<std::size_t>(x) * static_cast<std::size_t>(bpp);
        return bpp == 4 ? makeRgba(src[0], src[1], src[2], src[3]) : makeRgb(src[0], src[1], src[2]);
    }

    bool save(const std::filesystem::path &path) const
    {
        const std::vector<std::uint8_t> bytes = ArtworkCodec::encodePng(img);
        if (bytes.empty()) return false;
        return nt::writeFile(path, bytes);
    }
};

std::string source(const nt::TempDir &root, const std::string &name, Rgb32 color, bool noise = false)
{
    const std::filesystem::path directory = root.filePath(name);
    mkpath(directory);
    TestImage image(128, 128, /*alpha=*/false);
    image.fill(color);
    if (noise) {
        std::uint32_t value = color;
        auto *dst = image.img.pixels.data();
        for (int y = 0; y < image.img.height; ++y) {
            for (int x = 0; x < image.img.width; ++x) {
                value = value * 1664525U + 1013904223U;
                const std::size_t off = (static_cast<std::size_t>(y) * static_cast<std::size_t>(image.img.width)
                    + static_cast<std::size_t>(x)) * 3U;
                dst[off + 0] = static_cast<std::uint8_t>((value >> 16) & 0xff);
                dst[off + 1] = static_cast<std::uint8_t>((value >> 8) & 0xff);
                dst[off + 2] = static_cast<std::uint8_t>(value & 0xff);
            }
        }
    }
    if (!image.save(directory / "cover.png")) return {};
    return directory.string();
}

struct CacheDeleter {
    void operator()(ArtworkCache *value) const
    {
        if (!value) return;
        bool stopped = false;
        auto conn = value->stopped.connectScoped([&] { stopped = true; });
        value->beginShutdown();
        if (!nt::waitFor([&] { return stopped; }, 5000)) {
            NT_RECORD_FAILURE("The artwork worker did not stop");
        }
        delete value;
    }
};
using CachePtr = std::unique_ptr<ArtworkCache, CacheDeleter>;

void waitInitialized(ArtworkCache &value)
{
    bool gotUsage = false;
    auto conn = value.usageChanged.connectScoped([&](ArtworkCacheUsage) { gotUsage = true; });
    value.requestUsage();
    if (!nt::waitFor([&] { return gotUsage; }, 5000)) {
        NT_FAIL("The artwork worker did not initialize");
    }
}

CachePtr cache(const std::string &path, ArtworkRetentionLimits limits)
{
    CachePtr result(new ArtworkCache(path, limits));
    waitInitialized(*result);
    return result;
}

CachePtr cache(const std::string &path, std::int64_t bytes = 4 * 1024 * 1024, std::int64_t rows = 2)
{
    return cache(path, {.payloadBytes = bytes, .rows = rows, .fileBytes = 8 * 1024 * 1024});
}

TestImage request(ArtworkCache &c, const std::string &directory, std::uint64_t generation = 1, int size = 128)
{
    bool got = false;
    std::uint64_t gotGen = 0;
    ArtworkImage gotImage;
    auto conn = c.artworkReady.connectScoped([&](std::string, ArtworkImage img, std::uint64_t gen) {
        if (!got) {
            got = true;
            gotGen = gen;
            gotImage = std::move(img);
        }
    });
    c.requestArtwork("cover", directory, {}, size, generation);
    if (!nt::waitFor([&] { return got; }, 5000)) return {};
    if (gotGen != generation) return {};
    return TestImage(gotImage);
}

std::vector<std::uint8_t> encodeTestPng(int width, int height, int bitDepth, int colorType, int interlace,
    const std::vector<std::uint8_t> &rawRows, const std::vector<png_color> &palette = {},
    const std::vector<std::uint8_t> &trns = {})
{
    std::vector<std::uint8_t> out;
    png_structp png = png_create_write_struct(PNG_LIBPNG_VER_STRING, nullptr, nullptr, nullptr);
    png_infop info = png ? png_create_info_struct(png) : nullptr;
    const auto cleanup = nt::makeScopeGuard([&] {
        if (png) png_destroy_write_struct(&png, &info);
    });
    if (!png || !info) return {};
    if (setjmp(png_jmpbuf(png))) return {};
    png_set_write_fn(
        png, &out,
        [](png_structp p, png_bytep data, png_size_t len) {
            auto *vec = static_cast<std::vector<std::uint8_t> *>(png_get_io_ptr(p));
            vec->insert(vec->end(), data, data + len);
        },
        [](png_structp) {});
    png_set_IHDR(png, info, static_cast<png_uint_32>(width), static_cast<png_uint_32>(height),
        bitDepth, colorType, interlace, PNG_COMPRESSION_TYPE_DEFAULT, PNG_FILTER_TYPE_DEFAULT);
    if (!palette.empty()) {
        png_set_PLTE(png, info, palette.data(), static_cast<int>(palette.size()));
    }
    if (!trns.empty()) {
        png_set_tRNS(png, info, trns.data(), static_cast<int>(trns.size()), nullptr);
    }
    png_write_info(png, info);
    const std::size_t rowBytes = rawRows.size() / static_cast<std::size_t>(height);
    std::vector<png_bytep> rows(static_cast<std::size_t>(height));
    for (int y = 0; y < height; ++y) {
        rows[static_cast<std::size_t>(y)] = const_cast<png_bytep>(
            rawRows.data() + static_cast<std::size_t>(y) * rowBytes);
    }
    png_write_image(png, rows.data());
    png_write_end(png, nullptr);
    return out;
}

std::vector<std::uint8_t> encodeTestJpeg(int width, int height, J_COLOR_SPACE colorSpace, int components,
    const std::vector<std::uint8_t> &rawPixels)
{
    jpeg_compress_struct cinfo{};
    jpeg_error_mgr jerr{};
    cinfo.err = jpeg_std_error(&jerr);
    jpeg_create_compress(&cinfo);
    unsigned char *memBuf = nullptr;
    unsigned long memSize = 0;
    const auto cleanup = nt::makeScopeGuard([&] {
        jpeg_destroy_compress(&cinfo);
        if (memBuf) std::free(memBuf);
    });
    jpeg_mem_dest(&cinfo, &memBuf, &memSize);
    cinfo.image_width = static_cast<JDIMENSION>(width);
    cinfo.image_height = static_cast<JDIMENSION>(height);
    cinfo.input_components = components;
    cinfo.in_color_space = colorSpace;
    jpeg_set_defaults(&cinfo);
    jpeg_set_quality(&cinfo, 98, TRUE);
    jpeg_start_compress(&cinfo, TRUE);
    const std::size_t stride = static_cast<std::size_t>(width) * static_cast<std::size_t>(components);
    while (cinfo.next_scanline < cinfo.image_height) {
        JSAMPROW row = const_cast<JSAMPROW>(
            reinterpret_cast<const JSAMPLE *>(rawPixels.data()
                + static_cast<std::size_t>(cinfo.next_scanline) * stride));
        jpeg_write_scanlines(&cinfo, &row, 1);
    }
    jpeg_finish_compress(&cinfo);
    return std::vector<std::uint8_t>(memBuf, memBuf + memSize);
}

std::vector<std::uint8_t> makeTestBmp(int width, int height, int bitCount, bool topDown,
    const std::vector<TestColor> &rowColors)
{
    const int bpp = bitCount / 8;
    const std::uint32_t srcStride = static_cast<std::uint32_t>((width * bpp + 3) & ~3);
    const std::uint32_t imageBytes = srcStride * static_cast<std::uint32_t>(height);
    const std::uint32_t fileSize = 54U + imageBytes;
    std::vector<std::uint8_t> bmp(fileSize, 0);
    auto *p = bmp.data();
    p[0] = 'B';
    p[1] = 'M';
    muzaiten::native::writeLe32(p + 2, fileSize);
    muzaiten::native::writeLe32(p + 10, 54U);
    muzaiten::native::writeLe32(p + 14, 40U);
    muzaiten::native::writeLe32(p + 18, static_cast<std::uint32_t>(width));
    muzaiten::native::writeLe32(p + 22, static_cast<std::uint32_t>(topDown ? -height : height));
    muzaiten::native::writeLe16(p + 26, 1U);
    muzaiten::native::writeLe16(p + 28, static_cast<std::uint16_t>(bitCount));
    muzaiten::native::writeLe32(p + 30, 0U);
    muzaiten::native::writeLe32(p + 34, imageBytes);
    for (int fileRow = 0; fileRow < height; ++fileRow) {
        const int logicalY = topDown ? fileRow : (height - 1 - fileRow);
        const TestColor c = rowColors.at(static_cast<std::size_t>(logicalY));
        auto *dst = p + 54U + static_cast<std::size_t>(fileRow) * srcStride;
        for (int x = 0; x < width; ++x) {
            dst[x * bpp + 0] = static_cast<std::uint8_t>(c.blue());
            dst[x * bpp + 1] = static_cast<std::uint8_t>(c.green());
            dst[x * bpp + 2] = static_cast<std::uint8_t>(c.red());
            if (bpp == 4) {
                dst[x * bpp + 3] = static_cast<std::uint8_t>(c.alpha());
            }
        }
    }
    return bmp;
}

#ifdef MUZAITEN_HAVE_JXL
std::vector<std::uint8_t> encodeTestJxl(int width, int height, bool hasAlpha,
    const std::vector<std::uint8_t> &pixels)
{
    JxlEncoder *enc = JxlEncoderCreate(nullptr);
    if (!enc) return {};
    const auto cleanup = nt::makeScopeGuard([&] { JxlEncoderDestroy(enc); });

    JxlBasicInfo info{};
    JxlEncoderInitBasicInfo(&info);
    info.xsize = static_cast<uint32_t>(width);
    info.ysize = static_cast<uint32_t>(height);
    info.bits_per_sample = 8;
    info.uses_original_profile = JXL_TRUE;
    if (hasAlpha) {
        info.num_extra_channels = 1;
        info.alpha_bits = 8;
    }
    if (JxlEncoderSetBasicInfo(enc, &info) != JXL_ENC_SUCCESS) return {};

    JxlEncoderFrameSettings *settings = JxlEncoderFrameSettingsCreate(enc, nullptr);
    if (!settings) return {};
    if (JxlEncoderSetFrameLossless(settings, JXL_TRUE) != JXL_ENC_SUCCESS) return {};

    JxlPixelFormat format{hasAlpha ? 4U : 3U, JXL_TYPE_UINT8, JXL_NATIVE_ENDIAN, 0};
    if (JxlEncoderAddImageFrame(settings, &format, pixels.data(), pixels.size()) != JXL_ENC_SUCCESS) {
        return {};
    }
    JxlEncoderCloseInput(enc);

    std::vector<std::uint8_t> out;
    std::vector<uint8_t> chunk(4096);
    for (;;) {
        uint8_t *nextOut = chunk.data();
        size_t availOut = chunk.size();
        const JxlEncoderStatus status = JxlEncoderProcessOutput(enc, &nextOut, &availOut);
        const size_t written = chunk.size() - availOut;
        if (written > 0) {
            out.insert(out.end(), chunk.begin(), chunk.begin() + static_cast<std::ptrdiff_t>(written));
        }
        if (status == JXL_ENC_SUCCESS) break;
        if (status != JXL_ENC_NEED_MORE_OUTPUT) return {};
    }
    return out;
}
#endif

std::string entryKey(int index)
{
    char buf[32];
    std::snprintf(buf, sizeof(buf), "!entry-%05d", index);
    return buf;
}

// Fills the store with `count` entries in insertion order, so later entries sit
// nearer the end of the file. The first `cold` entries keep the lowest
// retention priority; the rest take their index. Retention accounts for the
// size the ledger records, so `accounted` can declare payload at full scale
// while each stored blob stays `stored` bytes.
bool seed(Connection &connection, int count, int cold, int stored = 524288, std::int64_t accounted = 524288)
{
    if (!connection.transaction()) return false;
    auto blob = connection.db.prepare("INSERT INTO artwork_blobs VALUES(?, 0, 128, 128, 0, zeroblob(?), '2000-01-01')");
    auto retention = connection.db.prepare("INSERT INTO artwork_retention VALUES(?, ?, ?)");
    if (!blob || !retention) return false;
    for (int i = 0; i < count; ++i) {
        const std::string key = entryKey(i);
        blob->resetAndClear();
        blob->bind(1, std::string_view(key));
        blob->bind(2, stored);
        retention->resetAndClear();
        retention->bind(1, std::string_view(key));
        retention->bind(2, i < cold ? 0 : i);
        retention->bind(3, accounted);
        if (!blob->exec() || !retention->exec()) return false;
    }
    blob->reset();
    retention->reset();
    return connection.commit() && connection.exec("PRAGMA wal_checkpoint(TRUNCATE)");
}

// Leaves 16 MiB of free pages at the front of the file and 4 MiB of live
// entries behind them, so reclaiming the free pages relocates live ones.
bool fragment(const std::filesystem::path &path)
{
    Connection connection(path);
    return seed(connection, 40, 32)
        && connection.exec("DELETE FROM artwork_blobs WHERE cache_key IN "
                           "(SELECT cache_key FROM artwork_retention WHERE last_access = 0)")
        && connection.exec("DELETE FROM artwork_retention WHERE last_access = 0")
        && connection.exec("PRAGMA wal_checkpoint(TRUNCATE)");
}

std::vector<Rgb32> colors(Connection &connection)
{
    std::vector<Rgb32> result;
    auto query = connection.db.prepare("SELECT data FROM artwork_blobs");
    if (!query) return {};
    while (true) {
        auto row = query->step();
        if (!row || !*row) break;
        const TestImage image(ArtworkCodec::decodePng(query->columnBlobView(0)));
        if (!image.isNull()) result.push_back(image.pixel(0, 0));
    }
    return result;
}

bool containsColor(const std::vector<Rgb32> &list, Rgb32 c)
{
    return std::find(list.begin(), list.end(), c) != list.end();
}

} // namespace

class ArtworkCacheTest final {
public:
    NT_SUITE(ArtworkCacheTest)
        NT_CASE(hitsProtectRecentCoversAndEvictedCoversRegenerate)
        NT_CASE(bufferedHitsReachTheLedger)
        NT_CASE(revisionsSizesAndOversizedImagesStayBounded)
        NT_CASE(opaqueCoversAreStoredWithoutAlpha)
        NT_CASE(legacyCacheIsReplacedByAnEmptyStore)
        NT_CASE(failedAdmissionRollsBackEvictionAndReturnsSourceArt)
        NT_CASE(readerSnapshotSurvivesEvictionAndReclamationRetries)
        NT_CASE(busyWriterDelaysWritesWithoutDisablingPersistence)
        NT_CASE(newerSchemaIsBypassedWithoutChanges)
        NT_CASE(walPressurePausesAdmissionUntilReaderReleases)
        NT_CASE(evictionDoesNotRewriteEvictedPages)
        NT_CASE(reclamationFreesBatchesWhileReaderPinsWal)
        NT_CASE(reclamationPausesWhileWalIsOverBrake)
        NT_CASE(budgetDerivesFileAndRowLimits)
        NT_CASE(budgetFollowsRecommendationUnlessSet)
        NT_CASE(loweredBudgetTrimsOldestOnMaintenance)
        NT_CASE(disabledPersistenceStopsMaintenanceAndDoesNotWriteOrSpin)
        NT_CASE(twoWorkersSharingOneCacheEnforceRetentionLimit)
        NT_CASE(nativePngVariantsAndBounds)
        NT_CASE(nativeJpegDecodesRgbGrayscaleCmykAndDownscales)
        NT_CASE(nativeBmpDecodes24And32BitTopDownAndBottomUp)
        NT_CASE(nativeWebpJxlTiffGifDecodeEndToEnd)
        NT_CASE(squareArtUpscaleDownscaleAndPremultipliedAlpha)
        NT_CASE(requestArtworkPngServesMissHitMissingAndExtensionPng)
    NT_END_SUITE()

    void hitsProtectRecentCoversAndEvictedCoversRegenerate()
    {
        nt::TempDir root;
        NT_VERIFY(root.isValid());
        const std::string red = source(root, "red", makeRgb(255, 0, 0));
        const std::string green = source(root, "green", makeRgb(0, 255, 0));
        const std::string blue = source(root, "blue", makeRgb(0, 0, 255));
        const std::string path = root.filePathString("artwork.sqlite");
        auto worker = cache(path);
        Connection db(path);
        NT_COMPARE(request(*worker, red).pixel(0, 0), makeRgb(255, 0, 0));
        NT_VERIFY(!request(*worker, green).isNull());
        // Keep the cache identity while making a source decode impossible.
        NT_VERIFY(corruptHeadPreservingMtime(std::filesystem::path(red) / "cover.png"));
        NT_COMPARE(request(*worker, red, 44).pixel(0, 0), makeRgb(255, 0, 0));
        NT_VERIFY(!request(*worker, blue).isNull());
        NT_COMPARE(db.scalar("SELECT count(*) FROM artwork_blobs"), std::int64_t{2});
        const auto retained = colors(db);
        NT_VERIFY(containsColor(retained, makeRgb(255, 0, 0)));
        NT_VERIFY(containsColor(retained, makeRgb(0, 0, 255)));
        NT_VERIFY(!containsColor(retained, makeRgb(0, 255, 0)));
        NT_COMPARE(request(*worker, green).pixel(0, 0), makeRgb(0, 255, 0));
    }

    // Claim: hit recency buffered within a worker turn reaches the ledger
    // without a later admission to carry it. Rejects losing those hits, which
    // would evict a just-viewed cover after a restart.
    void bufferedHitsReachTheLedger()
    {
        nt::TempDir root;
        NT_VERIFY(root.isValid());
        const std::string red = source(root, "red", makeRgb(255, 0, 0));
        const std::string green = source(root, "green", makeRgb(0, 255, 0));
        const std::string path = root.filePathString("artwork.sqlite");
        {
            auto worker = cache(path);
            NT_VERIFY(!request(*worker, red).isNull());
            NT_VERIFY(!request(*worker, green).isNull());
            NT_VERIFY(!request(*worker, red).isNull());
        }
        auto worker = cache(path);
        NT_VERIFY(!request(*worker, source(root, "blue", makeRgb(0, 0, 255))).isNull());
        Connection db(path);
        const auto retained = colors(db);
        NT_VERIFY(containsColor(retained, makeRgb(255, 0, 0)));
        NT_VERIFY(!containsColor(retained, makeRgb(0, 255, 0)));
    }

    void revisionsSizesAndOversizedImagesStayBounded()
    {
        nt::TempDir root;
        NT_VERIFY(root.isValid());
        const std::string directory = source(root, "noise", makeRgb(4, 9, 30), true);
        const std::string path = root.filePathString("artwork.sqlite");
        auto worker = cache(path, 80 * 1024, 100);
        Connection db(path);
        for (int revision = 0; revision < 8; ++revision) {
            NT_VERIFY(!source(root, "noise", makeRgb(revision, 9, 30), true).empty());
            NT_VERIFY(setFileMtimeSecs(std::filesystem::path(directory) / "cover.png", 1700000000 + revision));
            const TestImage result = request(*worker, directory);
            NT_VERIFY(!result.isNull());
            NT_VERIFY(db.scalar("SELECT coalesce(sum(length(data)), 0) FROM artwork_blobs") <= 80 * 1024);
            NT_COMPARE(db.scalar("SELECT count(*) FROM artwork_blobs"), std::int64_t{1});
        }
        NT_COMPARE(request(*worker, directory, 1, 256).size(), (ArtworkSize{256, 256}));
        NT_VERIFY(db.scalar("SELECT coalesce(sum(length(data)), 0) FROM artwork_blobs") <= 80 * 1024);
        NT_COMPARE(request(*worker, directory, 1, 128).size(), (ArtworkSize{128, 128}));
        NT_TRY_VERIFY_WITH_TIMEOUT(fileSizeOrZero(path + "-wal") == 0, 5000);
        NT_VERIFY(fileSizeOrZero(path) < 2 * 1024 * 1024);
    }

    // Claim: an opaque square cover is stored as an RGB PNG, and a letterboxed
    // one keeps its transparent bars. Rejects storing an alpha channel for
    // every pixel of an opaque cover, about 13% of its PNG size.
    void opaqueCoversAreStoredWithoutAlpha()
    {
        nt::TempDir root;
        NT_VERIFY(root.isValid());
        const std::string path = root.filePathString("artwork.sqlite");
        auto worker = cache(path, 4 * 1024 * 1024, 10);
        const std::string square = source(root, "square", makeRgb(20, 40, 60), true);
        const std::filesystem::path wide = root.filePath("wide");
        mkpath(wide);
        TestImage banner(256, 128, false);
        banner.fill(makeRgb(90, 10, 10));
        NT_VERIFY(banner.save(wide / "cover.png"));
        NT_VERIFY(!request(*worker, square).hasAlphaChannel());
        const TestImage letterboxed = request(*worker, wide.string());
        NT_COMPARE(chanAlpha(letterboxed.pixel(0, 0)), 0);
        NT_COMPARE(chanAlpha(letterboxed.pixel(64, 64)), 255);
        Connection db(path);
        auto query = db.db.prepare("SELECT width, data FROM artwork_blobs ORDER BY rowid");
        NT_VERIFY(query.has_value());
        std::vector<int> colorTypes;
        while (true) {
            auto row = query->step();
            NT_VERIFY(row.has_value());
            if (!*row) break;
            const auto blob = query->columnBlobView(1);
            NT_VERIFY(blob.size() > 25);
            colorTypes.push_back(static_cast<int>(blob[25]));
        }
        // PNG IHDR color type: 2 is RGB, 6 is RGB with alpha.
        NT_COMPARE(colorTypes, (std::vector<int>{2, 6}));
    }

    // Claim: a store from before retention (or one whose conversion never
    // finished) is replaced by an empty store at open, without rewriting its
    // pages, and covers regenerate on request. Rejects converting it with a
    // VACUUM, which held the worker, and a quit, for seconds on large stores.
    void legacyCacheIsReplacedByAnEmptyStore()
    {
        nt::TempDir root;
        NT_VERIFY(root.isValid());
        const std::string directory = source(root, "current", makeRgb(13, 29, 47));
        const std::string path = root.filePathString("artwork.sqlite");
        for (const bool retentionLedger : {false, true}) {
            removeFileIfExists(path);
            {
                Connection db(path);
                NT_VERIFY(db.exec("PRAGMA auto_vacuum=NONE"));
                NT_VERIFY(db.exec(
                    "CREATE TABLE artwork_blobs (cache_key TEXT PRIMARY KEY, source INTEGER NOT NULL, width INTEGER, "
                    "height INTEGER, format INTEGER NOT NULL DEFAULT 0, data BLOB NOT NULL, updated_at TEXT NOT NULL)"));
                if (retentionLedger) {
                    NT_VERIFY(db.exec(
                        "CREATE TABLE artwork_retention (cache_key TEXT PRIMARY KEY, last_access INTEGER NOT NULL, "
                        "blob_bytes INTEGER NOT NULL) WITHOUT ROWID"));
                    NT_VERIFY(db.exec("PRAGMA user_version=1"));
                }
                NT_VERIFY(db.transaction());
                auto query = db.db.prepare("INSERT INTO artwork_blobs VALUES(?, 0, 1024, 1024, 0, zeroblob(524288), '2000-01-01')");
                NT_VERIFY(query.has_value());
                for (int i = 0; i < 64; ++i) {
                    query->resetAndClear();
                    const std::string key = "!obsolete-" + std::to_string(i);
                    query->bind(1, std::string_view(key));
                    NT_VERIFY(query->exec().has_value());
                }
                query->reset();
                NT_VERIFY(db.commit());
            }
            NT_VERIFY(fileSizeOrZero(path) > 32 * 1024 * 1024);
            // A budget that holds every legacy cover, so nothing is pruned.
            auto worker = cache(path, {.payloadBytes = 64 * 1024 * 1024, .rows = 100, .fileBytes = 96 * 1024 * 1024});
            NT_VERIFY(fileSizeOrZero(path) < 1024 * 1024);
            Connection db(path);
            NT_COMPARE(db.scalar("PRAGMA user_version"), std::int64_t{1});
            NT_COMPARE(db.scalar("PRAGMA auto_vacuum"), std::int64_t{2});
            NT_COMPARE(db.scalar("SELECT count(*) FROM artwork_blobs"), std::int64_t{0});
            NT_COMPARE(request(*worker, directory).pixel(0, 0), makeRgb(13, 29, 47));
            NT_COMPARE(db.scalar("SELECT count(*) FROM artwork_blobs"), std::int64_t{1});
        }
    }

    void failedAdmissionRollsBackEvictionAndReturnsSourceArt()
    {
        nt::TempDir root;
        NT_VERIFY(root.isValid());
        const std::string path = root.filePathString("artwork.sqlite");
        auto worker = cache(path);
        Connection db(path);
        NT_VERIFY(!request(*worker, source(root, "red", makeRgb(255, 0, 0))).isNull());
        NT_VERIFY(!request(*worker, source(root, "green", makeRgb(0, 255, 0))).isNull());
        NT_VERIFY(db.exec(
            "CREATE TRIGGER reject_admission BEFORE INSERT ON artwork_retention BEGIN SELECT RAISE(ABORT, 'fixture failure'); END"));
        int errorsCount = 0;
        auto errConn = worker->cacheUnavailable.connectScoped([&](std::string, std::string) { ++errorsCount; });
        const std::string blue = source(root, "blue", makeRgb(0, 0, 255));
        NT_COMPARE(request(*worker, blue).pixel(0, 0), makeRgb(0, 0, 255));
        NT_TRY_COMPARE(errorsCount, 1);
        NT_COMPARE(db.scalar("SELECT count(*) FROM artwork_blobs"), std::int64_t{2});
        const auto curColors = colors(db);
        NT_COMPARE(curColors.size(), std::size_t{2});
        NT_VERIFY(containsColor(curColors, makeRgb(255, 0, 0)));
        NT_VERIFY(containsColor(curColors, makeRgb(0, 255, 0)));
        NT_VERIFY(!request(*worker, blue).isNull());
        NT_COMPARE(errorsCount, 1);
        NT_COMPARE(db.scalar("SELECT count(*) FROM artwork_retention"), std::int64_t{2});
    }

    void readerSnapshotSurvivesEvictionAndReclamationRetries()
    {
        nt::TempDir root;
        NT_VERIFY(root.isValid());
        const std::string path = root.filePathString("artwork.sqlite");
        auto worker = cache(path, 80 * 1024, 1);
        Connection db(path);
        const std::string first = source(root, "first", makeRgb(1, 2, 3), true);
        NT_VERIFY(!request(*worker, first).isNull());
        NT_VERIFY(db.transaction());
        NT_COMPARE(db.scalar("SELECT count(*) FROM artwork_blobs"), std::int64_t{1});
        const auto oldColors = colors(db);
        NT_VERIFY(!request(*worker, source(root, "second", makeRgb(9, 8, 7), true)).isNull());
        NT_COMPARE(colors(db), oldColors);
        NT_VERIFY(fileSizeOrZero(path + "-wal") > 0);
        NT_VERIFY(db.commit());
        NT_TRY_COMPARE_WITH_TIMEOUT(fileSizeOrZero(path + "-wal"), std::int64_t{0}, 5000);
        NT_VERIFY(colors(db) != oldColors);
        NT_COMPARE(db.scalar("SELECT count(*) FROM artwork_blobs"), std::int64_t{1});
    }

    // Claim: another connection's write lock delays cache writes, at open and
    // at admission, without turning persistence off. Rejects disabling the
    // cache for the run on the first SQLITE_BUSY.
    void busyWriterDelaysWritesWithoutDisablingPersistence()
    {
        nt::TempDir root;
        NT_VERIFY(root.isValid());
        const std::string path = root.filePathString("artwork.sqlite");
        cache(path);
        Connection writer(path);
        NT_VERIFY(writer.exec("BEGIN IMMEDIATE"));
        auto worker = cache(path);
        int errorsCount = 0;
        auto errConn = worker->cacheUnavailable.connectScoped([&](std::string, std::string) { ++errorsCount; });
        const std::string red = source(root, "red", makeRgb(255, 0, 0));
        NT_COMPARE(request(*worker, red).pixel(0, 0), makeRgb(255, 0, 0));
        NT_VERIFY(writer.exec("COMMIT"));
        NT_WAIT(1500);
        NT_VERIFY(writer.exec("BEGIN IMMEDIATE"));
        const std::string green = source(root, "green", makeRgb(0, 255, 0));
        NT_COMPARE(request(*worker, green).pixel(0, 0), makeRgb(0, 255, 0));
        NT_WAIT(600);
        NT_COMPARE(writer.scalar("SELECT count(*) FROM artwork_blobs"), std::int64_t{0});
        NT_VERIFY(writer.exec("COMMIT"));
        NT_TRY_COMPARE_WITH_TIMEOUT(writer.scalar("SELECT count(*) FROM artwork_blobs"), std::int64_t{1}, 5000);
        NT_VERIFY(containsColor(colors(writer), makeRgb(0, 255, 0)));
        NT_VERIFY(!request(*worker, red).isNull());
        NT_TRY_COMPARE_WITH_TIMEOUT(writer.scalar("SELECT count(*) FROM artwork_blobs"), std::int64_t{2}, 5000);
        NT_COMPARE(errorsCount, 0);
    }

    void newerSchemaIsBypassedWithoutChanges()
    {
        nt::TempDir root;
        NT_VERIFY(root.isValid());
        const std::string path = root.filePathString("artwork.sqlite");
        {
            Connection db(path);
            NT_VERIFY(db.exec("PRAGMA user_version=9"));
            NT_VERIFY(db.exec("CREATE TABLE future_data(value TEXT)"));
            NT_VERIFY(db.exec("INSERT INTO future_data VALUES('retained')"));
        }
        auto worker = cache(path);
        NT_VERIFY(!request(*worker, source(root, "red", makeRgb(255, 0, 0))).isNull());
        Connection db(path);
        NT_COMPARE(db.scalar("PRAGMA user_version"), std::int64_t{9});
        NT_COMPARE(db.scalar("SELECT count(*) FROM future_data"), std::int64_t{1});
        NT_COMPARE(db.scalar("SELECT count(*) FROM sqlite_master WHERE name='artwork_blobs'"), std::int64_t{0});
    }

    void walPressurePausesAdmissionUntilReaderReleases()
    {
        nt::TempDir root;
        NT_VERIFY(root.isValid());
        const std::string path = root.filePathString("artwork.sqlite");
        auto worker = cache(path, {.payloadBytes = 80 * 1024, .rows = 1, .fileBytes = 8 * 1024 * 1024, .walBytes = 128 * 1024});
        const std::string first = source(root, "first", makeRgb(1, 2, 3), true);
        NT_VERIFY(!request(*worker, first).isNull());
        NT_TRY_COMPARE_WITH_TIMEOUT(fileSizeOrZero(path + "-wal"), std::int64_t{0}, 5000);
        Connection reader(path);
        NT_VERIFY(reader.transaction());
        NT_COMPARE(reader.scalar("SELECT count(*) FROM artwork_blobs"), std::int64_t{1});
        std::string last;
        TestImage lastImage;
        for (int i = 0; i < 6; ++i) {
            last = source(root, "image-" + std::to_string(i), makeRgb(i + 20, 8, 7), true);
            lastImage = request(*worker, last);
            NT_VERIFY(!lastImage.isNull());
        }
        NT_VERIFY(fileSizeOrZero(path + "-wal") >= 128 * 1024);
        Connection observer(path);
        NT_VERIFY(!containsColor(colors(observer), lastImage.pixel(0, 0)));
        NT_VERIFY(reader.commit());
        NT_TRY_COMPARE_WITH_TIMEOUT(fileSizeOrZero(path + "-wal"), std::int64_t{0}, 5000);
        NT_COMPARE(request(*worker, last).pixel(0, 0), lastImage.pixel(0, 0));
        NT_VERIFY(containsColor(colors(observer), lastImage.pixel(0, 0)));
    }

    // Claim: eviction frees pages without rewriting them. Rejects a store that
    // zeroes every evicted page through the WAL (SQLite builds with
    // SQLITE_SECURE_DELETE), doubling eviction writes and filling the WAL a
    // reader has pinned with zeros.
    void evictionDoesNotRewriteEvictedPages()
    {
        nt::TempDir root;
        NT_VERIFY(root.isValid());
        const std::string path = root.filePathString("artwork.sqlite");
        cache(path);
        Connection pin(path);
        NT_VERIFY(seed(pin, 32, 32));
        NT_VERIFY(pin.transaction());
        NT_COMPARE(pin.scalar("SELECT count(*) FROM artwork_blobs"), std::int64_t{32});
        // Opening under a 4 MiB budget evicts 24 entries, 12 MiB of payload.
        auto worker = cache(path, {.payloadBytes = 8 * 524288, .rows = 100, .fileBytes = 64 * 1024 * 1024});
        Connection observer(path);
        NT_TRY_COMPARE_WITH_TIMEOUT(observer.scalar("SELECT count(*) FROM artwork_blobs"), std::int64_t{8}, 5000);
        const std::int64_t pinnedWal = fileSizeOrZero(path + "-wal");
        NT_VERIFY2(pinnedWal < 6 * 1024 * 1024, "WAL " + std::to_string(pinnedWal) + " bytes");
        NT_VERIFY(pin.commit());
        NT_TRY_VERIFY_WITH_TIMEOUT(fileSizeOrZero(path) < 6 * 1024 * 1024, 10000);
    }

    // Claim: a reclamation pass frees a batch of up to 256 pages. Rejects a
    // pass that frees a single page, which a reader pinning the WAL (one
    // checkpoint retry per second) turns into a page per second.
    void reclamationFreesBatchesWhileReaderPinsWal()
    {
        nt::TempDir root;
        NT_VERIFY(root.isValid());
        const std::string path = root.filePathString("artwork.sqlite");
        cache(path);
        NT_VERIFY(fragment(path));
        Connection observer(path);
        const std::int64_t freePages = observer.scalar("PRAGMA freelist_count");
        NT_VERIFY(freePages >= 4096);
        Connection pin(path);
        NT_VERIFY(pin.transaction());
        NT_COMPARE(pin.scalar("SELECT count(*) FROM artwork_blobs"), std::int64_t{8});
        auto worker = cache(path, {.payloadBytes = 16 * 524288, .rows = 100, .fileBytes = 64 * 1024 * 1024});
        NT_TRY_VERIFY_WITH_TIMEOUT(observer.scalar("PRAGMA freelist_count") <= freePages - 256, 5000);
        NT_VERIFY(pin.commit());
        NT_TRY_COMPARE_WITH_TIMEOUT(observer.scalar("PRAGMA freelist_count"), std::int64_t{0}, 10000);
        NT_TRY_VERIFY_WITH_TIMEOUT(fileSizeOrZero(path) < 6 * 1024 * 1024, 5000);
        NT_COMPARE(observer.scalar("SELECT count(*) FROM artwork_blobs"), std::int64_t{8});
    }

    // Claim: reclamation honors the WAL brake like admission does. Rejects a
    // worker that keeps relocating pages into a WAL a reader has pinned.
    void reclamationPausesWhileWalIsOverBrake()
    {
        nt::TempDir root;
        NT_VERIFY(root.isValid());
        const std::string path = root.filePathString("artwork.sqlite");
        cache(path);
        NT_VERIFY(fragment(path));
        Connection observer(path);
        const std::int64_t freePages = observer.scalar("PRAGMA freelist_count");
        Connection pin(path);
        NT_VERIFY(pin.transaction());
        NT_COMPARE(pin.scalar("SELECT count(*) FROM artwork_blobs"), std::int64_t{8});
        constexpr std::int64_t brake = 512 * 1024;
        auto worker = cache(path, {.payloadBytes = 16 * 524288, .rows = 100, .fileBytes = 64 * 1024 * 1024, .walBytes = brake});
        // Checkpoint retries come once a second; three give an unbraked worker three more passes.
        NT_WAIT(3500);
        // The first pass starts below the brake and may cross it by its own 256 pages.
        const std::int64_t pinnedWal = fileSizeOrZero(path + "-wal");
        NT_VERIFY2(pinnedWal < brake + 1536 * 1024, "WAL " + std::to_string(pinnedWal) + " bytes");
        NT_VERIFY(observer.scalar("PRAGMA freelist_count") > freePages - 512);
        NT_VERIFY(pin.commit());
        NT_TRY_COMPARE_WITH_TIMEOUT(observer.scalar("PRAGMA freelist_count"), std::int64_t{0}, 10000);
        NT_TRY_COMPARE_WITH_TIMEOUT(fileSizeOrZero(path + "-wal"), std::int64_t{0}, 5000);
    }

    // Claim: a payload budget derives the other limits: the main file may
    // reach 1.5 times it, and rows are capped at one per 8 KiB of it, never
    // below 4,096.
    void budgetDerivesFileAndRowLimits()
    {
        const auto large = ArtworkRetentionLimits::forBudget(512LL * 1024 * 1024);
        NT_COMPARE(large.payloadBytes, 512LL * 1024 * 1024);
        NT_COMPARE(large.fileBytes, 768LL * 1024 * 1024);
        NT_COMPARE(large.rows, std::int64_t{65536});
        const auto small = ArtworkRetentionLimits::forBudget(1024 * 1024);
        NT_COMPARE(small.rows, std::int64_t{4096});
        NT_COMPARE(small.fileBytes, 16LL * 1024 * 1024);
    }

    // Claim: without a user budget the cache enforces the recommendation for
    // the library it is told about, and a user budget overrides it. Rejects a
    // fixed built-in budget and an ignored user setting.
    void budgetFollowsRecommendationUnlessSet()
    {
        nt::TempDir root;
        NT_VERIFY(root.isValid());
        const std::string path = root.filePathString("artwork.sqlite");
        CachePtr worker(new ArtworkCache(path));
        std::vector<ArtworkCacheUsage> usage;
        auto usageConn = worker->usageChanged.connectScoped([&](ArtworkCacheUsage u) { usage.push_back(std::move(u)); });
        worker->setBudgetInputs({.albumCount = 1000, .gridSize = 192, .nowPlayingSize = 1024});
        auto latest = [&]() -> const ArtworkCacheUsage & { return usage.back(); };
        NT_TRY_VERIFY_WITH_TIMEOUT(!usage.empty() && latest().budgetBytes > 0, 5000);
        ArtworkSizing::BudgetInputs expectedInputs{};
        expectedInputs.albumCount = 1000;
        expectedInputs.gridSize = 192;
        expectedInputs.nowPlayingSize = 1024;
        const ArtworkSizing::Recommendation expected = ArtworkSizing::recommendBudget(expectedInputs);
        NT_COMPARE(latest().recommendation.unboundedBytes, expected.unboundedBytes);
        NT_COMPARE(latest().budgetBytes, latest().recommendation.bytes);
        NT_VERIFY(latest().budgetBytes > 0);
        worker->setBudgetInputs({.albumCount = 1000, .gridSize = 192, .nowPlayingSize = 1024,
                                 .userBudgetBytes = 3 * 1024 * 1024});
        NT_TRY_COMPARE_WITH_TIMEOUT(latest().budgetBytes, 3LL * 1024 * 1024, 5000);
        NT_COMPARE(latest().recommendation.unboundedBytes, expected.unboundedBytes);
    }

    // Claim: nothing is evicted before the budget is known, and a lowered
    // budget is enforced on the following maintenance turns, oldest first,
    // even when the file already exceeds the lowered file cap, and the freed
    // pages are returned. Rejects evicting against a placeholder at startup,
    // a budget change that waits for a restart or an admission, and a trim
    // that the oversized file blocks.
    void loweredBudgetTrimsOldestOnMaintenance()
    {
        nt::TempDir root;
        NT_VERIFY(root.isValid());
        const std::string path = root.filePathString("artwork.sqlite");
        cache(path, ArtworkRetentionLimits::forBudget(64 * 1024 * 1024));
        {
            Connection db(path);
            NT_VERIFY(seed(db, 512, 0, 65536, 65536));
        }
        NT_VERIFY(fileSizeOrZero(path) > 32 * 1024 * 1024);
        CachePtr worker(new ArtworkCache(path));
        waitInitialized(*worker);
        Connection db(path);
        NT_WAIT(300);
        NT_COMPARE(db.scalar("SELECT count(*) FROM artwork_blobs"), std::int64_t{512});
        const ArtworkBudgetInputs inputs{.albumCount = 10, .gridSize = 192, .nowPlayingSize = 1024,
                                         .userBudgetBytes = 64 * 1024 * 1024};
        worker->setBudgetInputs(inputs);
        NT_WAIT(300);
        NT_COMPARE(db.scalar("SELECT count(*) FROM artwork_blobs"), std::int64_t{512});
        ArtworkBudgetInputs lowered = inputs;
        lowered.userBudgetBytes = 4 * 1024 * 1024;
        worker->setBudgetInputs(lowered);
        NT_TRY_COMPARE_WITH_TIMEOUT(db.scalar("SELECT count(*) FROM artwork_blobs"), std::int64_t{64}, 10000);
        NT_COMPARE(db.scalar("SELECT sum(blob_bytes) FROM artwork_retention"), 4LL * 1024 * 1024);
        NT_COMPARE(db.scalar("SELECT count(*) FROM artwork_blobs WHERE cache_key = '" + entryKey(447) + "'"), std::int64_t{0});
        NT_COMPARE(db.scalar("SELECT count(*) FROM artwork_blobs WHERE cache_key = '" + entryKey(448) + "'"), std::int64_t{1});
        NT_TRY_VERIFY_WITH_TIMEOUT(fileSizeOrZero(path) < 8 * 1024 * 1024, 10000);
        NT_COMPARE(request(*worker, source(root, "red", makeRgb(255, 0, 0))).pixel(0, 0), makeRgb(255, 0, 0));
        NT_COMPARE(db.scalar("SELECT count(*) FROM artwork_blobs WHERE cache_key = '" + entryKey(448) + "'"), std::int64_t{0});
    }

    // Claim: once a non-busy SQLite error disables persistence, maintenance and
    // budget changes stop touching the database, never spin, and still serve
    // decoded source art.
    void disabledPersistenceStopsMaintenanceAndDoesNotWriteOrSpin()
    {
        nt::TempDir root;
        NT_VERIFY(root.isValid());
        const std::string red = source(root, "red", makeRgb(255, 0, 0));
        const std::string green = source(root, "green", makeRgb(0, 255, 0));
        const std::string blue = source(root, "blue", makeRgb(0, 0, 255));

        // Init-time non-busy failure after open succeeds (read-only schema-v1 store).
        if (::geteuid() != 0) {
            const std::string roPath = root.filePathString("readonly-init.sqlite");
            {
                auto setup = cache(roPath, 4 * 1024 * 1024, 10);
                NT_VERIFY(!request(*setup, red).isNull());
            }
            NT_TRY_COMPARE_WITH_TIMEOUT(fileSizeOrZero(roPath + "-wal"), std::int64_t{0}, 5000);
            NT_COMPARE(::chmod(roPath.c_str(), 0400), 0);
            const auto restorePerms = nt::makeScopeGuard([&] {
                ::chmod(roPath.c_str(), 0600);
            });
            CachePtr worker(new ArtworkCache(roPath));
            int errorsCount = 0;
            auto errConn = worker->cacheUnavailable.connectScoped([&](std::string, std::string) { ++errorsCount; });
            NT_TRY_COMPARE_WITH_TIMEOUT(errorsCount, 1, 5000);
            worker->setBudgetInputs({.albumCount = 10, .gridSize = 128, .nowPlayingSize = 256,
                                     .userBudgetBytes = 2 * 1024 * 1024});
            std::vector<ArtworkCacheUsage> usage;
            auto usageConn = worker->usageChanged.connectScoped([&](ArtworkCacheUsage u) { usage.push_back(std::move(u)); });
            worker->requestUsage();
            NT_TRY_VERIFY_WITH_TIMEOUT(!usage.empty(), 5000);
            NT_COMPARE(usage.back().persistent, false);
            NT_COMPARE(request(*worker, green).pixel(0, 0), makeRgb(0, 255, 0));
            NT_WAIT(200);
            NT_COMPARE(errorsCount, 1);
            // Worker remains responsive (no 0 ms maintenance spin) and closes cleanly.
            usage.clear();
            worker->requestUsage();
            NT_TRY_VERIFY_WITH_TIMEOUT(!usage.empty(), 5000);
            NT_COMPARE(usage.back().persistent, false);
        }

        // Runtime non-busy failure while free pages remain pending reclamation.
        const std::string path = root.filePathString("runtime-disabled.sqlite");
        auto worker = cache(path, {.payloadBytes = 16 * 524288, .rows = 100, .fileBytes = 64 * 1024 * 1024});
        NT_TRY_COMPARE_WITH_TIMEOUT(fileSizeOrZero(path + "-wal"), std::int64_t{0}, 5000);
        NT_VERIFY(fragment(path));
        Connection db(path);
        const std::int64_t freeBefore = db.scalar("PRAGMA freelist_count");
        NT_VERIFY(freeBefore >= 4096);
        NT_VERIFY(db.exec(
            "CREATE TRIGGER reject_runtime BEFORE INSERT ON artwork_retention "
            "BEGIN SELECT RAISE(ABORT, 'runtime failure'); END"));
        int errorsCount = 0;
        auto errConn = worker->cacheUnavailable.connectScoped([&](std::string, std::string) { ++errorsCount; });
        NT_COMPARE(request(*worker, blue).pixel(0, 0), makeRgb(0, 0, 255));
        NT_TRY_COMPARE_WITH_TIMEOUT(errorsCount, 1, 5000);
        const std::int64_t freeAfterDisable = db.scalar("PRAGMA freelist_count");
        NT_COMPARE(freeAfterDisable, freeBefore);
        worker->setBudgetInputs({.albumCount = 10, .gridSize = 128, .nowPlayingSize = 256,
                                 .userBudgetBytes = 524288});
        NT_WAIT(300);
        NT_COMPARE(db.scalar("PRAGMA freelist_count"), freeAfterDisable);
        NT_COMPARE(db.scalar("SELECT count(*) FROM artwork_blobs"), std::int64_t{8});
        std::vector<ArtworkCacheUsage> usage;
        auto usageConn = worker->usageChanged.connectScoped([&](ArtworkCacheUsage u) { usage.push_back(std::move(u)); });
        worker->requestUsage();
        NT_TRY_VERIFY_WITH_TIMEOUT(!usage.empty(), 5000);
        NT_COMPARE(usage.back().persistent, false);
        NT_COMPARE(errorsCount, 1);
    }

    // Claim: two open workers sharing one cache file refresh retention totals
    // under the write lock after external commits and enforce row and byte limits.
    void twoWorkersSharingOneCacheEnforceRetentionLimit()
    {
        nt::TempDir root;
        NT_VERIFY(root.isValid());
        const std::string red = source(root, "red", makeRgb(255, 0, 0));
        const std::string green = source(root, "green", makeRgb(0, 255, 0));
        const std::string blue = source(root, "blue", makeRgb(0, 0, 255));

        const std::string rowPath = root.filePathString("shared-rows.sqlite");
        const ArtworkRetentionLimits oneRow{.payloadBytes = 4 * 1024 * 1024, .rows = 1, .fileBytes = 8 * 1024 * 1024};
        auto workerA = cache(rowPath, oneRow);
        auto workerB = cache(rowPath, oneRow);
        Connection db(rowPath);

        NT_COMPARE(request(*workerA, red).pixel(0, 0), makeRgb(255, 0, 0));
        NT_COMPARE(db.scalar("SELECT count(*) FROM artwork_retention"), std::int64_t{1});
        NT_COMPARE(db.scalar("SELECT count(*) FROM artwork_blobs"), std::int64_t{1});
        NT_COMPARE(colors(db), (std::vector<Rgb32>{makeRgb(255, 0, 0)}));
        const std::int64_t accessAfterA = db.scalar("SELECT max(last_access) FROM artwork_retention");

        NT_COMPARE(request(*workerB, green).pixel(0, 0), makeRgb(0, 255, 0));
        NT_COMPARE(db.scalar("SELECT count(*) FROM artwork_retention"), std::int64_t{1});
        NT_COMPARE(db.scalar("SELECT count(*) FROM artwork_blobs"), std::int64_t{1});
        NT_COMPARE(colors(db), (std::vector<Rgb32>{makeRgb(0, 255, 0)}));
        const std::int64_t accessAfterB = db.scalar("SELECT max(last_access) FROM artwork_retention");
        NT_VERIFY(accessAfterB > accessAfterA);

        NT_COMPARE(request(*workerA, blue).pixel(0, 0), makeRgb(0, 0, 255));
        NT_COMPARE(db.scalar("SELECT count(*) FROM artwork_retention"), std::int64_t{1});
        NT_COMPARE(db.scalar("SELECT count(*) FROM artwork_blobs"), std::int64_t{1});
        NT_COMPARE(colors(db), (std::vector<Rgb32>{makeRgb(0, 0, 255)}));
        NT_VERIFY(db.scalar("SELECT max(last_access) FROM artwork_retention") > accessAfterB);

        const std::string bytePath = root.filePathString("shared-bytes.sqlite");
        const std::string noiseA = source(root, "noise-a", makeRgb(11, 22, 33), true);
        const std::string noiseB = source(root, "noise-b", makeRgb(44, 55, 66), true);
        const ArtworkRetentionLimits byteCap{.payloadBytes = 80 * 1024, .rows = 100, .fileBytes = 8 * 1024 * 1024};
        auto workerC = cache(bytePath, byteCap);
        auto workerD = cache(bytePath, byteCap);
        Connection byteDb(bytePath);
        NT_VERIFY(!request(*workerC, noiseA).isNull());
        NT_VERIFY(!request(*workerD, noiseB).isNull());
        NT_COMPARE(byteDb.scalar("SELECT count(*) FROM artwork_retention"), std::int64_t{1});
        NT_VERIFY(byteDb.scalar("SELECT coalesce(sum(blob_bytes), 0) FROM artwork_retention") <= 80 * 1024);
    }

    void nativePngVariantsAndBounds()
    {
        // 8-bit grayscale
        {
            const std::vector<std::uint8_t> gray(4 * 4, 120);
            const auto png = encodeTestPng(4, 4, 8, PNG_COLOR_TYPE_GRAY, PNG_INTERLACE_NONE, gray);
            NT_COMPARE(ArtworkCodec::decodePngSize(png), std::optional<ArtworkSize>(ArtworkSize{4, 4}));
            const ArtworkImage img = ArtworkCodec::decodeBytes(png, 128);
            NT_COMPARE(img.format, ArtworkImage::Format::Rgb888);
            NT_COMPARE(img.size(), (ArtworkSize{4, 4}));
            NT_COMPARE(img.pixels.at(0), std::uint8_t{120});
            NT_COMPARE(img.pixels.at(1), std::uint8_t{120});
            NT_COMPARE(img.pixels.at(2), std::uint8_t{120});
        }

        // Palette with tRNS alpha
        {
            const std::vector<png_color> pal{{200, 50, 25}, {10, 20, 30}};
            const std::vector<std::uint8_t> trns{0x80, 0xff};
            std::vector<std::uint8_t> idx(4 * 4, 0);
            idx[1] = 1;
            const auto png = encodeTestPng(4, 4, 8, PNG_COLOR_TYPE_PALETTE, PNG_INTERLACE_NONE, idx, pal, trns);
            const ArtworkImage img = ArtworkCodec::decodeBytes(png, 128);
            NT_COMPARE(img.format, ArtworkImage::Format::Rgba8888);
            NT_COMPARE(img.pixels.at(0), std::uint8_t{200});
            NT_COMPARE(img.pixels.at(1), std::uint8_t{50});
            NT_COMPARE(img.pixels.at(2), std::uint8_t{25});
            NT_COMPARE(img.pixels.at(3), std::uint8_t{128});
            NT_COMPARE(img.pixels.at(7), std::uint8_t{255});
        }

        // 16-bit RGB stripped to 8-bit and Adam7 interlaced
        {
            std::vector<std::uint8_t> rgb16(4 * 4 * 6, 0);
            for (std::size_t i = 0; i < 16; ++i) {
                rgb16[i * 6 + 0] = 0xaa;
                rgb16[i * 6 + 1] = 0xaa;
                rgb16[i * 6 + 2] = 0x44;
                rgb16[i * 6 + 3] = 0x44;
                rgb16[i * 6 + 4] = 0x11;
                rgb16[i * 6 + 5] = 0x11;
            }
            const auto png = encodeTestPng(4, 4, 16, PNG_COLOR_TYPE_RGB, PNG_INTERLACE_ADAM7, rgb16);
            const ArtworkImage img = ArtworkCodec::decodePng(png);
            NT_COMPARE(img.format, ArtworkImage::Format::Rgb888);
            NT_COMPARE(img.size(), (ArtworkSize{4, 4}));
            NT_COMPARE(img.pixels.at(0), std::uint8_t{0xaa});
            NT_COMPARE(img.pixels.at(1), std::uint8_t{0x44});
            NT_COMPARE(img.pixels.at(2), std::uint8_t{0x11});
        }

        // Decompression bomb header (30000x30000) and truncated PNG fail cleanly.
        {
            std::vector<std::uint8_t> bomb = ArtworkCodec::encodePng(
                ArtworkImage{4, 4, ArtworkImage::Format::Rgb888, std::vector<std::uint8_t>(4 * 4 * 3, 0x40)});
            NT_VERIFY(bomb.size() >= 33);
            muzaiten::native::writeBe32(bomb.data() + 16, 30000U);
            muzaiten::native::writeBe32(bomb.data() + 20, 30000U);
            NT_COMPARE(ArtworkCodec::decodePngSize(bomb), std::optional<ArtworkSize>(ArtworkSize{30000, 30000}));
            NT_VERIFY(ArtworkCodec::decodePng(bomb).isNull());
            NT_VERIFY(ArtworkCodec::decodePng(std::span<const std::uint8_t>(bomb.data(), 20)).isNull());
        }
    }

    void nativeJpegDecodesRgbGrayscaleCmykAndDownscales()
    {
        // Oversized 1024x1024 RGB JPEG downscales cleanly via DCT scale_num/8.
        {
            std::vector<std::uint8_t> rgb(1024U * 1024U * 3U, 0);
            for (std::size_t i = 0; i < 1024U * 1024U; ++i) {
                rgb[i * 3 + 0] = 200;
                rgb[i * 3 + 1] = 60;
                rgb[i * 3 + 2] = 30;
            }
            const auto jpg = encodeTestJpeg(1024, 1024, JCS_RGB, 3, rgb);
            const ArtworkImage img = ArtworkCodec::decodeBytes(jpg, 128);
            NT_VERIFY(!img.isNull());
            NT_COMPARE(img.format, ArtworkImage::Format::Rgb888);
            NT_COMPARE(img.size(), (ArtworkSize{128, 128}));
            NT_VERIFY(std::abs(int(img.pixels.at(0)) - 200) <= 3);
            NT_VERIFY(std::abs(int(img.pixels.at(1)) - 60) <= 3);
            NT_VERIFY(std::abs(int(img.pixels.at(2)) - 30) <= 3);
        }

        // Grayscale JPEG
        {
            const std::vector<std::uint8_t> gray(32 * 32, 140);
            const auto jpg = encodeTestJpeg(32, 32, JCS_GRAYSCALE, 1, gray);
            const ArtworkImage img = ArtworkCodec::decodeBytes(jpg, 128);
            NT_VERIFY(!img.isNull());
            NT_COMPARE(img.format, ArtworkImage::Format::Rgb888);
            NT_COMPARE(img.size(), (ArtworkSize{32, 32}));
            NT_VERIFY(std::abs(int(img.pixels.at(0)) - 140) <= 3);
            NT_COMPARE(img.pixels.at(0), img.pixels.at(1));
            NT_COMPARE(img.pixels.at(1), img.pixels.at(2));
        }

        // CMYK JPEG (Adobe-convention inverted CMYK: C=255, M=0, Y=0, K=255 -> pure red)
        {
            std::vector<std::uint8_t> cmyk(32 * 32 * 4, 0);
            for (std::size_t i = 0; i < 32 * 32; ++i) {
                cmyk[i * 4 + 0] = 255;
                cmyk[i * 4 + 1] = 0;
                cmyk[i * 4 + 2] = 0;
                cmyk[i * 4 + 3] = 255;
            }
            const auto jpg = encodeTestJpeg(32, 32, JCS_CMYK, 4, cmyk);
            const ArtworkImage img = ArtworkCodec::decodeBytes(jpg, 128);
            NT_VERIFY(!img.isNull());
            NT_COMPARE(img.format, ArtworkImage::Format::Rgb888);
            NT_VERIFY(img.pixels.at(0) >= 250);
            NT_VERIFY(img.pixels.at(1) <= 5);
            NT_VERIFY(img.pixels.at(2) <= 5);
        }

        // Corrupt JPEG recovers cleanly via setjmp without aborting.
        const std::vector<std::uint8_t> badJpeg{0xff, 0xd8, 0xff, 0xe0, 0x00, 0x04, 'b', 'a', 'd'};
        NT_VERIFY(ArtworkCodec::decodeBytes(badJpeg, 128).isNull());
    }

    void nativeBmpDecodes24And32BitTopDownAndBottomUp()
    {
        const std::vector<TestColor> rows{TestColor(220, 10, 20, 255), TestColor(10, 210, 30, 128), TestColor(20, 30, 230, 255)};

        for (const bool topDown : {false, true}) {
            const auto bmp24 = makeTestBmp(5, 3, 24, topDown, rows);
            const ArtworkImage img24 = ArtworkCodec::decodeBytes(bmp24, 128);
            NT_VERIFY(!img24.isNull());
            NT_COMPARE(img24.format, ArtworkImage::Format::Rgb888);
            NT_COMPARE(img24.size(), (ArtworkSize{5, 3}));
            // Top row (y=0) must match rows[0], bottom row (y=2) must match rows[2].
            NT_COMPARE(img24.pixels.at(0), std::uint8_t{220});
            NT_COMPARE(img24.pixels.at(1), std::uint8_t{10});
            NT_COMPARE(img24.pixels.at(2), std::uint8_t{20});
            const std::size_t row2 = 2 * static_cast<std::size_t>(img24.stride());
            NT_COMPARE(img24.pixels.at(row2 + 0), std::uint8_t{20});
            NT_COMPARE(img24.pixels.at(row2 + 1), std::uint8_t{30});
            NT_COMPARE(img24.pixels.at(row2 + 2), std::uint8_t{230});

            const auto bmp32 = makeTestBmp(5, 3, 32, topDown, rows);
            const ArtworkImage img32 = ArtworkCodec::decodeBytes(bmp32, 128);
            NT_VERIFY(!img32.isNull());
            NT_COMPARE(img32.format, ArtworkImage::Format::Rgba8888);
            NT_COMPARE(img32.size(), (ArtworkSize{5, 3}));
            const std::size_t row1 = static_cast<std::size_t>(img32.stride());
            NT_COMPARE(img32.pixels.at(row1 + 0), std::uint8_t{10});
            NT_COMPARE(img32.pixels.at(row1 + 1), std::uint8_t{210});
            NT_COMPARE(img32.pixels.at(row1 + 2), std::uint8_t{30});
            NT_COMPARE(img32.pixels.at(row1 + 3), std::uint8_t{128});
        }

        // Standard 32-bit BI_RGB XRGB (all alpha bytes zero) decodes opaque Rgb888.
        const std::vector<TestColor> xrgbRows{TestColor(11, 22, 33, 0), TestColor(44, 55, 66, 0)};
        const ArtworkImage xrgb = ArtworkCodec::decodeBytes(makeTestBmp(4, 2, 32, false, xrgbRows), 128);
        NT_VERIFY(!xrgb.isNull());
        NT_COMPARE(xrgb.format, ArtworkImage::Format::Rgb888);
        NT_COMPARE(xrgb.pixels.at(0), std::uint8_t{11});
        NT_COMPARE(xrgb.pixels.at(1), std::uint8_t{22});
        NT_COMPARE(xrgb.pixels.at(2), std::uint8_t{33});
    }

    void nativeWebpJxlTiffGifDecodeEndToEnd()
    {
        nt::TempDir root;
        NT_VERIFY(root.isValid());
        const std::string dbPath = root.filePathString("artwork.sqlite");
        auto worker = cache(dbPath, 4 * 1024 * 1024, 20);
        const auto hasExt = [](const char *ext) {
            const auto exts = ArtworkCodec::supportedImageExtensions();
            return std::find(exts.begin(), exts.end(), std::string(ext)) != exts.end();
        };

#ifdef MUZAITEN_HAVE_WEBP
        NT_VERIFY(hasExt("webp"));
        {
            // Oversized 512x512 RGB WebP scales via WebPDecoderOptions::use_scaling.
            std::vector<std::uint8_t> rgb(512U * 512U * 3U, 0);
            for (std::size_t i = 0; i < 512U * 512U; ++i) {
                rgb[i * 3 + 0] = 35;
                rgb[i * 3 + 1] = 145;
                rgb[i * 3 + 2] = 215;
            }
            uint8_t *encoded = nullptr;
            const size_t encodedSize = WebPEncodeLosslessRGB(rgb.data(), 512, 512, 512 * 3, &encoded);
            NT_VERIFY(encoded != nullptr && encodedSize > 0);
            const auto freeWebp = nt::makeScopeGuard([&] { WebPFree(encoded); });
            const std::span<const std::uint8_t> view(encoded, encodedSize);
            const ArtworkImage scaled = ArtworkCodec::decodeBytes(view, 128);
            NT_COMPARE(scaled.format, ArtworkImage::Format::Rgb888);
            NT_COMPARE(scaled.size(), (ArtworkSize{128, 128}));
            NT_COMPARE(scaled.pixels.at(0), std::uint8_t{35});
            NT_COMPARE(scaled.pixels.at(1), std::uint8_t{145});
            NT_COMPARE(scaled.pixels.at(2), std::uint8_t{215});

            // Folder-art discovery and caching for cover.webp.
            const std::filesystem::path webpDir = root.filePath("webp-album");
            NT_VERIFY(mkpath(webpDir));
            NT_VERIFY(nt::writeFile(webpDir / "cover.webp", view));
            const TestImage fetched = request(*worker, webpDir.string(), 1, 128);
            NT_COMPARE(fetched.size(), (ArtworkSize{128, 128}));
            NT_COMPARE(fetched.pixel(64, 64), makeRgb(35, 145, 215));
        }
#endif

#ifdef MUZAITEN_HAVE_JXL
        NT_VERIFY(hasExt("jxl"));
        {
            std::vector<std::uint8_t> rgba(16 * 16 * 4, 0);
            for (std::size_t i = 0; i < 16 * 16; ++i) {
                rgba[i * 4 + 0] = 180;
                rgba[i * 4 + 1] = 70;
                rgba[i * 4 + 2] = 240;
                rgba[i * 4 + 3] = (i == 0 ? 128 : 255);
            }
            const auto jxl = encodeTestJxl(16, 16, true, rgba);
            NT_VERIFY(!jxl.empty());
            const ArtworkImage decoded = ArtworkCodec::decodeBytes(jxl, 128);
            NT_COMPARE(decoded.format, ArtworkImage::Format::Rgba8888);
            NT_COMPARE(decoded.size(), (ArtworkSize{16, 16}));
            NT_COMPARE(decoded.pixels.at(0), std::uint8_t{180});
            NT_COMPARE(decoded.pixels.at(1), std::uint8_t{70});
            NT_COMPARE(decoded.pixels.at(2), std::uint8_t{240});
            NT_COMPARE(decoded.pixels.at(3), std::uint8_t{128});

            const std::filesystem::path jxlDir = root.filePath("jxl-album");
            NT_VERIFY(mkpath(jxlDir));
            NT_VERIFY(nt::writeFile(jxlDir / "cover.jxl", jxl));
            const TestImage fetched = request(*worker, jxlDir.string(), 2, 128);
            NT_COMPARE(fetched.size(), (ArtworkSize{128, 128}));
            NT_COMPARE(fetched.pixel(64, 64), makeRgba(180, 70, 240, 255));
        }
#endif

#ifdef MUZAITEN_HAVE_TIFF
        NT_VERIFY(hasExt("tiff"));
        {
            const std::string tiffPath = root.filePathString("sample.tiff");
            TIFF *tif = TIFFOpen(tiffPath.c_str(), "w");
            NT_VERIFY(tif != nullptr);
            TIFFSetField(tif, TIFFTAG_IMAGEWIDTH, 8);
            TIFFSetField(tif, TIFFTAG_IMAGELENGTH, 8);
            TIFFSetField(tif, TIFFTAG_SAMPLESPERPIXEL, 4);
            TIFFSetField(tif, TIFFTAG_BITSPERSAMPLE, 8);
            TIFFSetField(tif, TIFFTAG_ORIENTATION, ORIENTATION_TOPLEFT);
            TIFFSetField(tif, TIFFTAG_PLANARCONFIG, PLANARCONFIG_CONTIG);
            TIFFSetField(tif, TIFFTAG_PHOTOMETRIC, PHOTOMETRIC_RGB);
            const uint16_t extra = EXTRASAMPLE_UNASSALPHA;
            TIFFSetField(tif, TIFFTAG_EXTRASAMPLES, 1, &extra);
            unsigned char row[8 * 4];
            for (int x = 0; x < 8; ++x) {
                row[x * 4 + 0] = 60;
                row[x * 4 + 1] = 180;
                row[x * 4 + 2] = 90;
                row[x * 4 + 3] = 255;
            }
            for (uint32_t y = 0; y < 8; ++y) {
                NT_COMPARE(TIFFWriteScanline(tif, row, y, 0), 1);
            }
            TIFFClose(tif);
            const ArtworkImage decoded = ArtworkCodec::decodeFile(tiffPath, 128);
            NT_COMPARE(decoded.format, ArtworkImage::Format::Rgba8888);
            NT_COMPARE(decoded.size(), (ArtworkSize{8, 8}));
            NT_COMPARE(decoded.pixels.at(0), std::uint8_t{60});
            NT_COMPARE(decoded.pixels.at(1), std::uint8_t{180});
            NT_COMPARE(decoded.pixels.at(2), std::uint8_t{90});
        }
#endif

#ifdef MUZAITEN_HAVE_GIF
        NT_VERIFY(hasExt("gif"));
        {
            const std::string gifPath = root.filePathString("sample.gif");
            int err = 0;
            GifFileType *gif = EGifOpenFileName(gifPath.c_str(), false, &err);
            NT_VERIFY(gif != nullptr);
            GifColorType gifColors[2] = {{0, 0, 0}, {240, 120, 40}};
            ColorMapObject *cmap = GifMakeMapObject(2, gifColors);
            NT_VERIFY(cmap != nullptr);
            NT_COMPARE(EGifPutScreenDesc(gif, 4, 4, 1, 0, cmap), GIF_OK);
            GifByteType gce[4] = {0x01, 0, 0, 0}; // transparent index 0
            NT_COMPARE(EGifPutExtension(gif, GRAPHICS_EXT_FUNC_CODE, 4, gce), GIF_OK);
            NT_COMPARE(EGifPutImageDesc(gif, 0, 0, 4, 4, false, nullptr), GIF_OK);
            GifPixelType row[4] = {0, 1, 1, 1};
            for (int y = 0; y < 4; ++y) {
                NT_COMPARE(EGifPutLine(gif, row, 4), GIF_OK);
            }
            GifFreeMapObject(cmap);
            NT_COMPARE(EGifCloseFile(gif, &err), GIF_OK);

            const ArtworkImage decoded = ArtworkCodec::decodeFile(gifPath, 128);
            NT_COMPARE(decoded.format, ArtworkImage::Format::Rgba8888);
            NT_COMPARE(decoded.size(), (ArtworkSize{4, 4}));
            NT_COMPARE(decoded.pixels.at(3), std::uint8_t{0});
            NT_COMPARE(decoded.pixels.at(4), std::uint8_t{240});
            NT_COMPARE(decoded.pixels.at(5), std::uint8_t{120});
            NT_COMPARE(decoded.pixels.at(6), std::uint8_t{40});
            NT_COMPARE(decoded.pixels.at(7), std::uint8_t{255});
        }
#endif
    }

    void squareArtUpscaleDownscaleAndPremultipliedAlpha()
    {
        // Upscaling opaque RGBA 32x32 -> 128x128 strips alpha and encodes PNG color type 2.
        ArtworkImage smallOpaque{32, 32, ArtworkImage::Format::Rgba8888, std::vector<std::uint8_t>(32 * 32 * 4, 0)};
        for (std::size_t i = 0; i < 32 * 32; ++i) {
            smallOpaque.pixels[i * 4 + 0] = 100;
            smallOpaque.pixels[i * 4 + 1] = 150;
            smallOpaque.pixels[i * 4 + 2] = 200;
            smallOpaque.pixels[i * 4 + 3] = 255;
        }
        const ArtworkImage upscaled = ArtworkCodec::squareArt(smallOpaque, 128);
        NT_COMPARE(upscaled.format, ArtworkImage::Format::Rgb888);
        NT_COMPARE(upscaled.size(), (ArtworkSize{128, 128}));
        const std::vector<std::uint8_t> opaquePng = ArtworkCodec::encodePng(upscaled);
        NT_COMPARE(opaquePng.at(25), std::uint8_t{2});

        // Downscaling 2x2 half opaque red / half transparent black keeps pure red without dark bleed.
        ArtworkImage halfAlpha{2, 2, ArtworkImage::Format::Rgba8888, std::vector<std::uint8_t>(2 * 2 * 4, 0)};
        halfAlpha.pixels[0] = 255;
        halfAlpha.pixels[3] = 255;
        halfAlpha.pixels[8] = 255;
        halfAlpha.pixels[11] = 255;
        const ArtworkImage averaged = ArtworkCodec::squareArt(halfAlpha, 1);
        NT_COMPARE(averaged.format, ArtworkImage::Format::Rgba8888);
        NT_COMPARE(averaged.pixels.at(0), std::uint8_t{255});
        NT_COMPARE(averaged.pixels.at(1), std::uint8_t{0});
        NT_COMPARE(averaged.pixels.at(2), std::uint8_t{0});
        NT_COMPARE(averaged.pixels.at(3), std::uint8_t{128});
        const std::vector<std::uint8_t> alphaPng = ArtworkCodec::encodePng(averaged);
        NT_COMPARE(alphaPng.at(25), std::uint8_t{6});
    }

    void requestArtworkPngServesMissHitMissingAndExtensionPng()
    {
        nt::TempDir root;
        NT_VERIFY(root.isValid());
        const std::string dbPath = root.filePathString("artwork.sqlite");
        const std::string albumDir = source(root, "png-ipc", makeRgb(70, 130, 190));
        const std::filesystem::path emptyDir = root.filePath("empty-dir");
        NT_VERIFY(mkpath(emptyDir));
        auto worker = cache(dbPath, 4 * 1024 * 1024, 16);

        struct PngReadyItem { std::string token; std::string key; int w; int h; std::vector<std::uint8_t> png; std::uint64_t gen; };
        struct PngMissingItem { std::string token; std::uint64_t gen; };
        std::vector<PngReadyItem> pngReady;
        std::vector<PngMissingItem> pngMissing;
        auto pngReadyConn = worker->artworkPngReady.connectScoped(
            [&](std::string tok, std::string k, int w, int h, std::vector<std::uint8_t> p, std::uint64_t g) {
                pngReady.push_back({std::move(tok), std::move(k), w, h, std::move(p), g});
            });
        auto pngMissingConn = worker->artworkPngMissing.connectScoped(
            [&](std::string tok, std::uint64_t g) {
                pngMissing.push_back({std::move(tok), g});
            });

        // Cache miss renders, stores, and returns encoded PNG bytes.
        worker->requestArtworkPng("tok-1", albumDir, {}, 128, 7);
        NT_TRY_COMPARE_WITH_TIMEOUT(pngReady.size(), std::size_t{1}, 5000);
        const std::string missKey = pngReady.front().key;
        const int missW = pngReady.front().w;
        const int missH = pngReady.front().h;
        const std::vector<std::uint8_t> missPng = pngReady.front().png;
        NT_COMPARE(pngReady.front().token, std::string("tok-1"));
        NT_COMPARE(pngReady.front().gen, std::uint64_t{7});
        NT_VERIFY(!missKey.empty());
        NT_COMPARE(missW, 128);
        NT_COMPARE(missH, 128);
        NT_COMPARE(missPng.at(25), std::uint8_t{2});
        NT_COMPARE(ArtworkCodec::decodePngSize(missPng), std::optional<ArtworkSize>(ArtworkSize{128, 128}));

        // Corrupt source while keeping mtime+size so only a direct PNG cache hit can succeed.
        NT_VERIFY(corruptHeadPreservingMtime(std::filesystem::path(albumDir) / "cover.png"));

        pngReady.clear();
        worker->requestArtworkPng("tok-2", albumDir, {}, 128, 8);
        NT_TRY_COMPARE_WITH_TIMEOUT(pngReady.size(), std::size_t{1}, 5000);
        NT_COMPARE(pngReady.front().key, missKey);
        NT_COMPARE(pngReady.front().w, 128);
        NT_COMPARE(pngReady.front().h, 128);
        NT_COMPARE(pngReady.front().png, missPng);
        NT_COMPARE(pngReady.front().gen, std::uint64_t{8});

        // Missing art emits artworkPngMissing.
        worker->requestArtworkPng("tok-3", emptyDir.string(), {}, 128, 9);
        NT_TRY_COMPARE_WITH_TIMEOUT(pngMissing.size(), std::size_t{1}, 5000);
        NT_COMPARE(pngMissing.front().token, std::string("tok-3"));
        NT_COMPARE(pngMissing.front().gen, std::uint64_t{9});

        // Extension rendition PNG store/lookup round-trip.
        const std::string route = "route-ext-1";
        const ExtensionArtworkCacheKey extKey{"a1b2c3d4", static_cast<int>(ExtensionArtwork::Size::Row)};
        const int side = extKey.side;
        struct ExtPngItem { std::string route; std::uint64_t token; std::string key; int w; int h; std::vector<std::uint8_t> png; };
        std::vector<ExtPngItem> extPngReady;
        auto extPngConn = worker->extensionRenditionPngReady.connectScoped(
            [&](std::string r, std::uint64_t tok, std::string k, int w, int h, std::vector<std::uint8_t> p) {
                extPngReady.push_back({std::move(r), tok, std::move(k), w, h, std::move(p)});
            });

        // Miss first.
        worker->lookupExtensionRenditionPng(route, 1, extKey);
        NT_TRY_COMPARE_WITH_TIMEOUT(extPngReady.size(), std::size_t{1}, 5000);
        NT_VERIFY(extPngReady.front().png.empty());

        // Store RGBA and look up directly as PNG.
        std::vector<std::uint8_t> rgba(static_cast<std::size_t>(side) * static_cast<std::size_t>(side) * 4, 0);
        for (std::size_t i = 0; i < static_cast<std::size_t>(side) * static_cast<std::size_t>(side); ++i) {
            rgba[i * 4 + 0] = 12;
            rgba[i * 4 + 1] = 34;
            rgba[i * 4 + 2] = 56;
            rgba[i * 4 + 3] = 255;
        }
        worker->storeExtensionRenditionRgba(extKey, side, rgba);
        extPngReady.clear();
        worker->lookupExtensionRenditionPng(route, 2, extKey);
        NT_TRY_COMPARE_WITH_TIMEOUT(extPngReady.size(), std::size_t{1}, 5000);
        NT_COMPARE(extPngReady.front().route, route);
        NT_COMPARE(extPngReady.front().token, std::uint64_t{2});
        NT_COMPARE(extPngReady.front().w, side);
        NT_COMPARE(extPngReady.front().h, side);
        const std::vector<std::uint8_t> extPng = extPngReady.front().png;
        NT_VERIFY(!extPng.empty());
        NT_COMPARE(ArtworkCodec::decodePngSize(extPng), std::optional<ArtworkSize>(ArtworkSize{side, side}));
    }
};

NT_MAIN(ArtworkCacheTest)

#include <QBuffer>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QObject>
#include <QScopeGuard>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QTest>
#include <QUuid>

#include "TestSqlUtilQt.h"
#include "extensions/ExtensionArtwork.h"
#include "scanner/ArtworkCache.h"
#include "scanner/ArtworkCodec.h"
#include "scanner/ArtworkSizing.h"

#include <QtEndian>
#include <cstring>
#include <memory>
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
class Connection {
public:
    explicit Connection(const QString &path)
    {
        if (auto opened = muzaiten::native::SqliteDb::open(SqlUtil::fsPath(path))) {
            db = std::move(*opened);
        }
    }
    qint64 scalar(const QString &sql)
    {
        auto q = db.prepare(SqlUtil::toUtf8(sql));
        if (!q) return -1;
        auto row = q->step();
        if (!row || !*row) return -1;
        return q->columnInt64(0);
    }
    bool exec(const QString &sql) { return db.exec(SqlUtil::toUtf8(sql)).has_value(); }
    bool transaction() { return db.exec("BEGIN").has_value(); }
    bool commit() { return db.exec("COMMIT").has_value(); }
    muzaiten::native::SqliteDb db;
};

using QRgb = quint32;
constexpr QRgb qRgba(int r, int g, int b, int a) noexcept
{
    return (static_cast<QRgb>(a & 0xff) << 24) | (static_cast<QRgb>(r & 0xff) << 16)
        | (static_cast<QRgb>(g & 0xff) << 8) | static_cast<QRgb>(b & 0xff);
}
constexpr QRgb qRgb(int r, int g, int b) noexcept { return qRgba(r, g, b, 255); }
constexpr int qRed(QRgb rgb) noexcept { return static_cast<int>((rgb >> 16) & 0xff); }
constexpr int qGreen(QRgb rgb) noexcept { return static_cast<int>((rgb >> 8) & 0xff); }
constexpr int qBlue(QRgb rgb) noexcept { return static_cast<int>(rgb & 0xff); }
constexpr int qAlpha(QRgb rgb) noexcept { return static_cast<int>((rgb >> 24) & 0xff); }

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
        img.pixels.resize(static_cast<qsizetype>(w) * h * img.bytesPerPixel());
    }

    bool isNull() const { return img.isNull(); }
    ArtworkSize size() const { return img.size(); }
    bool hasAlphaChannel() const { return img.format == ArtworkImage::Format::Rgba8888; }

    void fill(QRgb color)
    {
        const int bpp = img.bytesPerPixel();
        auto *dst = reinterpret_cast<uchar *>(img.pixels.data());
        for (int i = 0; i < img.width * img.height; ++i) {
            dst[i * bpp + 0] = static_cast<uchar>(qRed(color));
            dst[i * bpp + 1] = static_cast<uchar>(qGreen(color));
            dst[i * bpp + 2] = static_cast<uchar>(qBlue(color));
            if (bpp == 4) dst[i * bpp + 3] = static_cast<uchar>(qAlpha(color));
        }
    }

    QRgb pixel(int x, int y) const
    {
        if (img.isNull() || x < 0 || y < 0 || x >= img.width || y >= img.height) return 0;
        const int bpp = img.bytesPerPixel();
        const auto *src = img.pixels.data() + static_cast<std::size_t>(y) * static_cast<std::size_t>(img.stride()) + static_cast<std::size_t>(x) * static_cast<std::size_t>(bpp);
        return bpp == 4 ? qRgba(src[0], src[1], src[2], src[3]) : qRgb(src[0], src[1], src[2]);
    }

    bool save(const QString &path) const
    {
        const std::vector<std::uint8_t> bytes = ArtworkCodec::encodePng(img);
        if (bytes.empty()) return false;
        QFile file(path);
        return file.open(QIODevice::WriteOnly)
            && file.write(reinterpret_cast<const char *>(bytes.data()), static_cast<qint64>(bytes.size()))
                   == static_cast<qint64>(bytes.size());
    }
};

std::span<const std::uint8_t> asBytes(const QByteArray &data)
{
    return {reinterpret_cast<const std::uint8_t *>(data.constData()), static_cast<std::size_t>(data.size())};
}

std::span<const std::uint8_t> asBytes(QByteArrayView data)
{
    return {reinterpret_cast<const std::uint8_t *>(data.data()), static_cast<std::size_t>(data.size())};
}

std::vector<std::uint8_t> toVec(const QByteArray &data)
{
    const auto *p = reinterpret_cast<const std::uint8_t *>(data.constData());
    return std::vector<std::uint8_t>(p, p + data.size());
}

QByteArray toQBytes(const std::vector<std::uint8_t> &data)
{
    return QByteArray(reinterpret_cast<const char *>(data.data()), static_cast<qsizetype>(data.size()));
}

QString source(const QTemporaryDir &root, const QString &name, QRgb color, bool noise = false)
{
    const QString directory = root.filePath(name);
    QDir().mkpath(directory);
    TestImage image(128, 128, /*alpha=*/false);
    image.fill(color);
    if (noise) {
        quint32 value = static_cast<quint32>(color);
        auto *dst = reinterpret_cast<uchar *>(image.img.pixels.data());
        for (int y = 0; y < image.img.height; ++y) {
            for (int x = 0; x < image.img.width; ++x) {
                value = value * 1664525U + 1013904223U;
                const qsizetype off = (static_cast<qsizetype>(y) * image.img.width + x) * 3;
                dst[off + 0] = static_cast<uchar>((value >> 16) & 0xff);
                dst[off + 1] = static_cast<uchar>((value >> 8) & 0xff);
                dst[off + 2] = static_cast<uchar>(value & 0xff);
            }
        }
    }
    if (!image.save(directory + QStringLiteral("/cover.png"))) return {};
    return directory;
}

struct CacheDeleter {
    void operator()(ArtworkCache *value) const
    {
        if (!value) return;
        bool stopped = false;
        auto conn = value->stopped.connectScoped([&] { stopped = true; });
        value->beginShutdown();
        if (!QTest::qWaitFor([&] { return stopped; }, 5000))
            QTest::qFail("The artwork worker did not stop", __FILE__, __LINE__);
        delete value;
    }
};
using CachePtr = std::unique_ptr<ArtworkCache, CacheDeleter>;

void waitInitialized(ArtworkCache &value)
{
    bool gotUsage = false;
    auto conn = value.usageChanged.connectScoped([&](ArtworkCacheUsage) { gotUsage = true; });
    value.requestUsage();
    if (!QTest::qWaitFor([&] { return gotUsage; }, 5000))
        QTest::qFail("The artwork worker did not initialize", __FILE__, __LINE__);
}

CachePtr cache(const QString &path, ArtworkRetentionLimits limits)
{
    CachePtr result(new ArtworkCache(path.toStdString(), limits));
    waitInitialized(*result);
    return result;
}

CachePtr cache(const QString &path, qint64 bytes = 4 * 1024 * 1024, qint64 rows = 2)
{
    return cache(path, {.payloadBytes = bytes, .rows = rows, .fileBytes = 8 * 1024 * 1024});
}

TestImage request(ArtworkCache &cache, const QString &directory, quint64 generation = 1, int size = 128)
{
    bool got = false;
    quint64 gotGen = 0;
    ArtworkImage gotImage;
    auto conn = cache.artworkReady.connectScoped([&](std::string, ArtworkImage img, std::uint64_t gen) {
        if (!got) {
            got = true;
            gotGen = gen;
            gotImage = std::move(img);
        }
    });
    cache.requestArtwork("cover", directory.toStdString(), {}, size, generation);
    if (!QTest::qWaitFor([&] { return got; }, 5000)) return {};
    if (gotGen != generation) return {};
    return TestImage(gotImage);
}

QByteArray encodeTestPng(int width, int height, int bitDepth, int colorType, int interlace,
                         const QByteArray &rawRows, const QList<png_color> &palette = {},
                         const QByteArray &trns = {})
{
    QByteArray out;
    png_structp png = png_create_write_struct(PNG_LIBPNG_VER_STRING, nullptr, nullptr, nullptr);
    png_infop info = png ? png_create_info_struct(png) : nullptr;
    const auto cleanup = qScopeGuard([&] {
        if (png) png_destroy_write_struct(&png, &info);
    });
    if (!png || !info) return {};
    if (setjmp(png_jmpbuf(png))) return {};
    png_set_write_fn(
        png, &out,
        [](png_structp p, png_bytep data, png_size_t len) {
            static_cast<QByteArray *>(png_get_io_ptr(p))
                ->append(reinterpret_cast<const char *>(data), static_cast<qsizetype>(len));
        },
        [](png_structp) {});
    png_set_IHDR(png, info, static_cast<png_uint_32>(width), static_cast<png_uint_32>(height),
                 bitDepth, colorType, interlace, PNG_COMPRESSION_TYPE_DEFAULT, PNG_FILTER_TYPE_DEFAULT);
    if (!palette.isEmpty()) {
        png_set_PLTE(png, info, palette.constData(), static_cast<int>(palette.size()));
    }
    if (!trns.isEmpty()) {
        png_set_tRNS(png, info, reinterpret_cast<png_const_bytep>(trns.constData()),
                     static_cast<int>(trns.size()), nullptr);
    }
    png_write_info(png, info);
    const qsizetype rowBytes = rawRows.size() / height;
    std::vector<png_bytep> rows(static_cast<size_t>(height));
    for (int y = 0; y < height; ++y) {
        rows[static_cast<size_t>(y)] = const_cast<png_bytep>(
            reinterpret_cast<const png_byte *>(rawRows.constData() + static_cast<qsizetype>(y) * rowBytes));
    }
    png_write_image(png, rows.data());
    png_write_end(png, nullptr);
    return out;
}

QByteArray encodeTestJpeg(int width, int height, J_COLOR_SPACE colorSpace, int components,
                          const QByteArray &rawPixels)
{
    jpeg_compress_struct cinfo{};
    jpeg_error_mgr jerr{};
    cinfo.err = jpeg_std_error(&jerr);
    jpeg_create_compress(&cinfo);
    unsigned char *memBuf = nullptr;
    unsigned long memSize = 0;
    const auto cleanup = qScopeGuard([&] {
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
    const qsizetype stride = static_cast<qsizetype>(width) * components;
    while (cinfo.next_scanline < cinfo.image_height) {
        JSAMPROW row = const_cast<JSAMPROW>(
            reinterpret_cast<const JSAMPLE *>(rawPixels.constData()
                                              + static_cast<qsizetype>(cinfo.next_scanline) * stride));
        jpeg_write_scanlines(&cinfo, &row, 1);
    }
    jpeg_finish_compress(&cinfo);
    return QByteArray(reinterpret_cast<const char *>(memBuf), static_cast<qsizetype>(memSize));
}

QByteArray makeTestBmp(int width, int height, int bitCount, bool topDown,
                       const QList<TestColor> &rowColors)
{
    const int bpp = bitCount / 8;
    const quint32 srcStride = static_cast<quint32>((width * bpp + 3) & ~3);
    const quint32 imageBytes = srcStride * static_cast<quint32>(height);
    const quint32 fileSize = 54U + imageBytes;
    QByteArray bmp(static_cast<qsizetype>(fileSize), '\0');
    char *p = bmp.data();
    p[0] = 'B';
    p[1] = 'M';
    qToLittleEndian<quint32>(fileSize, p + 2);
    qToLittleEndian<quint32>(54U, p + 10);
    qToLittleEndian<quint32>(40U, p + 14);
    qToLittleEndian<qint32>(width, p + 18);
    qToLittleEndian<qint32>(topDown ? -height : height, p + 22);
    qToLittleEndian<quint16>(1U, p + 26);
    qToLittleEndian<quint16>(static_cast<quint16>(bitCount), p + 28);
    qToLittleEndian<quint32>(0U, p + 30);
    qToLittleEndian<quint32>(imageBytes, p + 34);
    for (int fileRow = 0; fileRow < height; ++fileRow) {
        const int logicalY = topDown ? fileRow : (height - 1 - fileRow);
        const TestColor c = rowColors.at(logicalY);
        auto *dst = reinterpret_cast<uchar *>(p + 54 + static_cast<qsizetype>(fileRow) * srcStride);
        for (int x = 0; x < width; ++x) {
            dst[x * bpp + 0] = static_cast<uchar>(c.blue());
            dst[x * bpp + 1] = static_cast<uchar>(c.green());
            dst[x * bpp + 2] = static_cast<uchar>(c.red());
            if (bpp == 4) {
                dst[x * bpp + 3] = static_cast<uchar>(c.alpha());
            }
        }
    }
    return bmp;
}

#ifdef MUZAITEN_HAVE_JXL
QByteArray encodeTestJxl(int width, int height, bool hasAlpha, const QByteArray &pixels)
{
    JxlEncoder *enc = JxlEncoderCreate(nullptr);
    if (!enc) return {};
    const auto cleanup = qScopeGuard([&] { JxlEncoderDestroy(enc); });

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
    if (JxlEncoderAddImageFrame(settings, &format, pixels.constData(),
                                static_cast<size_t>(pixels.size())) != JXL_ENC_SUCCESS) {
        return {};
    }
    JxlEncoderCloseInput(enc);

    QByteArray out;
    std::vector<uint8_t> chunk(4096);
    for (;;) {
        uint8_t *nextOut = chunk.data();
        size_t availOut = chunk.size();
        const JxlEncoderStatus status = JxlEncoderProcessOutput(enc, &nextOut, &availOut);
        const size_t written = chunk.size() - availOut;
        if (written > 0) {
            out.append(reinterpret_cast<const char *>(chunk.data()), static_cast<qsizetype>(written));
        }
        if (status == JXL_ENC_SUCCESS) break;
        if (status != JXL_ENC_NEED_MORE_OUTPUT) return {};
    }
    return out;
}
#endif

QString entryKey(int index)
{
    return QStringLiteral("!entry-%1").arg(index, 5, 10, QLatin1Char('0'));
}

// Fills the store with `count` entries in insertion order, so later entries sit
// nearer the end of the file. The first `cold` entries keep the lowest
// retention priority; the rest take their index. Retention accounts for the
// size the ledger records, so `accounted` can declare payload at full scale
// while each stored blob stays `stored` bytes.
bool seed(Connection &connection, int count, int cold, int stored = 524288, qint64 accounted = 524288)
{
    if (!connection.transaction()) return false;
    auto blob = connection.db.prepare("INSERT INTO artwork_blobs VALUES(?, 0, 128, 128, 0, zeroblob(?), '2000-01-01')");
    auto retention = connection.db.prepare("INSERT INTO artwork_retention VALUES(?, ?, ?)");
    if (!blob || !retention) return false;
    for (int i = 0; i < count; ++i) {
        blob->resetAndClear();
        SqlUtil::bindText(*blob, 1, entryKey(i));
        blob->bind(2, stored);
        retention->resetAndClear();
        SqlUtil::bindText(*retention, 1, entryKey(i));
        retention->bind(2, i < cold ? 0 : i);
        retention->bind(3, accounted);
        if (!blob->exec() || !retention->exec()) return false;
    }
    blob->reset();
    retention->reset();
    return connection.commit() && connection.exec(QStringLiteral("PRAGMA wal_checkpoint(TRUNCATE)"));
}

// Leaves 16 MiB of free pages at the front of the file and 4 MiB of live
// entries behind them, so reclaiming the free pages relocates live ones.
bool fragment(const QString &path)
{
    Connection connection(path);
    return seed(connection, 40, 32)
        && connection.exec(QStringLiteral("DELETE FROM artwork_blobs WHERE cache_key IN "
                                          "(SELECT cache_key FROM artwork_retention WHERE last_access = 0)"))
        && connection.exec(QStringLiteral("DELETE FROM artwork_retention WHERE last_access = 0"))
        && connection.exec(QStringLiteral("PRAGMA wal_checkpoint(TRUNCATE)"));
}

QList<QRgb> colors(Connection &connection)
{
    QList<QRgb> result;
    auto query = connection.db.prepare("SELECT data FROM artwork_blobs");
    if (!query) return {};
    while (true) {
        auto row = query->step();
        if (!row || !*row) break;
        const TestImage image(ArtworkCodec::decodePng(SqlUtil::columnBytes(*query, 0)));
        if (!image.isNull()) result.append(image.pixel(0, 0));
    }
    return result;
}
} // namespace

class ArtworkCacheTest final : public QObject {
    Q_OBJECT
private slots:
    void hitsProtectRecentCoversAndEvictedCoversRegenerate()
    {
        QTemporaryDir root;
        QVERIFY(root.isValid());
        const QString red = source(root, QStringLiteral("red"), qRgb(255, 0, 0));
        const QString green = source(root, QStringLiteral("green"), qRgb(0, 255, 0));
        const QString blue = source(root, QStringLiteral("blue"), qRgb(0, 0, 255));
        const QString path = root.filePath(QStringLiteral("artwork.sqlite"));
        auto worker = cache(path);
        Connection db(path);
        QCOMPARE(request(*worker, red).pixel(0, 0), qRgb(255, 0, 0));
        QVERIFY(!request(*worker, green).isNull());
        // Keep the cache identity while making a source decode impossible.
        QFile redFile(red + QStringLiteral("/cover.png"));
        const QDateTime modified = QFileInfo(redFile).lastModified();
        QVERIFY(redFile.open(QIODevice::ReadWrite));
        QCOMPARE(redFile.write(QByteArray(8, '\0')), 8);
        // Restore the time after the bytes reach the file, or closing would stamp it anew.
        QVERIFY(redFile.flush());
        QVERIFY(redFile.setFileTime(modified, QFileDevice::FileModificationTime));
        redFile.close();
        QCOMPARE(request(*worker, red, 44).pixel(0, 0), qRgb(255, 0, 0));
        QVERIFY(!request(*worker, blue).isNull());
        QCOMPARE(db.scalar(QStringLiteral("SELECT count(*) FROM artwork_blobs")), 2);
        const auto retained = colors(db);
        QVERIFY(retained.contains(qRgb(255, 0, 0)));
        QVERIFY(retained.contains(qRgb(0, 0, 255)));
        QVERIFY(!retained.contains(qRgb(0, 255, 0)));
        QCOMPARE(request(*worker, green).pixel(0, 0), qRgb(0, 255, 0));
    }

    // Claim: hit recency buffered within a worker turn reaches the ledger
    // without a later admission to carry it. Rejects losing those hits, which
    // would evict a just-viewed cover after a restart.
    void bufferedHitsReachTheLedger()
    {
        QTemporaryDir root;
        QVERIFY(root.isValid());
        const QString red = source(root, QStringLiteral("red"), qRgb(255, 0, 0));
        const QString green = source(root, QStringLiteral("green"), qRgb(0, 255, 0));
        const QString path = root.filePath(QStringLiteral("artwork.sqlite"));
        {
            auto worker = cache(path);
            QVERIFY(!request(*worker, red).isNull());
            QVERIFY(!request(*worker, green).isNull());
            QVERIFY(!request(*worker, red).isNull());
        }
        auto worker = cache(path);
        QVERIFY(!request(*worker, source(root, QStringLiteral("blue"), qRgb(0, 0, 255))).isNull());
        Connection db(path);
        const auto retained = colors(db);
        QVERIFY(retained.contains(qRgb(255, 0, 0)));
        QVERIFY(!retained.contains(qRgb(0, 255, 0)));
    }

    void revisionsSizesAndOversizedImagesStayBounded()
    {
        QTemporaryDir root;
        QVERIFY(root.isValid());
        const QString directory = source(root, QStringLiteral("noise"), qRgb(4, 9, 30), true);
        const QString path = root.filePath(QStringLiteral("artwork.sqlite"));
        auto worker = cache(path, 80 * 1024, 100);
        Connection db(path);
        for (int revision = 0; revision < 8; ++revision) {
            QVERIFY(!source(root, QStringLiteral("noise"), qRgb(revision, 9, 30), true).isEmpty());
            QFile file(directory + QStringLiteral("/cover.png"));
            QVERIFY(file.open(QIODevice::ReadWrite));
            QVERIFY(file.setFileTime(QDateTime::fromSecsSinceEpoch(1700000000 + revision), QFileDevice::FileModificationTime));
            file.close();
            const TestImage result = request(*worker, directory);
            QVERIFY(!result.isNull());
            QVERIFY(db.scalar(QStringLiteral("SELECT coalesce(sum(length(data)), 0) FROM artwork_blobs")) <= 80 * 1024);
            QCOMPARE(db.scalar(QStringLiteral("SELECT count(*) FROM artwork_blobs")), 1);
        }
        QCOMPARE(request(*worker, directory, 1, 256).size(), (ArtworkSize{256, 256}));
        QVERIFY(db.scalar(QStringLiteral("SELECT coalesce(sum(length(data)), 0) FROM artwork_blobs")) <= 80 * 1024);
        QCOMPARE(request(*worker, directory, 1, 128).size(), (ArtworkSize{128, 128}));
        QTRY_VERIFY_WITH_TIMEOUT(QFileInfo(path + QStringLiteral("-wal")).size() == 0, 5000);
        QVERIFY(QFileInfo(path).size() < 2 * 1024 * 1024);
    }

    // Claim: an opaque square cover is stored as an RGB PNG, and a letterboxed
    // one keeps its transparent bars. Rejects storing an alpha channel for
    // every pixel of an opaque cover, about 13% of its PNG size.
    void opaqueCoversAreStoredWithoutAlpha()
    {
        QTemporaryDir root;
        QVERIFY(root.isValid());
        const QString path = root.filePath(QStringLiteral("artwork.sqlite"));
        auto worker = cache(path, 4 * 1024 * 1024, 10);
        const QString square = source(root, QStringLiteral("square"), qRgb(20, 40, 60), true);
        const QString wide = root.filePath(QStringLiteral("wide"));
        QDir().mkpath(wide);
        TestImage banner(256, 128, false);
        banner.fill(qRgb(90, 10, 10));
        QVERIFY(banner.save(wide + QStringLiteral("/cover.png")));
        QVERIFY(!request(*worker, square).hasAlphaChannel());
        const TestImage letterboxed = request(*worker, wide);
        QCOMPARE(qAlpha(letterboxed.pixel(0, 0)), 0);
        QCOMPARE(qAlpha(letterboxed.pixel(64, 64)), 255);
        Connection db(path);
        auto query = db.db.prepare("SELECT width, data FROM artwork_blobs ORDER BY rowid");
        QVERIFY(query.has_value());
        QList<int> colorTypes;
        while (true) {
            auto row = query->step();
            QVERIFY(row.has_value());
            if (!*row) break;
            colorTypes.append(static_cast<unsigned char>(SqlUtil::columnBytes(*query, 1).at(25)));
        }
        // PNG IHDR color type: 2 is RGB, 6 is RGB with alpha.
        QCOMPARE(colorTypes, (QList<int>{2, 6}));
    }

    // Claim: a store from before retention (or one whose conversion never
    // finished) is replaced by an empty store at open, without rewriting its
    // pages, and covers regenerate on request. Rejects converting it with a
    // VACUUM, which held the worker, and a quit, for seconds on large stores.
    void legacyCacheIsReplacedByAnEmptyStore()
    {
        QTemporaryDir root;
        QVERIFY(root.isValid());
        const QString directory = source(root, QStringLiteral("current"), qRgb(13, 29, 47));
        const QString path = root.filePath(QStringLiteral("artwork.sqlite"));
        for (const bool retentionLedger : {false, true}) {
            QFile::remove(path);
            {
                Connection db(path);
                QVERIFY(db.exec(QStringLiteral("PRAGMA auto_vacuum=NONE")));
                QVERIFY(db.exec(QStringLiteral(
                    "CREATE TABLE artwork_blobs (cache_key TEXT PRIMARY KEY, source INTEGER NOT NULL, width INTEGER, "
                    "height INTEGER, format INTEGER NOT NULL DEFAULT 0, data BLOB NOT NULL, updated_at TEXT NOT NULL)")));
                if (retentionLedger) {
                    QVERIFY(db.exec(QStringLiteral(
                        "CREATE TABLE artwork_retention (cache_key TEXT PRIMARY KEY, last_access INTEGER NOT NULL, "
                        "blob_bytes INTEGER NOT NULL) WITHOUT ROWID")));
                    QVERIFY(db.exec(QStringLiteral("PRAGMA user_version=1")));
                }
                QVERIFY(db.transaction());
                auto query = db.db.prepare("INSERT INTO artwork_blobs VALUES(?, 0, 1024, 1024, 0, zeroblob(524288), '2000-01-01')");
                QVERIFY(query.has_value());
                for (int i = 0; i < 64; ++i) {
                    query->resetAndClear();
                    SqlUtil::bindText(*query, 1, QStringLiteral("!obsolete-%1").arg(i));
                    QVERIFY(query->exec().has_value());
                }
                query->reset();
                QVERIFY(db.commit());
            }
            QVERIFY(QFileInfo(path).size() > 32 * 1024 * 1024);
            // A budget that holds every legacy cover, so nothing is pruned.
            auto worker = cache(path, {.payloadBytes = 64 * 1024 * 1024, .rows = 100, .fileBytes = 96 * 1024 * 1024});
            QVERIFY(QFileInfo(path).size() < 1024 * 1024);
            Connection db(path);
            QCOMPARE(db.scalar(QStringLiteral("PRAGMA user_version")), 1);
            QCOMPARE(db.scalar(QStringLiteral("PRAGMA auto_vacuum")), 2);
            QCOMPARE(db.scalar(QStringLiteral("SELECT count(*) FROM artwork_blobs")), 0);
            QCOMPARE(request(*worker, directory).pixel(0, 0), qRgb(13, 29, 47));
            QCOMPARE(db.scalar(QStringLiteral("SELECT count(*) FROM artwork_blobs")), 1);
        }
    }

    void failedAdmissionRollsBackEvictionAndReturnsSourceArt()
    {
        QTemporaryDir root;
        QVERIFY(root.isValid());
        const QString path = root.filePath(QStringLiteral("artwork.sqlite"));
        auto worker = cache(path);
        Connection db(path);
        QVERIFY(!request(*worker, source(root, QStringLiteral("red"), qRgb(255, 0, 0))).isNull());
        QVERIFY(!request(*worker, source(root, QStringLiteral("green"), qRgb(0, 255, 0))).isNull());
        QVERIFY(db.exec(QStringLiteral(
            "CREATE TRIGGER reject_admission BEFORE INSERT ON artwork_retention BEGIN SELECT RAISE(ABORT, 'fixture failure'); END")));
        int errorsCount = 0;
        auto errConn = worker->cacheUnavailable.connectScoped([&](std::string, std::string) { ++errorsCount; });
        const QString blue = source(root, QStringLiteral("blue"), qRgb(0, 0, 255));
        QCOMPARE(request(*worker, blue).pixel(0, 0), qRgb(0, 0, 255));
        QTRY_COMPARE(errorsCount, 1);
        QCOMPARE(db.scalar(QStringLiteral("SELECT count(*) FROM artwork_blobs")), 2);
        QCOMPARE(colors(db).size(), 2);
        QVERIFY(colors(db).contains(qRgb(255, 0, 0)));
        QVERIFY(colors(db).contains(qRgb(0, 255, 0)));
        QVERIFY(!request(*worker, blue).isNull());
        QCOMPARE(errorsCount, 1);
        QCOMPARE(db.scalar(QStringLiteral("SELECT count(*) FROM artwork_retention")), 2);
    }

    void readerSnapshotSurvivesEvictionAndReclamationRetries()
    {
        QTemporaryDir root;
        QVERIFY(root.isValid());
        const QString path = root.filePath(QStringLiteral("artwork.sqlite"));
        auto worker = cache(path, 80 * 1024, 1);
        Connection db(path);
        const QString first = source(root, QStringLiteral("first"), qRgb(1, 2, 3), true);
        QVERIFY(!request(*worker, first).isNull());
        QVERIFY(db.transaction());
        QCOMPARE(db.scalar(QStringLiteral("SELECT count(*) FROM artwork_blobs")), 1);
        const auto oldColors = colors(db);
        QVERIFY(!request(*worker, source(root, QStringLiteral("second"), qRgb(9, 8, 7), true)).isNull());
        QCOMPARE(colors(db), oldColors);
        QVERIFY(QFileInfo(path + QStringLiteral("-wal")).size() > 0);
        QVERIFY(db.commit());
        QTRY_COMPARE_WITH_TIMEOUT(QFileInfo(path + QStringLiteral("-wal")).size(), 0, 5000);
        QVERIFY(colors(db) != oldColors);
        QCOMPARE(db.scalar(QStringLiteral("SELECT count(*) FROM artwork_blobs")), 1);
    }

    // Claim: another connection's write lock delays cache writes, at open and
    // at admission, without turning persistence off. Rejects disabling the
    // cache for the run on the first SQLITE_BUSY.
    void busyWriterDelaysWritesWithoutDisablingPersistence()
    {
        QTemporaryDir root;
        QVERIFY(root.isValid());
        const QString path = root.filePath(QStringLiteral("artwork.sqlite"));
        cache(path);
        Connection writer(path);
        QVERIFY(writer.exec(QStringLiteral("BEGIN IMMEDIATE")));
        auto worker = cache(path);
        int errorsCount = 0;
        auto errConn = worker->cacheUnavailable.connectScoped([&](std::string, std::string) { ++errorsCount; });
        const QString red = source(root, QStringLiteral("red"), qRgb(255, 0, 0));
        QCOMPARE(request(*worker, red).pixel(0, 0), qRgb(255, 0, 0));
        QVERIFY(writer.exec(QStringLiteral("COMMIT")));
        QTest::qWait(1500);
        QVERIFY(writer.exec(QStringLiteral("BEGIN IMMEDIATE")));
        const QString green = source(root, QStringLiteral("green"), qRgb(0, 255, 0));
        QCOMPARE(request(*worker, green).pixel(0, 0), qRgb(0, 255, 0));
        QTest::qWait(600);
        QCOMPARE(writer.scalar(QStringLiteral("SELECT count(*) FROM artwork_blobs")), 0);
        QVERIFY(writer.exec(QStringLiteral("COMMIT")));
        QTRY_COMPARE_WITH_TIMEOUT(writer.scalar(QStringLiteral("SELECT count(*) FROM artwork_blobs")), 1, 5000);
        QVERIFY(colors(writer).contains(qRgb(0, 255, 0)));
        QVERIFY(!request(*worker, red).isNull());
        QTRY_COMPARE_WITH_TIMEOUT(writer.scalar(QStringLiteral("SELECT count(*) FROM artwork_blobs")), 2, 5000);
        QCOMPARE(errorsCount, 0);
    }

    void newerSchemaIsBypassedWithoutChanges()
    {
        QTemporaryDir root;
        QVERIFY(root.isValid());
        const QString path = root.filePath(QStringLiteral("artwork.sqlite"));
        {
            Connection db(path);
            QVERIFY(db.exec(QStringLiteral("PRAGMA user_version=9")));
            QVERIFY(db.exec(QStringLiteral("CREATE TABLE future_data(value TEXT)")));
            QVERIFY(db.exec(QStringLiteral("INSERT INTO future_data VALUES('retained')")));
        }
        auto worker = cache(path);
        QVERIFY(!request(*worker, source(root, QStringLiteral("red"), qRgb(255, 0, 0))).isNull());
        Connection db(path);
        QCOMPARE(db.scalar(QStringLiteral("PRAGMA user_version")), 9);
        QCOMPARE(db.scalar(QStringLiteral("SELECT count(*) FROM future_data")), 1);
        QCOMPARE(db.scalar(QStringLiteral("SELECT count(*) FROM sqlite_master WHERE name='artwork_blobs'")), 0);
    }

    void walPressurePausesAdmissionUntilReaderReleases()
    {
        QTemporaryDir root;
        QVERIFY(root.isValid());
        const QString path = root.filePath(QStringLiteral("artwork.sqlite"));
        auto worker = cache(path, {.payloadBytes = 80 * 1024, .rows = 1, .fileBytes = 8 * 1024 * 1024, .walBytes = 128 * 1024});
        const QString first = source(root, QStringLiteral("first"), qRgb(1, 2, 3), true);
        QVERIFY(!request(*worker, first).isNull());
        QTRY_COMPARE_WITH_TIMEOUT(QFileInfo(path + QStringLiteral("-wal")).size(), 0, 5000);
        Connection reader(path);
        QVERIFY(reader.transaction());
        QCOMPARE(reader.scalar(QStringLiteral("SELECT count(*) FROM artwork_blobs")), 1);
        QString last;
        TestImage lastImage;
        for (int i = 0; i < 6; ++i) {
            last = source(root, QStringLiteral("image-%1").arg(i), qRgb(i + 20, 8, 7), true);
            lastImage = request(*worker, last);
            QVERIFY(!lastImage.isNull());
        }
        QVERIFY(QFileInfo(path + QStringLiteral("-wal")).size() >= 128 * 1024);
        Connection observer(path);
        QVERIFY(!colors(observer).contains(lastImage.pixel(0, 0)));
        QVERIFY(reader.commit());
        QTRY_COMPARE_WITH_TIMEOUT(QFileInfo(path + QStringLiteral("-wal")).size(), 0, 5000);
        QCOMPARE(request(*worker, last).pixel(0, 0), lastImage.pixel(0, 0));
        QVERIFY(colors(observer).contains(lastImage.pixel(0, 0)));
    }


    // Claim: eviction frees pages without rewriting them. Rejects a store that
    // zeroes every evicted page through the WAL (SQLite builds with
    // SQLITE_SECURE_DELETE), doubling eviction writes and filling the WAL a
    // reader has pinned with zeros.
    void evictionDoesNotRewriteEvictedPages()
    {
        QTemporaryDir root;
        QVERIFY(root.isValid());
        const QString path = root.filePath(QStringLiteral("artwork.sqlite"));
        cache(path);
        Connection pin(path);
        QVERIFY(seed(pin, 32, 32));
        QVERIFY(pin.transaction());
        QCOMPARE(pin.scalar(QStringLiteral("SELECT count(*) FROM artwork_blobs")), 32);
        // Opening under a 4 MiB budget evicts 24 entries, 12 MiB of payload.
        auto worker = cache(path, {.payloadBytes = 8 * 524288, .rows = 100, .fileBytes = 64 * 1024 * 1024});
        Connection observer(path);
        QTRY_COMPARE_WITH_TIMEOUT(observer.scalar(QStringLiteral("SELECT count(*) FROM artwork_blobs")), 8, 5000);
        const qint64 pinnedWal = QFileInfo(path + QStringLiteral("-wal")).size();
        QVERIFY2(pinnedWal < 6 * 1024 * 1024, qPrintable(QStringLiteral("WAL %1 bytes").arg(pinnedWal)));
        QVERIFY(pin.commit());
        QTRY_VERIFY_WITH_TIMEOUT(QFileInfo(path).size() < 6 * 1024 * 1024, 10000);
    }

    // Claim: a reclamation pass frees a batch of up to 256 pages. Rejects a
    // pass that frees a single page, which a reader pinning the WAL (one
    // checkpoint retry per second) turns into a page per second.
    void reclamationFreesBatchesWhileReaderPinsWal()
    {
        QTemporaryDir root;
        QVERIFY(root.isValid());
        const QString path = root.filePath(QStringLiteral("artwork.sqlite"));
        cache(path);
        QVERIFY(fragment(path));
        Connection observer(path);
        const qint64 freePages = observer.scalar(QStringLiteral("PRAGMA freelist_count"));
        QVERIFY(freePages >= 4096);
        Connection pin(path);
        QVERIFY(pin.transaction());
        QCOMPARE(pin.scalar(QStringLiteral("SELECT count(*) FROM artwork_blobs")), 8);
        auto worker = cache(path, {.payloadBytes = 16 * 524288, .rows = 100, .fileBytes = 64 * 1024 * 1024});
        QTRY_VERIFY_WITH_TIMEOUT(observer.scalar(QStringLiteral("PRAGMA freelist_count")) <= freePages - 256, 5000);
        QVERIFY(pin.commit());
        QTRY_COMPARE_WITH_TIMEOUT(observer.scalar(QStringLiteral("PRAGMA freelist_count")), 0, 10000);
        QTRY_VERIFY_WITH_TIMEOUT(QFileInfo(path).size() < 6 * 1024 * 1024, 5000);
        QCOMPARE(observer.scalar(QStringLiteral("SELECT count(*) FROM artwork_blobs")), 8);
    }

    // Claim: reclamation honors the WAL brake like admission does. Rejects a
    // worker that keeps relocating pages into a WAL a reader has pinned.
    void reclamationPausesWhileWalIsOverBrake()
    {
        QTemporaryDir root;
        QVERIFY(root.isValid());
        const QString path = root.filePath(QStringLiteral("artwork.sqlite"));
        cache(path);
        QVERIFY(fragment(path));
        Connection observer(path);
        const qint64 freePages = observer.scalar(QStringLiteral("PRAGMA freelist_count"));
        Connection pin(path);
        QVERIFY(pin.transaction());
        QCOMPARE(pin.scalar(QStringLiteral("SELECT count(*) FROM artwork_blobs")), 8);
        constexpr qint64 brake = 512 * 1024;
        auto worker = cache(path, {.payloadBytes = 16 * 524288, .rows = 100, .fileBytes = 64 * 1024 * 1024, .walBytes = brake});
        // Checkpoint retries come once a second; three give an unbraked worker three more passes.
        QTest::qWait(3500);
        // The first pass starts below the brake and may cross it by its own 256 pages.
        const qint64 pinnedWal = QFileInfo(path + QStringLiteral("-wal")).size();
        QVERIFY2(pinnedWal < brake + 1536 * 1024, qPrintable(QStringLiteral("WAL %1 bytes").arg(pinnedWal)));
        QVERIFY(observer.scalar(QStringLiteral("PRAGMA freelist_count")) > freePages - 512);
        QVERIFY(pin.commit());
        QTRY_COMPARE_WITH_TIMEOUT(observer.scalar(QStringLiteral("PRAGMA freelist_count")), 0, 10000);
        QTRY_COMPARE_WITH_TIMEOUT(QFileInfo(path + QStringLiteral("-wal")).size(), 0, 5000);
    }

    // Claim: a payload budget derives the other limits: the main file may
    // reach 1.5 times it, and rows are capped at one per 8 KiB of it, never
    // below 4,096.
    void budgetDerivesFileAndRowLimits()
    {
        const auto large = ArtworkRetentionLimits::forBudget(512LL * 1024 * 1024);
        QCOMPARE(large.payloadBytes, 512LL * 1024 * 1024);
        QCOMPARE(large.fileBytes, 768LL * 1024 * 1024);
        QCOMPARE(large.rows, 65536);
        const auto small = ArtworkRetentionLimits::forBudget(1024 * 1024);
        QCOMPARE(small.rows, 4096);
        QCOMPARE(small.fileBytes, 16LL * 1024 * 1024);
    }

    // Claim: without a user budget the cache enforces the recommendation for
    // the library it is told about, and a user budget overrides it. Rejects a
    // fixed built-in budget and an ignored user setting.
    void budgetFollowsRecommendationUnlessSet()
    {
        QTemporaryDir root;
        QVERIFY(root.isValid());
        const QString path = root.filePath(QStringLiteral("artwork.sqlite"));
        CachePtr worker(new ArtworkCache(path.toStdString()));
        QVector<ArtworkCacheUsage> usage;
        auto usageConn = worker->usageChanged.connectScoped([&](ArtworkCacheUsage u) { usage.push_back(std::move(u)); });
        worker->setBudgetInputs({.albumCount = 1000, .gridSize = 192, .nowPlayingSize = 1024});
        auto latest = [&] { return usage.last(); };
        QTRY_VERIFY_WITH_TIMEOUT(!usage.isEmpty() && latest().budgetBytes > 0, 5000);
        const ArtworkSizing::Recommendation expected = ArtworkSizing::recommendBudget(
            {.albumCount = 1000, .gridSize = 192, .nowPlayingSize = 1024});
        QCOMPARE(latest().recommendation.unboundedBytes, expected.unboundedBytes);
        QCOMPARE(latest().budgetBytes, latest().recommendation.bytes);
        QVERIFY(latest().budgetBytes > 0);
        worker->setBudgetInputs({.albumCount = 1000, .gridSize = 192, .nowPlayingSize = 1024,
                                 .userBudgetBytes = 3 * 1024 * 1024});
        QTRY_COMPARE_WITH_TIMEOUT(latest().budgetBytes, 3LL * 1024 * 1024, 5000);
        QCOMPARE(latest().recommendation.unboundedBytes, expected.unboundedBytes);
    }

    // Claim: nothing is evicted before the budget is known, and a lowered
    // budget is enforced on the following maintenance turns, oldest first,
    // even when the file already exceeds the lowered file cap, and the freed
    // pages are returned. Rejects evicting against a placeholder at startup,
    // a budget change that waits for a restart or an admission, and a trim
    // that the oversized file blocks.
    void loweredBudgetTrimsOldestOnMaintenance()
    {
        QTemporaryDir root;
        QVERIFY(root.isValid());
        const QString path = root.filePath(QStringLiteral("artwork.sqlite"));
        cache(path, ArtworkRetentionLimits::forBudget(64 * 1024 * 1024));
        {
            Connection db(path);
            QVERIFY(seed(db, 512, 0, 65536, 65536));
        }
        QVERIFY(QFileInfo(path).size() > 32 * 1024 * 1024);
        CachePtr worker(new ArtworkCache(path.toStdString()));
        waitInitialized(*worker);
        Connection db(path);
        QTest::qWait(300);
        QCOMPARE(db.scalar(QStringLiteral("SELECT count(*) FROM artwork_blobs")), 512);
        const ArtworkBudgetInputs inputs{.albumCount = 10, .gridSize = 192, .nowPlayingSize = 1024,
                                         .userBudgetBytes = 64 * 1024 * 1024};
        worker->setBudgetInputs(inputs);
        QTest::qWait(300);
        QCOMPARE(db.scalar(QStringLiteral("SELECT count(*) FROM artwork_blobs")), 512);
        ArtworkBudgetInputs lowered = inputs;
        lowered.userBudgetBytes = 4 * 1024 * 1024;
        worker->setBudgetInputs(lowered);
        QTRY_COMPARE_WITH_TIMEOUT(db.scalar(QStringLiteral("SELECT count(*) FROM artwork_blobs")), 64, 10000);
        QCOMPARE(db.scalar(QStringLiteral("SELECT sum(blob_bytes) FROM artwork_retention")), 4LL * 1024 * 1024);
        QCOMPARE(db.scalar(QStringLiteral("SELECT count(*) FROM artwork_blobs WHERE cache_key = '%1'").arg(entryKey(447))), 0);
        QCOMPARE(db.scalar(QStringLiteral("SELECT count(*) FROM artwork_blobs WHERE cache_key = '%1'").arg(entryKey(448))), 1);
        QTRY_VERIFY_WITH_TIMEOUT(QFileInfo(path).size() < 8 * 1024 * 1024, 10000);
        QCOMPARE(request(*worker, source(root, QStringLiteral("red"), qRgb(255, 0, 0))).pixel(0, 0), qRgb(255, 0, 0));
        QCOMPARE(db.scalar(QStringLiteral("SELECT count(*) FROM artwork_blobs WHERE cache_key = '%1'").arg(entryKey(448))), 0);
    }

    // Claim: once a non-busy SQLite error disables persistence, maintenance and
    // budget changes stop touching the database, never spin, and still serve
    // decoded source art.
    void disabledPersistenceStopsMaintenanceAndDoesNotWriteOrSpin()
    {
        QTemporaryDir root;
        QVERIFY(root.isValid());
        const QString red = source(root, QStringLiteral("red"), qRgb(255, 0, 0));
        const QString green = source(root, QStringLiteral("green"), qRgb(0, 255, 0));
        const QString blue = source(root, QStringLiteral("blue"), qRgb(0, 0, 255));

        // Init-time non-busy failure after open succeeds (read-only schema-v1 store).
        if (::geteuid() != 0) {
            const QString roPath = root.filePath(QStringLiteral("readonly-init.sqlite"));
            {
                auto setup = cache(roPath, 4 * 1024 * 1024, 10);
                QVERIFY(!request(*setup, red).isNull());
            }
            QTRY_COMPARE_WITH_TIMEOUT(QFileInfo(roPath + QStringLiteral("-wal")).size(), 0, 5000);
            QVERIFY(QFile::setPermissions(roPath, QFileDevice::ReadOwner));
            const auto restorePerms = qScopeGuard([&] {
                QFile::setPermissions(roPath, QFileDevice::ReadOwner | QFileDevice::WriteOwner);
            });
            CachePtr worker(new ArtworkCache(roPath.toStdString()));
            int errorsCount = 0;
            auto errConn = worker->cacheUnavailable.connectScoped([&](std::string, std::string) { ++errorsCount; });
            QTRY_COMPARE_WITH_TIMEOUT(errorsCount, 1, 5000);
            worker->setBudgetInputs({.albumCount = 10, .gridSize = 128, .nowPlayingSize = 256,
                                     .userBudgetBytes = 2 * 1024 * 1024});
            QVector<ArtworkCacheUsage> usage;
            auto usageConn = worker->usageChanged.connectScoped([&](ArtworkCacheUsage u) { usage.push_back(std::move(u)); });
            worker->requestUsage();
            QTRY_VERIFY_WITH_TIMEOUT(!usage.isEmpty(), 5000);
            QCOMPARE(usage.last().persistent, false);
            QCOMPARE(request(*worker, green).pixel(0, 0), qRgb(0, 255, 0));
            QTest::qWait(200);
            QCOMPARE(errorsCount, 1);
            // Worker remains responsive (no 0 ms maintenance spin) and closes cleanly.
            usage.clear();
            worker->requestUsage();
            QTRY_VERIFY_WITH_TIMEOUT(!usage.isEmpty(), 5000);
            QCOMPARE(usage.last().persistent, false);
        }

        // Runtime non-busy failure while free pages remain pending reclamation.
        const QString path = root.filePath(QStringLiteral("runtime-disabled.sqlite"));
        auto worker = cache(path, {.payloadBytes = 16 * 524288, .rows = 100, .fileBytes = 64 * 1024 * 1024});
        QTRY_COMPARE_WITH_TIMEOUT(QFileInfo(path + QStringLiteral("-wal")).size(), 0, 5000);
        QVERIFY(fragment(path));
        Connection db(path);
        const qint64 freeBefore = db.scalar(QStringLiteral("PRAGMA freelist_count"));
        QVERIFY(freeBefore >= 4096);
        QVERIFY(db.exec(QStringLiteral(
            "CREATE TRIGGER reject_runtime BEFORE INSERT ON artwork_retention "
            "BEGIN SELECT RAISE(ABORT, 'runtime failure'); END")));
        int errorsCount = 0;
        auto errConn = worker->cacheUnavailable.connectScoped([&](std::string, std::string) { ++errorsCount; });
        QCOMPARE(request(*worker, blue).pixel(0, 0), qRgb(0, 0, 255));
        QTRY_COMPARE_WITH_TIMEOUT(errorsCount, 1, 5000);
        const qint64 freeAfterDisable = db.scalar(QStringLiteral("PRAGMA freelist_count"));
        QCOMPARE(freeAfterDisable, freeBefore);
        worker->setBudgetInputs({.albumCount = 10, .gridSize = 128, .nowPlayingSize = 256,
                                 .userBudgetBytes = 524288});
        QTest::qWait(300);
        QCOMPARE(db.scalar(QStringLiteral("PRAGMA freelist_count")), freeAfterDisable);
        QCOMPARE(db.scalar(QStringLiteral("SELECT count(*) FROM artwork_blobs")), 8);
        QVector<ArtworkCacheUsage> usage;
        auto usageConn = worker->usageChanged.connectScoped([&](ArtworkCacheUsage u) { usage.push_back(std::move(u)); });
        worker->requestUsage();
        QTRY_VERIFY_WITH_TIMEOUT(!usage.isEmpty(), 5000);
        QCOMPARE(usage.last().persistent, false);
        QCOMPARE(errorsCount, 1);
    }

    // Claim: two open workers sharing one cache file refresh retention totals
    // under the write lock after external commits and enforce row and byte limits.
    void twoWorkersSharingOneCacheEnforceRetentionLimit()
    {
        QTemporaryDir root;
        QVERIFY(root.isValid());
        const QString red = source(root, QStringLiteral("red"), qRgb(255, 0, 0));
        const QString green = source(root, QStringLiteral("green"), qRgb(0, 255, 0));
        const QString blue = source(root, QStringLiteral("blue"), qRgb(0, 0, 255));

        const QString rowPath = root.filePath(QStringLiteral("shared-rows.sqlite"));
        const ArtworkRetentionLimits oneRow{.payloadBytes = 4 * 1024 * 1024, .rows = 1, .fileBytes = 8 * 1024 * 1024};
        auto workerA = cache(rowPath, oneRow);
        auto workerB = cache(rowPath, oneRow);
        Connection db(rowPath);

        QCOMPARE(request(*workerA, red).pixel(0, 0), qRgb(255, 0, 0));
        QCOMPARE(db.scalar(QStringLiteral("SELECT count(*) FROM artwork_retention")), 1);
        QCOMPARE(db.scalar(QStringLiteral("SELECT count(*) FROM artwork_blobs")), 1);
        QCOMPARE(colors(db), (QList<QRgb>{qRgb(255, 0, 0)}));
        const qint64 accessAfterA = db.scalar(QStringLiteral("SELECT max(last_access) FROM artwork_retention"));

        QCOMPARE(request(*workerB, green).pixel(0, 0), qRgb(0, 255, 0));
        QCOMPARE(db.scalar(QStringLiteral("SELECT count(*) FROM artwork_retention")), 1);
        QCOMPARE(db.scalar(QStringLiteral("SELECT count(*) FROM artwork_blobs")), 1);
        QCOMPARE(colors(db), (QList<QRgb>{qRgb(0, 255, 0)}));
        const qint64 accessAfterB = db.scalar(QStringLiteral("SELECT max(last_access) FROM artwork_retention"));
        QVERIFY(accessAfterB > accessAfterA);

        QCOMPARE(request(*workerA, blue).pixel(0, 0), qRgb(0, 0, 255));
        QCOMPARE(db.scalar(QStringLiteral("SELECT count(*) FROM artwork_retention")), 1);
        QCOMPARE(db.scalar(QStringLiteral("SELECT count(*) FROM artwork_blobs")), 1);
        QCOMPARE(colors(db), (QList<QRgb>{qRgb(0, 0, 255)}));
        QVERIFY(db.scalar(QStringLiteral("SELECT max(last_access) FROM artwork_retention")) > accessAfterB);

        const QString bytePath = root.filePath(QStringLiteral("shared-bytes.sqlite"));
        const QString noiseA = source(root, QStringLiteral("noise-a"), qRgb(11, 22, 33), true);
        const QString noiseB = source(root, QStringLiteral("noise-b"), qRgb(44, 55, 66), true);
        const ArtworkRetentionLimits byteCap{.payloadBytes = 80 * 1024, .rows = 100, .fileBytes = 8 * 1024 * 1024};
        auto workerC = cache(bytePath, byteCap);
        auto workerD = cache(bytePath, byteCap);
        Connection byteDb(bytePath);
        QVERIFY(!request(*workerC, noiseA).isNull());
        QVERIFY(!request(*workerD, noiseB).isNull());
        QCOMPARE(byteDb.scalar(QStringLiteral("SELECT count(*) FROM artwork_retention")), 1);
        QVERIFY(byteDb.scalar(QStringLiteral("SELECT coalesce(sum(blob_bytes), 0) FROM artwork_retention")) <= 80 * 1024);
    }

    void nativePngVariantsAndBounds()
    {
        // 8-bit grayscale
        {
            QByteArray gray(4 * 4, static_cast<char>(120));
            const QByteArray png = encodeTestPng(4, 4, 8, PNG_COLOR_TYPE_GRAY, PNG_INTERLACE_NONE, gray);
            QCOMPARE(ArtworkCodec::decodePngSize(asBytes(png)), std::optional<ArtworkSize>(ArtworkSize{4, 4}));
            const ArtworkImage img = ArtworkCodec::decodeBytes(asBytes(png), 128);
            QCOMPARE(img.format, ArtworkImage::Format::Rgb888);
            QCOMPARE(img.size(), (ArtworkSize{4, 4}));
            QCOMPARE(static_cast<uchar>(img.pixels.at(0)), uchar(120));
            QCOMPARE(static_cast<uchar>(img.pixels.at(1)), uchar(120));
            QCOMPARE(static_cast<uchar>(img.pixels.at(2)), uchar(120));
        }

        // Palette with tRNS alpha
        {
            const QList<png_color> pal{{200, 50, 25}, {10, 20, 30}};
            const QByteArray trns("\x80\xff", 2);
            QByteArray idx(4 * 4, '\0');
            idx[1] = '\x01';
            const QByteArray png = encodeTestPng(4, 4, 8, PNG_COLOR_TYPE_PALETTE, PNG_INTERLACE_NONE, idx, pal, trns);
            const ArtworkImage img = ArtworkCodec::decodeBytes(asBytes(png), 128);
            QCOMPARE(img.format, ArtworkImage::Format::Rgba8888);
            QCOMPARE(static_cast<uchar>(img.pixels.at(0)), uchar(200));
            QCOMPARE(static_cast<uchar>(img.pixels.at(1)), uchar(50));
            QCOMPARE(static_cast<uchar>(img.pixels.at(2)), uchar(25));
            QCOMPARE(static_cast<uchar>(img.pixels.at(3)), uchar(128));
            QCOMPARE(static_cast<uchar>(img.pixels.at(7)), uchar(255));
        }

        // 16-bit RGB stripped to 8-bit and Adam7 interlaced
        {
            QByteArray rgb16(4 * 4 * 6, '\0');
            for (int i = 0; i < 16; ++i) {
                rgb16[i * 6 + 0] = static_cast<char>(0xaa);
                rgb16[i * 6 + 1] = static_cast<char>(0xaa);
                rgb16[i * 6 + 2] = static_cast<char>(0x44);
                rgb16[i * 6 + 3] = static_cast<char>(0x44);
                rgb16[i * 6 + 4] = static_cast<char>(0x11);
                rgb16[i * 6 + 5] = static_cast<char>(0x11);
            }
            const QByteArray png = encodeTestPng(4, 4, 16, PNG_COLOR_TYPE_RGB, PNG_INTERLACE_ADAM7, rgb16);
            const ArtworkImage img = ArtworkCodec::decodePng(asBytes(png));
            QCOMPARE(img.format, ArtworkImage::Format::Rgb888);
            QCOMPARE(img.size(), (ArtworkSize{4, 4}));
            QCOMPARE(static_cast<uchar>(img.pixels.at(0)), uchar(0xaa));
            QCOMPARE(static_cast<uchar>(img.pixels.at(1)), uchar(0x44));
            QCOMPARE(static_cast<uchar>(img.pixels.at(2)), uchar(0x11));
        }

        // Decompression bomb header (30000x30000) and truncated PNG fail cleanly.
        {
            QByteArray bomb = toQBytes(ArtworkCodec::encodePng(
                ArtworkImage{4, 4, ArtworkImage::Format::Rgb888, std::vector<std::uint8_t>(4 * 4 * 3, 0x40)}));
            QVERIFY(bomb.size() >= 33);
            qToBigEndian<quint32>(30000U, bomb.data() + 16);
            qToBigEndian<quint32>(30000U, bomb.data() + 20);
            QCOMPARE(ArtworkCodec::decodePngSize(asBytes(bomb)), std::optional<ArtworkSize>(ArtworkSize{30000, 30000}));
            QVERIFY(ArtworkCodec::decodePng(asBytes(bomb)).isNull());
            QVERIFY(ArtworkCodec::decodePng(asBytes(bomb.left(20))).isNull());
        }
    }

    void nativeJpegDecodesRgbGrayscaleCmykAndDownscales()
    {
        // Oversized 1024x1024 RGB JPEG downscales cleanly via DCT scale_num/8.
        {
            QByteArray rgb(1024 * 1024 * 3, '\0');
            for (qsizetype i = 0; i < 1024 * 1024; ++i) {
                rgb[i * 3 + 0] = static_cast<char>(200);
                rgb[i * 3 + 1] = static_cast<char>(60);
                rgb[i * 3 + 2] = static_cast<char>(30);
            }
            const QByteArray jpg = encodeTestJpeg(1024, 1024, JCS_RGB, 3, rgb);
            const ArtworkImage img = ArtworkCodec::decodeBytes(asBytes(jpg), 128);
            QVERIFY(!img.isNull());
            QCOMPARE(img.format, ArtworkImage::Format::Rgb888);
            QCOMPARE(img.size(), (ArtworkSize{128, 128}));
            QVERIFY(std::abs(int(static_cast<uchar>(img.pixels.at(0))) - 200) <= 3);
            QVERIFY(std::abs(int(static_cast<uchar>(img.pixels.at(1))) - 60) <= 3);
            QVERIFY(std::abs(int(static_cast<uchar>(img.pixels.at(2))) - 30) <= 3);
        }

        // Grayscale JPEG
        {
            QByteArray gray(32 * 32, static_cast<char>(140));
            const QByteArray jpg = encodeTestJpeg(32, 32, JCS_GRAYSCALE, 1, gray);
            const ArtworkImage img = ArtworkCodec::decodeBytes(asBytes(jpg), 128);
            QVERIFY(!img.isNull());
            QCOMPARE(img.format, ArtworkImage::Format::Rgb888);
            QCOMPARE(img.size(), (ArtworkSize{32, 32}));
            QVERIFY(std::abs(int(static_cast<uchar>(img.pixels.at(0))) - 140) <= 3);
            QCOMPARE(img.pixels.at(0), img.pixels.at(1));
            QCOMPARE(img.pixels.at(1), img.pixels.at(2));
        }

        // CMYK JPEG (Adobe-convention inverted CMYK: C=255, M=0, Y=0, K=255 -> pure red)
        {
            QByteArray cmyk(32 * 32 * 4, '\0');
            for (qsizetype i = 0; i < 32 * 32; ++i) {
                cmyk[i * 4 + 0] = static_cast<char>(255);
                cmyk[i * 4 + 1] = static_cast<char>(0);
                cmyk[i * 4 + 2] = static_cast<char>(0);
                cmyk[i * 4 + 3] = static_cast<char>(255);
            }
            const QByteArray jpg = encodeTestJpeg(32, 32, JCS_CMYK, 4, cmyk);
            const ArtworkImage img = ArtworkCodec::decodeBytes(asBytes(jpg), 128);
            QVERIFY(!img.isNull());
            QCOMPARE(img.format, ArtworkImage::Format::Rgb888);
            QVERIFY(static_cast<uchar>(img.pixels.at(0)) >= 250);
            QVERIFY(static_cast<uchar>(img.pixels.at(1)) <= 5);
            QVERIFY(static_cast<uchar>(img.pixels.at(2)) <= 5);
        }

        // Corrupt JPEG recovers cleanly via setjmp without aborting.
        QVERIFY(ArtworkCodec::decodeBytes(asBytes(QByteArray("\xff\xd8\xff\xe0\x00\x04" "bad", 9)), 128).isNull());
    }

    void nativeBmpDecodes24And32BitTopDownAndBottomUp()
    {
        const QList<TestColor> rows{TestColor(220, 10, 20, 255), TestColor(10, 210, 30, 128), TestColor(20, 30, 230, 255)};

        for (const bool topDown : {false, true}) {
            const QByteArray bmp24 = makeTestBmp(5, 3, 24, topDown, rows);
            const ArtworkImage img24 = ArtworkCodec::decodeBytes(asBytes(bmp24), 128);
            QVERIFY(!img24.isNull());
            QCOMPARE(img24.format, ArtworkImage::Format::Rgb888);
            QCOMPARE(img24.size(), (ArtworkSize{5, 3}));
            // Top row (y=0) must match rows[0], bottom row (y=2) must match rows[2].
            QCOMPARE(static_cast<uchar>(img24.pixels.at(0)), uchar(220));
            QCOMPARE(static_cast<uchar>(img24.pixels.at(1)), uchar(10));
            QCOMPARE(static_cast<uchar>(img24.pixels.at(2)), uchar(20));
            const std::size_t row2 = 2 * static_cast<std::size_t>(img24.stride());
            QCOMPARE(static_cast<uchar>(img24.pixels.at(row2 + 0)), uchar(20));
            QCOMPARE(static_cast<uchar>(img24.pixels.at(row2 + 1)), uchar(30));
            QCOMPARE(static_cast<uchar>(img24.pixels.at(row2 + 2)), uchar(230));

            const QByteArray bmp32 = makeTestBmp(5, 3, 32, topDown, rows);
            const ArtworkImage img32 = ArtworkCodec::decodeBytes(asBytes(bmp32), 128);
            QVERIFY(!img32.isNull());
            QCOMPARE(img32.format, ArtworkImage::Format::Rgba8888);
            QCOMPARE(img32.size(), (ArtworkSize{5, 3}));
            const std::size_t row1 = static_cast<std::size_t>(img32.stride());
            QCOMPARE(static_cast<uchar>(img32.pixels.at(row1 + 0)), uchar(10));
            QCOMPARE(static_cast<uchar>(img32.pixels.at(row1 + 1)), uchar(210));
            QCOMPARE(static_cast<uchar>(img32.pixels.at(row1 + 2)), uchar(30));
            QCOMPARE(static_cast<uchar>(img32.pixels.at(row1 + 3)), uchar(128));
        }

        // Standard 32-bit BI_RGB XRGB (all alpha bytes zero) decodes opaque Rgb888.
        const QList<TestColor> xrgbRows{TestColor(11, 22, 33, 0), TestColor(44, 55, 66, 0)};
        const ArtworkImage xrgb = ArtworkCodec::decodeBytes(asBytes(makeTestBmp(4, 2, 32, false, xrgbRows)), 128);
        QVERIFY(!xrgb.isNull());
        QCOMPARE(xrgb.format, ArtworkImage::Format::Rgb888);
        QCOMPARE(static_cast<uchar>(xrgb.pixels.at(0)), uchar(11));
        QCOMPARE(static_cast<uchar>(xrgb.pixels.at(1)), uchar(22));
        QCOMPARE(static_cast<uchar>(xrgb.pixels.at(2)), uchar(33));
    }

    void nativeWebpJxlTiffGifDecodeEndToEnd()
    {
        QTemporaryDir root;
        QVERIFY(root.isValid());
        const QString dbPath = root.filePath(QStringLiteral("artwork.sqlite"));
        auto worker = cache(dbPath, 4 * 1024 * 1024, 20);
        const auto hasExt = [](const char *ext) {
            const auto exts = ArtworkCodec::supportedImageExtensions();
            return std::find(exts.begin(), exts.end(), std::string(ext)) != exts.end();
        };

#ifdef MUZAITEN_HAVE_WEBP
        QVERIFY(hasExt("webp"));
        {
            // Oversized 512x512 RGB WebP scales via WebPDecoderOptions::use_scaling.
            QByteArray rgb(512 * 512 * 3, '\0');
            for (qsizetype i = 0; i < 512 * 512; ++i) {
                rgb[i * 3 + 0] = static_cast<char>(35);
                rgb[i * 3 + 1] = static_cast<char>(145);
                rgb[i * 3 + 2] = static_cast<char>(215);
            }
            uint8_t *encoded = nullptr;
            const size_t encodedSize = WebPEncodeLosslessRGB(
                reinterpret_cast<const uint8_t *>(rgb.constData()), 512, 512, 512 * 3, &encoded);
            QVERIFY(encoded != nullptr && encodedSize > 0);
            const auto freeWebp = qScopeGuard([&] { WebPFree(encoded); });
            const QByteArrayView view(reinterpret_cast<const char *>(encoded), static_cast<qsizetype>(encodedSize));
            const ArtworkImage scaled = ArtworkCodec::decodeBytes(asBytes(view), 128);
            QCOMPARE(scaled.format, ArtworkImage::Format::Rgb888);
            QCOMPARE(scaled.size(), (ArtworkSize{128, 128}));
            QCOMPARE(static_cast<uchar>(scaled.pixels.at(0)), uchar(35));
            QCOMPARE(static_cast<uchar>(scaled.pixels.at(1)), uchar(145));
            QCOMPARE(static_cast<uchar>(scaled.pixels.at(2)), uchar(215));

            // Folder-art discovery and caching for cover.webp.
            const QString webpDir = root.filePath(QStringLiteral("webp-album"));
            QVERIFY(QDir().mkpath(webpDir));
            QFile f(webpDir + QStringLiteral("/cover.webp"));
            QVERIFY(f.open(QIODevice::WriteOnly));
            QCOMPARE(f.write(view.data(), view.size()), view.size());
            f.close();
            const TestImage fetched = request(*worker, webpDir, 1, 128);
            QCOMPARE(fetched.size(), (ArtworkSize{128, 128}));
            QCOMPARE(fetched.pixel(64, 64), qRgb(35, 145, 215));
        }
#endif

#ifdef MUZAITEN_HAVE_JXL
        QVERIFY(hasExt("jxl"));
        {
            QByteArray rgba(16 * 16 * 4, '\0');
            for (qsizetype i = 0; i < 16 * 16; ++i) {
                rgba[i * 4 + 0] = static_cast<char>(180);
                rgba[i * 4 + 1] = static_cast<char>(70);
                rgba[i * 4 + 2] = static_cast<char>(240);
                rgba[i * 4 + 3] = static_cast<char>(i == 0 ? 128 : 255);
            }
            const QByteArray jxl = encodeTestJxl(16, 16, true, rgba);
            QVERIFY(!jxl.isEmpty());
            const ArtworkImage decoded = ArtworkCodec::decodeBytes(asBytes(jxl), 128);
            QCOMPARE(decoded.format, ArtworkImage::Format::Rgba8888);
            QCOMPARE(decoded.size(), (ArtworkSize{16, 16}));
            QCOMPARE(static_cast<uchar>(decoded.pixels.at(0)), uchar(180));
            QCOMPARE(static_cast<uchar>(decoded.pixels.at(1)), uchar(70));
            QCOMPARE(static_cast<uchar>(decoded.pixels.at(2)), uchar(240));
            QCOMPARE(static_cast<uchar>(decoded.pixels.at(3)), uchar(128));

            const QString jxlDir = root.filePath(QStringLiteral("jxl-album"));
            QVERIFY(QDir().mkpath(jxlDir));
            QFile f(jxlDir + QStringLiteral("/cover.jxl"));
            QVERIFY(f.open(QIODevice::WriteOnly));
            QCOMPARE(f.write(jxl), jxl.size());
            f.close();
            const TestImage fetched = request(*worker, jxlDir, 2, 128);
            QCOMPARE(fetched.size(), (ArtworkSize{128, 128}));
            QCOMPARE(fetched.pixel(64, 64), qRgba(180, 70, 240, 255));
        }
#endif

#ifdef MUZAITEN_HAVE_TIFF
        QVERIFY(hasExt("tiff"));
        {
            const QString tiffPath = root.filePath(QStringLiteral("sample.tiff"));
            TIFF *tif = TIFFOpen(QFile::encodeName(tiffPath).constData(), "w");
            QVERIFY(tif != nullptr);
            TIFFSetField(tif, TIFFTAG_IMAGEWIDTH, 8);
            TIFFSetField(tif, TIFFTAG_IMAGELENGTH, 8);
            TIFFSetField(tif, TIFFTAG_SAMPLESPERPIXEL, 4);
            TIFFSetField(tif, TIFFTAG_BITSPERSAMPLE, 8);
            TIFFSetField(tif, TIFFTAG_ORIENTATION, ORIENTATION_TOPLEFT);
            TIFFSetField(tif, TIFFTAG_PLANARCONFIG, PLANARCONFIG_CONTIG);
            TIFFSetField(tif, TIFFTAG_PHOTOMETRIC, PHOTOMETRIC_RGB);
            const uint16_t extra = EXTRASAMPLE_UNASSALPHA;
            TIFFSetField(tif, TIFFTAG_EXTRASAMPLES, 1, &extra);
            uchar row[8 * 4];
            for (int x = 0; x < 8; ++x) {
                row[x * 4 + 0] = 60;
                row[x * 4 + 1] = 180;
                row[x * 4 + 2] = 90;
                row[x * 4 + 3] = 255;
            }
            for (uint32_t y = 0; y < 8; ++y) {
                QCOMPARE(TIFFWriteScanline(tif, row, y, 0), 1);
            }
            TIFFClose(tif);
            const ArtworkImage decoded = ArtworkCodec::decodeFile(tiffPath.toStdString(), 128);
            QCOMPARE(decoded.format, ArtworkImage::Format::Rgba8888);
            QCOMPARE(decoded.size(), (ArtworkSize{8, 8}));
            QCOMPARE(static_cast<uchar>(decoded.pixels.at(0)), uchar(60));
            QCOMPARE(static_cast<uchar>(decoded.pixels.at(1)), uchar(180));
            QCOMPARE(static_cast<uchar>(decoded.pixels.at(2)), uchar(90));
        }
#endif

#ifdef MUZAITEN_HAVE_GIF
        QVERIFY(hasExt("gif"));
        {
            const QString gifPath = root.filePath(QStringLiteral("sample.gif"));
            int err = 0;
            GifFileType *gif = EGifOpenFileName(QFile::encodeName(gifPath).constData(), false, &err);
            QVERIFY(gif != nullptr);
            GifColorType colors[2] = {{0, 0, 0}, {240, 120, 40}};
            ColorMapObject *cmap = GifMakeMapObject(2, colors);
            QVERIFY(cmap != nullptr);
            QCOMPARE(EGifPutScreenDesc(gif, 4, 4, 1, 0, cmap), GIF_OK);
            GifByteType gce[4] = {0x01, 0, 0, 0}; // transparent index 0
            QCOMPARE(EGifPutExtension(gif, GRAPHICS_EXT_FUNC_CODE, 4, gce), GIF_OK);
            QCOMPARE(EGifPutImageDesc(gif, 0, 0, 4, 4, false, nullptr), GIF_OK);
            GifPixelType row[4] = {0, 1, 1, 1};
            for (int y = 0; y < 4; ++y) {
                QCOMPARE(EGifPutLine(gif, row, 4), GIF_OK);
            }
            GifFreeMapObject(cmap);
            QCOMPARE(EGifCloseFile(gif, &err), GIF_OK);

            const ArtworkImage decoded = ArtworkCodec::decodeFile(gifPath.toStdString(), 128);
            QCOMPARE(decoded.format, ArtworkImage::Format::Rgba8888);
            QCOMPARE(decoded.size(), (ArtworkSize{4, 4}));
            QCOMPARE(static_cast<uchar>(decoded.pixels.at(3)), uchar(0));
            QCOMPARE(static_cast<uchar>(decoded.pixels.at(4)), uchar(240));
            QCOMPARE(static_cast<uchar>(decoded.pixels.at(5)), uchar(120));
            QCOMPARE(static_cast<uchar>(decoded.pixels.at(6)), uchar(40));
            QCOMPARE(static_cast<uchar>(decoded.pixels.at(7)), uchar(255));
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
        QCOMPARE(upscaled.format, ArtworkImage::Format::Rgb888);
        QCOMPARE(upscaled.size(), (ArtworkSize{128, 128}));
        const std::vector<std::uint8_t> opaquePng = ArtworkCodec::encodePng(upscaled);
        QCOMPARE(static_cast<uchar>(opaquePng.at(25)), uchar(2));

        // Downscaling 2x2 half opaque red / half transparent black keeps pure red without dark bleed.
        ArtworkImage halfAlpha{2, 2, ArtworkImage::Format::Rgba8888, std::vector<std::uint8_t>(2 * 2 * 4, 0)};
        halfAlpha.pixels[0] = 255;
        halfAlpha.pixels[3] = 255;
        halfAlpha.pixels[8] = 255;
        halfAlpha.pixels[11] = 255;
        const ArtworkImage averaged = ArtworkCodec::squareArt(halfAlpha, 1);
        QCOMPARE(averaged.format, ArtworkImage::Format::Rgba8888);
        QCOMPARE(static_cast<uchar>(averaged.pixels.at(0)), uchar(255));
        QCOMPARE(static_cast<uchar>(averaged.pixels.at(1)), uchar(0));
        QCOMPARE(static_cast<uchar>(averaged.pixels.at(2)), uchar(0));
        QCOMPARE(static_cast<uchar>(averaged.pixels.at(3)), uchar(128));
        const std::vector<std::uint8_t> alphaPng = ArtworkCodec::encodePng(averaged);
        QCOMPARE(static_cast<uchar>(alphaPng.at(25)), uchar(6));
    }

    void requestArtworkPngServesMissHitMissingAndExtensionPng()
    {
        QTemporaryDir root;
        QVERIFY(root.isValid());
        const QString dbPath = root.filePath(QStringLiteral("artwork.sqlite"));
        const QString albumDir = source(root, QStringLiteral("png-ipc"), qRgb(70, 130, 190));
        const QString emptyDir = root.filePath(QStringLiteral("empty-dir"));
        QVERIFY(QDir().mkpath(emptyDir));
        auto worker = cache(dbPath, 4 * 1024 * 1024, 16);

        struct PngReadyItem { std::string token; std::string key; int w; int h; std::vector<std::uint8_t> png; std::uint64_t gen; };
        struct PngMissingItem { std::string token; std::uint64_t gen; };
        QVector<PngReadyItem> pngReady;
        QVector<PngMissingItem> pngMissing;
        auto pngReadyConn = worker->artworkPngReady.connectScoped(
            [&](std::string tok, std::string k, int w, int h, std::vector<std::uint8_t> p, std::uint64_t g) {
                pngReady.push_back({std::move(tok), std::move(k), w, h, std::move(p), g});
            });
        auto pngMissingConn = worker->artworkPngMissing.connectScoped(
            [&](std::string tok, std::uint64_t g) {
                pngMissing.push_back({std::move(tok), g});
            });

        // Cache miss renders, stores, and returns encoded PNG bytes.
        worker->requestArtworkPng("tok-1", albumDir.toStdString(), {}, 128, 7);
        QTRY_COMPARE_WITH_TIMEOUT(pngReady.size(), 1, 5000);
        const std::string missKey = pngReady.first().key;
        const int missW = pngReady.first().w;
        const int missH = pngReady.first().h;
        const std::vector<std::uint8_t> missPng = pngReady.first().png;
        QCOMPARE(pngReady.first().token, std::string("tok-1"));
        QCOMPARE(pngReady.first().gen, std::uint64_t(7));
        QVERIFY(!missKey.empty());
        QCOMPARE(missW, 128);
        QCOMPARE(missH, 128);
        QCOMPARE(static_cast<uchar>(missPng.at(25)), uchar(2));
        QCOMPARE(ArtworkCodec::decodePngSize(missPng), std::optional<ArtworkSize>(ArtworkSize{128, 128}));

        // Corrupt source while keeping mtime+size so only a direct PNG cache hit can succeed.
        QFile coverFile(albumDir + QStringLiteral("/cover.png"));
        const QDateTime modified = QFileInfo(coverFile).lastModified();
        QVERIFY(coverFile.open(QIODevice::ReadWrite));
        QCOMPARE(coverFile.write(QByteArray(8, '\0')), 8);
        QVERIFY(coverFile.flush());
        QVERIFY(coverFile.setFileTime(modified, QFileDevice::FileModificationTime));
        coverFile.close();

        pngReady.clear();
        worker->requestArtworkPng("tok-2", albumDir.toStdString(), {}, 128, 8);
        QTRY_COMPARE_WITH_TIMEOUT(pngReady.size(), 1, 5000);
        QCOMPARE(pngReady.first().key, missKey);
        QCOMPARE(pngReady.first().w, 128);
        QCOMPARE(pngReady.first().h, 128);
        QCOMPARE(pngReady.first().png, missPng);
        QCOMPARE(pngReady.first().gen, std::uint64_t(8));

        // Missing art emits artworkPngMissing.
        worker->requestArtworkPng("tok-3", emptyDir.toStdString(), {}, 128, 9);
        QTRY_COMPARE_WITH_TIMEOUT(pngMissing.size(), 1, 5000);
        QCOMPARE(pngMissing.first().token, std::string("tok-3"));
        QCOMPARE(pngMissing.first().gen, std::uint64_t(9));

        // Extension rendition PNG store/lookup round-trip.
        const std::string route = "route-ext-1";
        const ExtensionArtworkCacheKey extKey{"a1b2c3d4", static_cast<int>(ExtensionArtwork::Size::Row)};
        const int side = extKey.side;
        struct ExtPngItem { std::string route; std::uint64_t token; std::string key; int w; int h; std::vector<std::uint8_t> png; };
        QVector<ExtPngItem> extPngReady;
        auto extPngConn = worker->extensionRenditionPngReady.connectScoped(
            [&](std::string r, std::uint64_t tok, std::string k, int w, int h, std::vector<std::uint8_t> p) {
                extPngReady.push_back({std::move(r), tok, std::move(k), w, h, std::move(p)});
            });

        // Miss first.
        worker->lookupExtensionRenditionPng(route, 1, extKey);
        QTRY_COMPARE_WITH_TIMEOUT(extPngReady.size(), 1, 5000);
        QVERIFY(extPngReady.first().png.empty());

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
        QTRY_COMPARE_WITH_TIMEOUT(extPngReady.size(), 1, 5000);
        QCOMPARE(extPngReady.first().route, route);
        QCOMPARE(extPngReady.first().token, std::uint64_t(2));
        QCOMPARE(extPngReady.first().w, side);
        QCOMPARE(extPngReady.first().h, side);
        const std::vector<std::uint8_t> extPng = extPngReady.first().png;
        QVERIFY(!extPng.empty());
        QCOMPARE(ArtworkCodec::decodePngSize(extPng), std::optional<ArtworkSize>(ArtworkSize{side, side}));
    }
};

QTEST_GUILESS_MAIN(ArtworkCacheTest)
#include "test_artwork_cache.moc"

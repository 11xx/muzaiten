#include "artwork/ArtworkEncoder.h"
#include "artwork/ArtworkStore.h"
#include "scanner/ArtworkSizing.h"

#include <jpeglib.h>
#include <sqlite3.h>
#include <taglib/flacfile.h>
#include <taglib/flacpicture.h>

#include <atomic>
#include <cassert>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <future>
#include <iostream>
#include <mutex>
#include <string>
#include <sys/resource.h>
#include <thread>
#include <unistd.h>
#include <utime.h>
#include <vector>

namespace fs = std::filesystem;
using namespace muzaiten::artwork;

namespace {

int gFailures = 0;

#define CHECK(expr)                                                                                 \
    do {                                                                                            \
        if (!(expr)) {                                                                              \
            std::cerr << "FAIL " << __FILE__ << ":" << __LINE__ << ": " << #expr << "\n";           \
            ++gFailures;                                                                            \
            return;                                                                                 \
        }                                                                                           \
    } while (0)

struct TempDir {
    fs::path path;
    TempDir()
    {
        std::string tmpl = (fs::temp_directory_path() / "muzaiten_artwork_store_XXXXXX").string();
        std::vector<char> buf(tmpl.begin(), tmpl.end());
        buf.push_back('\0');
        char *created = ::mkdtemp(buf.data());
        assert(created != nullptr);
        path = created;
    }
    ~TempDir()
    {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
};

std::vector<std::uint8_t> makeSolidPngBytes(int w, int h, std::uint8_t r, std::uint8_t g, std::uint8_t b,
                                            std::uint8_t a = 255)
{
    RawImage img;
    img.width = w;
    img.height = h;
    if (a == 255) {
        img.format = PixelFormat::Rgb888;
        img.pixels.resize(static_cast<std::size_t>(w) * static_cast<std::size_t>(h) * 3U);
        for (std::size_t i = 0; i < static_cast<std::size_t>(w) * static_cast<std::size_t>(h); ++i) {
            img.pixels[i * 3U + 0U] = r;
            img.pixels[i * 3U + 1U] = g;
            img.pixels[i * 3U + 2U] = b;
        }
    } else {
        img.format = PixelFormat::Rgba8888;
        img.pixels.resize(static_cast<std::size_t>(w) * static_cast<std::size_t>(h) * 4U);
        for (std::size_t i = 0; i < static_cast<std::size_t>(w) * static_cast<std::size_t>(h); ++i) {
            img.pixels[i * 4U + 0U] = r;
            img.pixels[i * 4U + 1U] = g;
            img.pixels[i * 4U + 2U] = b;
            img.pixels[i * 4U + 3U] = a;
        }
    }
    return encodePng(img, 3);
}

std::vector<std::uint8_t> makeNoisyJpegBytes(int w, int h, std::uint32_t seed)
{
    RawImage img;
    img.width = w;
    img.height = h;
    img.format = PixelFormat::Rgb888;
    img.pixels.resize(static_cast<std::size_t>(w) * static_cast<std::size_t>(h) * 3U);
    std::uint32_t state = seed ? seed : 1U;
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            state = state * 1664525U + 1013904223U;
            const std::size_t idx = (static_cast<std::size_t>(y) * static_cast<std::size_t>(w)
                                     + static_cast<std::size_t>(x)) * 3U;
            img.pixels[idx + 0U] = static_cast<std::uint8_t>((state >> 24U) & 0xFFU);
            img.pixels[idx + 1U] = static_cast<std::uint8_t>(((state >> 16U) + static_cast<std::uint32_t>(x)) & 0xFFU);
            img.pixels[idx + 2U] = static_cast<std::uint8_t>(((state >> 8U) + static_cast<std::uint32_t>(y)) & 0xFFU);
        }
    }
    return encodeJpeg(img, 512, 95);
}

void writeFileBytes(const fs::path &p, const std::vector<std::uint8_t> &bytes)
{
    fs::create_directories(p.parent_path());
    std::ofstream out(p, std::ios::binary | std::ios::trunc);
    out.write(reinterpret_cast<const char *>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    out.close();
}

std::vector<std::uint8_t> readFileBytes(const fs::path &p)
{
    std::ifstream in(p, std::ios::binary | std::ios::ate);
    if (!in) return {};
    const auto sz = in.tellg();
    if (sz <= 0) return {};
    in.seekg(0, std::ios::beg);
    std::vector<std::uint8_t> buf(static_cast<std::size_t>(sz));
    in.read(reinterpret_cast<char *>(buf.data()), sz);
    return buf;
}

// Writes a minimal valid FLAC file containing a single embedded PICTURE block.
void writeFlacWithPicture(const fs::path &p, const std::vector<std::uint8_t> &imgBytes, const char *mime)
{
    // Minimal 42-byte FLAC header ("fLaC" + final STREAMINFO metadata block, 34 bytes).
    static constexpr std::uint8_t kMinFlac[42] = {
        'f', 'L', 'a', 'C',
        0x80, 0x00, 0x00, 0x22, // last-metadata-block=1, type=0 (STREAMINFO), length=34
        0x10, 0x00, 0x10, 0x00, // min/max block size = 4096
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, // min/max frame size = 0
        0x0A, 0xC4, 0x42, 0xF0, // 44100 Hz, 2ch, 16-bit
        0x00, 0x00, 0x00, 0x00, // total samples = 0
        0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 // MD5
    };
    writeFileBytes(p, std::vector<std::uint8_t>(std::begin(kMinFlac), std::end(kMinFlac)));

    TagLib::FLAC::File flac(p.c_str());
    assert(flac.isValid());
    auto *pic = new TagLib::FLAC::Picture();
    pic->setType(TagLib::FLAC::Picture::FrontCover);
    pic->setMimeType(mime);
    pic->setData(TagLib::ByteVector(reinterpret_cast<const char *>(imgBytes.data()),
                                    static_cast<unsigned int>(imgBytes.size())));
    flac.addPicture(pic);
    const bool saved = flac.save();
    assert(saved);
    (void)saved;
}

void addFlacPicture(const fs::path &p, const std::vector<std::uint8_t> &imgBytes, TagLib::FLAC::Picture::Type type)
{
    TagLib::FLAC::File flac(p.c_str());
    auto *pic = new TagLib::FLAC::Picture();
    pic->setType(type);
    pic->setMimeType("image/png");
    pic->setData(TagLib::ByteVector(reinterpret_cast<const char *>(imgBytes.data()),
                                    static_cast<unsigned int>(imgBytes.size())));
    flac.addPicture(pic);
    const bool saved = flac.save();
    assert(saved);
    (void)saved;
}

struct JpegHeaderInfo {
    bool valid = false;
    int width = 0;
    int height = 0;
    int yHSamp = 0;
    int yVSamp = 0;
    int cbHSamp = 0;
    int cbVSamp = 0;
};

JpegHeaderInfo inspectJpegHeader(const std::vector<std::uint8_t> &bytes)
{
    JpegHeaderInfo info;
    if (bytes.size() < 4 || bytes[0] != 0xFF || bytes[1] != 0xD8) return info;
    jpeg_decompress_struct cinfo{};
    jpeg_error_mgr jerr{};
    cinfo.err = jpeg_std_error(&jerr);
    jpeg_create_decompress(&cinfo);
    jpeg_mem_src(&cinfo, bytes.data(), static_cast<unsigned long>(bytes.size()));
    if (jpeg_read_header(&cinfo, TRUE) == JPEG_HEADER_OK) {
        info.valid = true;
        info.width = static_cast<int>(cinfo.image_width);
        info.height = static_cast<int>(cinfo.image_height);
        if (cinfo.num_components >= 3 && cinfo.comp_info != nullptr) {
            info.yHSamp = cinfo.comp_info[0].h_samp_factor;
            info.yVSamp = cinfo.comp_info[0].v_samp_factor;
            info.cbHSamp = cinfo.comp_info[1].h_samp_factor;
            info.cbVSamp = cinfo.comp_info[1].v_samp_factor;
        }
    }
    jpeg_destroy_decompress(&cinfo);
    return info;
}

ResolveResult resolveLocalSync(ArtworkStore &store, const std::string &dir, const std::string &file,
                               int px, bool allow1024 = false, bool forceCheck = false, bool readBytes = false)
{
    std::promise<ResolveResult> prom;
    auto fut = prom.get_future();
    store.resolveLocalAsync(dir, file, px, allow1024, Priority::Viewport, forceCheck, readBytes,
                            [&prom](ResolveResult r) { prom.set_value(std::move(r)); });
    return fut.get();
}

ResolveResult lookupExtSync(ArtworkStore &store, const std::string &ext, const std::string &conn,
                            const std::string &ref, const std::string &sha, int px, bool allow1024 = false)
{
    std::promise<ResolveResult> prom;
    auto fut = prom.get_future();
    store.lookupExtensionAsync(ext, conn, ref, sha, px, allow1024, Priority::Viewport, false,
                               [&prom](ResolveResult r) { prom.set_value(std::move(r)); });
    return fut.get();
}

ResolveResult ingestExtSync(ArtworkStore &store, const std::string &ext, const std::string &conn,
                            const std::string &ref, std::vector<std::uint8_t> raw,
                            const std::string &sha, int px, bool allow1024 = false,
                            const std::string &subjectUri = {}, bool subjectProvisional = false,
                            const std::string &subjectConnectionId = {})
{
    std::promise<ResolveResult> prom;
    auto fut = prom.get_future();
    store.ingestExtensionBytesAsync(ext, conn, ref, std::move(raw), sha, px, allow1024, Priority::Viewport, false,
                                    [&prom](ResolveResult r) { prom.set_value(std::move(r)); },
                                    subjectUri, subjectProvisional, subjectConnectionId);
    return fut.get();
}

// 1. Canonical tier selector tests.
void testCanonicalTiers()
{
    CHECK(ArtworkSizing::kMinCoverSize == 64);
    CHECK(ArtworkSizing::canonicalTier(16, false) == 64);
    CHECK(ArtworkSizing::canonicalTier(64, false) == 64);
    CHECK(ArtworkSizing::canonicalTier(65, false) == 128);
    CHECK(ArtworkSizing::canonicalTier(128, false) == 128);
    CHECK(ArtworkSizing::canonicalTier(200, false) == 256);
    CHECK(ArtworkSizing::canonicalTier(256, false) == 256);
    CHECK(ArtworkSizing::canonicalTier(384, false) == 512);
    CHECK(ArtworkSizing::canonicalTier(512, false) == 512);
    CHECK(ArtworkSizing::canonicalTier(800, false) == 512);
    CHECK(ArtworkSizing::canonicalTier(1024, false) == 512);
    CHECK(ArtworkSizing::canonicalTier(513, true) == 1024);
    CHECK(ArtworkSizing::canonicalTier(1024, true) == 1024);
    CHECK(ArtworkSizing::canonicalTier(2048, true) == 1024);
    std::cout << "PASS testCanonicalTiers\n";
}

// 2. Source-byte SHA-256 dedup (folder covers + embedded FLAC tracks).
void testSourceByteSha256Dedup()
{
    TempDir tmp;
    StoreConfig cfg;
    cfg.cacheDir = (tmp.path / "cache").string();
    cfg.workerThreads = 2;
    ArtworkStore store(cfg);
    store.waitForIdle();

    const auto coverBytes = makeSolidPngBytes(512, 512, 40, 120, 200);
    const std::string expectedSha = sha256Hex(coverBytes);

    // Two distinct album directories with identical cover.png bytes.
    const fs::path albumA = tmp.path / "albumA";
    const fs::path albumB = tmp.path / "albumB";
    writeFileBytes(albumA / "cover.png", coverBytes);
    writeFileBytes(albumB / "cover.png", coverBytes);

    const auto rA = resolveLocalSync(store, albumA.string(), "", 256);
    CHECK(rA.status == ResolveStatus::Ready);
    CHECK(rA.contentId == expectedSha);
    CHECK(rA.tier == 256);
    CHECK(rA.newlyMaterialized);
    CHECK(store.stats().decodeCount == 1);

    const auto rB = resolveLocalSync(store, albumB.string(), "", 256);
    CHECK(rB.status == ResolveStatus::Ready);
    CHECK(rB.contentId == expectedSha);
    CHECK(rB.path == rA.path);
    CHECK(!rB.newlyMaterialized);
    CHECK(store.stats().decodeCount == 1); // ZERO extra decode!

    // Two distinct FLAC tracks with identical embedded PICTURE bytes in a folder without folder art.
    const auto embBytes = makeSolidPngBytes(300, 300, 180, 70, 50);
    const std::string expectedEmbSha = sha256Hex(embBytes);
    const fs::path embDir = tmp.path / "embAlbum";
    const fs::path track1 = embDir / "01.flac";
    const fs::path track2 = embDir / "02.flac";
    writeFlacWithPicture(track1, embBytes, "image/png");
    writeFlacWithPicture(track2, embBytes, "image/png");

    const auto r1 = resolveLocalSync(store, embDir.string(), track1.string(), 256);
    CHECK(r1.status == ResolveStatus::Ready);
    CHECK(r1.contentId == expectedEmbSha);
    CHECK(store.stats().decodeCount == 2);

    const auto r2 = resolveLocalSync(store, embDir.string(), track2.string(), 256);
    CHECK(r2.status == ResolveStatus::Ready);
    CHECK(r2.contentId == expectedEmbSha);
    CHECK(r2.path == r1.path);
    CHECK(store.stats().decodeCount == 2); // Track 2 deduped! ZERO extra decode!
    std::cout << "PASS testSourceByteSha256Dedup\n";
}

// A hand-written TIFF: one uncompressed strip of RGBA pixels with unassociated alpha.
void testTiffAlphaKeepsColors()
{
    if (!isSupportedImageExtension("tiff")) {
        std::cout << "SKIP testTiffAlphaKeepsColors: built without TIFF\n";
        return;
    }
    constexpr std::uint32_t kSide = 16;
    constexpr std::uint32_t kPixels = 8;
    constexpr std::uint32_t kDepths = kPixels + kSide * kSide * 4;
    constexpr std::uint32_t kDirectory = kDepths + 8;
    std::vector<std::uint8_t> tiff{'I', 'I', 42, 0};
    const auto put = [&](std::uint32_t value, int bytes) {
        for (int i = 0; i < bytes; ++i) tiff.push_back(static_cast<std::uint8_t>(value >> (8 * i)));
    };
    put(kDirectory, 4);
    for (std::uint32_t i = 0; i < kSide * kSide; ++i) tiff.insert(tiff.end(), {200, 100, 50, 128});
    for (int i = 0; i < 4; ++i) put(8, 2);
    struct Entry { std::uint32_t tag, type, count, value; };
    constexpr Entry kEntries[] = {
        {256, 4, 1, kSide}, {257, 4, 1, kSide}, {258, 3, 4, kDepths}, {259, 3, 1, 1}, {262, 3, 1, 2},
        {273, 4, 1, kPixels}, {277, 3, 1, 4}, {278, 4, 1, kSide}, {279, 4, 1, kSide * kSide * 4},
        {284, 3, 1, 1}, {338, 3, 1, 2},
    };
    put(static_cast<std::uint32_t>(std::size(kEntries)), 2);
    for (const auto &e : kEntries) {
        put(e.tag, 2);
        put(e.type, 2);
        put(e.count, 4);
        put(e.value, 4);
    }
    put(0, 4);

    const RawImage image = decodeSourceBytes(tiff);
    CHECK(image.valid() && image.format == PixelFormat::Rgba8888);
    CHECK(image.pixels[3] == 128);
    CHECK(std::abs(image.pixels[0] - 200) <= 1);
    CHECK(std::abs(image.pixels[1] - 100) <= 1);
    CHECK(std::abs(image.pixels[2] - 50) <= 1);
    std::cout << "PASS testTiffAlphaKeepsColors\n";
}

// 3. Multi-tier emission + JPEG q90 4:4:4@64/128 & 4:2:0@256 + real alpha PNG + avg_rgb.
void testMultiTierAndCodecInvariants()
{
    TempDir tmp;
    StoreConfig cfg;
    cfg.cacheDir = (tmp.path / "cache").string();
    cfg.workerThreads = 2;
    ArtworkStore store(cfg);
    store.waitForIdle();

    // Opaque cover: (R=30, G=150, B=220).
    const fs::path opaqueDir = tmp.path / "opaque";
    const auto opaqueSrc = makeSolidPngBytes(512, 512, 30, 150, 220, 255);
    writeFileBytes(opaqueDir / "cover.png", opaqueSrc);

    const auto r256 = resolveLocalSync(store, opaqueDir.string(), "", 256);
    CHECK(r256.status == ResolveStatus::Ready);
    CHECK(r256.tier == 256);
    CHECK(r256.format == RenditionFormat::Jpeg);
    CHECK(r256.opaque);
    CHECK(store.stats().decodeCount == 1);
    CHECK(store.stats().encodeCount == 3); // 256 + 128 + 64 emitted from ONE decode!

    // Check avg_rgb accuracy.
    const int avgR = static_cast<int>((r256.avgRgb >> 16U) & 0xFFU);
    const int avgG = static_cast<int>((r256.avgRgb >> 8U) & 0xFFU);
    const int avgB = static_cast<int>(r256.avgRgb & 0xFFU);
    CHECK(std::abs(avgR - 30) <= 2);
    CHECK(std::abs(avgG - 150) <= 2);
    CHECK(std::abs(avgB - 220) <= 2);

    // Verify sharded paths and exact JPEG chroma subsampling for 64, 128, 256!
    const fs::path shard = fs::path(store.storeDir()) / r256.contentId.substr(0, 2);
    const fs::path p64 = shard / (r256.contentId + "-64.jpg");
    const fs::path p128 = shard / (r256.contentId + "-128.jpg");
    const fs::path p256 = shard / (r256.contentId + "-256.jpg");
    CHECK(fs::exists(p64));
    CHECK(fs::exists(p128));
    CHECK(fs::exists(p256));

    const auto h64 = inspectJpegHeader(readFileBytes(p64));
    CHECK(h64.valid && h64.width == 64 && h64.height == 64);
    CHECK(h64.yHSamp == 1 && h64.yVSamp == 1); // 4:4:4!

    const auto h128 = inspectJpegHeader(readFileBytes(p128));
    CHECK(h128.valid && h128.width == 128 && h128.height == 128);
    CHECK(h128.yHSamp == 1 && h128.yVSamp == 1); // 4:4:4!

    const auto h256 = inspectJpegHeader(readFileBytes(p256));
    CHECK(h256.valid && h256.width == 256 && h256.height == 256);
    CHECK(h256.yHSamp == 2 && h256.yVSamp == 2); // 4:2:0!

    // Requesting 128 and 64 now hits immediately with ZERO new decode/encode!
    const auto r128 = resolveLocalSync(store, opaqueDir.string(), "", 128);
    CHECK(r128.status == ResolveStatus::Ready && r128.tier == 128 && r128.path == p128.string());
    CHECK(store.stats().decodeCount == 1);
    CHECK(store.stats().encodeCount == 3);

    // Requesting 1024 (Now Playing) decodes once and only emits missing {512, 1024} (encodeCount 3 -> 5)!
    const auto r1024 = resolveLocalSync(store, opaqueDir.string(), "", 1024, /*allow1024=*/true);
    CHECK(r1024.status == ResolveStatus::Ready && r1024.tier == 1024);
    CHECK(store.stats().decodeCount == 2);
    CHECK(store.stats().encodeCount == 5);
    const auto h1024 = inspectJpegHeader(readFileBytes(r1024.path));
    CHECK(h1024.valid && h1024.width == 1024 && h1024.height == 1024 && h1024.yHSamp == 2 && h1024.yVSamp == 2);

    // Cover with real alpha -> must emit PNG with opaque=false!
    const fs::path alphaDir = tmp.path / "alpha";
    RawImage alphaImg;
    alphaImg.width = 256;
    alphaImg.height = 256;
    alphaImg.format = PixelFormat::Rgba8888;
    alphaImg.pixels.resize(256U * 256U * 4U);
    for (int y = 0; y < 256; ++y) {
        for (int x = 0; x < 256; ++x) {
            const std::size_t off = (static_cast<std::size_t>(y) * 256U + static_cast<std::size_t>(x)) * 4U;
            if (x < 128) {
                alphaImg.pixels[off + 0] = 200;
                alphaImg.pixels[off + 1] = 40;
                alphaImg.pixels[off + 2] = 60;
                alphaImg.pixels[off + 3] = 255;
            } else {
                alphaImg.pixels[off + 0] = 0;
                alphaImg.pixels[off + 1] = 0;
                alphaImg.pixels[off + 2] = 0;
                alphaImg.pixels[off + 3] = 0;
            }
        }
    }
    writeFileBytes(alphaDir / "cover.png", encodePng(alphaImg, 3));
    const auto rAlpha = resolveLocalSync(store, alphaDir.string(), "", 128);
    CHECK(rAlpha.status == ResolveStatus::Ready);
    CHECK(rAlpha.format == RenditionFormat::Png);
    CHECK(!rAlpha.opaque);
    CHECK(rAlpha.path.ends_with("-128.png"));
    const auto pngBytes = readFileBytes(rAlpha.path);
    CHECK(pngBytes.size() >= 8 && std::memcmp(pngBytes.data(), "\x89PNG\r\n\x1a\n", 8) == 0);
    // Alpha-weighted avg_rgb must reflect the opaque left half (200, 40, 60), NOT diluted by transparent black!
    CHECK(static_cast<int>((rAlpha.avgRgb >> 16U) & 0xFFU) == 200);
    CHECK(static_cast<int>((rAlpha.avgRgb >> 8U) & 0xFFU) == 40);
    CHECK(static_cast<int>(rAlpha.avgRgb & 0xFFU) == 60);
    std::cout << "PASS testMultiTierAndCodecInvariants\n";
}

// A camera stores the picture as the sensor saw it and records which way is up.
void testJpegOrientationIsApplied()
{
    // Quadrants: red, green over blue, white. Wide enough to tell a swap of the sides.
    constexpr int kW = 96;
    constexpr int kH = 64;
    RawImage stored;
    stored.width = kW;
    stored.height = kH;
    stored.format = PixelFormat::Rgb888;
    for (int y = 0; y < kH; ++y) {
        for (int x = 0; x < kW; ++x) {
            const bool right = x >= kW / 2;
            const bool bottom = y >= kH / 2;
            stored.pixels.push_back(right == bottom ? 255 : 0);
            stored.pixels.push_back(right ? 255 : 0);
            stored.pixels.push_back(bottom ? 255 : 0);
        }
    }
    const auto plain = encodeJpeg(stored, 128, 95);
    const auto withOrientation = [&](std::uint8_t value, bool little) {
        std::vector<std::uint8_t> exif{0xFF, 0xE1, 0, 34, 'E', 'x', 'i', 'f', 0, 0};
        const std::vector<std::uint8_t> le{'I', 'I', 42, 0, 8, 0, 0, 0, 1, 0, 0x12, 0x01, 3, 0, 1, 0, 0, 0, value, 0, 0, 0,
                                           0, 0, 0, 0};
        const std::vector<std::uint8_t> be{'M', 'M', 0, 42, 0, 0, 0, 8, 0, 1, 0x01, 0x12, 0, 3, 0, 0, 0, 1, 0, value, 0, 0,
                                           0, 0, 0, 0};
        const auto &tiff = little ? le : be;
        exif.insert(exif.end(), tiff.begin(), tiff.end());
        auto jpeg = plain;
        jpeg.insert(jpeg.begin() + 2, exif.begin(), exif.end());
        return jpeg;
    };
    // Corners of the shown picture: top left, top right, bottom left, bottom right.
    const auto corners = [](const RawImage &image) {
        std::string out;
        for (const int y : {4, image.height - 5}) {
            for (const int x : {4, image.width - 5}) {
                const std::uint8_t *p = image.pixels.data() + (y * image.width + x) * 3;
                out.push_back(p[0] > 128 ? (p[1] > 128 ? 'W' : 'R') : (p[1] > 128 ? 'G' : 'B'));
            }
        }
        return out;
    };
    static constexpr const char *kShown[9] = {"", "RGBW", "GRWB", "WBGR", "BWRG", "RBGW", "BRWG", "WGBR", "GWRB"};
    for (std::uint8_t value = 1; value <= 8; ++value) {
        for (const bool little : {true, false}) {
            const RawImage image = decodeSourceBytes(withOrientation(value, little));
            CHECK(image.valid());
            CHECK(image.width == (value >= 5 ? kH : kW));
            CHECK(corners(image) == kShown[value]);
        }
    }
    CHECK(corners(decodeSourceBytes(withOrientation(9, true))) == "RGBW");
    CHECK(corners(decodeSourceBytes(plain)) == "RGBW");
    std::cout << "PASS testJpegOrientationIsApplied\n";
}

void testLocalSourceRevalidation()
{
    TempDir tmp;
    StoreConfig cfg;
    cfg.cacheDir = (tmp.path / "cache").string();
    cfg.workerThreads = 4;
    const fs::path album = tmp.path / "album";
    const fs::path sidecar = album / "cover.png";
    const auto first = makeSolidPngBytes(192, 192, 40, 100, 170);
    const auto second = makeSolidPngBytes(224, 224, 236, 83, 7);
    const auto third = makeSolidPngBytes(160, 160, 30, 120, 45);
    writeFileBytes(sidecar, first);
    const std::string dir = album.string();
    const std::string other = (tmp.path / "other").string();
    writeFileBytes(fs::path(other) / "cover.png", third);
    ArtworkStore store(cfg);
    CHECK(resolveLocalSync(store, dir, "", 256).contentId == sha256Hex(first));
    CHECK(resolveLocalSync(store, other, "", 256).contentId == sha256Hex(third));
    const auto before = store.stats();
    for (int n = 0; n < 100; ++n) CHECK(store.probeLocal(dir, "", 256).hit);
    CHECK(store.stats().localValidationCount == before.localValidationCount);
    CHECK(store.stats().folderProbeCount == before.folderProbeCount);
    CHECK(store.stats().folderProbeCacheHits == before.folderProbeCacheHits);
    CHECK(store.stats().decodeCount == before.decodeCount);

    writeFileBytes(sidecar, second);
    CHECK(!store.probeLocal(dir, "", 256).hit);
    CHECK(store.probeLocal(other, "", 256).hit);
    // Distinct tracks sharing a sidecar can reach separate workers concurrently.
    std::atomic<int> correct{0};
    const std::string expected = sha256Hex(second);
    for (int i = 0; i < 24; ++i) {
        store.resolveLocalAsync(dir, (album / std::to_string(i)).string(), 256, false,
                                Priority::Viewport, false, false, [&](ResolveResult r) {
            if (r.status == ResolveStatus::Ready && r.contentId == expected) ++correct;
        });
    }
    store.waitForIdle();
    CHECK(correct == 24);
    CHECK(store.stats().localValidationCount == before.localValidationCount + 1);
    CHECK(store.stats().decodeCount == before.decodeCount + 1);
    CHECK(store.probeLocal(dir, "", 256).contentId == expected);
    CHECK(fs::remove(sidecar));
    CHECK(!store.probeLocal(dir, "", 256).hit);
    CHECK(resolveLocalSync(store, dir, "", 256).status == ResolveStatus::DefinitiveMissing);
    CHECK(!store.probeLocal(dir, "", 256).hit);
    CHECK(store.localMissCurrent(dir, ""));
    writeFileBytes(sidecar, third);
    CHECK(!store.localMissCurrent(dir, ""));
    CHECK(resolveLocalSync(store, dir, "", 256).contentId == sha256Hex(third));
    CHECK(store.clear() > 0);
    CHECK(!store.probeLocal(dir, "", 256).hit);
    std::cout << "PASS testLocalSourceRevalidation\n";
}

// A cover that cannot be stored right now is worth asking for again.
void testFailedWriteIsNotAMissingCover()
{
    TempDir tmp;
    StoreConfig cfg;
    cfg.cacheDir = (tmp.path / "cache").string();
    cfg.workerThreads = 1;
    const auto cover = makeSolidPngBytes(300, 300, 200, 30, 30);
    const fs::path album = tmp.path / "album";
    writeFileBytes(album / "cover.png", cover);
    ArtworkStore store(cfg);
    store.waitForIdle();

    // A file in place of the shard directory refuses the write, as a full disk does.
    const fs::path shard = tmp.path / "cache/artwork-v2" / sha256Hex(cover).substr(0, 2);
    writeFileBytes(shard, {1});
    CHECK(resolveLocalSync(store, album.string(), "", 256).status == ResolveStatus::TransientMissing);
    CHECK(!store.localMissCurrent(album.string(), ""));

    CHECK(fs::remove(shard));
    CHECK(resolveLocalSync(store, album.string(), "", 256).status == ResolveStatus::Ready);

    // An image that cannot be decoded stays a definitive miss.
    const fs::path broken = tmp.path / "broken";
    writeFileBytes(broken / "cover.png", {1, 2, 3, 4});
    CHECK(resolveLocalSync(store, broken.string(), "", 256).status == ResolveStatus::DefinitiveMissing);
    std::cout << "PASS testFailedWriteIsNotAMissingCover\n";
}

void testLocalEmbeddedSelectionAcrossRestart()
{
    TempDir tmp;
    StoreConfig cfg;
    cfg.cacheDir = (tmp.path / "cache").string();
    cfg.workerThreads = 2;
    const fs::path album = tmp.path / "embedded";
    const fs::path nested = album / "covers" / "front.png";
    fs::create_directories(nested.parent_path());
    const auto a = (album / "a.flac").string();
    const auto b = (album / "b.flac").string();
    const auto red = makeSolidPngBytes(180, 180, 210, 40, 20);
    const auto blue = makeSolidPngBytes(180, 180, 20, 40, 210);
    const auto green = makeSolidPngBytes(220, 220, 30, 160, 10);
    writeFlacWithPicture(a, red, "image/png");
    writeFlacWithPicture(b, blue, "image/png");
    {
        ArtworkStore store(cfg);
        CHECK(resolveLocalSync(store, "", a, 128).contentId == sha256Hex(red));
        CHECK(resolveLocalSync(store, "", b, 128).contentId == sha256Hex(blue));
        CHECK(store.probeLocal("", a, 128).contentId == sha256Hex(red));
        CHECK(store.probeLocal("", b, 128).contentId == sha256Hex(blue));
        const auto nestedTime = fs::last_write_time(nested.parent_path());
        writeFileBytes(nested, green);
        fs::last_write_time(nested.parent_path(), nestedTime);
        CHECK(!store.probeLocal("", a, 128).hit);
        CHECK(!store.probeLocal("", b, 128).hit);
        CHECK(resolveLocalSync(store, "", a, 128).contentId == sha256Hex(green));
        CHECK(store.probeLocal("", b, 128).contentId == sha256Hex(green));
        CHECK(fs::remove(nested));
        CHECK(!store.probeLocal("", b, 128).hit);
        CHECK(resolveLocalSync(store, "", b, 128).contentId == sha256Hex(blue));
        CHECK(resolveLocalSync(store, "", a, 128).contentId == sha256Hex(red));
    }
    const auto originalTime = fs::last_write_time(a);
    const auto replacement = album / "new.flac";
    writeFlacWithPicture(replacement, blue, "image/png");
    CHECK(fs::file_size(replacement) == fs::file_size(a));
    fs::last_write_time(replacement, originalTime);
    fs::rename(replacement, a);
    {
        ArtworkStore store(cfg);
        CHECK(!store.probeLocal("", a, 128).hit);
        CHECK(resolveLocalSync(store, "", a, 128).contentId == sha256Hex(blue));
        CHECK(store.stats().decodeCount == 0);
        CHECK(store.probeLocal("", a, 128).contentId == sha256Hex(blue));
        writeFlacWithPicture(a, green, "image/png");
        CHECK(!store.probeLocal("", a, 128).hit);
        CHECK(resolveLocalSync(store, "", a, 128).contentId == sha256Hex(green));
        CHECK(resolveLocalSync(store, "", b, 128).contentId == sha256Hex(blue));
    }
    const auto albumTime = fs::last_write_time(album);
    writeFileBytes(album / "cover.png", red);
    fs::last_write_time(album, albumTime);
    ArtworkStore restarted(cfg);
    CHECK(!restarted.probeLocal("", a, 128).hit);
    CHECK(resolveLocalSync(restarted, "", a, 128).contentId == sha256Hex(red));
    std::cout << "PASS testLocalEmbeddedSelectionAcrossRestart\n";
}

// An image that replaces a damaged folder cover answers only for the song that asked.
void testReplacementCoverStaysWithItsSong()
{
    TempDir tmp;
    StoreConfig cfg;
    cfg.cacheDir = (tmp.path / "cache").string();
    cfg.workerThreads = 1;
    ArtworkStore store(cfg);
    const fs::path album = tmp.path / "album";
    const auto artist = makeSolidPngBytes(180, 180, 20, 40, 210);
    const auto own = makeSolidPngBytes(180, 180, 210, 40, 20);
    writeFileBytes(album / "cover.jpg", {});
    writeFileBytes(album / "photo.png", artist);
    writeFlacWithPicture(album / "b.flac", own, "image/png");
    CHECK(resolveLocalSync(store, album.string(), "", 128).contentId == sha256Hex(artist));
    CHECK(resolveLocalSync(store, album.string(), (album / "b.flac").string(), 128).contentId == sha256Hex(own));
    std::cout << "PASS testReplacementCoverStaysWithItsSong\n";
}

// A file can hold an icon, a back cover and the front cover in any order.
void testEmbeddedFrontCoverIsPreferred()
{
    using Picture = TagLib::FLAC::Picture;
    TempDir tmp;
    StoreConfig cfg;
    cfg.cacheDir = (tmp.path / "cache").string();
    cfg.workerThreads = 1;
    ArtworkStore store(cfg);
    const auto icon = makeSolidPngBytes(32, 32, 20, 210, 40);
    const auto back = makeSolidPngBytes(300, 300, 20, 40, 230);
    const auto front = makeSolidPngBytes(300, 300, 220, 20, 20);
    static constexpr std::uint8_t kFlac[42] = {'f', 'L', 'a', 'C', 0x80, 0, 0, 0x22, 0x10, 0, 0x10, 0,
                                               0, 0, 0, 0, 0, 0, 0x0A, 0xC4, 0x42, 0xF0};
    const std::vector<std::uint8_t> empty(std::begin(kFlac), std::end(kFlac));

    const fs::path all = tmp.path / "all" / "a.flac";
    writeFileBytes(all, empty);
    addFlacPicture(all, icon, Picture::FileIcon);
    addFlacPicture(all, back, Picture::BackCover);
    addFlacPicture(all, front, Picture::FrontCover);
    CHECK(resolveLocalSync(store, "", all.string(), 256).contentId == sha256Hex(front));
    std::uint32_t position = 99;
    CHECK(ArtworkStore::readLocalArtworkSourceBytes(LocalArtSourceKind::Embedded, all.string(), &position) == front);
    CHECK(position == 2);

    // A damaged front cover leaves the place to the next picture.
    const fs::path damaged = tmp.path / "damaged" / "a.flac";
    const std::vector<std::uint8_t> cut(front.begin(), front.begin() + 40);
    writeFileBytes(damaged, empty);
    addFlacPicture(damaged, back, Picture::BackCover);
    addFlacPicture(damaged, cut, Picture::FrontCover);
    CHECK(resolveLocalSync(store, "", damaged.string(), 256).contentId == sha256Hex(back));
    CHECK(ArtworkStore::readLocalArtworkSourceBytes(LocalArtSourceKind::Embedded, damaged.string(), &position,
                                                    sha256Hex(back)) == back);
    CHECK(position == 0);

    const fs::path noFront = tmp.path / "no-front" / "a.flac";
    writeFileBytes(noFront, empty);
    addFlacPicture(noFront, icon, Picture::FileIcon);
    addFlacPicture(noFront, back, Picture::BackCover);
    CHECK(resolveLocalSync(store, "", noFront.string(), 256).contentId == sha256Hex(back));

    const fs::path onlyIcon = tmp.path / "only-icon" / "a.flac";
    writeFileBytes(onlyIcon, empty);
    addFlacPicture(onlyIcon, icon, Picture::FileIcon);
    CHECK(resolveLocalSync(store, "", onlyIcon.string(), 256).contentId == sha256Hex(icon));
    std::cout << "PASS testEmbeddedFrontCoverIsPreferred\n";
}

// 4. Folder-probe negative/positive caching & invalidation (dir mtime, file overwrite, subdir mtime).
void testFolderProbeCacheAndInvalidation()
{
    TempDir tmp;
    StoreConfig cfg;
    cfg.cacheDir = (tmp.path / "cache").string();
    cfg.workerThreads = 2;
    ArtworkStore store(cfg);
    store.waitForIdle();

    const fs::path dir = tmp.path / "probeAlbum";
    fs::create_directories(dir);

    // Negative probe cached: first call probes disk, second call hits folder_probe cache!
    const auto m1 = resolveLocalSync(store, dir.string(), "", 128);
    CHECK(m1.status == ResolveStatus::DefinitiveMissing);
    CHECK(store.stats().folderProbeCount == 1);

    const auto m2 = resolveLocalSync(store, dir.string(), "", 128);
    CHECK(m2.status == ResolveStatus::DefinitiveMissing);
    CHECK(store.stats().folderProbeCount == 1);
    CHECK(store.stats().folderProbeCacheHits >= 1);

    // Add cover inside covers/ subdir -> changes dir mtime -> invalidates negative cache!
    const fs::path coversSub = dir / "covers";
    fs::create_directories(coversSub);
    const auto redBytes = makeSolidPngBytes(128, 128, 220, 20, 20);
    writeFileBytes(coversSub / "scan.png", redBytes);
    // Ensure distinct mtime (bump +2s) to avoid filesystem coarse timestamp granularity.
    {
        struct utimbuf ut{};
        ut.actime = std::time(nullptr) + 2;
        ut.modtime = std::time(nullptr) + 2;
        ::utime(dir.c_str(), &ut);
    }

    const auto h1 = resolveLocalSync(store, dir.string(), "", 128);
    CHECK(h1.status == ResolveStatus::Ready);
    CHECK(h1.contentId == sha256Hex(redBytes));
    CHECK(store.stats().folderProbeCount == 2);

    // Second resolve hits positive folder_probe cache (no re-probe!).
    const auto h1Again = resolveLocalSync(store, dir.string(), "", 128);
    CHECK(h1Again.status == ResolveStatus::Ready && h1Again.contentId == h1.contentId);
    CHECK(store.stats().folderProbeCount == 2);

    // Add a higher-priority cover.png inside covers/ (WITHOUT changing parent `dir` mtime!)
    // -> `covers` subdir mtime changes -> subdirs_digest invalidates folder_probe!
    const auto blueBytes = makeSolidPngBytes(128, 128, 20, 40, 230);
    writeFileBytes(coversSub / "cover.png", blueBytes);
    {
        struct utimbuf ut{};
        ut.actime = std::time(nullptr) + 5;
        ut.modtime = std::time(nullptr) + 5;
        ::utime(coversSub.c_str(), &ut);
    }

    const auto h2 = resolveLocalSync(store, dir.string(), "", 128);
    CHECK(h2.status == ResolveStatus::Ready);
    CHECK(h2.contentId == sha256Hex(blueBytes));
    CHECK(store.stats().folderProbeCount == 3);

    // Overwrite covers/cover.png in-place -> source_alias invalidates on new mtime/size!
    const auto greenBytes = makeSolidPngBytes(160, 160, 20, 210, 40);
    writeFileBytes(coversSub / "cover.png", greenBytes);
    {
        struct utimbuf ut{};
        ut.actime = std::time(nullptr) + 8;
        ut.modtime = std::time(nullptr) + 8;
        ::utime((coversSub / "cover.png").c_str(), &ut);
    }
    const auto h3 = resolveLocalSync(store, dir.string(), "", 128);
    CHECK(h3.status == ResolveStatus::Ready);
    CHECK(h3.contentId == sha256Hex(greenBytes));
    std::cout << "PASS testFolderProbeCacheAndInvalidation\n";
}

// An interrupted download can leave an empty or damaged cover.jpg.
void testDamagedCoverFallsBackToAnotherImage()
{
    TempDir tmp;
    StoreConfig cfg;
    cfg.cacheDir = (tmp.path / "cache").string();
    cfg.workerThreads = 1;
    ArtworkStore store(cfg);
    const auto front = makeSolidPngBytes(300, 300, 220, 20, 20);
    const auto other = makeSolidPngBytes(300, 300, 20, 210, 40);
    const auto embedded = makeSolidPngBytes(300, 300, 20, 40, 230);

    const fs::path empty = tmp.path / "empty";
    writeFileBytes(empty / "cover.jpg", {});
    writeFileBytes(empty / "front.png", front);
    writeFileBytes(empty / "page 2.png", other);
    CHECK(resolveLocalSync(store, empty.string(), "", 256).contentId == sha256Hex(front));

    // A song's own picture still comes before the remaining images.
    const fs::path damaged = tmp.path / "damaged";
    writeFileBytes(damaged / "cover.jpg", {0xFF, 0xD8, 0xFF, 0xE0, 1, 2, 3});
    writeFileBytes(damaged / "page 2.png", other);
    writeFlacWithPicture(damaged / "a.flac", embedded, "image/png");
    CHECK(resolveLocalSync(store, "", (damaged / "a.flac").string(), 256).contentId == sha256Hex(embedded));

    // Repairing the file restores it.
    writeFileBytes(empty / "cover.jpg", other);
    CHECK(resolveLocalSync(store, empty.string(), "", 256).contentId == sha256Hex(other));

    const fs::path none = tmp.path / "none";
    writeFileBytes(none / "cover.jpg", {});
    writeFileBytes(none / "front.png", {1, 2, 3});
    CHECK(resolveLocalSync(store, none.string(), "", 256).status == ResolveStatus::DefinitiveMissing);
    std::cout << "PASS testDamagedCoverFallsBackToAnotherImage\n";
}

// 5. Extension ref alias lookup (without sha256) + survival across extension upgrade / reconnect.
void testExtensionAliasAndReconnectSurvival()
{
    TempDir tmp;
    StoreConfig cfg;
    cfg.cacheDir = (tmp.path / "cache").string();
    cfg.workerThreads = 2;
    ArtworkStore store(cfg);
    store.waitForIdle();

    const auto jpgBytes = makeNoisyJpegBytes(320, 320, 42);
    const std::string expectedSha = sha256Hex(jpgBytes);

    // Initial lookup misses.
    const auto miss = lookupExtSync(store, "org.test.ytm", "conn-1", "ref-abc", "", 256);
    CHECK(miss.status != ResolveStatus::Ready);

    // Ingest verified original bytes once.
    const auto ing = ingestExtSync(store, "org.test.ytm", "conn-1", "ref-abc", jpgBytes, expectedSha, 256);
    CHECK(ing.status == ResolveStatus::Ready);
    CHECK(ing.contentId == expectedSha);
    CHECK(ing.tier == 256);
    CHECK(store.stats().decodeCount == 1);

    // Lookup WITHOUT sha256 (via ext_ref_alias) hits for 256 AND smaller emitted tier 64!
    const auto hitNoSha = lookupExtSync(store, "org.test.ytm", "conn-1", "ref-abc", "", 256);
    CHECK(hitNoSha.status == ResolveStatus::Ready);
    CHECK(hitNoSha.contentId == expectedSha);
    CHECK(hitNoSha.path == ing.path);

    const auto hitSmall = lookupExtSync(store, "org.test.ytm", "conn-1", "ref-abc", "", 64);
    CHECK(hitSmall.status == ResolveStatus::Ready);
    CHECK(hitSmall.contentId == expectedSha);
    CHECK(hitSmall.tier == 64);

    // Simulated extension upgrade + reconnect (different connection_id & ref, known sha256):
    // hits content-addressed rendition immediately with ZERO extra decode!
    const auto hitReconnect = lookupExtSync(store, "org.test.ytm", "conn-2-upgraded", "ref-new", expectedSha, 256);
    CHECK(hitReconnect.status == ResolveStatus::Ready);
    CHECK(hitReconnect.contentId == expectedSha);
    CHECK(hitReconnect.path == ing.path);
    CHECK(store.stats().decodeCount == 1);
    // A byte-cache hit cannot manufacture a public alias.
    CHECK(lookupExtSync(store, "org.test.ytm", "", "other", expectedSha, 256).contentId == expectedSha);
    CHECK(!store.probeExtension("org.test.ytm", "", "other", "", 256).hit);
    std::cout << "PASS testExtensionAliasAndReconnectSurvival\n";
}

// Copying an album from macOS can leave "._Album cover.png" beside the image.
void testAppleDoubleFilesAreNotCovers()
{
    TempDir tmp;
    StoreConfig cfg;
    cfg.cacheDir = (tmp.path / "cache").string();
    cfg.workerThreads = 1;
    const fs::path album = tmp.path / "album";
    const auto cover = makeSolidPngBytes(300, 300, 220, 20, 20);
    writeFileBytes(album / "Album cover.png", cover);
    writeFileBytes(album / "._Album cover.png", {0x00, 0x05, 0x16, 0x07, 0x00, 0x02, 0x00, 0x00});
    {
        ArtworkStore store(cfg);
        const auto result = resolveLocalSync(store, album.string(), "", 256);
        CHECK(result.status == ResolveStatus::Ready);
        CHECK(result.contentId == sha256Hex(cover));
        store.waitForIdle();
    }

    // A remembered folder choice is held to the same rule.
    sqlite3 *db = nullptr;
    CHECK(sqlite3_open((tmp.path / "cache/artwork-v2.sqlite").c_str(), &db) == SQLITE_OK);
    const std::string sql = "UPDATE folder_probe SET resolved_path='" + (album / "._Album cover.png").string() + "'";
    CHECK(sqlite3_exec(db, sql.c_str(), nullptr, nullptr, nullptr) == SQLITE_OK);
    sqlite3_close(db);
    ArtworkStore store(cfg);
    CHECK(resolveLocalSync(store, album.string(), "", 256).status == ResolveStatus::Ready);
    std::cout << "PASS testAppleDoubleFilesAreNotCovers\n";
}

// 6. One-dial auto + fixed budget LRU eviction down to 90% + disk unlink + startup orphan sweep.
void testOneDialBudgetLruAndOrphanSweep()
{
    // Verify pure Auto budget formula + free-space guard.
    {
        ArtworkSizing::PoolBudgetInputs in;
        in.localAlbumCount = 10000;
        in.gridTier = 256;
        in.recentExtensionBytes30d = 50LL * ArtworkSizing::kMiB;
        in.poolBytes = 10LL * ArtworkSizing::kMiB;
        in.volumeFreeBytes = 100LL * 1024 * ArtworkSizing::kMiB; // 100 GiB free
        in.volumeTotalBytes = 500LL * 1024 * ArtworkSizing::kMiB;
        in.fixedBudgetBytes = 0;
        const auto res = ArtworkSizing::computePoolBudget(in);
        CHECK(!res.isFixed);
        CHECK(!res.limitedByFreeSpace);
        // L = 10000 * (22 KiB + 3 KiB) = 250,000 KiB (~244.14 MiB), E = 50 MiB, N = 12 MiB
        // 1.25 * (244.14 + 50) + 12 = ~380 MiB
        CHECK(res.effectiveBudgetBytes >= 370LL * ArtworkSizing::kMiB);
        CHECK(res.effectiveBudgetBytes <= 390LL * ArtworkSizing::kMiB);

        // Tiny free space triggers free-space guard (free >= max(1 GiB, 1% of volume)).
        in.volumeFreeBytes = 1024LL * ArtworkSizing::kMiB; // 1 GiB free
        in.volumeTotalBytes = 10LL * 1024 * ArtworkSizing::kMiB; // 10 GiB total -> reserve = 1 GiB
        in.poolBytes = 20LL * ArtworkSizing::kMiB;
        in.fixedBudgetBytes = 200LL * ArtworkSizing::kMiB;
        const auto guarded = ArtworkSizing::computePoolBudget(in);
        CHECK(guarded.isFixed);
        CHECK(guarded.limitedByFreeSpace);
        CHECK(guarded.effectiveBudgetBytes <= 20LL * ArtworkSizing::kMiB);
    }

    TempDir tmp;
    StoreConfig cfg;
    cfg.cacheDir = (tmp.path / "cache").string();
    cfg.workerThreads = 1;
    cfg.minFixedBudgetBytes = 4 * 1024; // allow small fixed cap for fast deterministic LRU test
    cfg.minFreeReserveBytes = 0;
    cfg.volumeSpaceProvider = [](const std::string &) {
        return VolumeSpace{100LL * 1024 * 1024 * 1024, 200LL * 1024 * 1024 * 1024};
    };

    std::vector<ResolveResult> inserted;
    {
        ArtworkStore store(cfg);
        store.waitForIdle();

        // Insert 6 noisy covers (~20-40 KiB each at tier 256+128+64).
        for (int i = 0; i < 6; ++i) {
            const fs::path d = tmp.path / ("album_" + std::to_string(i));
            writeFileBytes(d / "cover.jpg", makeNoisyJpegBytes(256, 256, static_cast<std::uint32_t>(100 + i * 17)));
            auto r = resolveLocalSync(store, d.string(), "", 256);
            CHECK(r.status == ResolveStatus::Ready);
            inserted.push_back(std::move(r));
        }
        const auto beforeStatus = store.status();
        CHECK(beforeStatus.entryCount == 18); // 6 covers * 3 tiers
        CHECK(beforeStatus.usedBytes > 40 * 1024);

        // Touch cover 0 so it becomes MRU; cover 1 becomes oldest LRU.
        const auto touched0 = resolveLocalSync(store, (tmp.path / "album_0").string(), "", 256);
        CHECK(touched0.status == ResolveStatus::Ready);

        // Lower fixed budget to half of current usage -> trims down to <= 90% of ceiling!
        const std::int64_t tightCeiling = beforeStatus.usedBytes / 2;
        store.setFixedBudgetBytes(tightCeiling);
        store.waitForIdle();

        const auto afterStatus = store.status();
        CHECK(afterStatus.isFixedBudget);
        CHECK(afterStatus.effectiveBudgetBytes == tightCeiling);
        CHECK(afterStatus.usedBytes <= (tightCeiling * 90) / 100);
        CHECK(store.stats().evictionCount > 0);
        // Oldest untouched cover (album_1's 256px) must be unlinked on disk, while MRU album_0 survives!
        CHECK(!fs::exists(inserted[1].path));
        CHECK(fs::exists(inserted[0].path));
    }

    // Plant an orphan file and delete one live file, then reopen ArtworkStore to test startup sweep!
    const fs::path orphanPath = tmp.path / "cache/artwork-v2/ff/ffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff-64.jpg";
    writeFileBytes(orphanPath, {0xFF, 0xD8, 0xFF, 0xD9});
    CHECK(fs::exists(orphanPath));
    CHECK(fs::remove(inserted[0].path));

    {
        ArtworkStore store2(cfg);
        store2.waitForIdle();
        const auto st = store2.stats();
        CHECK(st.startupSweepDone);
        CHECK(st.orphanFilesRemoved >= 1);
        CHECK(st.staleRowsPurged >= 1);
        CHECK(!fs::exists(orphanPath));
    }
    std::cout << "PASS testOneDialBudgetLruAndOrphanSweep\n";
}

// 6a. A damaged index is rebuilt instead of leaving the listener without covers.
void testDamagedIndexIsRebuilt()
{
    TempDir tmp;
    StoreConfig cfg;
    cfg.cacheDir = (tmp.path / "cache").string();
    cfg.workerThreads = 1;
    const fs::path index = tmp.path / "cache/artwork-v2.sqlite";
    const fs::path album = tmp.path / "album";
    writeFileBytes(album / "cover.png", makeSolidPngBytes(300, 300, 200, 30, 30));

    // The header is not SQLite's.
    writeFileBytes(index, std::vector<std::uint8_t>(8192, 'x'));
    {
        ArtworkStore store(cfg);
        CHECK(store.status().persistent);
        CHECK(resolveLocalSync(store, album.string(), "", 256).status == ResolveStatus::Ready);
        store.waitForIdle();
    }

    // The header and schema are intact and the rendition table's root page is not.
    int rootPage = 0;
    int pageSize = 0;
    {
        sqlite3 *db = nullptr;
        CHECK(sqlite3_open(index.c_str(), &db) == SQLITE_OK);
        CHECK(sqlite3_exec(db, "PRAGMA wal_checkpoint(TRUNCATE)", nullptr, nullptr, nullptr) == SQLITE_OK);
        const auto readInt = [](void *out, int, char **values, char **) {
            *static_cast<int *>(out) = std::atoi(values[0]);
            return 0;
        };
        sqlite3_exec(db, "SELECT rootpage FROM sqlite_schema WHERE name='renditions'", readInt, &rootPage, nullptr);
        sqlite3_exec(db, "PRAGMA page_size", readInt, &pageSize, nullptr);
        sqlite3_close(db);
    }
    CHECK(rootPage > 1 && pageSize > 0);
    {
        std::fstream file(index, std::ios::binary | std::ios::in | std::ios::out);
        file.seekp(static_cast<std::streamoff>(rootPage - 1) * pageSize);
        const std::vector<char> garbage(static_cast<std::size_t>(pageSize), '\x7f');
        file.write(garbage.data(), pageSize);
    }
    {
        ArtworkStore store(cfg);
        CHECK(store.status().persistent);
        const auto result = resolveLocalSync(store, album.string(), "", 256);
        CHECK(result.status == ResolveStatus::Ready);
        CHECK(fs::exists(result.path));
        CHECK(store.status().entryCount == 3);
    }
    std::cout << "PASS testDamagedIndexIsRebuilt\n";
}

// 7. Disposable legacy migration: unlinks legacy artwork.sqlite* and artwork-files/ asynchronously.
void testLegacyMigrationCleanup()
{
    TempDir tmp;
    const fs::path cacheDir = tmp.path / "cache";
    writeFileBytes(cacheDir / "artwork.sqlite", {'l', 'e', 'g', 'a', 'c', 'y'});
    writeFileBytes(cacheDir / "artwork.sqlite-wal", {'w', 'a', 'l'});
    writeFileBytes(cacheDir / "artwork-files" / "old.png", {'p', 'n', 'g'});
    CHECK(fs::exists(cacheDir / "artwork.sqlite"));
    CHECK(fs::exists(cacheDir / "artwork-files" / "old.png"));

    StoreConfig cfg;
    cfg.cacheDir = cacheDir.string();
    cfg.workerThreads = 2;
    cfg.runLegacyCleanup = true;
    ArtworkStore store(cfg);
    store.waitForIdle();

    CHECK(store.stats().legacyCleanupDone);
    CHECK(!fs::exists(cacheDir / "artwork.sqlite"));
    CHECK(!fs::exists(cacheDir / "artwork.sqlite-wal"));
    CHECK(!fs::exists(cacheDir / "artwork-files"));
    CHECK(fs::exists(cacheDir / "artwork-v2.sqlite"));
    CHECK(fs::is_directory(cacheDir / "artwork-v2"));
    std::cout << "PASS testLegacyMigrationCleanup\n";
}

// The free-space reserve is a share of the volume. Falling below it on a large
// disk must not evict every cover but the newest.
void testNearlyFullDiskKeepsVisibleCovers()
{
    TempDir tmp;
    StoreConfig cfg;
    cfg.cacheDir = (tmp.path / "cache").string();
    cfg.workerThreads = 1;
    std::atomic<std::int64_t> freeBytes{30LL * 1024 * ArtworkSizing::kMiB};
    cfg.volumeSpaceProvider = [&](const std::string &) {
        return VolumeSpace{freeBytes.load(), 4096LL * 1024 * ArtworkSizing::kMiB}; // 4 TiB volume
    };
    ArtworkStore store(cfg);
    store.waitForIdle();
    std::vector<std::string> paths;
    for (int i = 0; i < 6; ++i) {
        const fs::path d = tmp.path / ("album_" + std::to_string(i));
        writeFileBytes(d / "cover.jpg", makeNoisyJpegBytes(256, 256, static_cast<std::uint32_t>(300 + i * 17)));
        const auto r = resolveLocalSync(store, d.string(), "", 256);
        CHECK(r.status == ResolveStatus::Ready);
        paths.push_back(r.path);
    }
    for (const auto &path : paths) CHECK(fs::exists(path));
    CHECK(store.stats().evictionCount == 0);
    CHECK(store.status().limitedByFreeSpace);

    // With no room left the pool still gives most of its space back.
    const auto used = store.status().usedBytes;
    freeBytes = 0;
    store.setLibraryMetrics(1, 256);
    store.waitForIdle();
    CHECK(store.status().usedBytes <= used / 4);
    std::cout << "PASS testNearlyFullDiskKeepsVisibleCovers\n";
}

// 8. Priority ordering (Critical preempts Prefetch) & cancellation of not-yet-started jobs.
void testPriorityOrderingAndCancellation()
{
    TempDir tmp;
    StoreConfig cfg;
    cfg.cacheDir = (tmp.path / "cache").string();
    cfg.workerThreads = 1; // single worker for deterministic ordering
    cfg.runLegacyCleanup = false;
    cfg.runStartupSweep = false;
    ArtworkStore store(cfg);
    store.waitForIdle();

    // Prepare 4 distinct covers.
    std::vector<fs::path> dirs;
    for (int i = 0; i < 4; ++i) {
        fs::path d = tmp.path / ("prio_" + std::to_string(i));
        writeFileBytes(d / "cover.png", makeNoisyJpegBytes(512, 512, static_cast<std::uint32_t>(500 + i)));
        dirs.push_back(d);
    }

    // Occupy the single worker with job0 and hold it in job0's callback via a gate
    // so prefetch1, prefetch2 (canceled), and critical3 are guaranteed to sit in the
    // pending queue simultaneously (100% deterministic, zero sleep races).
    std::mutex orderMu;
    std::vector<std::string> completionOrder;
    std::atomic<int> canceledCount{0};
    std::promise<void> workerStarted;
    std::promise<void> releaseWorker;
    auto releaseFuture = releaseWorker.get_future().share();

    store.resolveLocalAsync(dirs[0].string(), "", 256, false, Priority::Viewport, false, false,
                            [&](ResolveResult) {
                                workerStarted.set_value();
                                releaseFuture.wait();
                                std::scoped_lock lk(orderMu);
                                completionOrder.push_back("job0");
                            });
    workerStarted.get_future().wait();

    const JobId idPrefetchKeep = store.resolveLocalAsync(
        dirs[1].string(), "", 256, false, Priority::Prefetch, false, false,
        [&](ResolveResult r) {
            if (r.status == ResolveStatus::Ready) {
                std::scoped_lock lk(orderMu);
                completionOrder.push_back("prefetch1");
            }
        });
    const JobId idPrefetchCancel = store.resolveLocalAsync(
        dirs[2].string(), "", 256, false, Priority::Prefetch, false, false,
        [&](ResolveResult r) {
            if (r.status == ResolveStatus::Superseded) {
                ++canceledCount;
            }
        });
    store.resolveLocalAsync(
        dirs[3].string(), "", 256, false, Priority::Critical, false, false,
        [&](ResolveResult r) {
            if (r.status == ResolveStatus::Ready) {
                std::scoped_lock lk(orderMu);
                completionOrder.push_back("critical3");
            }
        });

    (void)idPrefetchKeep;
    const bool didCancel = store.cancelJob(idPrefetchCancel);
    releaseWorker.set_value();
    store.waitForIdle();

    CHECK(didCancel);
    CHECK(canceledCount.load() == 1);

    // Find positions of critical3 and prefetch1: critical3 MUST complete before prefetch1!
    std::size_t posCrit = completionOrder.size();
    std::size_t posPref = completionOrder.size();
    for (std::size_t i = 0; i < completionOrder.size(); ++i) {
        if (completionOrder[i] == "critical3") posCrit = i;
        if (completionOrder[i] == "prefetch1") posPref = i;
    }
    CHECK(posCrit < posPref);
    std::cout << "PASS testPriorityOrderingAndCancellation\n";
}

// A song that cannot be opened for a moment keeps its embedded cover.
void testBusyFileIsNotAMissingCover()
{
    TempDir tmp;
    StoreConfig cfg;
    cfg.cacheDir = (tmp.path / "cache").string();
    cfg.workerThreads = 1;
    const fs::path song = tmp.path / "album" / "a.flac";
    const auto cover = makeSolidPngBytes(300, 300, 220, 20, 20);
    writeFlacWithPicture(song, cover, "image/png");
    ArtworkStore store(cfg);
    store.waitForIdle();

    rlimit usual{};
    CHECK(::getrlimit(RLIMIT_NOFILE, &usual) == 0);
    rlimit none = usual;
    none.rlim_cur = 0;
    CHECK(::setrlimit(RLIMIT_NOFILE, &none) == 0);
    const auto busy = resolveLocalSync(store, "", song.string(), 256);
    CHECK(::setrlimit(RLIMIT_NOFILE, &usual) == 0);
    CHECK(busy.status == ResolveStatus::TransientMissing);

    const auto later = resolveLocalSync(store, "", song.string(), 256);
    CHECK(later.status == ResolveStatus::Ready);
    CHECK(later.contentId == sha256Hex(cover));
    std::cout << "PASS testBusyFileIsNotAMissingCover\n";
}

// 9. Warm-only probes (probeLocal / probeExtension), batched touchRenditions, and reconcileDesiredKeys.
void testWarmProbesBatchedTouchAndReconcile()
{
    TempDir tmp;
    StoreConfig cfg;
    cfg.cacheDir = (tmp.path / "cache").string();
    cfg.workerThreads = 1; // deterministic queue ordering for reconcileDesiredKeys
    cfg.minFixedBudgetBytes = 4 * 1024;
    cfg.minFreeReserveBytes = 0;
    cfg.runLegacyCleanup = false;
    cfg.runStartupSweep = false;
    cfg.volumeSpaceProvider = [](const std::string &) {
        return VolumeSpace{100LL * 1024 * 1024 * 1024, 200LL * 1024 * 1024 * 1024};
    };
    ArtworkStore store(cfg);
    store.waitForIdle();

    // 1. Cold local probe must miss without incrementing decode/encode/folderProbe counts.
    const fs::path warmDir = tmp.path / "warm_local";
    const auto coverBytes = makeSolidPngBytes(256, 256, 45, 135, 225);
    writeFileBytes(warmDir / "cover.png", coverBytes);

    const auto coldLocal = store.probeLocal(warmDir.string(), "", 256);
    CHECK(!coldLocal.hit);
    CHECK(store.stats().decodeCount == 0);
    CHECK(store.stats().encodeCount == 0);
    CHECK(store.stats().folderProbeCount == 0);

    // Warm via resolveLocalAsync -> probeLocal hits immediately for 256 & 128, misses for 512, ZERO extra decode!
    const auto resolved = resolveLocalSync(store, warmDir.string(), "", 256);
    CHECK(resolved.status == ResolveStatus::Ready);
    const auto statsAfterWarm = store.stats();

    const auto hit256 = store.probeLocal(warmDir.string(), "", 256);
    CHECK(hit256.hit);
    CHECK(hit256.path == resolved.path);
    CHECK(hit256.contentId == resolved.contentId);
    CHECK(hit256.tier == 256);
    CHECK(hit256.opaque);
    CHECK(hit256.avgRgb == resolved.avgRgb);

    const auto hit128 = store.probeLocal(warmDir.string(), "", 128);
    CHECK(hit128.hit && hit128.tier == 128 && hit128.contentId == resolved.contentId);

    const auto miss512 = store.probeLocal(warmDir.string(), "", 512);
    CHECK(!miss512.hit);

    CHECK(store.stats().decodeCount == statsAfterWarm.decodeCount);
    CHECK(store.stats().encodeCount == statsAfterWarm.encodeCount);
    CHECK(store.stats().folderProbeCount == statsAfterWarm.folderProbeCount);

    // Embedded FLAC warm probe works without folder art.
    const fs::path embDir = tmp.path / "warm_emb";
    const fs::path flacPath = embDir / "01.flac";
    const auto embBytes = makeSolidPngBytes(200, 200, 210, 60, 80);
    writeFlacWithPicture(flacPath, embBytes, "image/png");
    CHECK(!store.probeLocal("", flacPath.string(), 256).hit);
    const auto embRes = resolveLocalSync(store, "", flacPath.string(), 256);
    CHECK(embRes.status == ResolveStatus::Ready);
    const auto embProbe = store.probeLocal("", flacPath.string(), 256);
    CHECK(embProbe.hit && embProbe.contentId == embRes.contentId && embProbe.path == embRes.path);

    // 2. Warm extension probe by sha256 AND by alias, ZERO decode/network!
    const auto extBytes = makeNoisyJpegBytes(256, 256, 777);
    const std::string extSha = sha256Hex(extBytes);
    CHECK(!store.probeExtension("org.test.ext", "conn-1", "ref-1", extSha, 256).hit);
    const auto extIng = ingestExtSync(store, "org.test.ext", "conn-1", "ref-1", extBytes, extSha, 256);
    CHECK(extIng.status == ResolveStatus::Ready);
    const auto decBeforeExtProbe = store.stats().decodeCount;

    const auto extProbeSha = store.probeExtension("org.test.ext", "conn-2", "ref-other", extSha, 256);
    CHECK(extProbeSha.hit && extProbeSha.contentId == extSha && extProbeSha.path == extIng.path);
    const auto extProbeAlias = store.probeExtension("org.test.ext", "conn-1", "ref-1", "", 128);
    CHECK(extProbeAlias.hit && extProbeAlias.contentId == extSha && extProbeAlias.tier == 128);
    CHECK(store.stats().decodeCount == decBeforeExtProbe);

    // 3. Batched touchRenditions refreshes LRU order in one transaction.
    std::vector<ResolveResult> lruCovers;
    for (int i = 0; i < 6; ++i) {
        const fs::path d = tmp.path / ("touch_alb_" + std::to_string(i));
        writeFileBytes(d / "cover.jpg", makeNoisyJpegBytes(256, 256, static_cast<std::uint32_t>(900 + i * 19)));
        auto r = resolveLocalSync(store, d.string(), "", 256);
        CHECK(r.status == ResolveStatus::Ready);
        lruCovers.push_back(std::move(r));
    }
    const std::vector<std::pair<std::string, int>> toTouch = {
        {lruCovers[0].contentId, 256},
        {lruCovers[1].contentId, 256},
    };
    const std::size_t touched = store.touchRenditions(toTouch);
    CHECK(touched == 2);

    const auto beforeTrim = store.status();
    store.setFixedBudgetBytes(beforeTrim.usedBytes / 2);
    store.waitForIdle();
    // Touched covers 0 & 1 survive LRU eviction while untouched older cover 2 is evicted!
    CHECK(fs::exists(lruCovers[0].path));
    CHECK(fs::exists(lruCovers[1].path));
    CHECK(!fs::exists(lruCovers[2].path));

    // Raise budget back so subsequent jobs aren't evicted.
    store.setFixedBudgetBytes(0);
    store.waitForIdle();

    // 4. reconcileDesiredKeys drops queued unstarted non-critical jobs outside desiredKeys
    //    with Superseded, preserves desired keys & Critical jobs, never interrupts running jobs!
    std::vector<fs::path> recDirs;
    for (int i = 0; i < 4; ++i) {
        fs::path d = tmp.path / ("rec_" + std::to_string(i));
        writeFileBytes(d / "cover.jpg", makeNoisyJpegBytes(256, 256, static_cast<std::uint32_t>(1200 + i)));
        recDirs.push_back(d);
    }
    std::promise<void> runningStarted;
    std::promise<void> releaseRunning;
    auto releaseFut = releaseRunning.get_future().share();
    std::atomic<int> runningDone{0}, keptDone{0}, critDone{0}, droppedSuperseded{0};

    // Job 0 occupies the single worker (already started -> must NOT be interrupted!).
    store.resolveLocalAsync(recDirs[0].string(), "", 256, false, Priority::Viewport, false, false,
                            [&](ResolveResult r) {
                                runningStarted.set_value();
                                releaseFut.wait();
                                if (r.status == ResolveStatus::Ready) ++runningDone;
                            });
    runningStarted.get_future().wait();

    // Queue 3 unstarted jobs: kept (Viewport), dropped (Viewport), critical (Critical).
    store.resolveLocalAsync(recDirs[1].string(), "", 256, false, Priority::Viewport, false, false,
                            [&](ResolveResult r) {
                                if (r.status == ResolveStatus::Ready) ++keptDone;
                            });
    store.resolveLocalAsync(recDirs[2].string(), "", 256, false, Priority::Viewport, false, false,
                            [&](ResolveResult r) {
                                if (r.status == ResolveStatus::Superseded) ++droppedSuperseded;
                            });
    store.resolveLocalAsync(recDirs[3].string(), "", 256, false, Priority::Critical, false, false,
                            [&](ResolveResult r) {
                                if (r.status == ResolveStatus::Ready) ++critDone;
                            });

    const std::unordered_set<std::string> desired = {
        ArtworkStore::localJobKey(recDirs[1].string(), "", 256),
    };
    const std::size_t canceled = store.reconcileDesiredKeys(desired, /*preserveCritical=*/true);
    releaseRunning.set_value();
    store.waitForIdle();

    CHECK(canceled == 1);
    CHECK(runningDone.load() == 1);
    CHECK(keptDone.load() == 1);
    CHECK(critDone.load() == 1);
    CHECK(droppedSuperseded.load() == 1);
    // Dropped cover recDirs[2] was never materialized on disk!
    CHECK(!store.probeLocal(recDirs[2].string(), "", 256).hit);
    std::cout << "PASS testWarmProbesBatchedTouchAndReconcile\n";
}

// An image named after its album is the cover, also when that name contains "back" or "obi".
void testAlbumNameIsNotAnotherSleevePart()
{
    TempDir tmp;
    StoreConfig cfg;
    cfg.cacheDir = (tmp.path / "cache").string();
    cfg.workerThreads = 1;
    ArtworkStore store(cfg);
    const auto wanted = makeSolidPngBytes(300, 300, 220, 20, 20);
    const auto other = makeSolidPngBytes(300, 300, 20, 40, 230);
    const auto shown = [&](const std::string &album, const std::string &wantedName, const std::string &otherName) {
        const fs::path dir = tmp.path / album;
        writeFileBytes(dir / wantedName, wanted);
        writeFileBytes(dir / otherName, other);
        return resolveLocalSync(store, dir.string(), "", 256).contentId == sha256Hex(wanted);
    };
    for (const std::string album : {"Back to the Harbor", "Mobile Lanterns", "Scandium", "Inserted Coins"}) {
        CHECK(shown(album, album + ".png", "artist.png"));
        CHECK(shown(album + " (Deluxe)", album + ".png", "artist.png"));
    }
    // Other parts of the sleeve still come last.
    int number = 0;
    for (const std::string part : {"back", "Back1", "scan 01", "Scans", "booklet-02", "obi", "insert"}) {
        CHECK(shown("Album " + std::to_string(++number), "photo.png", part + ".png"));
    }
    CHECK(shown("Joined Names", "CoverFront.png", "CoverBack.png"));
    CHECK(shown("Back to the Porch", "photo.png", "back.png"));
    CHECK(shown("Back to the Garden", "photo.png", "back 2.png"));
    std::cout << "PASS testAlbumNameIsNotAnotherSleevePart\n";
}

void testExtensionOwnershipAndSelection()
{
    TempDir tmp;
    StoreConfig cfg;
    cfg.cacheDir = tmp.path.string();
    cfg.runStartupSweep = false;
    ArtworkStore store(cfg);
    const auto a = makeNoisyJpegBytes(512, 512, 11);
    const auto b = makeNoisyJpegBytes(256, 256, 22);
    const auto c = makeNoisyJpegBytes(64, 64, 33);
    const auto high = ingestExtSync(store, "", "", "", a, sha256Hex(a), 512).contentId;
    const auto mid = ingestExtSync(store, "", "", "", b, sha256Hex(b), 256).contentId;
    const auto low = ingestExtSync(store, "", "", "", c, sha256Hex(c), 64).contentId;
    CHECK(!high.empty() && !mid.empty() && !low.empty());

    // With no explicit public declaration, a scoped transport stays scoped.
    std::promise<ResolveResult> done;
    store.ingestExtensionBytesAsync("fallback", "A", "private", a, high, 64, false, Priority::Viewport, false,
                                    [&](ResolveResult r) { done.set_value(std::move(r)); }, "song");
    CHECK(done.get_future().get().contentId == high);
    CHECK(store.probeExtensionSubject("fallback", "A", "song", 64).contentId == high);
    CHECK(!store.probeExtensionSubject("fallback", "", "song", 64).hit);
    CHECK(!store.probeExtension("fallback", "", "private", "", 64).hit);

    for (const bool publicFirst : {false, true}) {
        const std::string ext = publicFirst ? "first" : "last";
        const ExtensionRequest pub{ext, "", "track", "shared", {}};
        const ExtensionRequest one{ext, "A", "track", "shared", {}};
        const ExtensionRequest two{ext, "B", "track", "shared", {}};
        if (publicFirst) store.publishExtension(pub, mid);
        store.publishExtension(one, high);
        store.publishExtension(two, low);
        if (!publicFirst) {
            CHECK(!store.selectExtension(pub, 64).probe.hit);
            CHECK(!store.probeExtension(ext, "", "shared", "", 64).hit);
            store.publishExtension(pub, mid);
        }
        CHECK(store.selectExtension(pub, 64).probe.contentId == mid);
        CHECK(store.selectExtension(one, 64).probe.contentId == high);
        CHECK(store.selectExtension(two, 64).probe.contentId == low);
        CHECK(store.probeExtension(ext, "C", "shared", "", 64).contentId == mid);
        CHECK(lookupExtSync(store, ext, "A", "shared", "", 64).contentId == high);
        CHECK(lookupExtSync(store, ext, "C", "shared", "", 64).contentId == mid);
        store.invalidateExtension(one, mid);
        CHECK(store.selectExtension(one, 64).probe.contentId == high);
        store.invalidateExtension(pub, mid);
        CHECK(!store.probeExtension(ext, "C", "shared", "", 64).hit);
        CHECK(store.selectExtension(two, 64).probe.contentId == low);
    }

    CHECK(ArtworkStore::extensionLookupJobKey("ext", "a|b", "c", "", 64)
          != ArtworkStore::extensionLookupJobKey("ext", "a", "b|c", "", 64));
    const ExtensionRequest direct{"ext", "", "", "new", {}};
    store.publishExtension(direct, mid, 256);
    for (const bool provisional : {true, false}) {
        for (const bool withDigest : {true, false}) {
            ExtensionRequest request{"ext", "", "song", "new", withDigest ? mid : std::string{}};
            store.invalidateExtension(request, mid);
            store.publishExtension(direct, mid, 256);
            store.recordExtensionSubjectAlias("ext", "", "song", high, "old", provisional);
            const auto selected = store.selectExtension(request, 256);
            CHECK(!selected.fromSubject && selected.canBackfill && !selected.needsValidation);
            CHECK(selected.probe.contentId == mid && !selected.probe.provisional);
            CHECK(store.probeExtensionSubject("ext", "", "song", 256).contentId == high);
            store.backfillExtension(request, selected);
            CHECK(store.probeExtensionSubject("ext", "", "song", 256).contentId == mid);
        }
    }
    ExtensionRequest rotated{"ext", "", "song", "unseen", {}};
    auto selected = store.selectExtension(rotated, 256);
    CHECK(selected.fromSubject && selected.probe.contentId == mid && !selected.needsValidation);
    CHECK(!selected.canBackfill && selected.probe.sourceRef == "new");
    CHECK(!store.probeExtension("ext", "", "unseen", "", 256).hit);
    rotated.artworkRef = "new";
    rotated.sha256Hex = std::string(64, 'a');
    rotated.digestPx = 1200;
    CHECK(!store.selectExtension(rotated, 256).needsValidation);
    rotated.digestPx = 256;
    selected = store.selectExtension(rotated, 256);
    CHECK(selected.probe.contentId == mid && selected.needsValidation && !selected.canBackfill);
    rotated.sha256Hex = high;
    selected = store.selectExtension(rotated, 256);
    CHECK(selected.probe.contentId == high && !selected.canBackfill);
    store.backfillExtension(rotated, selected);
    CHECK(store.probeExtensionSubject("ext", "", "song", 256).contentId == mid);

    ExtensionRequest versioned{"ext", "A", "versioned", "cover", {}, false, 0, 5};
    store.publishExtension(versioned, high, 512);
    versioned.sourceVersion = 6;
    CHECK(store.selectExtension(versioned, 256).needsValidation);
    store.publishExtension(versioned, mid, 256);
    versioned.sourceVersion = 5;
    store.publishExtension(versioned, high, 512);
    store.invalidateExtension(versioned, mid);
    selected = store.selectExtension(versioned, 512, false, true);
    CHECK(selected.probe.contentId == mid && selected.probe.sourceVersion == 6);
    CHECK(!selected.needsValidation && selected.needsUpgrade);
    CHECK(!store.selectExtension(versioned, 512).probe.hit);
    versioned.sourceVersion = 6;
    store.publishExtension(versioned, low, 64);
    CHECK(store.probeExtension("ext", "A", "cover", "", 256).contentId == mid);
    CHECK(store.selectExtension(versioned, 256).probe.contentId == mid);

    // A successful forced refresh supersedes a larger stale image at the
    // same locator. Ordinary warm admissions cannot downgrade a known tier.
    store.publishExtension(versioned, low, 64, true);
    CHECK(store.probeExtension("ext", "A", "cover", "", 256).contentId == mid);
    CHECK(store.probeExtensionSubject("ext", "A", "versioned", 256).contentId == mid);
    store.publishExtension(versioned, low, 256, true);
    CHECK(store.probeExtension("ext", "A", "cover", "", 64).contentId == low);
    CHECK(store.probeExtensionSubject("ext", "A", "versioned", 64).contentId == low);
    versioned.provisional = true;
    store.publishExtension(versioned, high, 512, true);
    CHECK(store.selectExtension(versioned, 64).probe.contentId == low);

    ExtensionRequest poster{"ext", "", "poster", "temp", {}, true};
    store.publishExtension(poster, high);
    poster.provisional = false;
    CHECK(store.selectExtension(poster, 256).needsValidation);
    poster.artworkRef = "new";
    selected = store.selectExtension(poster, 512, false, true);
    CHECK(selected.probe.contentId == mid && selected.needsUpgrade && selected.canBackfill);
    store.invalidateExtension(direct, mid);
    store.backfillExtension(poster, selected);
    CHECK(store.probeExtensionSubject("ext", "", "poster", 256).contentId == high);
    store.publishExtension(poster, mid);
    poster.provisional = true;
    store.publishExtension(poster, high);
    CHECK(store.probeExtension("ext", "", "new", "", 256).contentId == mid);
    CHECK(store.probeExtensionSubject("ext", "", "poster", 256).contentId == mid);
    std::cout << "PASS testExtensionOwnershipAndSelection\n";
}

void testIndexMaintenance()
{
    TempDir tmp;
    StoreConfig cfg;
    cfg.cacheDir = tmp.path.string();
    const auto a = makeNoisyJpegBytes(256, 256, 41);
    const auto id = sha256Hex(a);
    {
        ArtworkStore store(cfg);
        store.waitForIdle();
        CHECK(ingestExtSync(store, "ext", "", "live", a, id, 256, false, "song").contentId == id);
        sqlite3 *db = nullptr;
        CHECK(sqlite3_open_v2(store.dbPath().c_str(), &db, SQLITE_OPEN_READWRITE, nullptr) == SQLITE_OK);
        const std::string seed =
            "INSERT INTO ext_subject_alias(extension_id,connection_id,subject_uri,content_id,updated_at) "
            "VALUES ('ext','','unproven','" + id + "',1);"
            "CREATE TEMP TABLE seq(n INTEGER);"
            "WITH RECURSIVE c(n) AS (VALUES(1) UNION ALL SELECT n+1 FROM c WHERE n<385) "
            "INSERT INTO seq SELECT n FROM c;"
            "INSERT INTO renditions SELECT printf('%064x',n),64,0,'missing/'||n,100,1,0,1,0 FROM seq;"
            "INSERT INTO ext_ref_alias(extension_id,connection_id,artwork_ref,content_id,updated_at) "
            "SELECT 'ext','acct','ref'||n,printf('%064x',n),1 FROM seq;"
            "INSERT INTO ext_subject_alias(extension_id,connection_id,subject_uri,content_id,updated_at) "
            "SELECT 'ext','acct','song'||n,printf('%064x',n),1 FROM seq;"
            "INSERT INTO source_alias(source_key,mtime_ns,file_size,content_id,updated_at) "
            "VALUES ('file:gone',1,1,'gone',1),('embedded:fresh',1,1,'',unixepoch()),('file:ok',1,1,'" + id + "',1);"
            "INSERT INTO folder_probe VALUES ('gone',1,'','gone',1),('live',1,'','ok',1),('fresh',1,'','',unixepoch());";
        CHECK(sqlite3_exec(db, seed.c_str(), nullptr, nullptr, nullptr) == SQLITE_OK);
        CHECK(!store.probeExtensionSubject("ext", "", "unproven", 256).hit);
        CHECK(!store.probeExtensionSubject("ext", "acct", "unproven", 256).hit);
        sqlite3_close(db);
    }
    ArtworkStore store(cfg);
    store.waitForIdle();
    const auto stats = store.stats();
    CHECK(stats.startupSweepDone && stats.sweepBatches >= 4);
    CHECK(stats.staleRowsPurged == 385 && stats.staleAliasesPurged == 773);
    CHECK(store.status().entryCount == 3);
    CHECK(store.probeExtension("ext", "", "live", "", 256).contentId == id);
    CHECK(store.probeExtensionSubject("ext", "", "song", 64).contentId == id);
    sqlite3 *db = nullptr;
    CHECK(sqlite3_open_v2(store.dbPath().c_str(), &db, SQLITE_OPEN_READONLY, nullptr) == SQLITE_OK);
    sqlite3_stmt *st = nullptr;
    CHECK(sqlite3_prepare_v2(db, "SELECT (SELECT count(*) FROM ext_ref_alias),"
                                  "(SELECT count(*) FROM ext_subject_alias),"
                                  "(SELECT count(*) FROM source_alias),(SELECT count(*) FROM folder_probe)",
                             -1, &st, nullptr) == SQLITE_OK);
    CHECK(sqlite3_step(st) == SQLITE_ROW);
    CHECK(sqlite3_column_int(st, 0) == 1 && sqlite3_column_int(st, 1) == 1);
    CHECK(sqlite3_column_int(st, 2) == 2 && sqlite3_column_int(st, 3) == 2);
    sqlite3_finalize(st);
    sqlite3_close(db);
    std::cout << "PASS testIndexMaintenance\n";
}

// Closing leaves the rest of a startup sweep for the next launch.
void testShutdownAbandonsStartupSweep()
{
    constexpr int kShards = 256;
    constexpr int kFilesPerShard = 80;
    TempDir tmp;
    StoreConfig cfg;
    cfg.cacheDir = (tmp.path / "cache").string();
    cfg.workerThreads = 1;
    const auto orphan = [&](int shard, int file) {
        char prefix[3];
        char suffix[7];
        std::snprintf(prefix, sizeof(prefix), "%02x", static_cast<unsigned>(shard) & 0xFFU);
        std::snprintf(suffix, sizeof(suffix), "%06x", static_cast<unsigned>(file) & 0xFFFFFFU);
        return tmp.path / "cache/artwork-v2" / prefix / (prefix + std::string(56, 'a') + suffix + "-64.jpg");
    };
    for (int s = 0; s < kShards; ++s) {
        for (int f = 0; f < kFilesPerShard; ++f) writeFileBytes(orphan(s, f), {1});
    }
    {
        ArtworkStore store(cfg);
        const auto started = [&] {
            for (int s = 0; s < kShards; ++s) {
                if (!fs::exists(orphan(s, 0))) return true;
            }
            return false;
        };
        while (!started()) std::this_thread::yield();
        store.shutdown();
        CHECK(!store.stats().startupSweepDone);
    }
    int left = 0;
    for (int s = 0; s < kShards; ++s) {
        for (int f = 0; f < kFilesPerShard; ++f) left += fs::exists(orphan(s, f)) ? 1 : 0;
    }
    CHECK(left > 0);

    ArtworkStore store(cfg);
    store.waitForIdle();
    CHECK(store.stats().startupSweepDone);
    CHECK(store.stats().orphanFilesRemoved == static_cast<std::uint64_t>(left));
    std::cout << "PASS testShutdownAbandonsStartupSweep\n";
}

// 10. Extension multi-size ingest never downgrades a higher-tier ext_ref_alias,
//     and higher-tier ingest upgrades a lower-tier alias cleanly.
void testExtensionMultiSizeAliasNoDowngrade()
{
    TempDir tmp;
    StoreConfig cfg;
    cfg.cacheDir = (tmp.path / "cache").string();
    cfg.workerThreads = 2;
    ArtworkStore store(cfg);
    store.waitForIdle();

    // Case A: 512 px ingested first, then a distinct 256 px variant under the same (ext, conn, ref).
    const auto img512 = makeNoisyJpegBytes(512, 512, 4242);
    const auto img256 = makeNoisyJpegBytes(256, 256, 9898);
    const std::string sha512 = sha256Hex(img512);
    const std::string sha256 = sha256Hex(img256);
    CHECK(sha512 != sha256);

    const auto r512 = ingestExtSync(store, "org.test.ext", "conn-a", "cover-1", img512, sha512, 512);
    CHECK(r512.status == ResolveStatus::Ready);
    CHECK(r512.contentId == sha512);
    CHECK(r512.tier == 512);

    // 512 px ingest populates 64, 128, 256, and 512 renditions.
    CHECK(store.probeExtension("org.test.ext", "conn-a", "cover-1", "", 64).hit);
    CHECK(store.probeExtension("org.test.ext", "conn-a", "cover-1", "", 128).hit);
    CHECK(store.probeExtension("org.test.ext", "conn-a", "cover-1", "", 256).hit);
    CHECK(store.probeExtension("org.test.ext", "conn-a", "cover-1", "", 512).hit);

    // Ingesting a smaller 256 px variant under the same ref must NOT downgrade the alias.
    const auto r256 = ingestExtSync(store, "org.test.ext", "conn-a", "cover-1", img256, sha256, 256);
    CHECK(r256.status == ResolveStatus::Ready);
    CHECK(r256.contentId == sha256);

    const auto probe256After = store.probeExtension("org.test.ext", "conn-a", "cover-1", "", 256);
    const auto probe512After = store.probeExtension("org.test.ext", "conn-a", "cover-1", "", 512);
    CHECK(probe256After.hit && probe256After.contentId == sha512 && probe256After.tier == 256);
    CHECK(probe512After.hit && probe512After.contentId == sha512 && probe512After.tier == 512);

    // Case B: 256 px ingested first, then 512 px upgrades the alias so both tiers hit the 512 px blob.
    const auto r256First = ingestExtSync(store, "org.test.ext", "conn-a", "cover-2", img256, sha256, 256);
    CHECK(r256First.status == ResolveStatus::Ready);
    CHECK(store.probeExtension("org.test.ext", "conn-a", "cover-2", "", 256).contentId == sha256);
    CHECK(!store.probeExtension("org.test.ext", "conn-a", "cover-2", "", 512).hit);

    const auto r512Upgrade = ingestExtSync(store, "org.test.ext", "conn-a", "cover-2", img512, sha512, 512);
    CHECK(r512Upgrade.status == ResolveStatus::Ready);
    const auto upgraded256 = store.probeExtension("org.test.ext", "conn-a", "cover-2", "", 256);
    const auto upgraded512 = store.probeExtension("org.test.ext", "conn-a", "cover-2", "", 512);
    CHECK(upgraded256.hit && upgraded256.contentId == sha512 && upgraded256.tier == 256);
    CHECK(upgraded512.hit && upgraded512.contentId == sha512 && upgraded512.tier == 512);

    std::cout << "PASS testExtensionMultiSizeAliasNoDowngrade\n";
}

// Giving a cover its read permission back is enough to show it.
void testUnreadableCoverIsNotAMissingCover()
{
    if (::geteuid() == 0) {
        std::cout << "SKIP testUnreadableCoverIsNotAMissingCover: root reads every file\n";
        return;
    }
    TempDir tmp;
    StoreConfig cfg;
    cfg.cacheDir = (tmp.path / "cache").string();
    cfg.workerThreads = 1;
    const fs::path album = tmp.path / "album";
    const fs::path image = album / "cover.png";
    const auto cover = makeSolidPngBytes(300, 300, 220, 20, 20);
    writeFileBytes(image, cover);
    fs::permissions(image, fs::perms::none);
    {
        ArtworkStore store(cfg);
        CHECK(resolveLocalSync(store, album.string(), "", 256).status == ResolveStatus::TransientMissing);
        fs::permissions(image, fs::perms::owner_read);
        CHECK(resolveLocalSync(store, album.string(), "", 256).contentId == sha256Hex(cover));
    }
    // An album without any image is still settled at once.
    const fs::path bare = tmp.path / "bare";
    fs::create_directories(bare);
    ArtworkStore store(cfg);
    CHECK(resolveLocalSync(store, bare.string(), "", 256).status == ResolveStatus::DefinitiveMissing);
    CHECK(resolveLocalSync(store, bare.string(), "", 256).status == ResolveStatus::DefinitiveMissing);
    std::cout << "PASS testUnreadableCoverIsNotAMissingCover\n";
}

// 11. probeByContentId exact tier miss vs allowLowerTierFallback returning largest live lower tier.
void testProbeByContentIdLowerTierFallback()
{
    TempDir tmp;
    StoreConfig cfg;
    cfg.cacheDir = (tmp.path / "cache").string();
    cfg.workerThreads = 2;
    ArtworkStore store(cfg);
    store.waitForIdle();

    const auto img256 = makeNoisyJpegBytes(256, 256, 7331);
    const std::string sha = sha256Hex(img256);

    const auto ing = ingestExtSync(store, "org.test.ext", "conn-fb", "cover-256", img256, sha, 256);
    CHECK(ing.status == ResolveStatus::Ready);
    CHECK(ing.contentId == sha);
    CHECK(ing.tier == 256);
    CHECK(fs::exists(ing.path));

    // Exact probe at 512 px misses because only {64, 128, 256} were materialized.
    const auto exactMiss = store.probeByContentId(sha, 512, true, false);
    CHECK(!exactMiss.hit);

    // Lower-tier fallback at 512 px hits the largest live on-disk tier (256 px).
    const auto fallbackHit = store.probeByContentId(sha, 512, true, true);
    CHECK(fallbackHit.hit);
    CHECK(fallbackHit.contentId == sha);
    CHECK(fallbackHit.tier == 256);
    CHECK(fallbackHit.path == ing.path);
    CHECK(fs::exists(fallbackHit.path));

    // Exact probe at 256 px still returns 256 px directly.
    const auto exactHit = store.probeByContentId(sha, 256, true, true);
    CHECK(exactHit.hit);
    CHECK(exactHit.tier == 256);
    CHECK(exactHit.path == ing.path);

    // A private locator is invisible to a public or unrelated account request.
    CHECK(!store.probeExtension("org.test.ext", "", "cover-256", "", 64).hit);
    CHECK(lookupExtSync(store, "org.test.ext", "", "cover-256", "", 64).status != ResolveStatus::Ready);
    const auto otherConnProbe = store.probeExtension("org.test.ext", "conn-other", "cover-256", "", 64);
    CHECK(!otherConnProbe.hit);

    // probeExtension with allowLowerTierFallback returns highest available disk tier (by sha and by alias).
    CHECK(!store.probeExtension("org.test.ext", "conn-fb", "cover-256", "", 512, true, false).hit);
    const auto extAliasFallback = store.probeExtension("org.test.ext", "conn-fb", "cover-256", "", 1024, true, true);
    CHECK(extAliasFallback.hit);
    CHECK(extAliasFallback.contentId == sha);
    CHECK(extAliasFallback.tier == 256);
    CHECK(extAliasFallback.path == ing.path);

    CHECK(!store.probeExtension("org.test.ext", "conn-other", "other-ref", sha, 512, true, false).hit);
    const auto extShaFallback = store.probeExtension("org.test.ext", "conn-other", "other-ref", sha, 1024, true, true);
    CHECK(extShaFallback.hit);
    CHECK(extShaFallback.contentId == sha);
    CHECK(extShaFallback.tier == 256);
    CHECK(extShaFallback.path == ing.path);

    std::cout << "PASS testProbeByContentIdLowerTierFallback\n";
}

// 12. ext_subject_alias write/probe, strict privacy isolation, provisional & replacement rules,
//     coalesced shared-cover ingest, and clear().
void testExtensionSubjectAliasPrivacyAndReplacement()
{
    TempDir tmp;
    StoreConfig cfg;
    cfg.cacheDir = (tmp.path / "cache").string();
    cfg.workerThreads = 1; // deterministic coalescing test
    cfg.runLegacyCleanup = false;
    cfg.runStartupSweep = false;
    ArtworkStore store(cfg);
    store.waitForIdle();

    const auto imgA = makeNoisyJpegBytes(512, 512, 1111);
    const auto imgB = makeNoisyJpegBytes(256, 256, 2222);
    const auto imgC = makeNoisyJpegBytes(128, 128, 3333);
    const auto imgD = makeNoisyJpegBytes(64, 64, 4444);
    const std::string shaA = sha256Hex(imgA);
    const std::string shaB = sha256Hex(imgB);
    const std::string shaC = sha256Hex(imgC);
    const std::string shaD = sha256Hex(imgD);

    // 1. Account-scoped subject alias: strict privacy isolation.
    const std::string privSubj = "muzaiten-ext:org.test.ytm/private-playlist-1";
    const auto rPriv = ingestExtSync(store, "org.test.ytm", "acct-1", "ref-priv-1",
                                     imgA, shaA, 256, false, privSubj, false, "acct-1");
    CHECK(rPriv.status == ResolveStatus::Ready);

    const auto hitAcct1 = store.probeExtensionSubject("org.test.ytm", "acct-1", privSubj, 256);
    CHECK(hitAcct1.hit && hitAcct1.contentId == shaA && hitAcct1.tier == 256);
    // Lower-tier fallback works via probeExtensionSubject too.
    CHECK(!store.probeExtensionSubject("org.test.ytm", "acct-1", privSubj, 512, true, false).hit);
    const auto hitAcct1Fb = store.probeExtensionSubject("org.test.ytm", "acct-1", privSubj, 1024, true, true);
    CHECK(hitAcct1Fb.hit && hitAcct1Fb.contentId == shaA && hitAcct1Fb.tier == 256);

    // Empty connectionId (public) and distinct account MUST NOT see acct-1's private row!
    CHECK(!store.probeExtensionSubject("org.test.ytm", "", privSubj, 256).hit);
    CHECK(!store.probeExtensionSubject("org.test.ytm", "", privSubj, 64, false, true).hit);
    CHECK(!store.probeExtensionSubject("org.test.ytm", "acct-2", privSubj, 256).hit);
    CHECK(!store.probeExtensionSubject("org.test.ytm", "acct-2", privSubj, 64, false, true).hit);

    // 2. Public subject alias is visible to public ("") and as fallback to accounts,
    //    while an exact account-scoped row overrides the public row.
    const std::string pubSubj = "muzaiten-ext:org.test.ytm/album-public-1";
    const auto rPub = ingestExtSync(store, "org.test.ytm", "acct-1", "ref-pub-1",
                                    imgB, shaB, 256, false, pubSubj, false, "");
    CHECK(rPub.status == ResolveStatus::Ready);

    CHECK(store.probeExtensionSubject("org.test.ytm", "", pubSubj, 256).contentId == shaB);
    CHECK(store.probeExtensionSubject("org.test.ytm", "acct-1", pubSubj, 256).contentId == shaB);
    CHECK(store.probeExtensionSubject("org.test.ytm", "acct-2", pubSubj, 256).contentId == shaB);

    // Add an account-scoped override for acct-1 on the same subjectUri.
    store.recordExtensionSubjectAlias("org.test.ytm", "acct-1", pubSubj, shaA, "ref-override-1", false);
    CHECK(store.probeExtensionSubject("org.test.ytm", "acct-1", pubSubj, 256).contentId == shaA);
    CHECK(store.probeExtensionSubject("org.test.ytm", "", pubSubj, 256).contentId == shaB);
    CHECK(store.probeExtensionSubject("org.test.ytm", "acct-2", pubSubj, 256).contentId == shaB);

    // 3. Provisional vs non-provisional & replacement rules.
    const auto r512A = ingestExtSync(store, "org.test.ytm", "acct-1", "ref-512a", imgA, shaA, 512);
    const auto r64D = ingestExtSync(store, "org.test.ytm", "acct-1", "ref-64d", imgD, shaD, 64);
    const auto r128C = ingestExtSync(store, "org.test.ytm", "acct-1", "ref-128c", imgC, shaC, 128);
    CHECK(r512A.status == ResolveStatus::Ready && r64D.status == ResolveStatus::Ready
          && r128C.status == ResolveStatus::Ready);

    // 3a. Provisional row (512px) is upgraded by a non-provisional row (even at lower tier 64px).
    const std::string provSubj = "muzaiten-ext:org.test.ytm/track-prov";
    store.recordExtensionSubjectAlias("org.test.ytm", "", provSubj, shaA, "ref-prov", /*provisional=*/true);
    CHECK(store.probeExtensionSubject("org.test.ytm", "", provSubj, 512).contentId == shaA);

    store.recordExtensionSubjectAlias("org.test.ytm", "", provSubj, shaD, "ref-canon", /*provisional=*/false);
    CHECK(store.probeExtensionSubject("org.test.ytm", "", provSubj, 64).contentId == shaD);
    CHECK(!store.probeExtensionSubject("org.test.ytm", "", provSubj, 512).hit);

    // 3b. Non-provisional row is NEVER overwritten by a provisional row (even with higher tier & new ref).
    store.recordExtensionSubjectAlias("org.test.ytm", "", provSubj, shaA, "ref-prov-new", /*provisional=*/true);
    CHECK(store.probeExtensionSubject("org.test.ytm", "", provSubj, 64).contentId == shaD);
    CHECK(!store.probeExtensionSubject("org.test.ytm", "", provSubj, 512).hit);

    // 3c. Different non-provisional sourceRef replaces an earlier non-provisional row (even lower tier 64 vs 512).
    const std::string repSubj = "muzaiten-ext:org.test.ytm/track-replace";
    store.recordExtensionSubjectAlias("org.test.ytm", "", repSubj, shaA, "ref-v1", /*provisional=*/false);
    CHECK(store.probeExtensionSubject("org.test.ytm", "", repSubj, 512).contentId == shaA);
    store.recordExtensionSubjectAlias("org.test.ytm", "", repSubj, shaD, "ref-v2", /*provisional=*/false);
    CHECK(store.probeExtensionSubject("org.test.ytm", "", repSubj, 64).contentId == shaD);
    CHECK(!store.probeExtensionSubject("org.test.ytm", "", repSubj, 512).hit);

    // 3d. Same sourceRef lower tier does NOT downgrade a higher-tier contentId,
    //     while a higher tier upgrades cleanly.
    const std::string noDownSubj = "muzaiten-ext:org.test.ytm/track-nodown";
    store.recordExtensionSubjectAlias("org.test.ytm", "", noDownSubj, shaA, "ref-same", /*provisional=*/false);
    CHECK(store.probeExtensionSubject("org.test.ytm", "", noDownSubj, 512).contentId == shaA);
    store.recordExtensionSubjectAlias("org.test.ytm", "", noDownSubj, shaC, "ref-same", /*provisional=*/false);
    CHECK(store.probeExtensionSubject("org.test.ytm", "", noDownSubj, 512).contentId == shaA);
    CHECK(store.probeExtensionSubject("org.test.ytm", "", noDownSubj, 128).contentId == shaA);

    // Same sourceRef higher tier upgrades 64 -> 512.
    const std::string upSubj = "muzaiten-ext:org.test.ytm/track-upgrade";
    store.recordExtensionSubjectAlias("org.test.ytm", "", upSubj, shaD, "ref-up", /*provisional=*/false);
    CHECK(store.probeExtensionSubject("org.test.ytm", "", upSubj, 64).contentId == shaD);
    store.recordExtensionSubjectAlias("org.test.ytm", "", upSubj, shaA, "ref-up", /*provisional=*/false);
    CHECK(store.probeExtensionSubject("org.test.ytm", "", upSubj, 512).contentId == shaA);

    // Empty sourceRef does not downgrade existing higher-tier contentId,
    // and populating an empty existing source_ref enables subsequent distinct-ref replacement.
    const std::string emptyRefSubj = "muzaiten-ext:org.test.ytm/track-emptyref";
    store.recordExtensionSubjectAlias("org.test.ytm", "", emptyRefSubj, shaA, "", /*provisional=*/false);
    store.recordExtensionSubjectAlias("org.test.ytm", "", emptyRefSubj, shaC, "ref-known", /*provisional=*/false);
    CHECK(store.probeExtensionSubject("org.test.ytm", "", emptyRefSubj, 512).contentId == shaA);
    store.recordExtensionSubjectAlias("org.test.ytm", "", emptyRefSubj, shaD, "ref-different", /*provisional=*/false);
    CHECK(store.probeExtensionSubject("org.test.ytm", "", emptyRefSubj, 64).contentId == shaD);

    // 4. Coalesced ingest with shared cover bytes records aliases for EVERY coalesced caller.
    const auto sharedBytes = makeNoisyJpegBytes(300, 300, 5555);
    const std::string sharedSha = sha256Hex(sharedBytes);
    const fs::path blockerDir = tmp.path / "coalesce_blocker";
    writeFileBytes(blockerDir / "cover.png", makeSolidPngBytes(128, 128, 10, 20, 30));

    std::promise<void> workerBusy;
    std::promise<void> releaseWorker;
    auto releaseFut = releaseWorker.get_future().share();
    store.resolveLocalAsync(blockerDir.string(), "", 128, false, Priority::Critical, false, false,
                            [&](ResolveResult) {
                                workerBusy.set_value();
                                releaseFut.wait();
                            });
    workerBusy.get_future().wait();

    const auto decodeBeforeCoalesce = store.stats().decodeCount;
    std::promise<ResolveResult> p1, p2;
    auto f1 = p1.get_future();
    auto f2 = p2.get_future();

    const std::string subj1 = "muzaiten-ext:org.test.ytm/album-track-1";
    const std::string subj2 = "muzaiten-ext:org.test.ytm/album-track-2";
    store.ingestExtensionBytesAsync("org.test.ytm", "acct-1", "ref-shared-1", sharedBytes, sharedSha,
                                    256, false, Priority::Viewport, false,
                                    [&p1](ResolveResult r) { p1.set_value(std::move(r)); },
                                    subj1, /*subjectProvisional=*/false, /*subjectConnectionId=*/"");
    store.ingestExtensionBytesAsync("org.test.ytm", "acct-2", "ref-shared-2", sharedBytes, sharedSha,
                                    256, false, Priority::Viewport, false,
                                    [&p2](ResolveResult r) { p2.set_value(std::move(r)); },
                                    subj2, /*subjectProvisional=*/false, /*subjectConnectionId=*/"acct-2");

    releaseWorker.set_value();
    const auto res1 = f1.get();
    const auto res2 = f2.get();
    store.waitForIdle();

    CHECK(res1.status == ResolveStatus::Ready && res1.contentId == sharedSha);
    CHECK(res2.status == ResolveStatus::Ready && res2.contentId == sharedSha);
    CHECK(store.stats().decodeCount == decodeBeforeCoalesce + 1); // Coalesced into ONE decode!

    // Both subject aliases and both ref aliases were persisted with their exact privacy scopes.
    CHECK(store.probeExtensionSubject("org.test.ytm", "", subj1, 256).contentId == sharedSha);
    CHECK(store.probeExtensionSubject("org.test.ytm", "acct-2", subj2, 256).contentId == sharedSha);
    CHECK(!store.probeExtensionSubject("org.test.ytm", "", subj2, 256).hit);
    CHECK(!store.probeExtensionSubject("org.test.ytm", "acct-1", subj2, 256).hit);
    CHECK(store.probeExtension("org.test.ytm", "acct-1", "ref-shared-1", "", 256).contentId == sharedSha);
    CHECK(store.probeExtension("org.test.ytm", "acct-2", "ref-shared-2", "", 256).contentId == sharedSha);

    // 5. clear() wipes ext_subject_alias cleanly.
    store.clear();
    CHECK(!store.probeExtensionSubject("org.test.ytm", "", subj1, 256).hit);
    CHECK(!store.probeExtensionSubject("org.test.ytm", "acct-2", subj2, 256).hit);
    CHECK(!store.probeExtensionSubject("org.test.ytm", "acct-1", privSubj, 256).hit);
    {
        sqlite3 *db = nullptr;
        CHECK(sqlite3_open_v2(store.dbPath().c_str(), &db, SQLITE_OPEN_READONLY, nullptr) == SQLITE_OK);
        sqlite3_stmt *st = nullptr;
        CHECK(sqlite3_prepare_v2(db, "SELECT COUNT(*) FROM ext_subject_alias", -1, &st, nullptr) == SQLITE_OK);
        CHECK(sqlite3_step(st) == SQLITE_ROW);
        CHECK(sqlite3_column_int64(st, 0) == 0);
        sqlite3_finalize(st);
        sqlite3_close(db);
    }

    std::cout << "PASS testExtensionSubjectAliasPrivacyAndReplacement\n";
}

// 13. Additive schema migration: opening an existing v1 artwork-v2.sqlite creates ext_subject_alias
//     and bumps user_version without dropping existing renditions or alias rows.
void testAdditiveSubjectAliasMigration()
{
    TempDir tmp;
    const fs::path cacheDir = tmp.path / "cache";
    const fs::path storeDir = cacheDir / "artwork-v2";
    const fs::path dbPath = cacheDir / "artwork-v2.sqlite";
    fs::create_directories(storeDir);

    const auto coverBytes = makeSolidPngBytes(256, 256, 80, 160, 240);
    const std::string cid = sha256Hex(coverBytes);
    const std::string relPath = cid.substr(0, 2) + "/" + cid + "-256.jpg";
    writeFileBytes(storeDir / relPath, coverBytes);

    // Construct a schema v1 database without ext_subject_alias.
    {
        sqlite3 *db = nullptr;
        CHECK(sqlite3_open_v2(dbPath.c_str(), &db, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, nullptr) == SQLITE_OK);
        const char *v1Sql =
            "CREATE TABLE source_alias ("
            "  source_key TEXT PRIMARY KEY, mtime_ns INTEGER NOT NULL, file_size INTEGER NOT NULL,"
            "  content_id TEXT NOT NULL, updated_at INTEGER NOT NULL);"
            "CREATE TABLE folder_probe ("
            "  dir_path TEXT PRIMARY KEY, dir_mtime_ns INTEGER NOT NULL, subdirs_digest TEXT NOT NULL,"
            "  resolved_path TEXT NOT NULL, updated_at INTEGER NOT NULL);"
            "CREATE TABLE ext_ref_alias ("
            "  extension_id TEXT NOT NULL, connection_id TEXT NOT NULL, artwork_ref TEXT NOT NULL,"
            "  content_id TEXT NOT NULL, updated_at INTEGER NOT NULL,"
            "  PRIMARY KEY (extension_id, connection_id, artwork_ref));"
            "CREATE TABLE renditions ("
            "  content_id TEXT NOT NULL, tier INTEGER NOT NULL, format INTEGER NOT NULL,"
            "  rel_path TEXT NOT NULL, bytes INTEGER NOT NULL, opaque INTEGER NOT NULL,"
            "  avg_rgb INTEGER NOT NULL, last_access INTEGER NOT NULL,"
            "  last_delivered_ext INTEGER NOT NULL DEFAULT 0,"
            "  PRIMARY KEY (content_id, tier));"
            "CREATE INDEX idx_renditions_last_access ON renditions(last_access, content_id, tier);"
            "PRAGMA user_version=1;";
        CHECK(sqlite3_exec(db, v1Sql, nullptr, nullptr, nullptr) == SQLITE_OK);

        const std::string insertSql =
            "INSERT INTO renditions VALUES ('" + cid + "', 256, 0, '" + relPath + "', "
            + std::to_string(coverBytes.size()) + ", 1, 5284080, 1000, 1000);"
            "INSERT INTO ext_ref_alias VALUES ('org.test.mig', 'conn-mig', 'ref-mig', '" + cid + "', 1000);"
            "INSERT INTO ext_ref_alias VALUES ('org.test.mig', '', 'ambiguous', '" + cid + "', 1000);"
            "INSERT INTO source_alias VALUES ('file:/mig/cover.jpg', 1234, 5678, '" + cid + "', 1000);"
            "INSERT INTO folder_probe VALUES ('/mig', 1234, '', '/mig/cover.jpg', 1000);";
        CHECK(sqlite3_exec(db, insertSql.c_str(), nullptr, nullptr, nullptr) == SQLITE_OK);
        sqlite3_close(db);
    }

    StoreConfig cfg;
    cfg.cacheDir = cacheDir.string();
    cfg.workerThreads = 1;
    cfg.runLegacyCleanup = false;
    cfg.runStartupSweep = false;
    ArtworkStore store(cfg);
    store.waitForIdle();

    // Existing rows survive intact!
    const auto byCid = store.probeByContentId(cid, 256);
    CHECK(byCid.hit && byCid.contentId == cid && byCid.tier == 256);
    const auto byExt = store.probeExtension("org.test.mig", "conn-mig", "ref-mig", "", 256);
    CHECK(byExt.hit && byExt.contentId == cid && byExt.tier == 256);
    CHECK(!store.probeExtension("org.test.mig", "", "ambiguous", "", 256).hit);
    CHECK(!store.probeExtension("org.test.mig", "other", "ambiguous", "", 256).hit);
    const auto byLocal = store.probeLocal("/mig", "", 256);
    CHECK(!byLocal.hit); // An absent source cannot authorize a cached rendition.

    // Newly added ext_subject_alias works immediately and user_version bumped to 3.
    store.recordExtensionSubjectAlias("org.test.mig", "", "muzaiten-ext:org.test.mig/migrated",
                                      cid, "ref-mig", false);
    const auto bySubj = store.probeExtensionSubject("org.test.mig", "", "muzaiten-ext:org.test.mig/migrated", 256);
    CHECK(bySubj.hit && bySubj.contentId == cid && bySubj.tier == 256);

    {
        sqlite3 *db = nullptr;
        CHECK(sqlite3_open_v2(dbPath.c_str(), &db, SQLITE_OPEN_READONLY, nullptr) == SQLITE_OK);
        sqlite3_stmt *st = nullptr;
        CHECK(sqlite3_prepare_v2(db, "PRAGMA user_version;", -1, &st, nullptr) == SQLITE_OK);
        CHECK(sqlite3_step(st) == SQLITE_ROW);
        CHECK(sqlite3_column_int(st, 0) == 3);
        sqlite3_finalize(st);
        sqlite3_close(db);
    }

    std::cout << "PASS testAdditiveSubjectAliasMigration\n";
}

// 18. Eviction must not unlink files or decrement accounting when the SQLite
//     transaction fails (e.g., SQLITE_BUSY), and missing files on disk must
//     never yield ResolveStatus::Ready with empty bytes.
void testEvictionRollbackAndPostCommitUnlink()
{
    TempDir tmp;
    const fs::path cacheDir = tmp.path / "cache";

    StoreConfig cfg;
    cfg.cacheDir = cacheDir.string();
    cfg.fixedBudgetBytes = 10 * 1024 * 1024;
    cfg.minFixedBudgetBytes = 4 * 1024;
    cfg.workerThreads = 1;
    cfg.runLegacyCleanup = false;
    cfg.runStartupSweep = false;

    ArtworkStore store(cfg);
    store.waitForIdle();

    std::vector<std::string> renditionPaths;
    for (int i = 0; i < 6; ++i) {
        const auto bytes = makeNoisyJpegBytes(512, 512, 700 + i);
        const std::string cid = sha256Hex(bytes);
        const auto res = ingestExtSync(store, "org.test.evict", "acct", "ref-" + std::to_string(i),
                                       bytes, cid, 512);
        CHECK(res.status == ResolveStatus::Ready);
        CHECK(!res.path.empty());
        CHECK(fs::exists(res.path));
        renditionPaths.push_back(res.path);
    }

    const auto beforeStatus = store.status();
    CHECK(beforeStatus.usedBytes > 4 * 1024);
    CHECK(beforeStatus.entryCount >= 6);

    // Hold an exclusive write lock on the SQLite DB from a second connection so
    // evictIfOverBudgetLocked's BEGIN IMMEDIATE fails with SQLITE_BUSY.
    sqlite3 *locker = nullptr;
    CHECK(sqlite3_open_v2(store.dbPath().c_str(), &locker, SQLITE_OPEN_READWRITE, nullptr) == SQLITE_OK);
    CHECK(sqlite3_exec(locker, "BEGIN EXCLUSIVE;", nullptr, nullptr, nullptr) == SQLITE_OK);

    store.setFixedBudgetBytes(4 * 1024);
    store.waitForIdle();

    // Every rendition file on disk and all pool counters must remain intact
    // because the eviction transaction could not commit.
    for (const std::string &path : renditionPaths) {
        CHECK(fs::exists(path));
    }
    const auto whileLockedStatus = store.status();
    CHECK(whileLockedStatus.usedBytes == beforeStatus.usedBytes);
    CHECK(whileLockedStatus.entryCount == beforeStatus.entryCount);

    CHECK(sqlite3_exec(locker, "ROLLBACK;", nullptr, nullptr, nullptr) == SQLITE_OK);
    sqlite3_close(locker);

    // Trigger trim now that the lock is released: rows commit and files unlink.
    store.setFixedBudgetBytes(4 * 1024);
    store.waitForIdle();
    const auto afterTrimStatus = store.status();
    CHECK(afterTrimStatus.usedBytes < beforeStatus.usedBytes);
    CHECK(afterTrimStatus.entryCount < beforeStatus.entryCount);

    // Unlink a surviving rendition file on disk and verify resolve with
    // readBytes=true never reports Ready with empty bytes.
    std::string survivingPath;
    for (const std::string &path : renditionPaths) {
        if (fs::exists(path)) {
            survivingPath = path;
            break;
        }
    }
    if (!survivingPath.empty()) {
        ::unlink(survivingPath.c_str());
    }
    for (int i = 0; i < 6; ++i) {
        std::promise<ResolveResult> prom;
        auto fut = prom.get_future();
        store.lookupExtensionAsync(
            "org.test.evict", "acct", "ref-" + std::to_string(i), "", 512, false,
            Priority::Viewport, true, [&](ResolveResult r) { prom.set_value(std::move(r)); });
        const ResolveResult res = fut.get();
        if (res.status == ResolveStatus::Ready) {
            CHECK(!res.bytes.empty());
        }
    }

    std::cout << "PASS testEvictionRollbackAndPostCommitUnlink\n";
}

} // namespace

int main()
{
    testCanonicalTiers();
    testSourceByteSha256Dedup();
    testTiffAlphaKeepsColors();
    testMultiTierAndCodecInvariants();
    testJpegOrientationIsApplied();
    testLocalSourceRevalidation();
    testFailedWriteIsNotAMissingCover();
    testLocalEmbeddedSelectionAcrossRestart();
    testEmbeddedFrontCoverIsPreferred();
    testReplacementCoverStaysWithItsSong();
    testFolderProbeCacheAndInvalidation();
    testDamagedCoverFallsBackToAnotherImage();
    testExtensionAliasAndReconnectSurvival();
    testAppleDoubleFilesAreNotCovers();
    testOneDialBudgetLruAndOrphanSweep();
    testDamagedIndexIsRebuilt();
    testLegacyMigrationCleanup();
    testNearlyFullDiskKeepsVisibleCovers();
    testPriorityOrderingAndCancellation();
    testBusyFileIsNotAMissingCover();
    testWarmProbesBatchedTouchAndReconcile();
    testAlbumNameIsNotAnotherSleevePart();
    testExtensionOwnershipAndSelection();
    testIndexMaintenance();
    testShutdownAbandonsStartupSweep();
    testExtensionMultiSizeAliasNoDowngrade();
    testUnreadableCoverIsNotAMissingCover();
    testProbeByContentIdLowerTierFallback();
    testExtensionSubjectAliasPrivacyAndReplacement();
    testAdditiveSubjectAliasMigration();
    testEvictionRollbackAndPostCommitUnlink();

    if (gFailures > 0) {
        std::cerr << gFailures << " check(s) failed\n";
        return 1;
    }
    std::cout << "ALL ArtworkStore tests passed!\n";
    return 0;
}

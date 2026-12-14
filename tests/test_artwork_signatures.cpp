#include "features/ArtworkPdq.h"
#include "features/ArtworkSignatures.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#ifdef MUZAITEN_HAS_LIBPNG
#include <png.h>
#endif

namespace {

using namespace muzaiten::features;

int gFailures = 0;

void check(bool cond, std::string_view msg)
{
    if (!cond) {
        std::cerr << "FAIL: " << msg << "\n";
        ++gFailures;
    }
}

std::string toHex(std::span<const std::uint8_t> bytes)
{
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out;
    out.reserve(bytes.size() * 2);
    for (const std::uint8_t b : bytes) {
        out.push_back(kHex[b >> 4]);
        out.push_back(kHex[b & 0x0FU]);
    }
    return out;
}

std::vector<std::uint8_t> makeGradient(int w, int h)
{
    std::vector<std::uint8_t> buf(static_cast<std::size_t>(w) * static_cast<std::size_t>(h) * 3);
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            const std::size_t i = (static_cast<std::size_t>(y) * static_cast<std::size_t>(w) + static_cast<std::size_t>(x)) * 3;
            buf[i] = static_cast<std::uint8_t>((x * 255) / std::max(1, w - 1));
            buf[i + 1] = static_cast<std::uint8_t>((y * 255) / std::max(1, h - 1));
            buf[i + 2] = static_cast<std::uint8_t>(((x ^ y) * 3) & 255);
        }
    }
    return buf;
}

std::vector<std::uint8_t> makeLetterbox(int w, int h, int bar)
{
    const int innerH = h - 2 * bar;
    const auto inner = makeGradient(w, innerH);
    std::vector<std::uint8_t> buf(static_cast<std::size_t>(w) * static_cast<std::size_t>(h) * 3);
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            const std::size_t i = (static_cast<std::size_t>(y) * static_cast<std::size_t>(w) + static_cast<std::size_t>(x)) * 3;
            if (y < bar || y >= h - bar) {
                buf[i] = 16;
                buf[i + 1] = 16;
                buf[i + 2] = 18;
            } else {
                const std::size_t j = (static_cast<std::size_t>(y - bar) * static_cast<std::size_t>(w)
                                       + static_cast<std::size_t>(x)) * 3;
                buf[i] = inner[j];
                buf[i + 1] = inner[j + 1];
                buf[i + 2] = inner[j + 2];
            }
        }
    }
    return buf;
}

std::vector<std::uint8_t> makeFlat(int w, int h, std::uint8_t r, std::uint8_t g, std::uint8_t b)
{
    std::vector<std::uint8_t> buf(static_cast<std::size_t>(w) * static_cast<std::size_t>(h) * 3);
    for (std::size_t i = 0; i < buf.size(); i += 3) {
        buf[i] = r;
        buf[i + 1] = g;
        buf[i + 2] = b;
    }
    return buf;
}

std::vector<std::uint8_t> makePortraitStriped(int w, int h)
{
    constexpr std::array<std::array<int, 3>, 5> kBands{{
        {220, 40, 40}, {240, 200, 30}, {30, 170, 80}, {40, 90, 220}, {160, 40, 180},
    }};
    std::vector<std::uint8_t> buf(static_cast<std::size_t>(w) * static_cast<std::size_t>(h) * 3);
    for (int y = 0; y < h; ++y) {
        const auto &c = kBands[static_cast<std::size_t>((y * 5) / h) % 5];
        for (int x = 0; x < w; ++x) {
            const std::size_t i = (static_cast<std::size_t>(y) * static_cast<std::size_t>(w) + static_cast<std::size_t>(x)) * 3;
            buf[i] = static_cast<std::uint8_t>((c[0] + (x % 17)) & 255);
            buf[i + 1] = static_cast<std::uint8_t>((c[1] + (y % 13)) & 255);
            buf[i + 2] = static_cast<std::uint8_t>(c[2]);
        }
    }
    return buf;
}

std::vector<std::uint8_t> makePortraitUncropped(int w, int h)
{
    std::vector<std::uint8_t> buf(static_cast<std::size_t>(w) * static_cast<std::size_t>(h) * 3);
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            const std::size_t i = (static_cast<std::size_t>(y) * static_cast<std::size_t>(w) + static_cast<std::size_t>(x)) * 3;
            buf[i] = static_cast<std::uint8_t>((x * 5 + y * 3) % 256);
            buf[i + 1] = static_cast<std::uint8_t>((x * 3 + y * 7) % 256);
            buf[i + 2] = static_cast<std::uint8_t>((x * 11 + y * 2) % 256);
        }
    }
    return buf;
}

void testSyntheticGoldenVectors()
{
    struct Golden {
        const char *name;
        int w;
        int h;
        std::vector<std::uint8_t> rgb;
        ArtworkRect crop;
        const char *pdq2Hex;
        const char *placeholderHex;
        const char *paletteHex;
    };

    const std::vector<Golden> cases{
        {
            "gradient_128x128", 128, 128, makeGradient(128, 128), {0, 0, 128, 128},
            "8c351c1709de4b70faa7c23d1d60334a2875339f9e9af4ea2578ecc16971ccc634",
            "28180e570e8487876077787877777787777728f877847008ff",
            "05d052e60b19c701499983f460097700f9a1c229a4039800c07bd01809d78c008154dc038ffac3007d",
        },
        {
            "letterbox_160x220_30", 160, 220, makeLetterbox(160, 220, 30), {0, 30, 160, 160},
            "e9e8cb45844f10f8c78229b848a7ccc79f3df107969a14bab4b763c82b7963ca3d",
            "28080e570e8487876077787877777787787728f887757007ff",
            "05d247e7b5127a013ea2a02948fcd500e69afaf25708f100dc591a0556f59d00857af011e3d88f007b",
        },
        {
            "flat_64x64_coral", 64, 64, makeFlat(64, 64, 210, 85, 60), {0, 0, 64, 64},
            "000000000000000000000000000000000000000000000000000000000000000000",
            "a67a02070088888888888888888888888888888888888808ff",
            "019bac230b16dc0400",
        },
        {
            "portrait_120x180", 120, 180, makePortraitStriped(120, 180), {0, 36, 120, 108},
            "6aaa9555955595556aaa6aaa6aaa9555955595556aaa6aaa6aaa95559555955546",
            "eb160e36a07878788f87878887778878877678888ff758e6",
            "04da35fac02b2e0160883bfb26cde70140aa98d94517e301409958ed96ef680020",
        },
        {
            "portrait_uncropped_120x180", 120, 180, makePortraitUncropped(120, 180), {0, 0, 120, 180},
            "329deb4633ddea06c3dd9f56cbfcbb49560294f9061a55d8deb0fc098853018964",
            "29f8010500765574416577350753549102ab902fe6aa",
            "05cdcaeb0611d6013ea55df2a0082600e5a36e2752faf100c984dc06e7d77e009d6c9c0a74fcc70077",
        },
    };

    for (const auto &c : cases) {
        const auto sig = computeArtworkSignaturesRgb888(c.rgb.data(), c.w, c.h);
        check(sig.valid(), std::string(c.name) + ": valid");
        check(sig.crop == c.crop, std::string(c.name) + ": crop");
        check(toHex(sig.pdq2) == c.pdq2Hex, std::string(c.name) + ": pdq/2 got " + toHex(sig.pdq2));
        check(toHex(sig.placeholder) == c.placeholderHex,
              std::string(c.name) + ": placeholder/1 got " + toHex(sig.placeholder));
        check(toHex(sig.palette) == c.paletteHex,
              std::string(c.name) + ": palette/1 got " + toHex(sig.palette));

        // Placeholder decode sanity.
        int dw = 0;
        int dh = 0;
        const auto rgba = decodePlaceholderThumbHashRgba(sig.placeholder, dw, dh);
        check(dw > 0 && dh > 0 && rgba.size() == static_cast<std::size_t>(dw * dh * 4),
              std::string(c.name) + ": decodePlaceholderThumbHashRgba dimensions");
        if (c.crop.width == c.crop.height) {
            check(dw == 32 && dh == 32, std::string(c.name) + ": square placeholder decodes to 32x32");
        } else if (c.crop.width > c.crop.height) {
            check(dw == 32 && dh < 32, std::string(c.name) + ": landscape placeholder decodes to 32x<32");
        } else {
            check(dh == 32 && dw < 32, std::string(c.name) + ": portrait placeholder decodes to <32x32");
        }
        check(rgba.size() >= 4 && rgba[3] == 255, std::string(c.name) + ": placeholder alpha opaque");

        // Palette decode & primary RGB + self-similarity sanity.
        const auto primary = palettePrimaryRgb(sig.palette);
        check(primary.has_value(), std::string(c.name) + ": palettePrimaryRgb");
        check(paletteSimilarityScore(sig.palette, sig.palette) == 1000,
              std::string(c.name) + ": palette self-similarity == 1000");
    }

    // Flat coral (210, 85, 60): primary RGB must round-trip within +-1 channel!
    {
        const auto flat = computeArtworkSignaturesRgb888(64, 64, makeFlat(64, 64, 210, 85, 60));
        const auto rgb = palettePrimaryRgb(flat.palette);
        check(rgb.has_value(), "flat coral primary rgb");
        if (rgb) {
            const int r = static_cast<int>((*rgb >> 16) & 0xFFU);
            const int g = static_cast<int>((*rgb >> 8) & 0xFFU);
            const int b = static_cast<int>(*rgb & 0xFFU);
            check(std::abs(r - 210) <= 1 && std::abs(g - 85) <= 1 && std::abs(b - 60) <= 1,
                  "flat coral OKLab->sRGB roundtrip");
        }
        // Decoded placeholder pixels should also be close to coral!
        int dw = 0;
        int dh = 0;
        const auto rgba = decodePlaceholderThumbHashRgba(flat.placeholder, dw, dh);
        check(dw == 32 && dh == 32 && rgba.size() == 32 * 32 * 4, "flat coral placeholder 32x32");
        check(std::abs(static_cast<int>(rgba[0]) - 210) <= 10
              && std::abs(static_cast<int>(rgba[1]) - 85) <= 10
              && std::abs(static_cast<int>(rgba[2]) - 60) <= 10, "flat coral placeholder color");
    }

    // Tiny crop (<5 pixels): pdq/2 is 33 zero bytes, placeholder & palette still valid.
    {
        const auto tiny = computeArtworkSignaturesRgb888(4, 4, makeFlat(4, 4, 10, 200, 30));
        check(tiny.valid(), "tiny 4x4 signatures valid");
        check(std::ranges::all_of(tiny.pdq2, [](std::uint8_t b) { return b == 0; }),
              "tiny 4x4 pdq/2 all zero");
    }

    // Invalid placeholder / palette rejection.
    {
        int w = 99;
        int h = 99;
        check(decodePlaceholderThumbHashRgba({}, w, h).empty() && w == 0 && h == 0, "empty placeholder refused");
        std::vector<std::uint8_t> bit23(25, 0);
        bit23[2] = 0x80;
        check(decodePlaceholderThumbHashRgba(bit23, w, h).empty(), "bit-23 set placeholder refused");
        check(!palettePrimaryRgb({}).has_value(), "empty palette refused");
        std::vector<std::uint8_t> badSum{1, 0, 0, 0, 0, 0, 0, 0, 10};
        check(!palettePrimaryRgb(badSum).has_value(), "bad cell sum palette refused");
        check(paletteSimilarityScore(badSum, badSum) == -1, "bad palette similarity refused");
    }
}

void testPdq2Boundaries()
{
    std::array<std::uint8_t, 33> base{};
    for (std::size_t i = 0; i < 32; ++i) base[i] = 0xAA; // 128 bits set
    base[32] = 50;

    auto flipBits = [](std::array<std::uint8_t, 33> h, int count) {
        for (int i = 0; i < count; ++i) {
            h[static_cast<std::size_t>(i / 8)] ^= static_cast<std::uint8_t>(1U << (i % 8));
        }
        return h;
    };

    check(pdqIsBalanced(base), "128 bits is balanced");
    check(pdq2AreClose(base, 100, 100, flipBits(base, 29), 125, 100),
          "distance 29, quality 50, 100x100 vs 125x100 (5:4) must be close");
    check(!pdq2AreClose(base, 100, 100, flipBits(base, 30), 100, 100),
          "distance 30 must NOT be close");
    check(!pdq2AreClose(base, 99, 99, base, 100, 100),
          "width/height 99 < 100 must NOT be close");
    check(!pdq2AreClose(base, 126, 100, base, 100, 100),
          "126x100 (> 5:4) must NOT be close");
    check(!pdq2AreClose(base, 1600, 900, base, 600, 600),
          "16:9 must NOT be close");

    auto lowQ = base;
    lowQ[32] = 49;
    check(!pdq2AreClose(lowQ, 600, 600, base, 600, 600), "quality 49 must NOT be close");

    // Bit balance boundaries: 15 vs 16 set bits, 240 vs 241 set bits.
    std::array<std::uint8_t, 33> b15{};
    b15[32] = 100;
    b15[0] = 0xFF;
    b15[1] = 0x7F; // 15 bits set
    check(!pdqIsBalanced(b15), "15 set bits is NOT balanced");
    check(!pdq2AreClose(b15, 600, 600, b15, 600, 600), "15 set bits must NOT be close");

    std::array<std::uint8_t, 33> b16 = b15;
    b16[1] = 0xFF; // 16 bits set
    check(pdqIsBalanced(b16), "16 set bits IS balanced");
    check(pdq2AreClose(b16, 600, 600, b16, 600, 600), "16 set bits IS close");

    std::array<std::uint8_t, 33> b240{};
    b240.fill(0xFF);
    b240[32] = 100;
    b240[0] = 0x00;
    b240[1] = 0x00; // 240 bits set (16 cleared)
    check(pdqIsBalanced(b240), "240 set bits IS balanced");

    std::array<std::uint8_t, 33> b241 = b240;
    b241[1] = 0x01; // 241 bits set (15 cleared)
    check(!pdqIsBalanced(b241), "241 set bits is NOT balanced");
}

#ifdef MUZAITEN_HAS_LIBPNG
bool decodePngRgb888(const std::filesystem::path &path, int &width, int &height, std::vector<std::uint8_t> &rgb)
{
    FILE *fp = std::fopen(path.c_str(), "rb");
    if (!fp) return false;
    png_structp png = png_create_read_struct(PNG_LIBPNG_VER_STRING, nullptr, nullptr, nullptr);
    png_infop info = png ? png_create_info_struct(png) : nullptr;
    if (!png || !info || setjmp(png_jmpbuf(png))) {
        if (png) png_destroy_read_struct(&png, info ? &info : nullptr, nullptr);
        std::fclose(fp);
        return false;
    }
    png_init_io(png, fp);
    png_read_info(png, info);
    width = static_cast<int>(png_get_image_width(png, info));
    height = static_cast<int>(png_get_image_height(png, info));
    const png_byte colorType = png_get_color_type(png, info);
    const png_byte bitDepth = png_get_bit_depth(png, info);
    if (bitDepth == 16) png_set_strip_16(png);
    if (colorType == PNG_COLOR_TYPE_PALETTE) png_set_palette_to_rgb(png);
    if (colorType == PNG_COLOR_TYPE_GRAY && bitDepth < 8) png_set_expand_gray_1_2_4_to_8(png);
    if (colorType == PNG_COLOR_TYPE_GRAY || colorType == PNG_COLOR_TYPE_GRAY_ALPHA) png_set_gray_to_rgb(png);
    if (colorType & PNG_COLOR_MASK_ALPHA) png_set_strip_alpha(png);
    png_read_update_info(png, info);

    rgb.resize(static_cast<std::size_t>(width) * static_cast<std::size_t>(height) * 3);
    std::vector<png_bytep> rows(static_cast<std::size_t>(height));
    for (int y = 0; y < height; ++y) {
        rows[static_cast<std::size_t>(y)] = rgb.data() + static_cast<std::size_t>(y) * static_cast<std::size_t>(width) * 3;
    }
    png_read_image(png, rows.data());
    png_destroy_read_struct(&png, &info, nullptr);
    std::fclose(fp);
    return true;
}

void testMusicDataCorpusPngs()
{
    std::filesystem::path musicDataDir;
    if (const char *env = std::getenv("MUZAITEN_MUSICDATA_DIR"); env && *env) {
        musicDataDir = env;
    } else if (const char *home = std::getenv("HOME"); home && *home) {
        const auto candidate = std::filesystem::path(home) / "code" / "music-data";
        if (std::filesystem::exists(candidate / "vectors" / "artwork" / "cases.tsv")) {
            musicDataDir = candidate;
        }
    }
    if (musicDataDir.empty()) return;

    const auto artworkDir = musicDataDir / "vectors" / "artwork";
    const auto casesPath = artworkDir / "cases.tsv";
    const auto sigsPath = artworkDir / "mahaf-signatures.tsv";
    if (!std::filesystem::exists(casesPath) || !std::filesystem::exists(sigsPath)) return;

    struct ExpectedSig {
        ArtworkRect crop;
        std::string pdq2Hex;
        std::string placeholderHex;
        std::string paletteHex;
    };
    std::unordered_map<std::string, ExpectedSig> expected;
    {
        std::ifstream in(sigsPath);
        std::string line;
        while (std::getline(in, line)) {
            if (line.empty() || line[0] == '#') continue;
            std::istringstream ss(line);
            std::string file, cropStr, pdqHex, phHex, palHex;
            if (!std::getline(ss, file, '\t')) continue;
            if (!std::getline(ss, cropStr, '\t')) continue;
            if (!std::getline(ss, pdqHex, '\t')) continue;
            if (!std::getline(ss, phHex, '\t')) continue;
            if (!std::getline(ss, palHex, '\t')) continue;
            int x = 0, y = 0, w = 0, h = 0;
            if (std::sscanf(cropStr.c_str(), "%d,%d,%dx%d", &x, &y, &w, &h) == 4) {
                expected[file] = {{x, y, w, h}, pdqHex, phHex, palHex};
            }
        }
    }

    int verifiedPngs = 0;
    std::ifstream cases(casesPath);
    std::string line;
    while (std::getline(cases, line)) {
        if (line.empty() || line[0] == '#') continue;
        std::istringstream ss(line);
        std::string file, cover, rectStr, outcome;
        std::getline(ss, file, '\t');
        std::getline(ss, cover, '\t');
        std::getline(ss, rectStr, '\t');
        std::getline(ss, outcome, '\t');
        if (outcome != "signed" || !file.ends_with(".png")) continue;
        const auto it = expected.find(file);
        if (it == expected.end()) continue;

        int w = 0, h = 0;
        std::vector<std::uint8_t> rgb;
        const bool ok = decodePngRgb888(artworkDir / "images" / file, w, h, rgb);
        check(ok, "decode corpus PNG " + file);
        if (!ok) continue;

        const auto sig = computeArtworkSignaturesRgb888(rgb.data(), w, h);
        check(sig.crop == it->second.crop, "corpus " + file + " crop");
        check(toHex(sig.pdq2) == it->second.pdq2Hex, "corpus " + file + " pdq/2");
        check(toHex(sig.placeholder) == it->second.placeholderHex, "corpus " + file + " placeholder/1");
        check(toHex(sig.palette) == it->second.paletteHex, "corpus " + file + " palette/1");
        ++verifiedPngs;
    }
    check(verifiedPngs >= 10, "verified >= 10 music-data corpus PNG vectors");
}
#endif

} // namespace

int main(int argc, char **argv)
{
    if (argc == 4 && std::string_view(argv[1]) == "--raw-rgb-stdin") {
        const int w = std::atoi(argv[2]);
        const int h = std::atoi(argv[3]);
        if (w <= 0 || h <= 0) return 2;
        const std::size_t bytes = static_cast<std::size_t>(w) * static_cast<std::size_t>(h) * 3;
        std::vector<std::uint8_t> rgb(bytes);
        std::cin.read(reinterpret_cast<char *>(rgb.data()), static_cast<std::streamsize>(bytes));
        if (static_cast<std::size_t>(std::cin.gcount()) != bytes) return 2;
        const auto sig = computeArtworkSignaturesRgb888(rgb.data(), w, h);
        std::cout << sig.crop.x << "," << sig.crop.y << "," << sig.crop.width << "x" << sig.crop.height
                  << "\t" << toHex(sig.pdq2)
                  << "\t" << toHex(sig.placeholder)
                  << "\t" << toHex(sig.palette) << "\n";
        return 0;
    }

    testSyntheticGoldenVectors();
    testPdq2Boundaries();
#ifdef MUZAITEN_HAS_LIBPNG
    testMusicDataCorpusPngs();
#endif

    if (gFailures > 0) {
        std::cerr << gFailures << " failure(s)\n";
        return 1;
    }
    return 0;
}

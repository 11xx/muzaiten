#include "artwork/ArtworkEncoder.h"
#include "artwork/ArtworkSignerClient.h"
#include "features/ArtworkPdq.h"
#include "features/ArtworkSignatures.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <vector>

namespace {

using namespace muzaiten::artwork;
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

RawImage makeSyntheticCover(int w, int h)
{
    RawImage img;
    img.width = w;
    img.height = h;
    img.format = PixelFormat::Rgb888;
    img.pixels.resize(static_cast<std::size_t>(w) * static_cast<std::size_t>(h) * 3);
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            const std::size_t i = (static_cast<std::size_t>(y) * static_cast<std::size_t>(w)
                                   + static_cast<std::size_t>(x)) * 3;
            img.pixels[i] = static_cast<std::uint8_t>((x * 255) / std::max(1, w - 1));
            img.pixels[i + 1] = static_cast<std::uint8_t>((y * 255) / std::max(1, h - 1));
            img.pixels[i + 2] = static_cast<std::uint8_t>(((x ^ y) * 5 + 37) & 255);
        }
    }
    return img;
}

std::vector<std::uint8_t> readFileBytes(const std::filesystem::path &path)
{
    std::ifstream in(path, std::ios::binary);
    if (!in) return {};
    return std::vector<std::uint8_t>(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

std::vector<std::uint8_t> makeOversizedPngHeader(std::uint32_t w, std::uint32_t h)
{
    // Minimal PNG signature + IHDR + dummy IDAT + IEND claiming (w, h) so
    // stbi_info_from_memory returns (w, h) and the signer rejects pre-decode.
    std::vector<std::uint8_t> out{
        0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A, // PNG magic
        0x00, 0x00, 0x00, 0x0D,                         // IHDR length = 13
        'I',  'H',  'D',  'R',                          // IHDR type
        static_cast<std::uint8_t>((w >> 24) & 0xFFU),
        static_cast<std::uint8_t>((w >> 16) & 0xFFU),
        static_cast<std::uint8_t>((w >> 8) & 0xFFU),
        static_cast<std::uint8_t>(w & 0xFFU),
        static_cast<std::uint8_t>((h >> 24) & 0xFFU),
        static_cast<std::uint8_t>((h >> 16) & 0xFFU),
        static_cast<std::uint8_t>((h >> 8) & 0xFFU),
        static_cast<std::uint8_t>(h & 0xFFU),
        8, 2, 0, 0, 0,                                  // 8-bit RGB, deflate, filter 0, non-interlaced
        0x00, 0x00, 0x00, 0x00,                         // dummy CRC
        0x00, 0x00, 0x00, 0x01,                         // IDAT length = 1
        'I',  'D',  'A',  'T',                          // IDAT type
        0x00,                                           // 1 dummy byte
        0x00, 0x00, 0x00, 0x00,                         // dummy CRC
        0x00, 0x00, 0x00, 0x00,                         // IEND length = 0
        'I',  'E',  'N',  'D',                          // IEND type
        0xAE, 0x42, 0x60, 0x82,                         // IEND CRC
    };
    return out;
}

void testSyntheticJpegAndPng(ArtworkSignerClient &client)
{
    const RawImage cover = makeSyntheticCover(160, 160);
    const auto pngBytes = encodePng(cover, 3);
    const auto jpgBytes = encodeJpeg(cover, 256, 90);
    check(!pngBytes.empty() && !jpgBytes.empty(), "synthetic PNG and JPEG encoded");

    const ArtworkSignResult pngRes = client.sign(pngBytes);
    check(pngRes.ok, "PNG sign succeeded: " + pngRes.error);
    check(pngRes.format == "image/png", "PNG format detected");
    check(pngRes.width == 160 && pngRes.height == 160, "PNG dimensions match");
    check(pngRes.sha256Hex == sha256Hex(pngBytes), "PNG sha256 matches raw bytes");
    check(pngRes.hasPdq && pngRes.pdqBalanced && pngRes.coverShaped, "PNG pdq flags set");
    check(!pngRes.placeholder.empty() && !pngRes.palette.empty(), "PNG placeholder & palette present");

    // Exact match against in-process computeArtworkSignaturesRgb888 (PNG is lossless).
    const ArtworkSignatures expectedPng = computeArtworkSignaturesRgb888(cover.pixels.data(), cover.width, cover.height);
    check(pngRes.pdq2 == expectedPng.pdq2, "PNG pdq2 bit-exact");
    check(pngRes.placeholder == expectedPng.placeholder, "PNG placeholder bit-exact");
    check(pngRes.palette == expectedPng.palette, "PNG palette bit-exact");
    check(pngRes.cropX == expectedPng.crop.x && pngRes.cropY == expectedPng.crop.y
              && pngRes.cropWidth == expectedPng.crop.width && pngRes.cropHeight == expectedPng.crop.height,
          "PNG crop matches");

    const pid_t pidAfterPng = client.childPid();
    check(pidAfterPng > 0, "persistent helper running after PNG");

    const ArtworkSignResult jpgRes = client.sign(jpgBytes);
    check(jpgRes.ok, "JPEG sign succeeded: " + jpgRes.error);
    check(jpgRes.format == "image/jpeg", "JPEG format detected");
    check(jpgRes.width == 160 && jpgRes.height == 160, "JPEG dimensions match");
    check(jpgRes.sha256Hex == sha256Hex(jpgBytes), "JPEG sha256 matches raw bytes");
    check(jpgRes.hasPdq && jpgRes.pdqBalanced && jpgRes.coverShaped, "JPEG pdq flags set");
    check(!jpgRes.placeholder.empty() && !jpgRes.palette.empty(), "JPEG placeholder & palette present");
    check(pdqHammingDistance(pngRes.pdq2, jpgRes.pdq2) <= kPdqCloseTolerance,
          "JPEG and PNG of same cover are PDQ-close");
    check(client.childPid() == pidAfterPng, "persistent helper reused across calls");
}

void testRefusalsAndSanity(ArtworkSignerClient &client)
{
    const pid_t pidBefore = client.childPid();
    check(pidBefore > 0, "helper alive before refusal checks");

    // Empty input.
    {
        const auto res = client.sign({});
        check(!res.ok && res.error == "empty-input", "empty input refused cleanly");
    }

    // WebP magic refused.
    {
        const std::vector<std::uint8_t> webp{'R', 'I', 'F', 'F', 20, 0, 0, 0, 'W', 'E', 'B', 'P', 'V', 'P', '8', ' '};
        const auto res = client.sign(webp);
        check(!res.ok && res.error == "unsupported-format", "WebP refused as unsupported-format");
        check(res.refused, "an examined image is marked as refused");
    }

    // GIF magic refused.
    {
        const std::vector<std::uint8_t> gif{'G', 'I', 'F', '8', '9', 'a', 1, 0, 1, 0, 0, 0, 0};
        const auto res = client.sign(gif);
        check(!res.ok && res.error == "unsupported-format", "GIF refused as unsupported-format");
    }

    // Random garbage refused.
    {
        const std::vector<std::uint8_t> junk{0x12, 0x34, 0x56, 0x78, 0x9A, 0xBC, 0xDE, 0xF0};
        const auto res = client.sign(junk);
        check(!res.ok && res.error == "unsupported-format", "garbage refused as unsupported-format");
    }

    // Oversized width (> 10000) refused pre-decode without OOM or crash.
    {
        const auto bigW = makeOversizedPngHeader(12000, 100);
        const auto res = client.sign(bigW);
        check(!res.ok && res.error == "dimensions-exceeded", "width > 10000 refused pre-decode");
    }

    // Oversized pixel area (8000 x 6000 = 48 MP > 40 MP) refused pre-decode without OOM or crash.
    {
        const auto bigArea = makeOversizedPngHeader(8000, 6000);
        const auto res = client.sign(bigArea);
        check(!res.ok && res.error == "dimensions-exceeded", "48 MP area refused pre-decode");
    }

    // Truncated / corrupt JPEG refused cleanly.
    {
        const std::vector<std::uint8_t> corruptJpg{0xFF, 0xD8, 0xFF, 0xE0, 0x00, 0x10, 'J', 'F', 'I', 'F', 0x00};
        const auto res = client.sign(corruptJpg);
        check(!res.ok && res.error == "decode-failed", "truncated JPEG refused as decode-failed");
    }

    check(client.childPid() == pidBefore, "helper stayed alive across all refusals");
}

void testCrashRecovery(ArtworkSignerClient &client)
{
    const RawImage cover = makeSyntheticCover(128, 128);
    const auto pngBytes = encodePng(cover, 3);
    const auto before = client.sign(pngBytes);
    check(before.ok, "sign before crash succeeded");

    const pid_t killedPid = client.childPid();
    check(killedPid > 0, "valid helper pid before kill");
    check(::kill(killedPid, SIGKILL) == 0, "SIGKILL sent to helper");
    int status = 0;
    (void)::waitpid(killedPid, &status, 0);

    // Next sign() call must transparently respawn the helper and produce identical output.
    const auto after = client.sign(pngBytes);
    check(after.ok, "sign after helper SIGKILL recovered transparently: " + after.error);
    check(client.childPid() > 0 && client.childPid() != killedPid, "new helper pid spawned");
    check(after.sha256Hex == before.sha256Hex, "recovered sha256 identical");
    check(after.pdq2 == before.pdq2, "recovered pdq2 identical");
    check(after.placeholder == before.placeholder, "recovered placeholder identical");
    check(after.palette == before.palette, "recovered palette identical");
}

// Conformance check against the music-data Draft 6 vectors in tests/musicdata/contract.tar.gz.
std::optional<std::string> extractJsonString(std::string_view block, std::string_view key)
{
    const std::string needle = "\"" + std::string(key) + "\":";
    const std::size_t pos = block.find(needle);
    if (pos == std::string_view::npos) return std::nullopt;
    const std::size_t q1 = block.find('"', pos + needle.size());
    if (q1 == std::string_view::npos) return std::nullopt;
    const std::size_t q2 = block.find('"', q1 + 1);
    if (q2 == std::string_view::npos) return std::nullopt;
    return std::string(block.substr(q1 + 1, q2 - q1 - 1));
}

std::optional<int> extractJsonInt(std::string_view block, std::string_view key)
{
    const std::string needle = "\"" + std::string(key) + "\":";
    const std::size_t pos = block.find(needle);
    if (pos == std::string_view::npos) return std::nullopt;
    std::size_t p = pos + needle.size();
    while (p < block.size() && (block[p] == ' ' || block[p] == '\t' || block[p] == '\n' || block[p] == '\r')) ++p;
    if (p >= block.size() || (block[p] != '-' && (block[p] < '0' || block[p] > '9'))) return std::nullopt;
    return std::stoi(std::string(block.substr(p)));
}

void testMusicDataVectorParity(ArtworkSignerClient &client)
{
    const char *configured = std::getenv("MUZAITEN_ARTWORK_VECTORS");
    if (configured == nullptr || *configured == '\0') {
        std::cout << "SKIP music-data vectors: set MUZAITEN_ARTWORK_VECTORS to vectors/artwork\n";
        return;
    }
    const std::filesystem::path vecDir(configured);
    std::ifstream in(vecDir / "manifest.json");
    check(in.good(), "read manifest.json in " + vecDir.string());
    if (!in) return;
    std::ostringstream ss;
    ss << in.rdbuf();
    const std::string json = ss.str();

    // Parse top-level entries ("filename": { ... }) from formatted manifest.json.
    std::size_t pos = 0;
    int checkedVectors = 0;
    while (true) {
        const std::size_t lineStart = json.find("\n  \"", pos);
        if (lineStart == std::string::npos) break;
        const std::size_t nameEnd = json.find("\": {", lineStart + 4);
        if (nameEnd == std::string::npos) break;
        const std::string fileName = json.substr(lineStart + 4, nameEnd - (lineStart + 4));
        const std::size_t nextEntry = json.find("\n  }", nameEnd);
        if (nextEntry == std::string::npos) break;
        const std::string_view block(json.data() + nameEnd, nextEntry - nameEnd);
        pos = nextEntry + 4;

        const auto bytes = readFileBytes(vecDir / "images" / fileName);
        check(!bytes.empty(), "read music-data vector " + fileName);
        if (bytes.empty()) continue;

        const auto res = client.sign(bytes);
        if (const auto refusal = extractJsonString(block, "refusal")) {
            check(!res.ok, "vector refusal rejected: " + fileName);
            if (*refusal == "unsupported") {
                check(res.error == "unsupported-format", "vector unsupported-format: " + fileName);
            } else if (*refusal == "corrupt") {
                check(res.error == "decode-failed", "vector decode-failed: " + fileName);
            } else if (*refusal == "too-large") {
                check(res.error == "dimensions-exceeded", "vector dimensions-exceeded: " + fileName);
            }
            ++checkedVectors;
            continue;
        }

        const auto expSha = extractJsonString(block, "sha256");
        const auto expW = extractJsonInt(block, "width");
        const auto expH = extractJsonInt(block, "height");
        const auto expPdq = extractJsonString(block, "pdq/2");
        const auto expPh = extractJsonString(block, "placeholder/1");
        const auto expPal = extractJsonString(block, "palette/1");
        if (!expSha || !expW || !expH || !expPdq || !expPh || !expPal) continue;

        check(res.ok, "vector signed cleanly: " + fileName + " (" + res.error + ")");
        check(res.sha256Hex == *expSha, "vector sha256 match: " + fileName);
        check(static_cast<int>(res.width) == *expW && static_cast<int>(res.height) == *expH,
              "vector dims match: " + fileName);
        check(toHex(res.pdq2) == *expPdq, "vector pdq/2 exact match: " + fileName);
        check(toHex(res.placeholder) == *expPh, "vector placeholder/1 exact match: " + fileName);
        check(toHex(res.palette) == *expPal, "vector palette/1 exact match: " + fileName);
        ++checkedVectors;
    }

    check(checkedVectors >= 10, "verified at least 10 music-data Draft 6 artwork vectors");
}

void testCancelActiveFastShutdown()
{
    const auto dir = std::filesystem::temp_directory_path() / ("muzaiten-signer-cancel-" + std::to_string(::getpid()));
    std::filesystem::create_directories(dir);
    const auto slowScript = dir / "slow-signer.sh";
    {
        std::ofstream out(slowScript);
        out << "#!/bin/sh\nsleep 30\n";
    }
    ::chmod(slowScript.c_str(), 0700);

    ArtworkSignerClient::Options opts;
    opts.binaryOverride = slowScript.string();
    opts.timeoutMs = 10000;
    ArtworkSignerClient client(std::move(opts));

    const auto png = encodePng(makeSyntheticCover(64, 64), 3);
    ArtworkSignResult signRes;
    std::thread worker([&] {
        signRes = client.sign(png);
    });

    const auto spawnDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    while (client.childPid() <= 0 && std::chrono::steady_clock::now() < spawnDeadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    check(client.childPid() > 0, "slow helper spawned before cancelActive");

    const auto cancelStart = std::chrono::steady_clock::now();
    client.cancelActive();
    worker.join();
    client.shutdown();
    const auto elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - cancelStart).count();

    check(!signRes.ok, "cancelled sign returns failure");
    check(client.childPid() == -1, "active childPid cleared after cancelActive + shutdown");
    check(elapsedMs < 1500, "cancelActive + shutdown completed in < 1500 ms (actual=" + std::to_string(elapsedMs) + "ms)");

    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

} // namespace

int main()
{
    ArtworkSignerClient client;
    testSyntheticJpegAndPng(client);
    testRefusalsAndSanity(client);
    testCrashRecovery(client);
    testMusicDataVectorParity(client);
    client.shutdown();
    testCancelActiveFastShutdown();

    if (gFailures > 0) {
        std::cerr << gFailures << " failure(s) in test_artwork_signer\n";
        return 1;
    }
    return 0;
}

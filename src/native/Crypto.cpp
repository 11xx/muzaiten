#include "native/Crypto.h"

#include <sodium.h>
#include <zlib.h>

#include <algorithm>
#include <cstring>
#include <limits>
#include <mutex>
#include <stdexcept>
#include <utility>

namespace muzaiten::native {

namespace {

void ensureSodiumInit()
{
    static std::once_flag once;
    static bool ok = false;
    std::call_once(once, []() {
        ok = (::sodium_init() >= 0);
    });
    if (!ok) {
        throw std::runtime_error("sodium_init failed");
    }
}

std::string toHexLower(std::span<const uint8_t> bytes)
{
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out;
    out.resize(bytes.size() * 2);
    for (size_t i = 0; i < bytes.size(); ++i) {
        out[i * 2] = kHex[(bytes[i] >> 4u) & 0x0Fu];
        out[i * 2 + 1] = kHex[bytes[i] & 0x0Fu];
    }
    return out;
}

// Self-contained RFC 1321 MD5 implementation.
struct Md5State {
    uint32_t state[4] = {0x67452301u, 0xEFCDAB89u, 0x98BADCFEu, 0x10325476u};
    uint64_t bitCount = 0;
    uint8_t buffer[64]{};
    size_t bufferLen = 0;

    static uint32_t rotl(uint32_t x, uint32_t n) noexcept
    {
        return (x << n) | (x >> (32u - n));
    }

    void transform(const uint8_t block[64]) noexcept
    {
        static constexpr uint32_t kShift[64] = {
            7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22,
            5,  9, 14, 20, 5,  9, 14, 20, 5,  9, 14, 20, 5,  9, 14, 20,
            4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23,
            6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21
        };
        static constexpr uint32_t kTable[64] = {
            0xd76aa478u, 0xe8c7b756u, 0x242070dbu, 0xc1bdceeeu,
            0xf57c0fafu, 0x4787c62au, 0xa8304613u, 0xfd469501u,
            0x698098d8u, 0x8b44f7afu, 0xffff5bb1u, 0x895cd7beu,
            0x6b901122u, 0xfd987193u, 0xa679438eu, 0x49b40821u,
            0xf61e2562u, 0xc040b340u, 0x265e5a51u, 0xe9b6c7aau,
            0xd62f105du, 0x02441453u, 0xd8a1e681u, 0xe7d3fbc8u,
            0x21e1cde6u, 0xc33707d6u, 0xf4d50d87u, 0x455a14edu,
            0xa9e3e905u, 0xfcefa3f8u, 0x676f02d9u, 0x8d2a4c8au,
            0xfffa3942u, 0x8771f681u, 0x6d9d6122u, 0xfde5380cu,
            0xa4beea44u, 0x4bdecfa9u, 0xf6bb4b60u, 0xbebfbc70u,
            0x289b7ec6u, 0xeaa127fau, 0xd4ef3085u, 0x04881d05u,
            0xd9d4d039u, 0xe6db99e5u, 0x1fa27cf8u, 0xc4ac5665u,
            0xf4292244u, 0x432aff97u, 0xab9423a7u, 0xfc93a039u,
            0x655b59c3u, 0x8f0ccc92u, 0xffeff47du, 0x85845dd1u,
            0x6fa87e4fu, 0xfe2ce6e0u, 0xa3014314u, 0x4e0811a1u,
            0xf7537e82u, 0xbd3af235u, 0x2ad7d2bbu, 0xeb86d391u
        };

        uint32_t m[16];
        for (size_t i = 0; i < 16; ++i) {
            m[i] = static_cast<uint32_t>(block[i * 4])
                | (static_cast<uint32_t>(block[i * 4 + 1]) << 8u)
                | (static_cast<uint32_t>(block[i * 4 + 2]) << 16u)
                | (static_cast<uint32_t>(block[i * 4 + 3]) << 24u);
        }

        uint32_t a = state[0];
        uint32_t b = state[1];
        uint32_t c = state[2];
        uint32_t d = state[3];

        for (uint32_t i = 0; i < 64; ++i) {
            uint32_t f = 0;
            uint32_t g = 0;
            if (i < 16) {
                f = (b & c) | ((~b) & d);
                g = i;
            } else if (i < 32) {
                f = (d & b) | ((~d) & c);
                g = (5u * i + 1u) % 16u;
            } else if (i < 48) {
                f = b ^ c ^ d;
                g = (3u * i + 5u) % 16u;
            } else {
                f = c ^ (b | (~d));
                g = (7u * i) % 16u;
            }
            const uint32_t temp = d;
            d = c;
            c = b;
            b = b + rotl(a + f + kTable[i] + m[g], kShift[i]);
            a = temp;
        }

        state[0] += a;
        state[1] += b;
        state[2] += c;
        state[3] += d;
    }

    void update(std::span<const uint8_t> data) noexcept
    {
        bitCount += static_cast<uint64_t>(data.size()) * 8u;
        size_t offset = 0;

        if (bufferLen > 0) {
            const size_t need = 64u - bufferLen;
            const size_t take = data.size() < need ? data.size() : need;
            std::memcpy(buffer + bufferLen, data.data(), take);
            bufferLen += take;
            offset += take;
            if (bufferLen == 64u) {
                transform(buffer);
                bufferLen = 0;
            }
        }

        while (offset + 64u <= data.size()) {
            transform(data.data() + offset);
            offset += 64u;
        }

        if (offset < data.size()) {
            const size_t rem = data.size() - offset;
            std::memcpy(buffer, data.data() + offset, rem);
            bufferLen = rem;
        }
    }

    std::array<uint8_t, 16> finalize() noexcept
    {
        const uint64_t totalBits = bitCount;
        const uint8_t padStart = 0x80u;
        update(std::span<const uint8_t>(&padStart, 1));

        static constexpr uint8_t kZeros[64]{};
        if (bufferLen > 56u) {
            update(std::span<const uint8_t>(kZeros, 64u - bufferLen));
        }
        if (bufferLen < 56u) {
            update(std::span<const uint8_t>(kZeros, 56u - bufferLen));
        }

        uint8_t lenBytes[8];
        for (size_t i = 0; i < 8; ++i) {
            lenBytes[i] = static_cast<uint8_t>((totalBits >> (i * 8u)) & 0xFFu);
        }
        update(std::span<const uint8_t>(lenBytes, 8));

        std::array<uint8_t, 16> digest{};
        for (size_t i = 0; i < 4; ++i) {
            digest[i * 4] = static_cast<uint8_t>(state[i] & 0xFFu);
            digest[i * 4 + 1] = static_cast<uint8_t>((state[i] >> 8u) & 0xFFu);
            digest[i * 4 + 2] = static_cast<uint8_t>((state[i] >> 16u) & 0xFFu);
            digest[i * 4 + 3] = static_cast<uint8_t>((state[i] >> 24u) & 0xFFu);
        }
        return digest;
    }
};

} // namespace

std::array<uint8_t, 32> sha256Bytes(std::span<const uint8_t> data)
{
    ensureSodiumInit();
    std::array<uint8_t, 32> out{};
    static constexpr uint8_t kEmpty = 0;
    const uint8_t *ptr = data.empty() ? &kEmpty : data.data();
    ::crypto_hash_sha256(out.data(), ptr, static_cast<unsigned long long>(data.size()));
    return out;
}

std::array<uint8_t, 32> sha256Bytes(std::string_view data)
{
    return sha256Bytes(std::span<const uint8_t>(
        reinterpret_cast<const uint8_t *>(data.data()),
        data.size()));
}

std::string sha256Hex(std::span<const uint8_t> data)
{
    const auto digest = sha256Bytes(data);
    return toHexLower(digest);
}

std::string sha256Hex(std::string_view data)
{
    const auto digest = sha256Bytes(data);
    return toHexLower(digest);
}

static_assert(sizeof(crypto_hash_sha256_state) <= 128, "Sha256Hasher state buffer too small");
static_assert(alignof(crypto_hash_sha256_state) <= 8, "Sha256Hasher state alignment too small");

Sha256Hasher::Sha256Hasher()
{
    ensureSodiumInit();
    auto *st = reinterpret_cast<crypto_hash_sha256_state *>(state_);
    ::crypto_hash_sha256_init(st);
}

void Sha256Hasher::update(std::span<const uint8_t> data) noexcept
{
    if (data.empty()) {
        return;
    }
    auto *st = reinterpret_cast<crypto_hash_sha256_state *>(state_);
    ::crypto_hash_sha256_update(st, data.data(), static_cast<unsigned long long>(data.size()));
}

void Sha256Hasher::update(std::string_view data) noexcept
{
    update(std::span<const uint8_t>(
        reinterpret_cast<const uint8_t *>(data.data()),
        data.size()));
}

std::array<uint8_t, 32> Sha256Hasher::finalizeBytes() noexcept
{
    auto *st = reinterpret_cast<crypto_hash_sha256_state *>(state_);
    crypto_hash_sha256_state copy = *st;
    std::array<uint8_t, 32> out{};
    ::crypto_hash_sha256_final(&copy, out.data());
    return out;
}

std::string Sha256Hasher::finalizeHex()
{
    return toHexLower(finalizeBytes());
}

void Md5Hasher::update(std::span<const uint8_t> data) noexcept
{
    if (data.empty()) {
        return;
    }
    Md5State ctx;
    std::memcpy(ctx.state, state_, sizeof(state_));
    ctx.bitCount = bitCount_;
    std::memcpy(ctx.buffer, buffer_, sizeof(buffer_));
    ctx.bufferLen = bufferLen_;
    ctx.update(data);
    std::memcpy(state_, ctx.state, sizeof(state_));
    bitCount_ = ctx.bitCount;
    std::memcpy(buffer_, ctx.buffer, sizeof(buffer_));
    bufferLen_ = ctx.bufferLen;
}

void Md5Hasher::update(std::string_view data) noexcept
{
    update(std::span<const uint8_t>(
        reinterpret_cast<const uint8_t *>(data.data()),
        data.size()));
}

std::array<uint8_t, 16> Md5Hasher::finalizeBytes() noexcept
{
    Md5State ctx;
    std::memcpy(ctx.state, state_, sizeof(state_));
    ctx.bitCount = bitCount_;
    std::memcpy(ctx.buffer, buffer_, sizeof(buffer_));
    ctx.bufferLen = bufferLen_;
    return ctx.finalize();
}

std::string Md5Hasher::finalizeHex()
{
    return toHexLower(finalizeBytes());
}

std::array<uint8_t, 16> md5Bytes(std::span<const uint8_t> data)
{
    Md5State ctx;
    if (!data.empty()) {
        ctx.update(data);
    }
    return ctx.finalize();
}

std::string md5Hex(std::span<const uint8_t> data)
{
    const auto digest = md5Bytes(data);
    return toHexLower(digest);
}

std::string md5Hex(std::string_view data)
{
    return md5Hex(std::span<const uint8_t>(
        reinterpret_cast<const uint8_t *>(data.data()),
        data.size()));
}

std::vector<uint8_t> randomBytes(size_t count)
{
    ensureSodiumInit();
    std::vector<uint8_t> out(count);
    if (count > 0) {
        ::randombytes_buf(out.data(), count);
    }
    return out;
}

std::string randomHex(size_t numBytes)
{
    const auto bytes = randomBytes(numBytes);
    return toHexLower(bytes);
}

std::string randomUuidV4()
{
    ensureSodiumInit();
    std::array<uint8_t, 16> b{};
    ::randombytes_buf(b.data(), b.size());
    // RFC 4122 version 4 and variant 10xx.
    b[6] = static_cast<uint8_t>((b[6] & 0x0Fu) | 0x40u);
    b[8] = static_cast<uint8_t>((b[8] & 0x3Fu) | 0x80u);

    const std::string hex = toHexLower(b);
    std::string uuid;
    uuid.reserve(36);
    uuid.append(hex, 0, 8);
    uuid.push_back('-');
    uuid.append(hex, 8, 4);
    uuid.push_back('-');
    uuid.append(hex, 12, 4);
    uuid.push_back('-');
    uuid.append(hex, 16, 4);
    uuid.push_back('-');
    uuid.append(hex, 20, 12);
    return uuid;
}

bool constantTimeEquals(std::span<const uint8_t> a, std::span<const uint8_t> b) noexcept
{
    if (a.size() != b.size()) {
        return false;
    }
    if (a.empty()) {
        return true;
    }
    return ::sodium_memcmp(a.data(), b.data(), a.size()) == 0;
}

bool constantTimeEquals(std::string_view a, std::string_view b) noexcept
{
    return constantTimeEquals(
        std::span<const uint8_t>(reinterpret_cast<const uint8_t *>(a.data()), a.size()),
        std::span<const uint8_t>(reinterpret_cast<const uint8_t *>(b.data()), b.size()));
}

std::string toHex(std::span<const uint8_t> data)
{
    return toHexLower(data);
}

std::string toHex(std::string_view data)
{
    return toHexLower(std::span<const uint8_t>(
        reinterpret_cast<const uint8_t *>(data.data()), data.size()));
}

std::optional<std::vector<uint8_t>> fromHex(std::string_view hex)
{
    if ((hex.size() & 1u) != 0) {
        return std::nullopt;
    }
    auto nibble = [](char ch) -> int {
        if (ch >= '0' && ch <= '9') return ch - '0';
        if (ch >= 'a' && ch <= 'f') return 10 + (ch - 'a');
        if (ch >= 'A' && ch <= 'F') return 10 + (ch - 'A');
        return -1;
    };
    std::vector<uint8_t> out;
    out.resize(hex.size() / 2);
    for (size_t i = 0; i < out.size(); ++i) {
        const int hi = nibble(hex[i * 2]);
        const int lo = nibble(hex[i * 2 + 1]);
        if (hi < 0 || lo < 0) {
            return std::nullopt;
        }
        out[i] = static_cast<uint8_t>((hi << 4) | lo);
    }
    return out;
}

std::string toBase64(std::span<const uint8_t> data)
{
    static constexpr char kTable[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve(((data.size() + 2) / 3) * 4);
    size_t i = 0;
    while (i + 3 <= data.size()) {
        const uint32_t v = (static_cast<uint32_t>(data[i]) << 16u)
            | (static_cast<uint32_t>(data[i + 1]) << 8u)
            | static_cast<uint32_t>(data[i + 2]);
        out.push_back(kTable[(v >> 18u) & 0x3Fu]);
        out.push_back(kTable[(v >> 12u) & 0x3Fu]);
        out.push_back(kTable[(v >> 6u) & 0x3Fu]);
        out.push_back(kTable[v & 0x3Fu]);
        i += 3;
    }
    const size_t rem = data.size() - i;
    if (rem == 1) {
        const uint32_t v = static_cast<uint32_t>(data[i]) << 16u;
        out.push_back(kTable[(v >> 18u) & 0x3Fu]);
        out.push_back(kTable[(v >> 12u) & 0x3Fu]);
        out.push_back('=');
        out.push_back('=');
    } else if (rem == 2) {
        const uint32_t v = (static_cast<uint32_t>(data[i]) << 16u)
            | (static_cast<uint32_t>(data[i + 1]) << 8u);
        out.push_back(kTable[(v >> 18u) & 0x3Fu]);
        out.push_back(kTable[(v >> 12u) & 0x3Fu]);
        out.push_back(kTable[(v >> 6u) & 0x3Fu]);
        out.push_back('=');
    }
    return out;
}

std::string toBase64(std::string_view data)
{
    return toBase64(std::span<const uint8_t>(
        reinterpret_cast<const uint8_t *>(data.data()), data.size()));
}

std::optional<std::vector<uint8_t>> fromBase64(std::string_view b64, bool strict)
{
    auto decodeChar = [](unsigned char c) -> int {
        if (c >= 'A' && c <= 'Z') return c - 'A';
        if (c >= 'a' && c <= 'z') return 26 + (c - 'a');
        if (c >= '0' && c <= '9') return 52 + (c - '0');
        if (c == '+') return 62;
        if (c == '/') return 63;
        return -1;
    };
    std::vector<uint8_t> out;
    out.reserve((b64.size() * 3) / 4);
    uint32_t buf = 0;
    int bits = 0;
    int padCount = 0;
    bool sawPad = false;
    for (const char ch : b64) {
        const unsigned char u = static_cast<unsigned char>(ch);
        if (u == '=') {
            sawPad = true;
            ++padCount;
            if (strict && padCount > 2) return std::nullopt;
            continue;
        }
        const int val = decodeChar(u);
        if (val < 0) {
            if (strict) return std::nullopt;
            continue;
        }
        if (sawPad) {
            if (strict) return std::nullopt;
            continue;
        }
        buf = (buf << 6u) | static_cast<uint32_t>(val);
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            out.push_back(static_cast<uint8_t>((buf >> static_cast<unsigned>(bits)) & 0xFFu));
        }
    }
    if (strict) {
        if ((b64.size() % 4u) != 0) return std::nullopt;
        if (bits > 0) {
            if (padCount == 0) return std::nullopt;
            if (bits == 6) return std::nullopt;
            if (bits == 2 && padCount != 1) return std::nullopt;
            if (bits == 4 && padCount != 2) return std::nullopt;
            if ((buf & ((1u << static_cast<unsigned>(bits)) - 1u)) != 0u) return std::nullopt;
        } else if (padCount != 0) {
            return std::nullopt;
        }
    }
    return out;
}

std::vector<uint8_t> zlibCompressPrefixed(std::span<const uint8_t> data, int level)
{
    if (data.empty()) {
        return {0, 0, 0, 0};
    }
    if (data.size() > std::numeric_limits<uint32_t>::max()) {
        return {};
    }
    const uLongf srcLen = static_cast<uLongf>(data.size());
    uLongf destLen = ::compressBound(srcLen);
    std::vector<uint8_t> out(4 + static_cast<size_t>(destLen));
    const uint32_t rawLen = static_cast<uint32_t>(data.size());
    out[0] = static_cast<uint8_t>((rawLen >> 24u) & 0xFFu);
    out[1] = static_cast<uint8_t>((rawLen >> 16u) & 0xFFu);
    out[2] = static_cast<uint8_t>((rawLen >> 8u) & 0xFFu);
    out[3] = static_cast<uint8_t>(rawLen & 0xFFu);
    const int zlevel = (level < -1 || level > 9) ? Z_DEFAULT_COMPRESSION : level;
    const int rc = ::compress2(out.data() + 4, &destLen, data.data(), srcLen, zlevel);
    if (rc != Z_OK) {
        return {};
    }
    out.resize(4 + static_cast<size_t>(destLen));
    return out;
}

std::vector<uint8_t> zlibCompressPrefixed(std::string_view data, int level)
{
    return zlibCompressPrefixed(
        std::span<const uint8_t>(reinterpret_cast<const uint8_t *>(data.data()), data.size()),
        level);
}

std::optional<std::vector<uint8_t>> zlibUncompressPrefixed(
    std::span<const uint8_t> data,
    size_t maxUncompressedBytes)
{
    if (data.size() < 4) {
        return std::nullopt;
    }
    const uint32_t expectedLen = (static_cast<uint32_t>(data[0]) << 24u)
        | (static_cast<uint32_t>(data[1]) << 16u)
        | (static_cast<uint32_t>(data[2]) << 8u)
        | static_cast<uint32_t>(data[3]);
    if (expectedLen == 0) {
        return std::vector<uint8_t>{};
    }
    if (expectedLen > maxUncompressedBytes) {
        return std::nullopt;
    }
    if (data.size() == 4) {
        return std::nullopt;
    }

    z_stream strm{};
    if (::inflateInit(&strm) != Z_OK) {
        return std::nullopt;
    }
    struct InflateGuard {
        z_stream *s;
        ~InflateGuard() { ::inflateEnd(s); }
    } guard{&strm};

    const uint8_t *inPtr = data.data() + 4;
    size_t inRemaining = data.size() - 4;

    // Grow incrementally instead of allocating expectedLen upfront so a tiny
    // corrupt header claiming 64 MiB cannot trigger a huge transient allocation.
    constexpr size_t kChunkSize = 16 * 1024;
    std::vector<uint8_t> out;
    out.reserve(std::min<size_t>(expectedLen, kChunkSize));

    uint8_t chunk[kChunkSize];
    int rc = Z_OK;
    while (rc != Z_STREAM_END) {
        if (strm.avail_in == 0) {
            if (inRemaining == 0) {
                return std::nullopt;
            }
            const uInt feed = static_cast<uInt>(std::min<size_t>(
                inRemaining, std::numeric_limits<uInt>::max()));
            strm.next_in = const_cast<Bytef *>(reinterpret_cast<const Bytef *>(inPtr));
            strm.avail_in = feed;
            inPtr += feed;
            inRemaining -= feed;
        }

        strm.next_out = reinterpret_cast<Bytef *>(chunk);
        strm.avail_out = static_cast<uInt>(sizeof(chunk));
        rc = ::inflate(&strm, Z_NO_FLUSH);
        if (rc != Z_OK && rc != Z_STREAM_END) {
            return std::nullopt;
        }

        const size_t produced = sizeof(chunk) - static_cast<size_t>(strm.avail_out);
        if (produced > 0) {
            if (out.size() + produced > expectedLen || out.size() + produced > maxUncompressedBytes) {
                return std::nullopt;
            }
            out.insert(out.end(), chunk, chunk + produced);
        } else if (rc == Z_OK && strm.avail_in == 0 && inRemaining == 0) {
            return std::nullopt;
        }
    }

    if (out.size() != expectedLen) {
        return std::nullopt;
    }
    return out;
}

// ---------------------------------------------------------------------------
// LockedBuffer
// ---------------------------------------------------------------------------

LockedBuffer::~LockedBuffer()
{
    reset();
}

LockedBuffer::LockedBuffer(LockedBuffer &&other) noexcept
    : data_(std::exchange(other.data_, nullptr))
    , size_(std::exchange(other.size_, 0))
{
}

LockedBuffer &LockedBuffer::operator=(LockedBuffer &&other) noexcept
{
    if (this != &other) {
        reset();
        data_ = std::exchange(other.data_, nullptr);
        size_ = std::exchange(other.size_, 0);
    }
    return *this;
}

void LockedBuffer::reset() noexcept
{
    if (data_ != nullptr) {
        ::sodium_memzero(data_, size_);
        ::sodium_free(data_);
        data_ = nullptr;
    }
    size_ = 0;
}

std::optional<LockedBuffer> LockedBuffer::allocate(size_t size)
{
    ensureSodiumInit();
    if (size == 0) {
        return LockedBuffer{};
    }
    void *mem = ::sodium_malloc(size);
    if (mem == nullptr) {
        return std::nullopt;
    }
    ::sodium_memzero(mem, size);
    return LockedBuffer(static_cast<uint8_t *>(mem), size);
}

std::optional<LockedBuffer> LockedBuffer::fromBytes(std::span<const uint8_t> data)
{
    auto buf = allocate(data.size());
    if (!buf.has_value()) {
        return std::nullopt;
    }
    if (!data.empty()) {
        std::memcpy(buf->data(), data.data(), data.size());
    }
    return buf;
}

std::optional<LockedBuffer> LockedBuffer::fromString(std::string_view text)
{
    return fromBytes(std::span<const uint8_t>(
        reinterpret_cast<const uint8_t *>(text.data()),
        text.size()));
}

} // namespace muzaiten::native

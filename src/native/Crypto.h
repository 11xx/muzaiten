#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace muzaiten::native {

[[nodiscard]] std::array<uint8_t, 32> sha256Bytes(std::span<const uint8_t> data);
[[nodiscard]] std::array<uint8_t, 32> sha256Bytes(std::string_view data);
[[nodiscard]] std::string sha256Hex(std::span<const uint8_t> data);
[[nodiscard]] std::string sha256Hex(std::string_view data);

class Sha256Hasher {
public:
    Sha256Hasher();
    void update(std::span<const uint8_t> data) noexcept;
    void update(std::string_view data) noexcept;
    [[nodiscard]] std::array<uint8_t, 32> finalizeBytes() noexcept;
    [[nodiscard]] std::string finalizeHex();

private:
    alignas(8) uint8_t state_[128]{};
};

// RFC 1321 MD5 digest for legacy protocol compatibility (e.g. Last.fm api_sig).
// Not suitable for cryptographic security.
[[nodiscard]] std::array<uint8_t, 16> md5Bytes(std::span<const uint8_t> data);
[[nodiscard]] std::string md5Hex(std::span<const uint8_t> data);
[[nodiscard]] std::string md5Hex(std::string_view data);

class Md5Hasher {
public:
    Md5Hasher() noexcept = default;
    void update(std::span<const uint8_t> data) noexcept;
    void update(std::string_view data) noexcept;
    [[nodiscard]] std::array<uint8_t, 16> finalizeBytes() noexcept;
    [[nodiscard]] std::string finalizeHex();

private:
    uint32_t state_[4] = {0x67452301u, 0xEFCDAB89u, 0x98BADCFEu, 0x10325476u};
    uint64_t bitCount_ = 0;
    uint8_t buffer_[64]{};
    size_t bufferLen_ = 0;
};

[[nodiscard]] std::vector<uint8_t> randomBytes(size_t count);
[[nodiscard]] std::string randomHex(size_t numBytes);
[[nodiscard]] std::string randomUuidV4();

[[nodiscard]] bool constantTimeEquals(std::span<const uint8_t> a, std::span<const uint8_t> b) noexcept;
[[nodiscard]] bool constantTimeEquals(std::string_view a, std::string_view b) noexcept;

[[nodiscard]] std::string toHex(std::span<const uint8_t> data);
[[nodiscard]] std::string toHex(std::string_view data);
[[nodiscard]] std::optional<std::vector<uint8_t>> fromHex(std::string_view hex);

[[nodiscard]] std::string toBase64(std::span<const uint8_t> data);
[[nodiscard]] std::string toBase64(std::string_view data);
[[nodiscard]] std::optional<std::vector<uint8_t>> fromBase64(std::string_view b64, bool strict = false);

// Wire-compatible with Qt's qCompress/qUncompress: 4-byte big-endian
// uncompressed length prefix followed by standard zlib deflate stream.
[[nodiscard]] std::vector<uint8_t> zlibCompressPrefixed(std::span<const uint8_t> data, int level = -1);
[[nodiscard]] std::vector<uint8_t> zlibCompressPrefixed(std::string_view data, int level = -1);
[[nodiscard]] std::optional<std::vector<uint8_t>> zlibUncompressPrefixed(
    std::span<const uint8_t> data,
    size_t maxUncompressedBytes = 64 * 1024 * 1024);

// Non-copyable, move-only secret buffer allocated with libsodium's guarded
// allocator (sodium_malloc) and wiped with sodium_memzero on destruction.
class LockedBuffer {
public:
    LockedBuffer() noexcept = default;
    ~LockedBuffer();

    LockedBuffer(const LockedBuffer &) = delete;
    LockedBuffer &operator=(const LockedBuffer &) = delete;
    LockedBuffer(LockedBuffer &&other) noexcept;
    LockedBuffer &operator=(LockedBuffer &&other) noexcept;

    [[nodiscard]] static std::optional<LockedBuffer> allocate(size_t size);
    [[nodiscard]] static std::optional<LockedBuffer> fromBytes(std::span<const uint8_t> data);
    [[nodiscard]] static std::optional<LockedBuffer> fromString(std::string_view text);

    void reset() noexcept;

    [[nodiscard]] uint8_t *data() noexcept { return data_; }
    [[nodiscard]] const uint8_t *data() const noexcept { return data_; }
    [[nodiscard]] size_t size() const noexcept { return size_; }
    [[nodiscard]] bool empty() const noexcept { return size_ == 0; }

    [[nodiscard]] std::span<uint8_t> span() noexcept { return {data_, size_}; }
    [[nodiscard]] std::span<const uint8_t> span() const noexcept { return {data_, size_}; }

    [[nodiscard]] std::string_view asStringView() const noexcept
    {
        return (data_ != nullptr && size_ > 0)
            ? std::string_view(reinterpret_cast<const char *>(data_), size_)
            : std::string_view{};
    }

private:
    LockedBuffer(uint8_t *data, size_t size) noexcept
        : data_(data)
        , size_(size)
    {
    }

    uint8_t *data_ = nullptr;
    size_t size_ = 0;
};

} // namespace muzaiten::native

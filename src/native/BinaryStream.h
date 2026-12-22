#pragma once

#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <string_view>
#include <type_traits>
#include <vector>

namespace muzaiten::native {

template <class T>
    requires std::is_integral_v<T>
[[nodiscard]] constexpr T fromBigEndian(T value) noexcept
{
    if constexpr (std::endian::native == std::endian::little && sizeof(T) > 1) {
        return std::byteswap(value);
    } else {
        return value;
    }
}

template <class T>
    requires std::is_integral_v<T>
[[nodiscard]] constexpr T fromLittleEndian(T value) noexcept
{
    if constexpr (std::endian::native == std::endian::big && sizeof(T) > 1) {
        return std::byteswap(value);
    } else {
        return value;
    }
}

template <class T>
    requires std::is_integral_v<T>
[[nodiscard]] constexpr T toBigEndian(T value) noexcept
{
    return fromBigEndian(value);
}

template <class T>
    requires std::is_integral_v<T>
[[nodiscard]] constexpr T toLittleEndian(T value) noexcept
{
    return fromLittleEndian(value);
}

[[nodiscard]] inline uint16_t readBe16(const void *src) noexcept
{
    uint16_t raw = 0;
    std::memcpy(&raw, src, sizeof(raw));
    return fromBigEndian(raw);
}

[[nodiscard]] inline uint32_t readBe32(const void *src) noexcept
{
    uint32_t raw = 0;
    std::memcpy(&raw, src, sizeof(raw));
    return fromBigEndian(raw);
}

[[nodiscard]] inline uint64_t readBe64(const void *src) noexcept
{
    uint64_t raw = 0;
    std::memcpy(&raw, src, sizeof(raw));
    return fromBigEndian(raw);
}

[[nodiscard]] inline uint16_t readLe16(const void *src) noexcept
{
    uint16_t raw = 0;
    std::memcpy(&raw, src, sizeof(raw));
    return fromLittleEndian(raw);
}

[[nodiscard]] inline uint32_t readLe32(const void *src) noexcept
{
    uint32_t raw = 0;
    std::memcpy(&raw, src, sizeof(raw));
    return fromLittleEndian(raw);
}

[[nodiscard]] inline uint64_t readLe64(const void *src) noexcept
{
    uint64_t raw = 0;
    std::memcpy(&raw, src, sizeof(raw));
    return fromLittleEndian(raw);
}

inline void writeBe16(void *dst, uint16_t value) noexcept
{
    const uint16_t raw = toBigEndian(value);
    std::memcpy(dst, &raw, sizeof(raw));
}

inline void writeBe32(void *dst, uint32_t value) noexcept
{
    const uint32_t raw = toBigEndian(value);
    std::memcpy(dst, &raw, sizeof(raw));
}

inline void writeBe64(void *dst, uint64_t value) noexcept
{
    const uint64_t raw = toBigEndian(value);
    std::memcpy(dst, &raw, sizeof(raw));
}

inline void writeLe16(void *dst, uint16_t value) noexcept
{
    const uint16_t raw = toLittleEndian(value);
    std::memcpy(dst, &raw, sizeof(raw));
}

inline void writeLe32(void *dst, uint32_t value) noexcept
{
    const uint32_t raw = toLittleEndian(value);
    std::memcpy(dst, &raw, sizeof(raw));
}

inline void writeLe64(void *dst, uint64_t value) noexcept
{
    const uint64_t raw = toLittleEndian(value);
    std::memcpy(dst, &raw, sizeof(raw));
}

// Bounds-checked explicit-endian binary reader over a byte span.
class BinaryReader {
public:
    explicit BinaryReader(std::span<const uint8_t> data) noexcept
        : data_(data)
    {
    }

    BinaryReader(const void *data, size_t size) noexcept
        : data_(reinterpret_cast<const uint8_t *>(data), size)
    {
    }

    [[nodiscard]] bool ok() const noexcept { return ok_; }
    [[nodiscard]] bool atEnd() const noexcept { return pos_ == data_.size(); }
    [[nodiscard]] size_t pos() const noexcept { return pos_; }
    [[nodiscard]] size_t size() const noexcept { return data_.size(); }
    [[nodiscard]] size_t remaining() const noexcept { return data_.size() - pos_; }

    bool skip(size_t count) noexcept
    {
        if (!ok_ || count > remaining()) {
            ok_ = false;
            return false;
        }
        pos_ += count;
        return true;
    }

    bool readU8(uint8_t &out) noexcept
    {
        if (!ok_ || remaining() < 1) {
            ok_ = false;
            return false;
        }
        out = data_[pos_++];
        return true;
    }

    bool readBe16(uint16_t &out) noexcept
    {
        if (!ok_ || remaining() < 2) {
            ok_ = false;
            return false;
        }
        out = muzaiten::native::readBe16(data_.data() + pos_);
        pos_ += 2;
        return true;
    }

    bool readBe32(uint32_t &out) noexcept
    {
        if (!ok_ || remaining() < 4) {
            ok_ = false;
            return false;
        }
        out = muzaiten::native::readBe32(data_.data() + pos_);
        pos_ += 4;
        return true;
    }

    bool readBe64(uint64_t &out) noexcept
    {
        if (!ok_ || remaining() < 8) {
            ok_ = false;
            return false;
        }
        out = muzaiten::native::readBe64(data_.data() + pos_);
        pos_ += 8;
        return true;
    }

    bool readLe16(uint16_t &out) noexcept
    {
        if (!ok_ || remaining() < 2) {
            ok_ = false;
            return false;
        }
        out = muzaiten::native::readLe16(data_.data() + pos_);
        pos_ += 2;
        return true;
    }

    bool readLe32(uint32_t &out) noexcept
    {
        if (!ok_ || remaining() < 4) {
            ok_ = false;
            return false;
        }
        out = muzaiten::native::readLe32(data_.data() + pos_);
        pos_ += 4;
        return true;
    }

    bool readLe64(uint64_t &out) noexcept
    {
        if (!ok_ || remaining() < 8) {
            ok_ = false;
            return false;
        }
        out = muzaiten::native::readLe64(data_.data() + pos_);
        pos_ += 8;
        return true;
    }

    bool readBytes(size_t count, std::span<const uint8_t> &out) noexcept
    {
        if (!ok_ || count > remaining()) {
            ok_ = false;
            return false;
        }
        out = data_.subspan(pos_, count);
        pos_ += count;
        return true;
    }

    bool readBytes(void *dst, size_t count) noexcept
    {
        if (!ok_ || count > remaining()) {
            ok_ = false;
            return false;
        }
        if (count > 0) {
            std::memcpy(dst, data_.data() + pos_, count);
            pos_ += count;
        }
        return true;
    }

private:
    std::span<const uint8_t> data_;
    size_t pos_ = 0;
    bool ok_ = true;
};

// Explicit-endian binary writer appending to an owned byte buffer.
class BinaryWriter {
public:
    BinaryWriter() = default;

    explicit BinaryWriter(size_t reserveBytes)
    {
        buf_.reserve(reserveBytes);
    }

    void writeU8(uint8_t value)
    {
        buf_.push_back(value);
    }

    void writeBe16(uint16_t value)
    {
        const size_t off = buf_.size();
        buf_.resize(off + 2);
        muzaiten::native::writeBe16(buf_.data() + off, value);
    }

    void writeBe32(uint32_t value)
    {
        const size_t off = buf_.size();
        buf_.resize(off + 4);
        muzaiten::native::writeBe32(buf_.data() + off, value);
    }

    void writeBe64(uint64_t value)
    {
        const size_t off = buf_.size();
        buf_.resize(off + 8);
        muzaiten::native::writeBe64(buf_.data() + off, value);
    }

    void writeLe16(uint16_t value)
    {
        const size_t off = buf_.size();
        buf_.resize(off + 2);
        muzaiten::native::writeLe16(buf_.data() + off, value);
    }

    void writeLe32(uint32_t value)
    {
        const size_t off = buf_.size();
        buf_.resize(off + 4);
        muzaiten::native::writeLe32(buf_.data() + off, value);
    }

    void writeLe64(uint64_t value)
    {
        const size_t off = buf_.size();
        buf_.resize(off + 8);
        muzaiten::native::writeLe64(buf_.data() + off, value);
    }

    void writeBytes(std::span<const uint8_t> data)
    {
        if (!data.empty()) {
            buf_.insert(buf_.end(), data.begin(), data.end());
        }
    }

    void writeBytes(const void *data, size_t count)
    {
        if (count > 0) {
            const auto *bytes = reinterpret_cast<const uint8_t *>(data);
            buf_.insert(buf_.end(), bytes, bytes + count);
        }
    }

    void writeBytes(std::string_view text)
    {
        writeBytes(text.data(), text.size());
    }

    [[nodiscard]] const std::vector<uint8_t> &bytes() const noexcept { return buf_; }
    [[nodiscard]] std::vector<uint8_t> takeBytes() noexcept { return std::move(buf_); }
    [[nodiscard]] size_t size() const noexcept { return buf_.size(); }
    void clear() noexcept { buf_.clear(); }

private:
    std::vector<uint8_t> buf_;
};

} // namespace muzaiten::native

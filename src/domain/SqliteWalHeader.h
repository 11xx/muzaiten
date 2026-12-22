#pragma once

#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>
#include <span>

namespace muzaiten::domain::detail {

struct WalChecksum {
    bool bigEndian;
    std::uint32_t first = 0;
    std::uint32_t second = 0;

    static std::uint32_t readU32BE(const std::uint8_t *p) noexcept
    {
        std::uint32_t v = 0;
        std::memcpy(&v, p, sizeof(v));
        if constexpr (std::endian::native == std::endian::little) {
            v = std::byteswap(v);
        }
        return v;
    }

    static std::uint32_t readU32LE(const std::uint8_t *p) noexcept
    {
        std::uint32_t v = 0;
        std::memcpy(&v, p, sizeof(v));
        if constexpr (std::endian::native == std::endian::big) {
            v = std::byteswap(v);
        }
        return v;
    }

    void add(std::span<const std::uint8_t> bytes) noexcept
    {
        const auto word = [&](std::size_t offset) noexcept {
            return bigEndian ? readU32BE(bytes.data() + offset)
                             : readU32LE(bytes.data() + offset);
        };
        for (std::size_t offset = 0; offset < bytes.size(); offset += 8) {
            first += word(offset) + second;
            second += word(offset + 4) + first;
        }
    }

    bool matches(const std::uint8_t *bytes) const noexcept
    {
        return first == readU32BE(bytes) && second == readU32BE(bytes + 4);
    }

    bool matches(const char *bytes) const noexcept
    {
        return matches(reinterpret_cast<const std::uint8_t *>(bytes));
    }
};

struct SqliteWalHeader {
    static constexpr std::size_t size = 32;
    std::uint32_t pageSize;
    WalChecksum checksum;

    static std::optional<SqliteWalHeader> parse(std::span<const std::uint8_t> bytes) noexcept
    {
        if (bytes.size() != size) return std::nullopt;
        const auto magic = WalChecksum::readU32BE(bytes.data());
        const auto pageSize = WalChecksum::readU32BE(bytes.data() + 8);
        if ((magic != 0x377f0682u && magic != 0x377f0683u)
            || WalChecksum::readU32BE(bytes.data() + 4) != 3007000u
            || pageSize < 512u || pageSize > 65536u || !std::has_single_bit(pageSize))
            return std::nullopt;
        WalChecksum checksum{bool(magic & 1u)};
        checksum.add(bytes.first(24));
        if (!checksum.matches(bytes.data() + 24)) return std::nullopt;
        return SqliteWalHeader{pageSize, checksum};
    }
};

} // namespace muzaiten::domain::detail

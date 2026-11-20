#pragma once

#include <array>
#include <cstdint>
#include <string>
#include <string_view>

namespace muzaiten::musicdata {

struct TypeId {
    using Uuid = std::array<std::uint8_t, 16>;
    using Entropy = std::array<std::uint8_t, 10>;

    std::string prefix;
    Uuid uuid{};

    static TypeId parse(std::string_view text);
    static TypeId mint(std::string_view prefix);
    static TypeId mint(std::string_view prefix, std::int64_t unixMillis, const Entropy &entropy);
    static TypeId forAuthorityRecord(std::string_view canonicalKey);
    [[nodiscard]] std::string format() const;
};

}

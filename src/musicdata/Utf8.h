#pragma once

#include <cstdint>
#include <string_view>

namespace muzaiten::musicdata {

inline bool validUtf8(std::string_view text)
{
    auto next = text.begin();
    while (next != text.end()) {
        const auto first = static_cast<std::uint8_t>(*next++);
        if (first <= 0x7f)
            continue;
        if (first < 0xc2 || first > 0xf4)
            return false;
        const unsigned tails = first < 0xe0 ? 1 : first < 0xf0 ? 2 : 3;
        if (text.end() - next < tails)
            return false;
        const auto second = static_cast<std::uint8_t>(*next);
        if ((first == 0xe0 && second < 0xa0) || (first == 0xed && second >= 0xa0)
            || (first == 0xf0 && second < 0x90) || (first == 0xf4 && second >= 0x90))
            return false;
        for (unsigned i = 0; i < tails; ++i) {
            if ((static_cast<std::uint8_t>(*next++) & 0xc0) != 0x80)
                return false;
        }
    }
    return true;
}

}

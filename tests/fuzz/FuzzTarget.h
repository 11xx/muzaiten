#pragma once

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string_view>

// Every target defines this entry point. libFuzzer calls it with generated
// input, and ReplayMain.cpp calls it once for each stored input.
extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t *data, std::size_t size);

namespace fuzz {

inline std::string_view text(const std::uint8_t *data, std::size_t size)
{
    return {reinterpret_cast<const char *>(data), size};
}

// A broken property ends the process, so libFuzzer keeps the input that broke
// it. assert() would vanish from a build with NDEBUG.
inline void require(bool holds, const char *property)
{
    if (holds) return;
    std::fprintf(stderr, "Property does not hold: %s\n", property);
    std::abort();
}

}

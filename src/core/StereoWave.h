#pragma once

#include <QtEndian>

#include <array>
#include <cstdint>
#include <optional>
#include <span>
#include <string_view>

namespace StereoWave {

struct Payload {
    std::uint64_t offset;
    std::uint32_t bytes, rate;
};

// Ordinary RIFF PCM carries decoded samples directly. Require one complete
// format and data chunk with the standard stereo channel order and exact size.
template<class Read>
std::optional<Payload> payload(std::uint64_t size, const Read &read)
{
    std::array<char, 12> header;
    if (size < header.size() || !read(0, header)) return {};
    if (std::string_view(header.data(), 4) != "RIFF" || std::string_view(header.data() + 8, 4) != "WAVE"
        || std::uint64_t(qFromLittleEndian<std::uint32_t>(header.data() + 4)) + 8 != size) return {};

    std::uint32_t rate = 0, payload = 0;
    std::uint64_t start = 0, offset = header.size();
    for (unsigned chunks = 0; offset < size; ++chunks) {
        std::array<char, 8> chunk;
        if (chunks >= 64 || size - offset < chunk.size() || !read(offset, chunk)) return {};
        const std::string_view name(chunk.data(), 4);
        const auto length = qFromLittleEndian<std::uint32_t>(chunk.data() + 4);
        offset += chunk.size();
        const auto padded = std::uint64_t(length) + (length % 2);
        if (padded > size - offset) return {};
        if (name == "fmt ") {
            std::array<char, 16> format;
            if (rate || length != format.size() || !read(offset, format)) return {};
            const auto field = [&](unsigned at) { return qFromLittleEndian<std::uint16_t>(format.data() + at); };
            rate = qFromLittleEndian<std::uint32_t>(format.data() + 4);
            if (field(0) != 1 || field(2) != 2 || field(12) != 4 || field(14) != 16
                || rate < 8000 || rate > 192000
                || qFromLittleEndian<std::uint32_t>(format.data() + 8) != 4 * rate) return {};
        } else if (name == "data") {
            if (start || !rate || length == 0 || length % 4) return {};
            start = offset;
            payload = length;
        } else if (name == "LIST") {
            std::array<char, 4> list;
            if (length < list.size() || !read(offset, list)
                || std::string_view(list.data(), list.size()) != "INFO") return {};
        } else if (name != "JUNK" && name != "PAD " && name != "id3 " && name != "ID3 " && name != "bext") {
            return {};
        }
        offset += padded;
    }
    if (!start || !rate) return {};
    return Payload{start, payload, rate};
}

}

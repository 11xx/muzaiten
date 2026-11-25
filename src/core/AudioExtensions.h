#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <string_view>

namespace muzaiten {

// Audio-only extensions. MP4-family audio enters through m4a/m4b; bare .mp4 is
// excluded because nothing downstream tells an audio stream from a video one,
// so admitting it would file movies as library tracks.
inline constexpr std::array<std::string_view, 23> kSupportedAudioExtensions = {
    "aac",
    "aif",
    "aifc",
    "aiff",
    "ape",
    "dff",
    "dsdiff",
    "dsf",
    "flac",
    "m4a",
    "m4b",
    "mka",
    "mp2",
    "mp3",
    "mpc",
    "oga",
    "ogg",
    "ogx",
    "opus",
    "tta",
    "wav",
    "wma",
    "wv",
};
static_assert(std::ranges::is_sorted(kSupportedAudioExtensions));

inline bool isSupportedAudioFilename(std::string_view name)
{
    const auto dot = name.rfind('.');
    if (dot == std::string_view::npos || dot == 0 || dot + 1 >= name.size())
        return false;
    const auto ext = name.substr(dot + 1);
    if (ext.size() > 8)
        return false;
    char lower[8];
    for (std::size_t i = 0; i < ext.size(); ++i) {
        const auto ch = static_cast<unsigned char>(ext[i]);
        lower[i] = (ch >= 'A' && ch <= 'Z') ? static_cast<char>(ch - 'A' + 'a') : static_cast<char>(ch);
    }
    return std::ranges::binary_search(kSupportedAudioExtensions, std::string_view(lower, ext.size()));
}

}

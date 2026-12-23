#pragma once

#include <cstdlib>
#include <string_view>

inline bool measurementNullOutput()
{
    const char *v = std::getenv("MUZAITEN_AUDIO_SINK");
    return v != nullptr && std::string_view(v) == "fakesink";
}

inline bool clockedNullOutput()
{
    return measurementNullOutput() || std::getenv("MUZAITEN_DEMO_SILENT_AUDIO") != nullptr;
}

#pragma once

#include <cstdint>
#include <string>
#include <string_view>

struct StreamRepresentation {
    enum class Mode { Sequential, Ranged };

    Mode mode = Mode::Sequential;
    std::int64_t contentLength = 0;
    std::string etag;
    std::string identity;

    bool acceptsInitialResponse(int status, std::int64_t responseContentLength, std::string_view contentRange,
                                std::string_view responseEtag, std::string_view responseIdentity) const;
    bool acceptsContinuation(std::int64_t start, int status, std::string_view contentRange,
                             std::string_view responseEtag, std::string_view responseIdentity) const;

    bool operator==(const StreamRepresentation &) const = default;
};

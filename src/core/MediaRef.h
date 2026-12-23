#pragma once

#include <optional>
#include <string>
#include <string_view>

struct MediaRef {
    std::string extensionId;
    std::string item;
    std::string toUri() const;
    static std::optional<MediaRef> fromUri(std::string_view uri);

    bool operator==(const MediaRef &) const = default;
};
bool isExtensionMedia(std::string_view path);

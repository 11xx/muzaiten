#include "core/MediaRef.h"

#include "native/Fs.h"

#include <string>
#include <string_view>

namespace {

bool isValidExtensionId(std::string_view extId) noexcept
{
    if (extId.empty() || extId.size() > 64) {
        return false;
    }
    const auto isLowerAlnum = [](char c) noexcept {
        return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9');
    };
    if (!isLowerAlnum(extId[0])) {
        return false;
    }
    for (std::size_t i = 1; i < extId.size(); ++i) {
        const char c = extId[i];
        if (!isLowerAlnum(c) && c != '.' && c != '-') {
            return false;
        }
    }
    return true;
}

int hexVal(char c) noexcept
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

std::string percentDecode(std::string_view input)
{
    std::string out;
    out.reserve(input.size());
    for (std::size_t i = 0; i < input.size(); ++i) {
        if (input[i] == '%' && i + 2 < input.size()) {
            const int hi = hexVal(input[i + 1]);
            const int lo = hexVal(input[i + 2]);
            if (hi >= 0 && lo >= 0) {
                out.push_back(static_cast<char>((hi << 4) | lo));
                i += 2;
                continue;
            }
        }
        out.push_back(input[i]);
    }
    return out;
}

} // namespace

std::string MediaRef::toUri() const
{
    if (!isValidExtensionId(extensionId) || item.empty()) return {};
    if (item.size() > 512) return {};
    const std::string encoded = muzaiten::native::urlEncodeComponent(item);
    return "muzaiten-ext:" + extensionId + "/" + encoded;
}

std::optional<MediaRef> MediaRef::fromUri(std::string_view uri)
{
    if (!isExtensionMedia(uri)) return std::nullopt;
    const std::string_view body = uri.substr(13);
    const std::size_t slash = body.find('/');
    if (slash == std::string_view::npos || slash == 0) return std::nullopt;
    const std::string decoded = percentDecode(body.substr(slash + 1));
    MediaRef value{
        std::string(body.substr(0, slash)),
        decoded,
    };
    if (value.toUri() != uri) return std::nullopt;
    return value;
}

bool isExtensionMedia(std::string_view path)
{
    return path.starts_with("muzaiten-ext:");
}

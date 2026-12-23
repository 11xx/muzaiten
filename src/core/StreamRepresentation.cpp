#include "core/StreamRepresentation.h"

#include "native/Utf8.h"

#include <charconv>
#include <string_view>

namespace {

bool parseUnsignedInt64(std::string_view s, std::int64_t &out) noexcept
{
    if (s.empty()) {
        return false;
    }
    for (const char ch : s) {
        if (ch < '0' || ch > '9') {
            return false;
        }
    }
    std::int64_t value = 0;
    const auto [ptr, ec] = std::from_chars(s.data(), s.data() + s.size(), value);
    if (ec != std::errc{} || ptr != s.data() + s.size()) {
        return false;
    }
    out = value;
    return true;
}

bool parseContentRange(std::string_view contentRange, std::int64_t &first, std::int64_t &last, std::int64_t &total)
{
    std::string_view sv = muzaiten::native::trim(contentRange);
    constexpr std::string_view kPrefix = "bytes ";
    if (!sv.starts_with(kPrefix)) {
        return false;
    }
    sv.remove_prefix(kPrefix.size());
    const size_t dash = sv.find('-');
    if (dash == std::string_view::npos) {
        return false;
    }
    const size_t slash = sv.find('/', dash + 1);
    if (slash == std::string_view::npos) {
        return false;
    }
    if (!parseUnsignedInt64(sv.substr(0, dash), first)
        || !parseUnsignedInt64(sv.substr(dash + 1, slash - dash - 1), last)
        || !parseUnsignedInt64(sv.substr(slash + 1), total)) {
        return false;
    }
    return first >= 0 && last >= first && last < total;
}

} // namespace

bool StreamRepresentation::acceptsInitialResponse(int status, std::int64_t responseContentLength,
                                                  std::string_view contentRange,
                                                  std::string_view responseEtag,
                                                  std::string_view responseIdentity) const
{
    if (mode == Mode::Sequential) {
        return status == 200;
    }
    if (contentLength <= 0) return false;
    const auto validatorMatches = [&]() {
        if (!etag.empty()) return responseEtag == etag;
        return !identity.empty() && responseIdentity == identity;
    };
    if (status == 200) {
        if (responseContentLength >= 0 && responseContentLength != contentLength) return false;
        return validatorMatches();
    }
    if (status == 206) {
        std::int64_t first = 0, last = 0, total = 0;
        if (!parseContentRange(contentRange, first, last, total)) return false;
        if (first != 0 || total != contentLength) return false;
        return validatorMatches();
    }
    return false;
}

bool StreamRepresentation::acceptsContinuation(std::int64_t start, int status, std::string_view contentRange,
                                               std::string_view responseEtag,
                                               std::string_view responseIdentity) const
{
    if (mode != Mode::Ranged || start <= 0 || start >= contentLength || status != 206) return false;
    std::int64_t first = 0, last = 0, total = 0;
    if (!parseContentRange(contentRange, first, last, total)) return false;
    if (first != start || total != contentLength) return false;
    return !etag.empty() ? responseEtag == etag : (!identity.empty() && responseIdentity == identity);
}

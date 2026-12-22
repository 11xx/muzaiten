#include "core/StreamRepresentation.h"

#include <charconv>
#include <string>
#include <string_view>

namespace {

bool parseUnsignedInt64(std::string_view s, qint64 &out) noexcept
{
    if (s.empty()) {
        return false;
    }
    for (const char ch : s) {
        if (ch < '0' || ch > '9') {
            return false;
        }
    }
    qint64 value = 0;
    const auto [ptr, ec] = std::from_chars(s.data(), s.data() + s.size(), value);
    if (ec != std::errc{} || ptr != s.data() + s.size()) {
        return false;
    }
    out = value;
    return true;
}

bool parseContentRange(const QString &contentRange, qint64 &first, qint64 &last, qint64 &total)
{
    const std::string trimmed = contentRange.trimmed().toStdString();
    std::string_view sv(trimmed);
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

bool StreamRepresentation::acceptsInitialResponse(int status, qint64 responseContentLength,
                                                  const QString &contentRange,
                                                  const QString &responseEtag,
                                                  const QString &responseIdentity) const
{
    if (mode == Mode::Sequential) {
        return status == 200;
    }
    if (contentLength <= 0) return false;
    const auto validatorMatches = [&]() {
        if (!etag.isEmpty()) return responseEtag == etag;
        return !identity.isEmpty() && responseIdentity == identity;
    };
    if (status == 200) {
        if (responseContentLength >= 0 && responseContentLength != contentLength) return false;
        return validatorMatches();
    }
    if (status == 206) {
        qint64 first = 0, last = 0, total = 0;
        if (!parseContentRange(contentRange, first, last, total)) return false;
        if (first != 0 || total != contentLength) return false;
        return validatorMatches();
    }
    return false;
}

bool StreamRepresentation::acceptsContinuation(qint64 start, int status, const QString &contentRange,
                                               const QString &responseEtag,
                                               const QString &responseIdentity) const
{
    if (mode != Mode::Ranged || start <= 0 || start >= contentLength || status != 206) return false;
    qint64 first = 0, last = 0, total = 0;
    if (!parseContentRange(contentRange, first, last, total)) return false;
    if (first != start || total != contentLength) return false;
    return !etag.isEmpty() ? responseEtag == etag : (!identity.isEmpty() && responseIdentity == identity);
}

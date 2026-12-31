#include "scrobble/ListenBrainzUrl.h"

#include "native/NetAddr.h"
#include "native/Utf8.h"

#include <array>
#include <charconv>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace ListenBrainzUrl {
namespace {

constexpr std::string_view kVersionSegment = "1";

Normalized invalid(std::string error)
{
    Normalized result;
    result.error = std::move(error);
    return result;
}

bool isValidPercentEscapes(std::string_view sv) noexcept
{
    const auto isHex = [](char c) noexcept {
        return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
    };
    for (size_t i = 0; i < sv.size(); ++i) {
        if (sv[i] == '%') {
            if (i + 2 >= sv.size() || !isHex(sv[i + 1]) || !isHex(sv[i + 2])) {
                return false;
            }
            i += 2;
        }
    }
    return true;
}

}   // namespace

Normalized normalizeBase(std::string_view input)
{
    const std::string trimmed = muzaiten::native::trimUnicode(input);
    if (trimmed.empty()) {
        return invalid("Enter a server URL.");
    }

    const std::string_view sv(trimmed);
    for (const char ch : sv) {
        const auto u = static_cast<unsigned char>(ch);
        if (u <= 0x20 || u == 0x7F) {
            return invalid("Not a valid URL.");
        }
    }

    const size_t schemeEnd = sv.find("://");
    if (schemeEnd == std::string_view::npos || schemeEnd == 0) {
        return invalid("The URL must start with http:// or https://.");
    }
    const std::string scheme = muzaiten::native::toLowerAscii(sv.substr(0, schemeEnd));
    if (scheme != "http" && scheme != "https") {
        return invalid("The URL must start with http:// or https://.");
    }

    const std::string_view rest = sv.substr(schemeEnd + 3);
    const size_t pathStart = rest.find_first_of("/?#");
    const std::string_view authority = (pathStart == std::string_view::npos) ? rest : rest.substr(0, pathStart);
    const std::string_view tail = (pathStart == std::string_view::npos) ? std::string_view{} : rest.substr(pathStart);

    if (authority.find('@') != std::string_view::npos) {
        return invalid("The URL must not contain a user name or password.");
    }

    std::string_view hostView;
    std::string_view portView;
    if (!authority.empty() && authority.front() == '[') {
        const size_t closeBracket = authority.find(']');
        if (closeBracket == std::string_view::npos) {
            return invalid("Not a valid URL.");
        }
        hostView = authority.substr(0, closeBracket + 1);
        const std::string_view after = authority.substr(closeBracket + 1);
        if (!after.empty()) {
            if (after.front() != ':') {
                return invalid("Not a valid URL.");
            }
            portView = after.substr(1);
            if (portView.empty()) {
                return invalid("Not a valid URL.");
            }
        }
    } else {
        const size_t colon = authority.find(':');
        if (colon != std::string_view::npos) {
            if (authority.find(':', colon + 1) != std::string_view::npos) {
                return invalid("Not a valid URL.");
            }
            hostView = authority.substr(0, colon);
            portView = authority.substr(colon + 1);
            if (portView.empty()) {
                return invalid("Not a valid URL.");
            }
        } else {
            hostView = authority;
        }
    }

    if (hostView.empty() || hostView == "[]") {
        return invalid("The URL has no host name.");
    }
    if (hostView.front() != '[') {
        for (const char ch : hostView) {
            const bool ok = (ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z')
                || (ch >= '0' && ch <= '9') || ch == '-' || ch == '.' || ch == '_';
            if (!ok) {
                return invalid("Not a valid URL.");
            }
        }
    }

    int port = -1;
    if (!portView.empty()) {
        for (const char ch : portView) {
            if (ch < '0' || ch > '9') {
                return invalid("Not a valid URL.");
            }
        }
        const auto [ptr, ec] = std::from_chars(portView.data(), portView.data() + portView.size(), port);
        if (ec != std::errc{} || ptr != portView.data() + portView.size() || port < 1 || port > 65535) {
            return invalid("Not a valid URL.");
        }
    }

    if (tail.find('?') != std::string_view::npos) {
        return invalid("The URL must not contain a query string.");
    }
    if (tail.find('#') != std::string_view::npos) {
        return invalid("The URL must not contain a fragment.");
    }
    if (!isValidPercentEscapes(tail)) {
        return invalid("Not a valid URL.");
    }

    std::vector<std::string_view> segments;
    for (const std::string_view segment : muzaiten::native::split(tail, '/', false)) {
        if (segment == "." || segment == "..") {
            return invalid("The URL path must not contain . or .. segments.");
        }
        segments.push_back(segment);
    }
    // The user may point either at the server root or at the API root; both name
    // the same server, so an explicit version segment is absorbed rather than
    // doubled.
    if (!segments.empty() && segments.back() == kVersionSegment) {
        segments.pop_back();
    }
    segments.push_back(kVersionSegment);

    std::string origin = scheme + "://" + muzaiten::native::toLowerAscii(hostView);
    if (port >= 0) {
        origin.push_back(':');
        origin.append(std::to_string(port));
    }

    Normalized result;
    result.valid = true;
    result.apiRoot = std::move(origin);
    for (const std::string_view seg : segments) {
        result.apiRoot.push_back('/');
        result.apiRoot.append(seg);
    }
    return result;
}

bool isUnencrypted(std::string_view apiRoot)
{
    constexpr std::string_view scheme = "http://";
    if (!apiRoot.starts_with(scheme)) {
        return false;
    }
    const std::string_view authority = apiRoot.substr(scheme.size(), apiRoot.find('/', scheme.size()) - scheme.size());
    const std::string_view host = authority.starts_with('[')
        ? authority.substr(0, authority.find(']') + 1)
        : authority.substr(0, authority.find(':'));
    // libcurl resolves this name to a loopback address without asking a resolver.
    if (host == "localhost") {
        return false;
    }
    const auto address = muzaiten::native::parseIpAddress(host);
    if (!address || host.contains('%')) {
        return true;
    }
    if (address->family == muzaiten::native::IpFamily::IPv4) {
        return address->bytes[0] != 127;
    }
    constexpr std::array<uint8_t, 16> loopback{0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1};
    return address->bytes != loopback;
}

std::string submitListensUrl(std::string_view apiRoot)
{
    std::string out(apiRoot);
    out.append("/submit-listens");
    return out;
}

std::string validateTokenUrl(std::string_view apiRoot)
{
    std::string out(apiRoot);
    out.append("/validate-token");
    return out;
}

std::string officialApiRoot()
{
    return "https://api.listenbrainz.org/1";
}

}   // namespace ListenBrainzUrl

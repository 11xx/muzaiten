#pragma once

#include "native/Fs.h"
#include "native/NetAddr.h"
#include "native/Utf8.h"

#include <charconv>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace muzaiten::native {

struct ParsedUrl {
    std::string scheme;
    std::string authority;
    std::string userInfo;
    std::string host;
    bool ipv6Host = false;
    int port = -1;
    std::string path;
    std::string query;
    std::string fragment;
    bool hasAuthority = false;
    bool hasQuery = false;
    bool hasFragment = false;

    [[nodiscard]] bool isLocalFile() const noexcept { return scheme == "file"; }

    [[nodiscard]] std::string formattedHost() const
    {
        if (ipv6Host) {
            return "[" + host + "]";
        }
        return host;
    }

    // Scheme + "://" + host (+ ":port" if present), without userInfo, path, query, or fragment.
    [[nodiscard]] std::string origin() const
    {
        std::string out = scheme + "://" + formattedHost();
        if (port >= 0) {
            out += ':';
            out += std::to_string(port);
        }
        return out;
    }

    [[nodiscard]] std::string toString() const
    {
        std::string out = scheme;
        out.push_back(':');
        if (hasAuthority) {
            out += "//";
            if (!userInfo.empty()) {
                out += userInfo;
                out.push_back('@');
            }
            out += formattedHost();
            if (port >= 0) {
                out.push_back(':');
                out += std::to_string(port);
            }
        }
        out += path;
        if (hasQuery) {
            out.push_back('?');
            out += query;
        }
        if (hasFragment) {
            out.push_back('#');
            out += fragment;
        }
        return out;
    }
};

namespace detail {

constexpr bool isHexDigit(char ch) noexcept
{
    return (ch >= '0' && ch <= '9')
        || (ch >= 'a' && ch <= 'f')
        || (ch >= 'A' && ch <= 'F');
}

constexpr bool isAsciiAlpha(char ch) noexcept
{
    return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z');
}

constexpr bool isSchemeChar(char ch) noexcept
{
    return isAsciiAlpha(ch) || (ch >= '0' && ch <= '9') || ch == '+' || ch == '-' || ch == '.';
}

constexpr bool isForbiddenUrlChar(char ch) noexcept
{
    const unsigned char u = static_cast<unsigned char>(ch);
    if (u <= 0x20u || u == 0x7Fu) {
        return true;
    }
    return ch == '<' || ch == '>' || ch == '"' || ch == '{' || ch == '}'
        || ch == '|' || ch == '\\' || ch == '^' || ch == '`';
}

} // namespace detail

// Strict RFC 3986 URL parser. Rejects relative URLs, control bytes, spaces,
// illegal URI delimiters, malformed percent-escapes, and invalid ports/IPv6 literals.
[[nodiscard]] inline std::optional<ParsedUrl> parseUrl(std::string_view raw)
{
    if (raw.empty()) {
        return std::nullopt;
    }
    for (size_t i = 0; i < raw.size(); ++i) {
        if (detail::isForbiddenUrlChar(raw[i])) {
            return std::nullopt;
        }
        if (raw[i] == '%') {
            if (i + 2 >= raw.size() || !detail::isHexDigit(raw[i + 1]) || !detail::isHexDigit(raw[i + 2])) {
                return std::nullopt;
            }
            i += 2;
        }
    }

    const size_t colon = raw.find(':');
    if (colon == std::string_view::npos || colon == 0 || !detail::isAsciiAlpha(raw[0])) {
        return std::nullopt;
    }
    for (size_t i = 1; i < colon; ++i) {
        if (!detail::isSchemeChar(raw[i])) {
            return std::nullopt;
        }
    }

    ParsedUrl parsed;
    parsed.scheme = toLowerAscii(raw.substr(0, colon));
    std::string_view rest = raw.substr(colon + 1);

    const size_t hash = rest.find('#');
    if (hash != std::string_view::npos) {
        parsed.hasFragment = true;
        parsed.fragment.assign(rest.substr(hash + 1));
        rest = rest.substr(0, hash);
    }

    const size_t qmark = rest.find('?');
    if (qmark != std::string_view::npos) {
        parsed.hasQuery = true;
        parsed.query.assign(rest.substr(qmark + 1));
        rest = rest.substr(0, qmark);
    }

    if (rest.starts_with("//")) {
        parsed.hasAuthority = true;
        rest.remove_prefix(2);
        const size_t slash = rest.find('/');
        const std::string_view auth = (slash == std::string_view::npos) ? rest : rest.substr(0, slash);
        parsed.path.assign((slash == std::string_view::npos) ? std::string_view{} : rest.substr(slash));
        parsed.authority.assign(auth);

        std::string_view hostPort = auth;
        const size_t at = auth.rfind('@');
        if (at != std::string_view::npos) {
            parsed.userInfo.assign(auth.substr(0, at));
            hostPort = auth.substr(at + 1);
        }

        if (!hostPort.empty() && hostPort.front() == '[') {
            const size_t close = hostPort.find(']');
            if (close == std::string_view::npos) {
                return std::nullopt;
            }
            const std::string_view addr = hostPort.substr(1, close - 1);
            if (!parseIpAddress(addr).has_value()) {
                return std::nullopt;
            }
            parsed.host.assign(addr);
            parsed.ipv6Host = true;
            const std::string_view tail = hostPort.substr(close + 1);
            if (!tail.empty()) {
                if (tail.front() != ':' || tail.size() == 1) {
                    return std::nullopt;
                }
                const std::string_view portStr = tail.substr(1);
                int portVal = -1;
                const auto [ptr, ec] = std::from_chars(portStr.data(), portStr.data() + portStr.size(), portVal);
                if (ec != std::errc{} || ptr != portStr.data() + portStr.size() || portVal < 0 || portVal > 65535) {
                    return std::nullopt;
                }
                parsed.port = portVal;
            }
        } else {
            if (hostPort.find('[') != std::string_view::npos || hostPort.find(']') != std::string_view::npos) {
                return std::nullopt;
            }
            const size_t portColon = hostPort.rfind(':');
            if (portColon != std::string_view::npos) {
                const std::string_view portStr = hostPort.substr(portColon + 1);
                if (portStr.empty()) {
                    return std::nullopt;
                }
                int portVal = -1;
                const auto [ptr, ec] = std::from_chars(portStr.data(), portStr.data() + portStr.size(), portVal);
                if (ec != std::errc{} || ptr != portStr.data() + portStr.size() || portVal < 0 || portVal > 65535) {
                    return std::nullopt;
                }
                parsed.port = portVal;
                parsed.host.assign(hostPort.substr(0, portColon));
            } else {
                parsed.host.assign(hostPort);
            }
        }
    } else {
        parsed.path.assign(rest);
    }

    return parsed;
}

[[nodiscard]] inline std::string replaceUrlHost(const ParsedUrl &parsed, std::string_view newHost)
{
    ParsedUrl copy = parsed;
    copy.host.assign(newHost);
    copy.ipv6Host = newHost.find(':') != std::string_view::npos;
    return copy.toString();
}

[[nodiscard]] inline std::string formatHttpEndpoint(std::string_view host, int port)
{
    const bool isIpv6 = host.find(':') != std::string_view::npos;
    std::string out = "http://";
    if (isIpv6) {
        out.push_back('[');
        out.append(host);
        out.push_back(']');
    } else {
        out.append(host);
    }
    out.push_back(':');
    out += std::to_string(port);
    return out;
}

// Like localPathFromFileUrl(), but also accepts file://localhost/path.
[[nodiscard]] inline std::optional<std::string> localPathFromFileUrlFlexible(std::string_view url)
{
    if (auto direct = localPathFromFileUrl(url)) {
        return direct;
    }
    constexpr std::string_view kLocalhostPrefix = "file://localhost/";
    if (url.size() >= kLocalhostPrefix.size()
        && toLowerAscii(url.substr(0, kLocalhostPrefix.size())) == kLocalhostPrefix) {
        const std::string normalized = "file:///" + std::string(url.substr(kLocalhostPrefix.size()));
        return localPathFromFileUrl(normalized);
    }
    return std::nullopt;
}

} // namespace muzaiten::native

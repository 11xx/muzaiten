#include "native/NetAddr.h"

#include <arpa/inet.h>
#include <netinet/in.h>

#include <cstring>

namespace muzaiten::native {

namespace {

bool isIpv4PrivateOrNonPublic(uint32_t ip) noexcept
{
    const uint8_t a = static_cast<uint8_t>((ip >> 24) & 0xffu);
    const uint8_t b = static_cast<uint8_t>((ip >> 16) & 0xffu);
    const uint8_t c = static_cast<uint8_t>((ip >> 8) & 0xffu);

    if (a == 0) return true;                                  // 0.0.0.0/8 unspecified / current network
    if (a == 10) return true;                                 // 10.0.0.0/8 RFC 1918
    if (a == 100 && (b & 0xc0u) == 64) return true;           // 100.64.0.0/10 RFC 6598 CGNAT
    if (a == 127) return true;                                // 127.0.0.0/8 loopback
    if (a == 169 && b == 254) return true;                    // 169.254.0.0/16 link-local
    if (a == 172 && (b & 0xf0u) == 16) return true;           // 172.16.0.0/12 RFC 1918
    if (a == 192 && b == 0 && c == 0) return true;            // 192.0.0.0/24 IETF protocol assignments
    if (a == 192 && b == 0 && c == 2) return true;            // 192.0.2.0/24 TEST-NET-1
    if (a == 192 && b == 168) return true;                    // 192.168.0.0/16 RFC 1918
    if (a == 198 && (b & 0xfeu) == 18) return true;           // 198.18.0.0/15 benchmarking
    if (a == 198 && b == 51 && c == 100) return true;         // 198.51.100.0/24 TEST-NET-2
    if (a == 203 && b == 0 && c == 113) return true;          // 203.0.113.0/24 TEST-NET-3
    if (a >= 224) return true;                                // 224.0.0.0/4 multicast, 240.0.0.0/4 reserved
    return false;
}

} // namespace

bool IpAddress::isIpv4MappedIpv6() const noexcept
{
    if (family != IpFamily::IPv6) {
        return false;
    }
    for (size_t i = 0; i < 10; ++i) {
        if (bytes[i] != 0) {
            return false;
        }
    }
    return bytes[10] == 0xffu && bytes[11] == 0xffu;
}

std::optional<uint32_t> IpAddress::toIpv4HostOrder() const noexcept
{
    if (family == IpFamily::IPv4) {
        return (static_cast<uint32_t>(bytes[0]) << 24)
            | (static_cast<uint32_t>(bytes[1]) << 16)
            | (static_cast<uint32_t>(bytes[2]) << 8)
            | static_cast<uint32_t>(bytes[3]);
    }
    if (isIpv4MappedIpv6()) {
        return (static_cast<uint32_t>(bytes[12]) << 24)
            | (static_cast<uint32_t>(bytes[13]) << 16)
            | (static_cast<uint32_t>(bytes[14]) << 8)
            | static_cast<uint32_t>(bytes[15]);
    }
    return std::nullopt;
}

bool IpAddress::isLoopback() const noexcept
{
    if (const auto v4 = toIpv4HostOrder()) {
        return ((*v4 >> 24) & 0xffu) == 127u;
    }
    for (size_t i = 0; i < 15; ++i) {
        if (bytes[i] != 0) {
            return false;
        }
    }
    return bytes[15] == 1u;
}

bool IpAddress::isPrivateOrNonPublic() const noexcept
{
    if (const auto v4 = toIpv4HostOrder()) {
        return isIpv4PrivateOrNonPublic(*v4);
    }
    // IPv6: unspecified (::) and loopback (::1)
    bool allZeroPrefix = true;
    for (size_t i = 0; i < 15; ++i) {
        if (bytes[i] != 0) {
            allZeroPrefix = false;
            break;
        }
    }
    if (allZeroPrefix && (bytes[15] == 0u || bytes[15] == 1u)) {
        return true;
    }
    // ULA fc00::/7
    if ((bytes[0] & 0xfeu) == 0xfcu) {
        return true;
    }
    // Link-local fe80::/10
    if (bytes[0] == 0xfeu && (bytes[1] & 0xc0u) == 0x80u) {
        return true;
    }
    // Multicast ff00::/8
    if (bytes[0] == 0xffu) {
        return true;
    }
    // Documentation 2001:db8::/32
    if (bytes[0] == 0x20u && bytes[1] == 0x01u && bytes[2] == 0x0du && bytes[3] == 0xb8u) {
        return true;
    }
    // Discard-only 100::/64
    if (bytes[0] == 0x01u && bytes[1] == 0x00u && bytes[2] == 0x00u && bytes[3] == 0x00u
        && bytes[4] == 0x00u && bytes[5] == 0x00u && bytes[6] == 0x00u && bytes[7] == 0x00u) {
        return true;
    }
    return false;
}

std::optional<IpAddress> parseIpAddress(std::string_view host) noexcept
{
    if (host.empty() || host.find('\0') != std::string_view::npos) {
        return std::nullopt;
    }

    bool bracketed = false;
    if (host.front() == '[') {
        if (host.size() < 3 || host.back() != ']') {
            return std::nullopt;
        }
        bracketed = true;
        host.remove_prefix(1);
        host.remove_suffix(1);
    }

    if (host.find(':') != std::string_view::npos) {
        // Strip optional IPv6 zone identifier (%scope).
        if (const size_t pct = host.find('%'); pct != std::string_view::npos) {
            if (pct == 0 || pct + 1 >= host.size()) {
                return std::nullopt;
            }
            host = host.substr(0, pct);
        }
        if (host.size() >= 64) {
            return std::nullopt;
        }
        char buf[64];
        std::memcpy(buf, host.data(), host.size());
        buf[host.size()] = '\0';

        in6_addr addr6{};
        if (::inet_pton(AF_INET6, buf, &addr6) != 1) {
            return std::nullopt;
        }
        IpAddress result;
        result.family = IpFamily::IPv6;
        std::memcpy(result.bytes.data(), &addr6, 16);
        return result;
    }

    if (bracketed) {
        // Brackets are only valid around IPv6 literals.
        return std::nullopt;
    }

    if (host.size() >= 32) {
        return std::nullopt;
    }
    char buf[32];
    std::memcpy(buf, host.data(), host.size());
    buf[host.size()] = '\0';

    in_addr addr4{};
    if (::inet_pton(AF_INET, buf, &addr4) != 1) {
        return std::nullopt;
    }
    IpAddress result;
    result.family = IpFamily::IPv4;
    std::memcpy(result.bytes.data(), &addr4, 4);
    return result;
}

bool isIpLiteral(std::string_view host) noexcept
{
    return parseIpAddress(host).has_value();
}

bool isLoopbackIp(std::string_view host) noexcept
{
    const auto parsed = parseIpAddress(host);
    return parsed.has_value() && parsed->isLoopback();
}

bool isPrivateOrNonPublicIp(std::string_view host) noexcept
{
    const auto parsed = parseIpAddress(host);
    return parsed.has_value() && parsed->isPrivateOrNonPublic();
}

} // namespace muzaiten::native

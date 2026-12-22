#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <string_view>

namespace muzaiten::native {

enum class IpFamily {
    IPv4,
    IPv6,
};

struct IpAddress {
    IpFamily family = IpFamily::IPv4;
    std::array<uint8_t, 16> bytes{};

    [[nodiscard]] bool isIpv4MappedIpv6() const noexcept;
    [[nodiscard]] std::optional<uint32_t> toIpv4HostOrder() const noexcept;
    [[nodiscard]] bool isLoopback() const noexcept;
    [[nodiscard]] bool isPrivateOrNonPublic() const noexcept;
};

// Parses an IPv4 or IPv6 address literal. Accepts bracketed IPv6 literals
// such as "[::1]" and IPv6 zone identifiers such as "fe80::1%eth0".
// Rejects hostnames, ports, whitespace, and embedded NUL bytes.
[[nodiscard]] std::optional<IpAddress> parseIpAddress(std::string_view host) noexcept;

[[nodiscard]] bool isIpLiteral(std::string_view host) noexcept;

// True for 127.0.0.0/8, ::1, and IPv4-mapped loopback ::ffff:127.0.0.0/104
// (including bracketed forms such as "[::1]").
[[nodiscard]] bool isLoopbackIp(std::string_view host) noexcept;

// True if host parses as an IP literal in a loopback, private, link-local,
// multicast, unspecified, documentation, carrier-grade NAT, or reserved range.
[[nodiscard]] bool isPrivateOrNonPublicIp(std::string_view host) noexcept;

} // namespace muzaiten::native

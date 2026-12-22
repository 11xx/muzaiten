#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace muzaiten::domain {

inline constexpr std::string_view authorityResolverRule = "org.muzaiten.authority-resolver/1";
inline constexpr std::string_view authorityRedirectRule = "org.muzaiten.authority-redirect/1";
inline constexpr std::string_view acoustIdLookupRule = "org.muzaiten.acoustid-lookup/1";

struct AuthorityRecordingMetadata {
    std::optional<std::string> title = {};
    std::optional<std::uint64_t> durationMs = {};
    std::vector<std::string> isrcs = {};
};

} // namespace muzaiten::domain

#pragma once

#include "core/ScanReadWitness.h"

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace AnalysisSource {

// A file version is cheap to verify at its original locator. A content key
// also permits exact reuse at another locator or after a supported retag.
std::string version(const ScanReadWitness &witness);
bool versionMatchesPersisted(std::string_view stored, std::string_view live) noexcept;
std::optional<ScanReadWitness> observe(const std::string &path);

inline constexpr std::int64_t maxFileBytes = 64 * 1024 * 1024;
std::string contentKey(const std::string &path, const ScanReadWitness &expected, std::int64_t &budget);

}

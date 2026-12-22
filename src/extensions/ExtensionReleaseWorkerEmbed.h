#pragma once

#include <cstdint>
#include <span>

namespace muzaiten::extensions {

[[nodiscard]] std::span<const uint8_t> embeddedExtensionReleaseWorker() noexcept;

} // namespace muzaiten::extensions

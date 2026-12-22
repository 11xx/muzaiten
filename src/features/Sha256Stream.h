#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>

namespace muzaiten::features {

// Streaming SHA-256 hash backed by libsodium so large audio files and PCM
// streams can be hashed incrementally without buffering the full payload.
class Sha256Stream final {
public:
    Sha256Stream();
    ~Sha256Stream();

    Sha256Stream(const Sha256Stream &) = delete;
    Sha256Stream &operator=(const Sha256Stream &) = delete;

    void update(std::span<const uint8_t> data) noexcept;
    void update(const void *data, std::size_t size) noexcept;
    [[nodiscard]] std::array<uint8_t, 32> finalizeBytes() noexcept;
    [[nodiscard]] std::string finalizeHex();

private:
    alignas(64) unsigned char m_state[128]{};
};

} // namespace muzaiten::features

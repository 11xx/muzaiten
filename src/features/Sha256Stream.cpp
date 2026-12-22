#include "features/Sha256Stream.h"

#include <sodium.h>

#include <mutex>
#include <stdexcept>

namespace muzaiten::features {

namespace {

void ensureSodiumInit()
{
    static std::once_flag once;
    static bool ok = false;
    std::call_once(once, [] { ok = (::sodium_init() >= 0); });
    if (!ok) {
        throw std::runtime_error("sodium_init failed");
    }
}

} // namespace

Sha256Stream::Sha256Stream()
{
    static_assert(sizeof(m_state) >= sizeof(crypto_hash_sha256_state));
    static_assert(alignof(Sha256Stream) >= alignof(crypto_hash_sha256_state));
    ensureSodiumInit();
    ::crypto_hash_sha256_init(reinterpret_cast<crypto_hash_sha256_state *>(m_state));
}

Sha256Stream::~Sha256Stream() = default;

void Sha256Stream::update(std::span<const uint8_t> data) noexcept
{
    if (data.empty()) {
        return;
    }
    ::crypto_hash_sha256_update(
        reinterpret_cast<crypto_hash_sha256_state *>(m_state),
        data.data(),
        static_cast<unsigned long long>(data.size()));
}

void Sha256Stream::update(const void *data, std::size_t size) noexcept
{
    if (data == nullptr || size == 0) {
        return;
    }
    update(std::span<const uint8_t>(static_cast<const uint8_t *>(data), size));
}

std::array<uint8_t, 32> Sha256Stream::finalizeBytes() noexcept
{
    std::array<uint8_t, 32> digest{};
    ::crypto_hash_sha256_final(reinterpret_cast<crypto_hash_sha256_state *>(m_state), digest.data());
    return digest;
}

std::string Sha256Stream::finalizeHex()
{
    static constexpr char kHex[] = "0123456789abcdef";
    const auto digest = finalizeBytes();
    std::string out;
    out.resize(digest.size() * 2);
    for (std::size_t i = 0; i < digest.size(); ++i) {
        out[i * 2] = kHex[(digest[i] >> 4u) & 0x0Fu];
        out[i * 2 + 1] = kHex[digest[i] & 0x0Fu];
    }
    return out;
}

} // namespace muzaiten::features

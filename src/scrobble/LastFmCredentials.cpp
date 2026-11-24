#include "scrobble/LastFmCredentials.h"

#include "LastFmBuildCredentials.h"

#include <array>
#include <cstddef>

namespace LastFmCredentials {
namespace {

// Fixed scrambling pad. Not a secret — it only randomizes the stored bytes so
// they are not greppable as plaintext in compiled binaries.
constexpr unsigned char kPad[] = {
    0x9e, 0x37, 0x79, 0xb9, 0x7f, 0x4a, 0x7c, 0x15,
    0xf3, 0x9c, 0xc0, 0x60, 0x5c, 0xed, 0xc8, 0x34,
};

template <std::size_t N>
struct Obfuscated {
    std::array<unsigned char, N> bytes{};
    std::size_t length = 0;

    [[nodiscard]] std::string reveal() const {
        std::string out;
        out.reserve(length);
        for (std::size_t i = 0; i < length; ++i) {
            out.push_back(static_cast<char>(bytes[i] ^ kPad[i % sizeof(kPad)]));
        }
        return out;
    }
};

template <std::size_t N>
consteval Obfuscated<N> obfuscate(const char (&literal)[N]) {
    Obfuscated<N> o;
    o.length = N > 0 ? N - 1 : 0; // drop the trailing NUL
    for (std::size_t i = 0; i < o.length; ++i) {
        o.bytes[i] = static_cast<unsigned char>(
            static_cast<unsigned char>(literal[i]) ^ kPad[i % sizeof(kPad)]);
    }
    return o;
}

constexpr auto kApiKey = obfuscate(MUZAITEN_LASTFM_API_KEY);
constexpr auto kSharedSecret = obfuscate(MUZAITEN_LASTFM_SHARED_SECRET);

} // namespace

bool hasEmbeddedDefaults() {
    return kApiKey.length > 0 && kSharedSecret.length > 0;
}

std::string defaultApiKey() { return kApiKey.reveal(); }

std::string defaultSharedSecret() { return kSharedSecret.reveal(); }

} // namespace LastFmCredentials

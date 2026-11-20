#include "TypeId.h"

#include "CodecError.h"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <glib.h>
#include <iterator>
#include <memory>
#include <span>
#include <sys/random.h>
#include <utility>

namespace muzaiten::musicdata {
namespace {

constexpr std::string_view alphabet = "0123456789abcdefghjkmnpqrstvwxyz";

void checkPrefix(std::string_view prefix)
{
    if (prefix.empty())
        return;
    if (prefix.size() > 63 || prefix.front() == '_' || prefix.back() == '_'
        || !std::ranges::all_of(prefix, [](char c) { return (c >= 'a' && c <= 'z') || c == '_'; }))
        throw CodecError("TYPEID-PREFIX");
}

bool canonicalMbid(std::string_view value)
{
    if (value.size() != 36)
        return false;
    bool nonzero = false;
    for (std::size_t i = 0; i < value.size(); ++i) {
        const char c = value[i];
        if (i == 8 || i == 13 || i == 18 || i == 23) {
            if (c != '-')
                return false;
        } else {
            if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f')))
                return false;
            nonzero |= c != '0';
        }
    }
    return nonzero;
}

}

TypeId TypeId::parse(std::string_view text)
{
    const auto separator = text.rfind('_');
    const auto prefix = separator == text.npos ? std::string_view{} : text.substr(0, separator);
    const auto digits = separator == text.npos ? text : text.substr(separator + 1);
    if (separator == 0)
        throw CodecError("TYPEID-PREFIX");
    checkPrefix(prefix);
    if (digits.size() != 26 || digits.front() < '0' || digits.front() > '7')
        throw CodecError("TYPEID-UUID");

    TypeId id{std::string(prefix), {}};
    unsigned bits = 3;
    unsigned pending = static_cast<unsigned>(digits.front() - '0');
    std::size_t byte = 0;
    for (char digit : digits.substr(1)) {
        const auto value = alphabet.find(digit);
        if (value == alphabet.npos)
            throw CodecError("TYPEID-UUID");
        pending = (pending << 5) | static_cast<unsigned>(value);
        bits += 5;
        if (bits >= 8) {
            bits -= 8;
            id.uuid[byte++] = static_cast<std::uint8_t>(pending >> bits);
        }
    }
    return id;
}

std::string TypeId::format() const
{
    checkPrefix(prefix);
    std::string text = prefix;
    if (!prefix.empty())
        text += '_';

    unsigned pending = 0;
    unsigned bits = 2; // The first base32 digit includes two zero padding bits.
    for (auto byte : uuid) {
        pending = (pending << 8) | byte;
        bits += 8;
        while (bits >= 5) {
            bits -= 5;
            text += alphabet[(pending >> bits) & 31];
        }
    }
    return text;
}

TypeId TypeId::mint(std::string_view prefix)
{
    checkPrefix(prefix);
    using namespace std::chrono;
    const auto millis = floor<milliseconds>(system_clock::now()).time_since_epoch().count();
    Entropy entropy;
    std::span<std::uint8_t> random(entropy);
    while (!random.empty()) {
        const auto count = getrandom(random.data(), random.size(), 0);
        if (count < 0 && errno == EINTR)
            continue;
        if (count <= 0)
            throw CodecError("UUIDV7-RANDOM");
        random = random.subspan(static_cast<std::size_t>(count));
    }
    return mint(prefix, millis, entropy);
}

TypeId TypeId::mint(std::string_view prefix, std::int64_t unixMillis, const Entropy &entropy)
{
    checkPrefix(prefix);
    if (unixMillis < 0 || unixMillis >= (std::int64_t{1} << 48))
        throw CodecError("UUIDV7-CLOCK");

    TypeId id{std::string(prefix), {}};
    for (unsigned i = 0; i < 6; ++i)
        id.uuid[5 - i] = static_cast<std::uint8_t>(unixMillis >> (8 * i));
    std::ranges::copy(entropy, id.uuid.begin() + 6);
    id.uuid[6] = (id.uuid[6] & 0x0f) | 0x70;
    id.uuid[8] = (id.uuid[8] & 0x3f) | 0x80;
    return id;
}

TypeId TypeId::forAuthorityRecord(std::string_view canonicalKey)
{
    static constexpr std::pair<std::string_view, std::string_view> schemes[] = {
        {"musicbrainz-artist", "artist"}, {"musicbrainz-work", "work"},
        {"musicbrainz-release-group", "release_group"}, {"musicbrainz-release", "release"},
        {"musicbrainz-recording", "recording"}, {"musicbrainz-release-track", "track"},
    };
    const auto colon = canonicalKey.find(':');
    if (colon == canonicalKey.npos || !canonicalMbid(canonicalKey.substr(colon + 1)))
        throw CodecError("IDENTIFIER-PROFILE");
    const auto scheme = std::ranges::find_if(schemes, [&](const auto &entry) {
        return entry.first == canonicalKey.substr(0, colon);
    });
    if (scheme == std::end(schemes))
        throw CodecError("IDENTIFIER-PROFILE");

    std::unique_ptr<GChecksum, decltype(&g_checksum_free)> hash(g_checksum_new(G_CHECKSUM_SHA256),
                                                               g_checksum_free);
    if (!hash)
        throw CodecError("RESOURCE-REFUSED");
    g_checksum_update(hash.get(), reinterpret_cast<const guchar *>(canonicalKey.data()),
                      static_cast<gssize>(canonicalKey.size()));
    std::array<guint8, 32> digest;
    gsize size = digest.size();
    g_checksum_get_digest(hash.get(), digest.data(), &size);
    TypeId id{std::string(scheme->second), {}};
    std::copy_n(digest.begin(), id.uuid.size(), id.uuid.begin());
    id.uuid[6] = (id.uuid[6] & 0x0f) | 0x80;
    id.uuid[8] = (id.uuid[8] & 0x3f) | 0x80;
    return id;
}

}

#include "TypeId.h"

#include "CodecError.h"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <span>
#include <sys/random.h>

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
    if (millis < 0 || millis >= (std::int64_t{1} << 48))
        throw CodecError("UUIDV7-CLOCK");

    TypeId id{std::string(prefix), {}};
    for (unsigned i = 0; i < 6; ++i)
        id.uuid[5 - i] = static_cast<std::uint8_t>(millis >> (8 * i));
    auto random = std::span(id.uuid).subspan(6);
    while (!random.empty()) {
        const auto count = getrandom(random.data(), random.size(), 0);
        if (count < 0 && errno == EINTR)
            continue;
        if (count <= 0)
            throw CodecError("UUIDV7-RANDOM");
        random = random.subspan(static_cast<std::size_t>(count));
    }
    id.uuid[6] = (id.uuid[6] & 0x0f) | 0x70;
    id.uuid[8] = (id.uuid[8] & 0x3f) | 0x80;
    return id;
}

}

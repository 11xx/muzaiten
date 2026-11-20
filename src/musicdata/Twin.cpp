#include "Twin.h"

#include "CodecError.h"
#include "Utf8.h"

#include <algorithm>
#include <charconv>
#include <limits>
#include <type_traits>
#include <unordered_set>

namespace muzaiten::musicdata {
namespace {

constexpr std::uint64_t withheldTag = 1835300712;
constexpr std::uint64_t jsonTag = 262;
constexpr unsigned maxJsonDepth = 3 * maxCborDepth + 1;
constexpr std::string_view hexDigits = "0123456789abcdef";
constexpr std::string_view twoTo64 = "18446744073709551616";

struct Number {
    std::string_view decimal;
};

struct Json {
    using Array = std::pmr::vector<Json>;
    using Object = std::pmr::vector<std::pair<std::pmr::string, Json>>;
    std::variant<std::monostate, bool, Number, std::pmr::string, Array, Object> data;
};

bool digit(char c)
{
    return c >= '0' && c <= '9';
}

void appendUtf8(std::pmr::string &out, unsigned scalar)
{
    if (scalar < 0x80) {
        out += static_cast<char>(scalar);
    } else if (scalar < 0x800) {
        out += static_cast<char>(0xc0 | (scalar >> 6));
        out += static_cast<char>(0x80 | (scalar & 0x3f));
    } else {
        if (scalar >= 0x10000) {
            out += static_cast<char>(0xf0 | (scalar >> 18));
            out += static_cast<char>(0x80 | ((scalar >> 12) & 0x3f));
        } else {
            out += static_cast<char>(0xe0 | (scalar >> 12));
        }
        out += static_cast<char>(0x80 | ((scalar >> 6) & 0x3f));
        out += static_cast<char>(0x80 | (scalar & 0x3f));
    }
}

class JsonReader {
public:
    explicit JsonReader(std::string_view text, std::pmr::memory_resource *scratch)
        : input(text), memory(scratch) {}

    Json read(unsigned depth = 0)
    {
        if (!validUtf8(input))
            throw CodecError("TWIN-JSON");
        auto result = value(depth);
        whitespace();
        if (at != input.size())
            throw CodecError("TWIN-JSON");
        return result;
    }

private:
    char peek() const { return at == input.size() ? '\0' : input[at]; }

    bool consume(char c)
    {
        if (peek() != c)
            return false;
        ++at;
        return true;
    }

    void expect(char c)
    {
        if (!consume(c))
            throw CodecError("TWIN-JSON");
    }

    void whitespace()
    {
        while (peek() == ' ' || peek() == '\t' || peek() == '\r' || peek() == '\n')
            ++at;
    }

    void literal(std::string_view text)
    {
        if (!input.substr(at).starts_with(text))
            throw CodecError("TWIN-JSON");
        at += text.size();
    }

    unsigned hexQuad()
    {
        if (input.size() - at < 4)
            throw CodecError("TWIN-JSON");
        unsigned result = 0;
        for (char c : input.substr(at, 4)) {
            if (c >= 'A' && c <= 'F')
                c = static_cast<char>(c + ('a' - 'A'));
            const auto nibble = hexDigits.find(c);
            if (nibble == hexDigits.npos)
                throw CodecError("TWIN-JSON");
            result = (result << 4) | static_cast<unsigned>(nibble);
        }
        at += 4;
        return result;
    }

    unsigned scalar()
    {
        auto code = hexQuad();
        if (code >= 0xd800 && code < 0xdc00) {
            literal("\\u");
            const auto low = hexQuad();
            if (low < 0xdc00 || low >= 0xe000)
                throw CodecError("TWIN-JSON");
            return 0x10000 + ((code - 0xd800) << 10) + (low - 0xdc00);
        }
        if (code >= 0xdc00 && code < 0xe000)
            throw CodecError("TWIN-JSON");
        return code;
    }

    std::pmr::string string()
    {
        expect('"');
        std::pmr::string result(memory);
        while (!consume('"')) {
            const auto c = static_cast<unsigned char>(peek());
            if (c < 0x20)
                throw CodecError("TWIN-JSON");
            ++at;
            if (c != '\\') {
                result += static_cast<char>(c);
                continue;
            }
            if (at == input.size())
                throw CodecError("TWIN-JSON");
            switch (const char escaped = input[at++]) {
            case '"': case '\\': case '/': result += escaped; break;
            case 'b': result += '\b'; break;
            case 't': result += '\t'; break;
            case 'n': result += '\n'; break;
            case 'f': result += '\f'; break;
            case 'r': result += '\r'; break;
            case 'u': appendUtf8(result, scalar()); break;
            default: throw CodecError("TWIN-JSON");
            }
        }
        return result;
    }

    Number number()
    {
        const auto start = at;
        consume('-');
        if (!consume('0')) {
            if (!digit(peek()))
                throw CodecError("TWIN-JSON");
            while (digit(peek()))
                ++at;
        }
        if (peek() == '.' || peek() == 'e' || peek() == 'E')
            throw CodecError("CBOR-FLOAT");
        const auto token = input.substr(start, at - start);
        return {token == "-0" ? std::string_view{"0"} : token};
    }

    Json::Array array(unsigned depth)
    {
        expect('[');
        whitespace();
        Json::Array result(memory);
        if (consume(']'))
            return result;
        do {
            result.push_back(value(depth + 1));
            whitespace();
        } while (consume(','));
        expect(']');
        return result;
    }

    Json::Object object(unsigned depth)
    {
        expect('{');
        whitespace();
        Json::Object result(memory);
        std::pmr::unordered_set<std::pmr::string> keys(memory);
        if (consume('}'))
            return result;
        do {
            whitespace();
            auto key = string();
            if (!keys.insert(key).second)
                throw CodecError("TWIN-DUP");
            whitespace();
            expect(':');
            result.emplace_back(std::move(key), value(depth + 1));
            whitespace();
        } while (consume(','));
        expect('}');
        return result;
    }

    Json value(unsigned depth)
    {
        if (depth > maxJsonDepth)
            throw CodecError("TWIN-JSON");
        whitespace();
        switch (peek()) {
        case '"': return {string()};
        case '[': return {array(depth)};
        case '{': return {object(depth)};
        case 'f': literal("false"); return {false};
        case 't': literal("true"); return {true};
        case 'n': literal("null"); return {};
        case 'N': case 'I': throw CodecError("CBOR-FLOAT");
        case '-':
            if (input.substr(at).starts_with("-Infinity"))
                throw CodecError("CBOR-FLOAT");
            [[fallthrough]];
        default: return {number()};
        }
    }

    std::string_view input;
    std::pmr::memory_resource *memory;
    std::size_t at = 0;
};

void quote(std::pmr::string &out, std::string_view text)
{
    out += '"';
    for (const unsigned char c : text) {
        switch (c) {
        case '"': out += "\\\""; break;
        case '\\': out += "\\\\"; break;
        case '\b': out += "\\b"; break;
        case '\t': out += "\\t"; break;
        case '\n': out += "\\n"; break;
        case '\f': out += "\\f"; break;
        case '\r': out += "\\r"; break;
        default:
            if (c < 0x20) {
                out += "\\u00";
                out += hexDigits[c >> 4];
                out += hexDigits[c & 15];
            } else {
                out += static_cast<char>(c);
            }
        }
    }
    out += '"';
}

void comma(std::pmr::string &out, bool &first)
{
    if (!std::exchange(first, false))
        out += ',';
}

void compact(std::pmr::string &out, const Json &value)
{
    std::visit([&](const auto &data) {
        using T = std::remove_cvref_t<decltype(data)>;
        if constexpr (std::is_same_v<T, std::monostate>) {
            out += "null";
        } else if constexpr (std::is_same_v<T, bool>) {
            out += data ? "true" : "false";
        } else if constexpr (std::is_same_v<T, Number>) {
            out += data.decimal;
        } else if constexpr (std::is_same_v<T, std::pmr::string>) {
            quote(out, data);
        } else if constexpr (std::is_same_v<T, Json::Array>) {
            bool first = true;
            out += '[';
            for (const auto &child : data) {
                comma(out, first);
                compact(out, child);
            }
            out += ']';
        } else if constexpr (std::is_same_v<T, Json::Object>) {
            bool first = true;
            out += '{';
            for (const auto &[key, child] : data) {
                comma(out, first);
                quote(out, key);
                out += ':';
                compact(out, child);
            }
            out += '}';
        }
    }, value.data);
}

std::uint64_t unsignedDecimal(std::string_view raw, const char *diagnostic)
{
    std::uint64_t result = 0;
    const auto end = raw.data() + raw.size();
    const auto parsed = std::from_chars(raw.data(), end, result);
    if (parsed.ec != std::errc{} || parsed.ptr != end)
        throw CodecError(diagnostic);
    return result;
}

Value integer(const Number &number)
{
    if (!number.decimal.starts_with('-'))
        return {unsignedDecimal(number.decimal, "CBOR-INTEGER")};
    const auto magnitude = number.decimal.substr(1);
    if (magnitude == twoTo64)
        return {Negative{std::numeric_limits<std::uint64_t>::max()}};
    return {Negative{unsignedDecimal(magnitude, "CBOR-INTEGER") - 1}};
}

Value build(const Json &value, unsigned depth);

Value tagged(std::uint64_t number, Value child)
{
    return {Tag{number, std::make_unique<Value>(std::move(child))}};
}

Value buildObject(const Json::Object &object, unsigned depth)
{
    if (object.size() == 1) {
        const auto &[key, child] = object.front();
        if (key == "$bytes") {
            const auto *hex = std::get_if<std::pmr::string>(&child.data);
            if (!hex || hex->size() % 2)
                throw CodecError("TWIN-BYTES");
            Bytes bytes;
            bytes.reserve(hex->size() / 2);
            for (std::size_t i = 0; i < hex->size(); i += 2) {
                const auto hi = hexDigits.find((*hex)[i]);
                const auto lo = hexDigits.find((*hex)[i + 1]);
                if (hi == hexDigits.npos || lo == hexDigits.npos)
                    throw CodecError("TWIN-BYTES");
                bytes.push_back(static_cast<std::uint8_t>((hi << 4) | lo));
            }
            return {std::move(bytes)};
        }
        if (key == "$withheld")
            return tagged(withheldTag, build(child, depth + 1));
        if (key == "$json") {
            std::pmr::string raw(object.get_allocator().resource());
            compact(raw, child);
            return tagged(jsonTag, Value{Bytes(raw.begin(), raw.end())});
        }
        if (key == "$tag") {
            const auto *pair = std::get_if<Json::Array>(&child.data);
            if (!pair || pair->size() != 2)
                throw CodecError("TWIN-TAG");
            const auto *number = std::get_if<Number>(&pair->front().data);
            if (!number)
                throw CodecError("TWIN-TAG");
            return tagged(unsignedDecimal(number->decimal, "TWIN-TAG"), build(pair->back(), depth + 1));
        }
        if (key == "$map") {
            const auto *pairs = std::get_if<Json::Array>(&child.data);
            if (!pairs)
                throw CodecError("TWIN-MAP");
            Value::Map result;
            result.reserve(pairs->size());
            for (const auto &row : *pairs) {
                const auto *pair = std::get_if<Json::Array>(&row.data);
                if (!pair || pair->size() != 2)
                    throw CodecError("TWIN-MAP");
                result.emplace_back(build(pair->front(), depth + 1), build(pair->back(), depth + 1));
            }
            return {std::move(result)};
        }
    }
    Value::Map result;
    result.reserve(object.size());
    for (const auto &[key, child] : object) {
        if (key.starts_with('$'))
            throw CodecError("TWIN-RESERVED");
        result.emplace_back(Value{std::string(key)}, build(child, depth + 1));
    }
    return {std::move(result)};
}

Value build(const Json &value, unsigned depth)
{
    if (depth > maxCborDepth)
        throw CodecError("CBOR-DEPTH");
    return std::visit([&](const auto &data) -> Value {
        using T = std::remove_cvref_t<decltype(data)>;
        if constexpr (std::is_same_v<T, Number>) {
            return integer(data);
        } else if constexpr (std::is_same_v<T, Json::Array>) {
            Value::Array result;
            result.reserve(data.size());
            for (const auto &child : data)
                result.push_back(build(child, depth + 1));
            return {std::move(result)};
        } else if constexpr (std::is_same_v<T, Json::Object>) {
            return buildObject(data, depth);
        } else if constexpr (std::is_same_v<T, std::pmr::string>) {
            return {std::string(data)};
        } else {
            return {data};
        }
    }, value.data);
}

bool dumpCompactJson(std::pmr::string &out, const Value &value, unsigned depth)
{
    const auto *bytes = std::get_if<Bytes>(&value.data);
    if (!bytes || bytes->empty())
        return false;
    const std::string_view raw(reinterpret_cast<const char *>(bytes->data()), bytes->size());
    try {
        std::pmr::string encoded(out.get_allocator().resource());
        compact(encoded, JsonReader(raw, out.get_allocator().resource()).read(depth + 1));
        if (encoded != raw)
            return false;
        out += "{\"$json\":";
        out += raw;
        out += '}';
        return true;
    } catch (const CodecError &error) {
        if (std::string_view(error.what()) == "RESOURCE-REFUSED")
            throw;
        return false;
    }
}

void dump(std::pmr::string &out, const Value &value, unsigned depth)
{
    if (depth > maxJsonDepth)
        throw CodecError("RESOURCE-REFUSED");
    std::visit([&](const auto &data) {
        using T = std::remove_cvref_t<decltype(data)>;
        if constexpr (std::is_same_v<T, std::monostate>) {
            out += "null";
        } else if constexpr (std::is_same_v<T, bool>) {
            out += data ? "true" : "false";
        } else if constexpr (std::is_same_v<T, std::uint64_t>) {
            out += std::to_string(data);
        } else if constexpr (std::is_same_v<T, Negative>) {
            out += '-';
            if (data.argument == std::numeric_limits<std::uint64_t>::max())
                out += twoTo64;
            else
                out += std::to_string(data.argument + 1);
        } else if constexpr (std::is_same_v<T, std::string>) {
            quote(out, data);
        } else if constexpr (std::is_same_v<T, Bytes>) {
            if (depth == maxJsonDepth)
                throw CodecError("RESOURCE-REFUSED");
            out += "{\"$bytes\":\"";
            for (auto byte : data) {
                out += hexDigits[byte >> 4];
                out += hexDigits[byte & 15];
            }
            out += "\"}";
        } else if constexpr (std::is_same_v<T, Value::Array>) {
            bool first = true;
            out += '[';
            for (const auto &child : data) {
                comma(out, first);
                dump(out, child, depth + 1);
            }
            out += ']';
        } else if constexpr (std::is_same_v<T, Value::Map>) {
            const bool ordinary = std::ranges::all_of(data, [](const auto &pair) {
                const auto *key = std::get_if<std::string>(&pair.first.data);
                return key && !key->starts_with('$');
            });
            bool first = true;
            out += ordinary ? "{" : "{\"$map\":[";
            for (const auto &[key, child] : data) {
                comma(out, first);
                if (ordinary) {
                    quote(out, std::get<std::string>(key.data));
                    out += ':';
                    dump(out, child, depth + 1);
                } else {
                    out += '[';
                    dump(out, key, depth + 3);
                    out += ',';
                    dump(out, child, depth + 3);
                    out += ']';
                }
            }
            out += ordinary ? "}" : "]}";
        } else if constexpr (std::is_same_v<T, Tag>) {
            if (data.number == withheldTag) {
                out += "{\"$withheld\":";
                dump(out, *data.item, depth + 1);
                out += '}';
            } else if (data.number != jsonTag || !dumpCompactJson(out, *data.item, depth)) {
                out += "{\"$tag\":[";
                out += std::to_string(data.number);
                out += ',';
                dump(out, *data.item, depth + 2);
                out += "]}";
            }
        }
    }, value.data);
}

Value requestValue(const Json &value, std::string_view twinMember = {})
{
    if (const auto *text = std::get_if<std::pmr::string>(&value.data))
        return {std::string(*text)};
    if (const auto *array = std::get_if<Json::Array>(&value.data)) {
        Value::Array result;
        result.reserve(array->size());
        for (const auto &item : *array)
            result.push_back(requestValue(item));
        return {std::move(result)};
    }
    if (const auto *object = std::get_if<Json::Object>(&value.data)) {
        Value::Map result;
        result.reserve(object->size());
        for (const auto &[key, item] : *object)
            result.emplace_back(Value{std::string(key)}, !twinMember.empty() && key == twinMember
                ? build(item, 0) : requestValue(item));
        return {std::move(result)};
    }
    if (const auto *number = std::get_if<Number>(&value.data))
        return integer(*number);
    if (const auto *boolean = std::get_if<bool>(&value.data))
        return {*boolean};
    return {};
}

}

std::string dumpTwinRecord(ByteView record)
{
    return std::string(dumpTwinRecord(record, std::pmr::get_default_resource()));
}

std::pmr::string dumpTwinRecord(ByteView record, std::pmr::memory_resource *scratch)
{
    std::pmr::string result(scratch);
    dump(result, decodeRecord(record), 0);
    result += '\n';
    return result;
}

std::pmr::string dumpTwinValue(const Value &value, std::pmr::memory_resource *scratch, unsigned depth)
{
    std::pmr::string result(scratch);
    dump(result, value, depth);
    return result;
}

Bytes buildTwinRecord(std::string_view line, std::pmr::memory_resource *scratch)
{
    if (!line.ends_with('\n'))
        throw CodecError("TWIN-LF");
    line.remove_suffix(1);
    if (line.contains('\n'))
        throw CodecError("TWIN-JSON");
    return encodeRecord(build(JsonReader(line, scratch).read(), 0));
}

Value parseRequestJson(std::string_view input, std::pmr::memory_resource *scratch, std::string_view twinMember)
{
    return requestValue(JsonReader(input, scratch).read(), twinMember);
}

}

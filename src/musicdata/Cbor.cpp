#include "Cbor.h"

#include "CodecError.h"
#include "Utf8.h"

#include <algorithm>
#include <compare>
#include <limits>
#include <optional>
#include <type_traits>

namespace muzaiten::musicdata {
namespace {

auto compareKeys(ByteView left, ByteView right)
{
    return std::lexicographical_compare_three_way(left.begin(), left.end(), right.begin(), right.end());
}

std::string_view textView(ByteView bytes)
{
    return {reinterpret_cast<const char *>(bytes.data()), bytes.size()};
}

class Cursor {
public:
    explicit Cursor(ByteView bytes, std::optional<std::size_t> budget = {}, bool reserveContainers = false)
        : input(bytes), remaining(budget), admitted(reserveContainers) {}

    [[nodiscard]] std::size_t position() const { return offset; }

    std::size_t budgetLeft() const { return remaining.value(); }

    void admit(std::uint64_t count, std::size_t unit)
    {
        if (!remaining)
            return;
        if (count > *remaining / unit)
            throw CodecError("RESOURCE-REFUSED");
        *remaining -= static_cast<std::size_t>(count) * unit;
    }

    ByteView take(std::uint64_t size)
    {
        if (size > input.size() - offset)
            throw CodecError("CBOR-TRUNCATED");
        const auto result = input.subspan(offset, static_cast<std::size_t>(size));
        offset += result.size();
        return result;
    }

    std::uint64_t argument(unsigned extra)
    {
        if (extra < 24)
            return extra;
        if (extra == 31)
            throw CodecError("CBOR-INDEFINITE");
        if (extra > 27)
            throw CodecError("CBOR-SIMPLE");

        constexpr std::uint64_t minimum[]{24, 256, 65536, std::uint64_t{1} << 32};
        const auto width = extra - 24;
        std::uint64_t value = 0;
        for (auto byte : take(1U << width))
            value = (value << 8) | byte;
        if (value < minimum[width])
            throw CodecError("CBOR-NONSHORTEST");
        return value;
    }

    void item(unsigned depth, Value *out = nullptr)
    {
        if (depth > maxCborDepth)
            throw CodecError("CBOR-DEPTH");
        const auto initial = take(1).front();
        const unsigned major = initial >> 5;
        const unsigned extra = initial & 31;
        if (major == 7) {
            if (extra == 20 || extra == 21) {
                if (out)
                    out->data = extra == 21;
            } else if (extra != 22) {
                throw CodecError(extra >= 25 && extra <= 27 ? "CBOR-FLOAT" : "CBOR-SIMPLE");
            }
            return;
        }

        const auto arg = argument(extra);
        switch (major) {
        case 0:
            if (out)
                out->data = arg;
            break;
        case 1:
            if (out)
                out->data = Negative{arg};
            break;
        case 2: {
            const auto bytes = take(arg);
            admit(arg, sizeof(std::uint8_t));
            if (out)
                out->data = Bytes(bytes.begin(), bytes.end());
            break;
        }
        case 3: {
            const auto text = textView(take(arg));
            if (!validUtf8(text))
                throw CodecError("CBOR-UTF8");
            if (!text.empty())
                admit(arg + 1, sizeof(char));
            if (out)
                out->data = std::string(text);
            break;
        }
        case 4: {
            if (arg > input.size() - offset)
                throw CodecError("CBOR-TRUNCATED");
            admit(arg, sizeof(Value));
            auto *array = out ? &out->data.emplace<Value::Array>() : nullptr;
            if (array && admitted)
                array->reserve(static_cast<std::size_t>(arg));
            for (std::uint64_t i = 0; i < arg; ++i)
                item(depth + 1, array ? &array->emplace_back() : nullptr);
            break;
        }
        case 5:
            map(arg, depth, out);
            break;
        case 6: {
            admit(1, sizeof(Value));
            auto child = out ? std::make_unique<Value>() : nullptr;
            item(depth + 1, child.get());
            if (out)
                out->data = Tag{arg, std::move(child)};
            break;
        }
        }
    }

private:
    void map(std::uint64_t count, unsigned depth, Value *out)
    {
        if (count > (input.size() - offset) / 2)
            throw CodecError("CBOR-TRUNCATED");
        admit(count, sizeof(Value::Map::value_type));
        auto *pairs = out ? &out->data.emplace<Value::Map>() : nullptr;
        if (pairs && admitted)
            pairs->reserve(static_cast<std::size_t>(count));
        ByteView previous;
        for (std::uint64_t i = 0; i < count; ++i) {
            auto *pair = pairs ? &pairs->emplace_back() : nullptr;
            const auto start = offset;
            item(depth + 1, pair ? &pair->first : nullptr);
            const auto key = input.subspan(start, offset - start);
            const auto order = compareKeys(previous, key);
            if (order == 0)
                throw CodecError("CBOR-MAP-DUP");
            if (order > 0)
                throw CodecError("CBOR-MAP-ORDER");
            previous = key;
            item(depth + 1, pair ? &pair->second : nullptr);
        }
    }

    ByteView input;
    std::optional<std::size_t> remaining;
    bool admitted;
    std::size_t offset = 0;
};

void head(Bytes &out, unsigned major, std::uint64_t arg)
{
    const auto initial = major << 5;
    if (arg < 24) {
        out.push_back(static_cast<std::uint8_t>(initial | arg));
        return;
    }
    unsigned width = 0;
    if (arg > std::numeric_limits<std::uint8_t>::max())
        ++width;
    if (arg > std::numeric_limits<std::uint16_t>::max())
        ++width;
    if (arg > std::numeric_limits<std::uint32_t>::max())
        ++width;
    out.push_back(static_cast<std::uint8_t>(initial | (24 + width)));
    for (unsigned remaining = 1U << width; remaining > 0; --remaining)
        out.push_back(static_cast<std::uint8_t>(arg >> (8 * (remaining - 1))));
}

void append(Bytes &out, const Value &value, unsigned depth)
{
    if (depth > maxCborDepth)
        throw CodecError("CBOR-DEPTH");

    std::visit([&](const auto &data) {
        using T = std::remove_cvref_t<decltype(data)>;
        if constexpr (std::is_same_v<T, std::monostate>) {
            out.push_back(0xf6);
        } else if constexpr (std::is_same_v<T, bool>) {
            out.push_back(data ? 0xf5 : 0xf4);
        } else if constexpr (std::is_same_v<T, std::uint64_t>) {
            head(out, 0, data);
        } else if constexpr (std::is_same_v<T, Negative>) {
            head(out, 1, data.argument);
        } else if constexpr (std::is_same_v<T, Bytes>) {
            head(out, 2, data.size());
            out.insert(out.end(), data.begin(), data.end());
        } else if constexpr (std::is_same_v<T, std::string>) {
            if (!validUtf8(data))
                throw CodecError("CBOR-UTF8");
            head(out, 3, data.size());
            out.insert(out.end(), data.begin(), data.end());
        } else if constexpr (std::is_same_v<T, Value::Array>) {
            head(out, 4, data.size());
            for (const auto &child : data)
                append(out, child, depth + 1);
        } else if constexpr (std::is_same_v<T, Value::Map>) {
            std::vector<std::pair<Bytes, const Value *>> ordered;
            ordered.reserve(data.size());
            for (const auto &[key, child] : data) {
                auto &entry = ordered.emplace_back(Bytes{}, &child);
                append(entry.first, key, depth + 1);
            }
            std::ranges::sort(ordered, [](const auto &left, const auto &right) {
                return compareKeys(left.first, right.first) < 0;
            });
            head(out, 5, ordered.size());
            ByteView previous;
            for (const auto &[key, child] : ordered) {
                if (compareKeys(previous, key) == 0)
                    throw CodecError("CBOR-MAP-DUP");
                out.insert(out.end(), key.begin(), key.end());
                append(out, *child, depth + 1);
                previous = key;
            }
        } else if constexpr (std::is_same_v<T, Tag>) {
            if (!data.item)
                throw CodecError("CBOR-SIMPLE");
            head(out, 6, data.number);
            append(out, *data.item, depth + 1);
        }
    }, value.data);
}

}

std::size_t recordSize(ByteView sequence)
{
    Cursor cursor(sequence);
    cursor.item(0);
    return cursor.position();
}

Value decodeRecord(ByteView record)
{
    Cursor cursor(record);
    Value value;
    cursor.item(0, &value);
    if (cursor.position() != record.size())
        throw CodecError("CBOR-TRAILING");
    return value;
}

namespace {

std::pair<Value, std::size_t> decodeAdmitted(ByteView sequence, std::size_t valueBudget, bool wholeItem,
    std::size_t *retainedBytes = nullptr)
{
    Cursor scanner(sequence, valueBudget);
    scanner.admit(1, sizeof(Value));
    scanner.item(0);
    if (wholeItem && scanner.position() != sequence.size())
        throw CodecError("CBOR-TRAILING");
    if (retainedBytes) *retainedBytes = valueBudget - scanner.budgetLeft();
    Cursor cursor(sequence.first(scanner.position()), {}, true);
    Value value;
    cursor.item(0, &value);
    return {std::move(value), scanner.position()};
}

}

Value decodeRecord(ByteView record, std::size_t valueBudget, std::size_t *retainedBytes)
{
    return decodeAdmitted(record, valueBudget, true, retainedBytes).first;
}

std::pair<Value, std::size_t> decodeNextRecord(ByteView sequence, std::size_t valueBudget)
{
    return decodeAdmitted(sequence, valueBudget, false);
}

Bytes encodeRecord(const Value &value)
{
    Bytes out;
    append(out, value, 0);
    return out;
}

void checkCarrierHeader(ByteView record, std::string_view format)
{
    Cursor cursor(record);
    if (cursor.take(1).front() != 0xa1 || cursor.take(1).front() != 0x66
        || textView(cursor.take(6)) != "header")
        throw CodecError("FRAME-FIRST-NOT-HEADER");
    const auto mapHead = cursor.take(1).front();
    if (mapHead >> 5 != 5)
        throw CodecError("FRAME-MAGIC-HEADER");
    const auto count = cursor.argument(mapHead & 31);
    bool formatMatches = false;
    bool majorMatches = false;
    for (std::uint64_t i = 0; i < count; ++i) {
        const auto keyStart = cursor.position();
        cursor.item(2);
        const auto key = textView(record.subspan(keyStart, cursor.position() - keyStart));
        const auto valueStart = cursor.position();
        cursor.item(2);
        const auto value = textView(record.subspan(valueStart, cursor.position() - valueStart));
        if (key == "\x66" "format")
            formatMatches = value.size() == 4 && value.front() == '\x63' && value.substr(1) == format;
        if (key == "\x67" "version")
            majorMatches = value == "\x01";
    }
    if (!formatMatches || !majorMatches)
        throw CodecError("FRAME-MAGIC-HEADER");
}

}

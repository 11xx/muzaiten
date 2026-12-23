#include "native/Json.h"

#include "yyjson.h"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstring>
#include <limits>
#include <memory>
#include <stdexcept>
#include <utility>

namespace muzaiten::native {

namespace {

using Member = Json::Member;
using Object = Json::Object;
using Array = Json::Array;

const Json &nullSingleton() noexcept
{
    static const Json kNull{};
    return kNull;
}

bool memberKeyLess(const Member &a, const Member &b) noexcept
{
    return a.first < b.first;
}

bool memberKeyLessView(const Member &m, std::string_view key) noexcept
{
    return std::string_view(m.first) < key;
}

void sortAndDeduplicateLastWins(Object &obj)
{
    if (obj.size() <= 1) {
        return;
    }
    bool strictlySorted = true;
    for (std::size_t i = 1; i < obj.size(); ++i) {
        if (!(obj[i - 1].first < obj[i].first)) {
            strictlySorted = false;
            break;
        }
    }
    if (strictlySorted) {
        return;
    }
    std::stable_sort(obj.begin(), obj.end(), memberKeyLess);
    std::size_t out = 0;
    for (std::size_t i = 0; i < obj.size(); ++i) {
        if (i + 1 < obj.size() && obj[i].first == obj[i + 1].first) {
            continue;
        }
        if (out != i) {
            obj[out] = std::move(obj[i]);
        }
        ++out;
    }
    obj.resize(out);
}

bool signedEqualsDouble(std::int64_t s, double d) noexcept
{
    if (!std::isfinite(d) || std::trunc(d) != d) {
        return false;
    }
    // 2^63 is exactly representable as double; values >= 2^63 or < -2^63 cannot match int64_t.
    constexpr double kMinInt64 = -9223372036854775808.0; // -2^63
    constexpr double kMaxInt64PlusOne = 9223372036854775808.0; // +2^63
    if (d < kMinInt64 || d >= kMaxInt64PlusOne) {
        return false;
    }
    return static_cast<std::int64_t>(d) == s;
}

bool unsignedEqualsDouble(std::uint64_t u, double d) noexcept
{
    if (!std::isfinite(d) || d < 0.0 || std::trunc(d) != d) {
        return false;
    }
    constexpr double kMaxUint64PlusOne = 18446744073709551616.0; // 2^64
    if (d >= kMaxUint64PlusOne) {
        return false;
    }
    return static_cast<std::uint64_t>(d) == u;
}

// Formats a finite IEEE-754 double using shortest round-trip decimal digits
// and canonical exponent thresholds matching RFC 8259 / Grisu2 formatting:
//   -4 < n <= 15 uses fixed notation (with ".0" for whole numbers),
//   outside that range uses scientific notation with at least 2 exponent digits.
void appendCanonicalDouble(std::string &out, double value)
{
    if (!std::isfinite(value)) {
        out.append("null", 4);
        return;
    }
    if (value == 0.0) {
        if (std::signbit(value)) {
            out.append("-0.0", 4);
        } else {
            out.append("0.0", 3);
        }
        return;
    }

    if (value < 0.0) {
        out.push_back('-');
        value = -value;
    }

    char sciBuf[64];
    const auto res = std::to_chars(sciBuf, sciBuf + sizeof(sciBuf), value, std::chars_format::scientific);
    if (res.ec != std::errc{}) {
        out.append("null", 4);
        return;
    }

    // Parse "<d>[.<frac>]e<sign><exp>" into pure digit buffer + base-10 exponent.
    char digits[32];
    int k = 0;
    const char *p = sciBuf;
    const char *const end = res.ptr;
    while (p < end && *p != 'e' && *p != 'E') {
        if (*p != '.') {
            digits[k++] = *p;
        }
        ++p;
    }
    int expVal = 0;
    if (p < end && (*p == 'e' || *p == 'E')) {
        ++p;
        bool negExp = false;
        if (p < end && (*p == '+' || *p == '-')) {
            negExp = (*p == '-');
            ++p;
        }
        while (p < end && *p >= '0' && *p <= '9') {
            expVal = expVal * 10 + (*p - '0');
            ++p;
        }
        if (negExp) {
            expVal = -expVal;
        }
    }

    // Trim any trailing zeros in digits (to_chars scientific already emits shortest,
    // keep at least 1 digit).
    while (k > 1 && digits[k - 1] == '0') {
        --k;
    }

    // n is the decimal point position relative to digits[0] (value = 0.digits * 10^n).
    const int n = expVal + 1;
    constexpr int kMinExp = -4;
    constexpr int kMaxExp = 15;

    if (k <= n && n <= kMaxExp) {
        out.append(digits, static_cast<std::size_t>(k));
        out.append(static_cast<std::size_t>(n - k), '0');
        out.append(".0", 2);
        return;
    }
    if (0 < n && n <= kMaxExp) {
        out.append(digits, static_cast<std::size_t>(n));
        out.push_back('.');
        out.append(digits + n, static_cast<std::size_t>(k - n));
        return;
    }
    if (kMinExp < n && n <= 0) {
        out.append("0.", 2);
        out.append(static_cast<std::size_t>(-n), '0');
        out.append(digits, static_cast<std::size_t>(k));
        return;
    }

    out.push_back(digits[0]);
    if (k > 1) {
        out.push_back('.');
        out.append(digits + 1, static_cast<std::size_t>(k - 1));
    }
    out.push_back('e');
    const int sciExp = n - 1;
    if (sciExp < 0) {
        out.push_back('-');
    } else {
        out.push_back('+');
    }
    const int absExp = sciExp < 0 ? -sciExp : sciExp;
    if (absExp >= 100) {
        out.push_back(static_cast<char>('0' + (absExp / 100)));
        out.push_back(static_cast<char>('0' + ((absExp / 10) % 10)));
        out.push_back(static_cast<char>('0' + (absExp % 10)));
    } else {
        out.push_back(static_cast<char>('0' + (absExp / 10)));
        out.push_back(static_cast<char>('0' + (absExp % 10)));
    }
}

void appendReplacementChar(std::string &out)
{
    static constexpr char kReplacement[3] = {'\xEF', '\xBF', '\xBD'};
    out.append(kReplacement, 3);
}

inline bool isContinuationByte(unsigned char b) noexcept
{
    return (b & 0xC0u) == 0x80u;
}

} // namespace

// ---------------------------------------------------------------------------
// Json::InitEntry
// ---------------------------------------------------------------------------

Json::InitEntry::InitEntry(const char *k, Json v)
    : key(k ? k : "")
    , value(std::move(v))
{}

Json::InitEntry::InitEntry(std::string k, Json v)
    : key(std::move(k))
    , value(std::move(v))
{}

Json::InitEntry::InitEntry(std::string_view k, Json v)
    : key(k)
    , value(std::move(v))
{}

// ---------------------------------------------------------------------------
// Json lifecycle and factories
// ---------------------------------------------------------------------------

Json::Json() noexcept
    : value_(nullptr)
{}

Json::Json(std::nullptr_t) noexcept
    : value_(nullptr)
{}

Json::Json(bool value) noexcept
    : value_(value)
{}

Json::Json(std::int64_t value) noexcept
    : value_(value)
{}

Json::Json(std::uint64_t value) noexcept
    : value_(value)
{}

Json::Json(double value) noexcept
    : value_(value)
{}

Json::Json(const char *value)
    : value_(value != nullptr ? Storage(std::in_place_type<std::string>, value) : Storage(nullptr))
{}

Json::Json(std::string value) noexcept
    : value_(std::move(value))
{}

Json::Json(std::string_view value)
    : value_(std::in_place_type<std::string>, value)
{}

Json::Json(Array value) noexcept
    : value_(std::move(value))
{}

Json::Json(Object value)
    : value_(std::in_place_type<Object>, std::move(value))
{
    sortAndDeduplicateLastWins(std::get<Object>(value_));
}

Json::Json(const std::vector<std::string> &values)
    : value_(std::in_place_type<Array>)
{
    auto &arr = std::get<Array>(value_);
    arr.reserve(values.size());
    for (const auto &v : values) {
        arr.emplace_back(v);
    }
}

Json::Json(SortedObjectTag, Object sorted) noexcept
    : value_(std::in_place_type<Object>, std::move(sorted))
{}

Json Json::fromSortedObject(Object sorted) noexcept
{
    return Json(SortedObjectTag{}, std::move(sorted));
}

Json::Json(std::initializer_list<InitEntry> members)
    : value_(std::in_place_type<Object>)
{
    auto &obj = std::get<Object>(value_);
    obj.reserve(members.size());
    for (const auto &entry : members) {
        obj.emplace_back(entry.key, entry.value);
    }
    sortAndDeduplicateLastWins(obj);
}

Json::Json(const Json &other) = default;
Json::Json(Json &&other) noexcept = default;
Json &Json::operator=(const Json &other) = default;
Json &Json::operator=(Json &&other) noexcept = default;
Json::~Json() noexcept = default;

Json Json::object()
{
    return Json(SortedObjectTag{}, Object{});
}

Json Json::object(std::initializer_list<InitEntry> members)
{
    return Json(members);
}

Json Json::array()
{
    return Json(Array{});
}

Json Json::array(std::initializer_list<Json> elements)
{
    Array arr;
    arr.reserve(elements.size());
    for (const auto &elem : elements) {
        arr.push_back(elem);
    }
    return Json(std::move(arr));
}

// ---------------------------------------------------------------------------
// Type predicates and container info
// ---------------------------------------------------------------------------

bool Json::is_null() const noexcept
{
    return std::holds_alternative<std::nullptr_t>(value_);
}

bool Json::is_boolean() const noexcept
{
    return std::holds_alternative<bool>(value_);
}

bool Json::is_number() const noexcept
{
    return std::holds_alternative<std::int64_t>(value_)
        || std::holds_alternative<std::uint64_t>(value_)
        || std::holds_alternative<double>(value_);
}

bool Json::is_number_integer() const noexcept
{
    return std::holds_alternative<std::int64_t>(value_)
        || std::holds_alternative<std::uint64_t>(value_);
}

bool Json::is_number_unsigned() const noexcept
{
    return std::holds_alternative<std::uint64_t>(value_);
}

bool Json::is_number_float() const noexcept
{
    return std::holds_alternative<double>(value_);
}

bool Json::is_string() const noexcept
{
    return std::holds_alternative<std::string>(value_);
}

bool Json::is_array() const noexcept
{
    return std::holds_alternative<Array>(value_);
}

bool Json::is_object() const noexcept
{
    return std::holds_alternative<Object>(value_);
}

bool Json::is_primitive() const noexcept
{
    return !is_array() && !is_object();
}

bool Json::is_structured() const noexcept
{
    return is_array() || is_object();
}

std::size_t Json::size() const noexcept
{
    if (const auto *arr = std::get_if<Array>(&value_)) {
        return arr->size();
    }
    if (const auto *obj = std::get_if<Object>(&value_)) {
        return obj->size();
    }
    return is_null() ? 0u : 1u;
}

bool Json::empty() const noexcept
{
    if (const auto *arr = std::get_if<Array>(&value_)) {
        return arr->empty();
    }
    if (const auto *obj = std::get_if<Object>(&value_)) {
        return obj->empty();
    }
    return is_null();
}

void Json::clear() noexcept
{
    if (auto *arr = std::get_if<Array>(&value_)) {
        arr->clear();
    } else if (auto *obj = std::get_if<Object>(&value_)) {
        obj->clear();
    } else if (auto *str = std::get_if<std::string>(&value_)) {
        str->clear();
    } else if (std::holds_alternative<bool>(value_)) {
        value_ = false;
    } else if (std::holds_alternative<std::int64_t>(value_)) {
        value_ = std::int64_t{0};
    } else if (std::holds_alternative<std::uint64_t>(value_)) {
        value_ = std::uint64_t{0};
    } else if (std::holds_alternative<double>(value_)) {
        value_ = 0.0;
    }
}

void Json::reserve(std::size_t capacity)
{
    if (auto *arr = std::get_if<Array>(&value_)) {
        arr->reserve(capacity);
    } else if (auto *obj = std::get_if<Object>(&value_)) {
        obj->reserve(capacity);
    }
}

// ---------------------------------------------------------------------------
// Indexing, lookup, and modification
// ---------------------------------------------------------------------------

const Json *Json::findPtr(std::string_view key) const noexcept
{
    const auto *obj = std::get_if<Object>(&value_);
    if (obj == nullptr) {
        return nullptr;
    }
    const auto it = std::lower_bound(obj->begin(), obj->end(), key, memberKeyLessView);
    if (it == obj->end() || it->first != key) {
        return nullptr;
    }
    return &it->second;
}

Json &Json::operator[](std::size_t index)
{
    if (is_null()) {
        value_.emplace<Array>();
    }
    auto *arr = std::get_if<Array>(&value_);
    if (arr == nullptr) {
        throw std::logic_error("Json::operator[](size_t) called on non-array value");
    }
    if (index >= arr->size()) {
        arr->resize(index + 1);
    }
    return (*arr)[index];
}

const Json &Json::operator[](std::size_t index) const
{
    const auto *arr = std::get_if<Array>(&value_);
    if (arr == nullptr || index >= arr->size()) {
        return nullSingleton();
    }
    return (*arr)[index];
}

Json &Json::operator[](std::string_view key)
{
    if (is_null()) {
        value_.emplace<Object>();
    }
    auto *obj = std::get_if<Object>(&value_);
    if (obj == nullptr) {
        throw std::logic_error("Json::operator[](string_view) called on non-object value");
    }
    const auto it = std::lower_bound(obj->begin(), obj->end(), key, memberKeyLessView);
    if (it != obj->end() && it->first == key) {
        return it->second;
    }
    return obj->emplace(it, std::string(key), Json{})->second;
}

const Json &Json::operator[](std::string_view key) const
{
    if (const Json *found = findPtr(key); found != nullptr) {
        return *found;
    }
    return nullSingleton();
}

Json &Json::at(std::size_t index)
{
    auto *arr = std::get_if<Array>(&value_);
    if (arr == nullptr) {
        throw std::logic_error("Json::at(size_t) called on non-array value");
    }
    return arr->at(index);
}

const Json &Json::at(std::size_t index) const
{
    const auto *arr = std::get_if<Array>(&value_);
    if (arr == nullptr) {
        throw std::logic_error("Json::at(size_t) called on non-array value");
    }
    return arr->at(index);
}

Json &Json::at(std::string_view key)
{
    auto *obj = std::get_if<Object>(&value_);
    if (obj == nullptr) {
        throw std::logic_error("Json::at(string_view) called on non-object value");
    }
    const auto it = std::lower_bound(obj->begin(), obj->end(), key, memberKeyLessView);
    if (it == obj->end() || it->first != key) {
        throw std::out_of_range("Json key not found: " + std::string(key));
    }
    return it->second;
}

const Json &Json::at(std::string_view key) const
{
    const auto *obj = std::get_if<Object>(&value_);
    if (obj == nullptr) {
        throw std::logic_error("Json::at(string_view) called on non-object value");
    }
    const auto it = std::lower_bound(obj->begin(), obj->end(), key, memberKeyLessView);
    if (it == obj->end() || it->first != key) {
        throw std::out_of_range("Json key not found: " + std::string(key));
    }
    return it->second;
}

bool Json::contains(std::string_view key) const noexcept
{
    return findPtr(key) != nullptr;
}

Json::iterator Json::find(std::string_view key) noexcept
{
    auto *obj = std::get_if<Object>(&value_);
    if (obj == nullptr) {
        return end();
    }
    const auto it = std::lower_bound(obj->begin(), obj->end(), key, memberKeyLessView);
    if (it == obj->end() || it->first != key) {
        return end();
    }
    return iterator(obj->data() + (it - obj->begin()));
}

Json::const_iterator Json::find(std::string_view key) const noexcept
{
    const auto *obj = std::get_if<Object>(&value_);
    if (obj == nullptr) {
        return end();
    }
    const auto it = std::lower_bound(obj->begin(), obj->end(), key, memberKeyLessView);
    if (it == obj->end() || it->first != key) {
        return end();
    }
    return const_iterator(obj->data() + (it - obj->begin()));
}

std::size_t Json::erase(std::string_view key)
{
    auto *obj = std::get_if<Object>(&value_);
    if (obj == nullptr) {
        return 0;
    }
    const auto it = std::lower_bound(obj->begin(), obj->end(), key, memberKeyLessView);
    if (it == obj->end() || it->first != key) {
        return 0;
    }
    obj->erase(it);
    return 1;
}

Json::iterator Json::erase(const_iterator pos)
{
    if (auto *arr = std::get_if<Array>(&value_)) {
        if (pos.kind_ != const_iterator::Kind::Array) {
            return end();
        }
        const auto offset = pos.elem_ - arr->data();
        const auto next = arr->erase(arr->begin() + offset);
        return iterator(iterator::Kind::Array, arr->data() + (next - arr->begin()));
    }
    if (auto *obj = std::get_if<Object>(&value_)) {
        if (pos.kind_ != const_iterator::Kind::Object) {
            return end();
        }
        const auto offset = pos.member_ - obj->data();
        const auto next = obj->erase(obj->begin() + offset);
        return iterator(obj->data() + (next - obj->begin()));
    }
    return end();
}

Json::iterator Json::erase(const_iterator first, const_iterator last)
{
    if (auto *arr = std::get_if<Array>(&value_)) {
        if (first.kind_ != const_iterator::Kind::Array || last.kind_ != const_iterator::Kind::Array) {
            return end();
        }
        const auto offFirst = first.elem_ - arr->data();
        const auto offLast = last.elem_ - arr->data();
        const auto next = arr->erase(arr->begin() + offFirst, arr->begin() + offLast);
        return iterator(iterator::Kind::Array, arr->data() + (next - arr->begin()));
    }
    if (auto *obj = std::get_if<Object>(&value_)) {
        if (first.kind_ != const_iterator::Kind::Object || last.kind_ != const_iterator::Kind::Object) {
            return end();
        }
        const auto offFirst = first.member_ - obj->data();
        const auto offLast = last.member_ - obj->data();
        const auto next = obj->erase(obj->begin() + offFirst, obj->begin() + offLast);
        return iterator(obj->data() + (next - obj->begin()));
    }
    return end();
}

std::optional<Json> Json::extract(std::string_view key)
{
    auto *obj = std::get_if<Object>(&value_);
    if (obj == nullptr) {
        return std::nullopt;
    }
    const auto it = std::lower_bound(obj->begin(), obj->end(), key, memberKeyLessView);
    if (it == obj->end() || it->first != key) {
        return std::nullopt;
    }
    Json extracted = std::move(it->second);
    obj->erase(it);
    return extracted;
}

void Json::push_back(const Json &value)
{
    if (is_null()) {
        value_.emplace<Array>();
    }
    auto *arr = std::get_if<Array>(&value_);
    if (arr == nullptr) {
        throw std::logic_error("Json::push_back called on non-array value");
    }
    arr->push_back(value);
}

void Json::push_back(Json &&value)
{
    if (is_null()) {
        value_.emplace<Array>();
    }
    auto *arr = std::get_if<Array>(&value_);
    if (arr == nullptr) {
        throw std::logic_error("Json::push_back called on non-array value");
    }
    arr->push_back(std::move(value));
}

Json &Json::emplaceBackValue(Json &&value)
{
    if (is_null()) {
        value_.emplace<Array>();
    }
    auto *arr = std::get_if<Array>(&value_);
    if (arr == nullptr) {
        throw std::logic_error("Json::emplace_back called on non-array value");
    }
    return arr->emplace_back(std::move(value));
}

Json::iterator Json::insert(const_iterator pos, const Json &value)
{
    auto *arr = std::get_if<Array>(&value_);
    if (arr == nullptr) {
        throw std::logic_error("Json::insert called on non-array value");
    }
    const std::ptrdiff_t offset = (pos.kind_ == const_iterator::Kind::Array && pos.elem_ != nullptr)
        ? (pos.elem_ - arr->data())
        : static_cast<std::ptrdiff_t>(arr->size());
    const auto inserted = arr->insert(arr->begin() + offset, value);
    return iterator(iterator::Kind::Array, arr->data() + (inserted - arr->begin()));
}

Json::iterator Json::insert(const_iterator pos, Json &&value)
{
    auto *arr = std::get_if<Array>(&value_);
    if (arr == nullptr) {
        throw std::logic_error("Json::insert called on non-array value");
    }
    const std::ptrdiff_t offset = (pos.kind_ == const_iterator::Kind::Array && pos.elem_ != nullptr)
        ? (pos.elem_ - arr->data())
        : static_cast<std::ptrdiff_t>(arr->size());
    const auto inserted = arr->insert(arr->begin() + offset, std::move(value));
    return iterator(iterator::Kind::Array, arr->data() + (inserted - arr->begin()));
}

Json &Json::front()
{
    if (auto *arr = std::get_if<Array>(&value_)) {
        return arr->front();
    }
    if (auto *obj = std::get_if<Object>(&value_)) {
        return obj->front().second;
    }
    return *this;
}

const Json &Json::front() const
{
    if (const auto *arr = std::get_if<Array>(&value_)) {
        return arr->front();
    }
    if (const auto *obj = std::get_if<Object>(&value_)) {
        return obj->front().second;
    }
    return *this;
}

Json &Json::back()
{
    if (auto *arr = std::get_if<Array>(&value_)) {
        return arr->back();
    }
    if (auto *obj = std::get_if<Object>(&value_)) {
        return obj->back().second;
    }
    return *this;
}

const Json &Json::back() const
{
    if (const auto *arr = std::get_if<Array>(&value_)) {
        return arr->back();
    }
    if (const auto *obj = std::get_if<Object>(&value_)) {
        return obj->back().second;
    }
    return *this;
}

// ---------------------------------------------------------------------------
// Typed accessors
// ---------------------------------------------------------------------------

bool Json::asBool() const
{
    if (const auto *b = std::get_if<bool>(&value_)) {
        return *b;
    }
    throw std::runtime_error("Json value is not a boolean");
}

std::int64_t Json::asInt64() const
{
    if (const auto *s = std::get_if<std::int64_t>(&value_)) {
        return *s;
    }
    if (const auto *u = std::get_if<std::uint64_t>(&value_)) {
        return static_cast<std::int64_t>(*u);
    }
    if (const auto *d = std::get_if<double>(&value_)) {
        return static_cast<std::int64_t>(*d);
    }
    throw std::runtime_error("Json value is not a number");
}

std::uint64_t Json::asUint64() const
{
    if (const auto *u = std::get_if<std::uint64_t>(&value_)) {
        return *u;
    }
    if (const auto *s = std::get_if<std::int64_t>(&value_)) {
        return static_cast<std::uint64_t>(*s);
    }
    if (const auto *d = std::get_if<double>(&value_)) {
        return static_cast<std::uint64_t>(*d);
    }
    throw std::runtime_error("Json value is not a number");
}

double Json::asDouble() const
{
    if (const auto *d = std::get_if<double>(&value_)) {
        return *d;
    }
    if (const auto *s = std::get_if<std::int64_t>(&value_)) {
        return static_cast<double>(*s);
    }
    if (const auto *u = std::get_if<std::uint64_t>(&value_)) {
        return static_cast<double>(*u);
    }
    throw std::runtime_error("Json value is not a number");
}

const std::string &Json::asString() const
{
    if (const auto *s = std::get_if<std::string>(&value_)) {
        return *s;
    }
    throw std::runtime_error("Json value is not a string");
}

std::string &Json::asString()
{
    if (auto *s = std::get_if<std::string>(&value_)) {
        return *s;
    }
    throw std::runtime_error("Json value is not a string");
}

const Json::Array &Json::asArray() const
{
    if (const auto *a = std::get_if<Array>(&value_)) {
        return *a;
    }
    throw std::runtime_error("Json value is not an array");
}

Json::Array &Json::asArray()
{
    if (auto *a = std::get_if<Array>(&value_)) {
        return *a;
    }
    throw std::runtime_error("Json value is not an array");
}

const Json::Object &Json::asObject() const
{
    if (const auto *o = std::get_if<Object>(&value_)) {
        return *o;
    }
    throw std::runtime_error("Json value is not an object");
}

Json::Object &Json::asObject()
{
    if (auto *o = std::get_if<Object>(&value_)) {
        return *o;
    }
    throw std::runtime_error("Json value is not an object");
}

std::string Json::value(std::string_view key, const char *defaultValue) const
{
    if (const Json *found = findPtr(key); found != nullptr) {
        return found->asString();
    }
    return defaultValue ? std::string(defaultValue) : std::string{};
}

// ---------------------------------------------------------------------------
// Iteration
// ---------------------------------------------------------------------------

Json::iterator Json::begin() noexcept
{
    if (auto *arr = std::get_if<Array>(&value_)) {
        return iterator(iterator::Kind::Array, arr->data());
    }
    if (auto *obj = std::get_if<Object>(&value_)) {
        return iterator(obj->data());
    }
    if (is_null()) {
        return iterator();
    }
    return iterator(iterator::Kind::Scalar, this);
}

Json::iterator Json::end() noexcept
{
    if (auto *arr = std::get_if<Array>(&value_)) {
        return iterator(iterator::Kind::Array, arr->data() + arr->size());
    }
    if (auto *obj = std::get_if<Object>(&value_)) {
        return iterator(obj->data() + obj->size());
    }
    if (is_null()) {
        return iterator();
    }
    return iterator(iterator::Kind::Scalar, this + 1);
}

Json::const_iterator Json::begin() const noexcept
{
    if (const auto *arr = std::get_if<Array>(&value_)) {
        return const_iterator(const_iterator::Kind::Array, arr->data());
    }
    if (const auto *obj = std::get_if<Object>(&value_)) {
        return const_iterator(obj->data());
    }
    if (is_null()) {
        return const_iterator();
    }
    return const_iterator(const_iterator::Kind::Scalar, this);
}

Json::const_iterator Json::end() const noexcept
{
    if (const auto *arr = std::get_if<Array>(&value_)) {
        return const_iterator(const_iterator::Kind::Array, arr->data() + arr->size());
    }
    if (const auto *obj = std::get_if<Object>(&value_)) {
        return const_iterator(obj->data() + obj->size());
    }
    if (is_null()) {
        return const_iterator();
    }
    return const_iterator(const_iterator::Kind::Scalar, this + 1);
}

Json::ItemsView<false> Json::items() noexcept
{
    if (auto *obj = std::get_if<Object>(&value_)) {
        return ItemsView<false>(obj->data(), obj->data() + obj->size());
    }
    return ItemsView<false>(nullptr, nullptr);
}

Json::ItemsView<true> Json::items() const noexcept
{
    if (const auto *obj = std::get_if<Object>(&value_)) {
        return ItemsView<true>(obj->data(), obj->data() + obj->size());
    }
    return ItemsView<true>(nullptr, nullptr);
}

// ---------------------------------------------------------------------------
// Equality, swap, and dump
// ---------------------------------------------------------------------------

void Json::swap(Json &other) noexcept
{
    value_.swap(other.value_);
}

bool operator==(const Json &lhs, const Json &rhs) noexcept
{
    if (lhs.value_.index() == rhs.value_.index()) {
        return lhs.value_ == rhs.value_;
    }
    // Cross-type numeric equality without signed/unsigned wraparound.
    if (const auto *ls = std::get_if<std::int64_t>(&lhs.value_)) {
        if (const auto *ru = std::get_if<std::uint64_t>(&rhs.value_)) {
            return std::cmp_equal(*ls, *ru);
        }
        if (const auto *rd = std::get_if<double>(&rhs.value_)) {
            return signedEqualsDouble(*ls, *rd);
        }
        return false;
    }
    if (const auto *lu = std::get_if<std::uint64_t>(&lhs.value_)) {
        if (const auto *rs = std::get_if<std::int64_t>(&rhs.value_)) {
            return std::cmp_equal(*lu, *rs);
        }
        if (const auto *rd = std::get_if<double>(&rhs.value_)) {
            return unsignedEqualsDouble(*lu, *rd);
        }
        return false;
    }
    if (const auto *ld = std::get_if<double>(&lhs.value_)) {
        if (const auto *rs = std::get_if<std::int64_t>(&rhs.value_)) {
            return signedEqualsDouble(*rs, *ld);
        }
        if (const auto *ru = std::get_if<std::uint64_t>(&rhs.value_)) {
            return unsignedEqualsDouble(*ru, *ld);
        }
        return false;
    }
    return false;
}

std::string Json::dump(int indent) const
{
    JsonWriter writer(indent);
    writer.writeValue(*this);
    return std::move(writer).take();
}

// ---------------------------------------------------------------------------
// JsonWriter
// ---------------------------------------------------------------------------

JsonWriter::JsonWriter(int indent)
    : indent_(indent)
{}

void JsonWriter::reserve(std::size_t bytes)
{
    buf_.reserve(bytes);
}

void JsonWriter::clear()
{
    buf_.clear();
    stack_.clear();
}

void JsonWriter::writeIndent(std::size_t depth)
{
    if (indent_ > 0 && depth > 0) {
        buf_.append(static_cast<std::size_t>(indent_) * depth, ' ');
    }
}

void JsonWriter::beforeValue()
{
    if (stack_.empty()) {
        return;
    }
    Frame &top = stack_.back();
    if (top.isObject) {
        top.expectingValue = false;
        return;
    }
    if (top.hasElements) {
        buf_.push_back(',');
    }
    if (indent_ >= 0) {
        buf_.push_back('\n');
        writeIndent(stack_.size());
    }
    top.hasElements = true;
}

void JsonWriter::writeEscapedString(std::string_view text)
{
    static constexpr char kHex[] = "0123456789abcdef";
    buf_.push_back('"');
    const auto *data = reinterpret_cast<const unsigned char *>(text.data());
    const std::size_t len = text.size();
    std::size_t i = 0;

    while (i < len) {
        const std::size_t asciiStart = i;
        while (i < len) {
            const unsigned char c = data[i];
            if (c < 0x20u || c >= 0x80u || c == '"' || c == '\\') {
                break;
            }
            ++i;
        }
        if (i > asciiStart) {
            buf_.append(text.data() + asciiStart, i - asciiStart);
        }
        if (i >= len) {
            break;
        }

        const unsigned char b0 = data[i];
        if (b0 == '"') {
            buf_.append("\\\"", 2);
            ++i;
        } else if (b0 == '\\') {
            buf_.append("\\\\", 2);
            ++i;
        } else if (b0 < 0x20u) {
            switch (b0) {
            case '\b': buf_.append("\\b", 2); break;
            case '\f': buf_.append("\\f", 2); break;
            case '\n': buf_.append("\\n", 2); break;
            case '\r': buf_.append("\\r", 2); break;
            case '\t': buf_.append("\\t", 2); break;
            default: {
                char esc[6] = {'\\', 'u', '0', '0', kHex[b0 >> 4], kHex[b0 & 0x0Fu]};
                buf_.append(esc, 6);
                break;
            }
            }
            ++i;
        } else if (b0 >= 0xC2u && b0 <= 0xDFu) {
            if (i + 1 < len && isContinuationByte(data[i + 1])) {
                buf_.append(text.data() + i, 2);
                i += 2;
            } else {
                appendReplacementChar(buf_);
                ++i;
            }
        } else if (b0 >= 0xE0u && b0 <= 0xEFu) {
            const unsigned char minB1 = (b0 == 0xE0u) ? 0xA0u : 0x80u;
            const unsigned char maxB1 = (b0 == 0xEDu) ? 0x9Fu : 0xBFu;
            if (i + 1 < len && data[i + 1] >= minB1 && data[i + 1] <= maxB1) {
                if (i + 2 < len && isContinuationByte(data[i + 2])) {
                    buf_.append(text.data() + i, 3);
                    i += 3;
                } else {
                    appendReplacementChar(buf_);
                    i += 2;
                }
            } else {
                appendReplacementChar(buf_);
                ++i;
            }
        } else if (b0 >= 0xF0u && b0 <= 0xF4u) {
            const unsigned char minB1 = (b0 == 0xF0u) ? 0x90u : 0x80u;
            const unsigned char maxB1 = (b0 == 0xF4u) ? 0x8Fu : 0xBFu;
            if (i + 1 < len && data[i + 1] >= minB1 && data[i + 1] <= maxB1) {
                if (i + 2 < len && isContinuationByte(data[i + 2])) {
                    if (i + 3 < len && isContinuationByte(data[i + 3])) {
                        buf_.append(text.data() + i, 4);
                        i += 4;
                    } else {
                        appendReplacementChar(buf_);
                        i += 3;
                    }
                } else {
                    appendReplacementChar(buf_);
                    i += 2;
                }
            } else {
                appendReplacementChar(buf_);
                ++i;
            }
        } else {
            appendReplacementChar(buf_);
            ++i;
        }
    }
    buf_.push_back('"');
}

void JsonWriter::writeNull()
{
    beforeValue();
    buf_.append("null", 4);
}

void JsonWriter::writeBool(bool value)
{
    beforeValue();
    if (value) {
        buf_.append("true", 4);
    } else {
        buf_.append("false", 5);
    }
}

void JsonWriter::writeInt(std::int64_t value)
{
    beforeValue();
    char numBuf[32];
    const auto res = std::to_chars(numBuf, numBuf + sizeof(numBuf), value);
    buf_.append(numBuf, static_cast<std::size_t>(res.ptr - numBuf));
}

void JsonWriter::writeUint(std::uint64_t value)
{
    beforeValue();
    char numBuf[32];
    const auto res = std::to_chars(numBuf, numBuf + sizeof(numBuf), value);
    buf_.append(numBuf, static_cast<std::size_t>(res.ptr - numBuf));
}

void JsonWriter::writeDouble(double value)
{
    beforeValue();
    appendCanonicalDouble(buf_, value);
}

void JsonWriter::writeString(std::string_view value)
{
    beforeValue();
    writeEscapedString(value);
}

void JsonWriter::beginObject()
{
    beforeValue();
    buf_.push_back('{');
    stack_.push_back(Frame{true, false, false});
}

void JsonWriter::writeKey(std::string_view key)
{
    if (!stack_.empty()) {
        Frame &top = stack_.back();
        if (top.hasElements) {
            buf_.push_back(',');
        }
        if (indent_ >= 0) {
            buf_.push_back('\n');
            writeIndent(stack_.size());
        }
        top.hasElements = true;
        top.expectingValue = true;
    }
    writeEscapedString(key);
    buf_.push_back(':');
    if (indent_ >= 0) {
        buf_.push_back(' ');
    }
}

void JsonWriter::endObject()
{
    const bool hadElements = !stack_.empty() && stack_.back().hasElements;
    if (!stack_.empty()) {
        stack_.pop_back();
    }
    if (hadElements && indent_ >= 0) {
        buf_.push_back('\n');
        writeIndent(stack_.size());
    }
    buf_.push_back('}');
}

void JsonWriter::beginArray()
{
    beforeValue();
    buf_.push_back('[');
    stack_.push_back(Frame{false, false, false});
}

void JsonWriter::endArray()
{
    const bool hadElements = !stack_.empty() && stack_.back().hasElements;
    if (!stack_.empty()) {
        stack_.pop_back();
    }
    if (hadElements && indent_ >= 0) {
        buf_.push_back('\n');
        writeIndent(stack_.size());
    }
    buf_.push_back(']');
}

void JsonWriter::field(std::string_view key, std::nullptr_t)
{
    writeKey(key);
    writeNull();
}

void JsonWriter::field(std::string_view key, bool value)
{
    writeKey(key);
    writeBool(value);
}

void JsonWriter::field(std::string_view key, std::int64_t value)
{
    writeKey(key);
    writeInt(value);
}

void JsonWriter::field(std::string_view key, std::uint64_t value)
{
    writeKey(key);
    writeUint(value);
}

void JsonWriter::field(std::string_view key, double value)
{
    writeKey(key);
    writeDouble(value);
}

void JsonWriter::field(std::string_view key, std::string_view value)
{
    writeKey(key);
    writeString(value);
}

void JsonWriter::field(std::string_view key, const Json &value)
{
    writeKey(key);
    writeValue(value);
}

void JsonWriter::writeValue(const Json &value)
{
    if (std::holds_alternative<std::nullptr_t>(value.value_)) {
        writeNull();
    } else if (const auto *b = std::get_if<bool>(&value.value_)) {
        writeBool(*b);
    } else if (const auto *s = std::get_if<std::int64_t>(&value.value_)) {
        writeInt(*s);
    } else if (const auto *u = std::get_if<std::uint64_t>(&value.value_)) {
        writeUint(*u);
    } else if (const auto *d = std::get_if<double>(&value.value_)) {
        writeDouble(*d);
    } else if (const auto *str = std::get_if<std::string>(&value.value_)) {
        writeString(*str);
    } else if (const auto *arr = std::get_if<Array>(&value.value_)) {
        beginArray();
        for (const auto &elem : *arr) {
            writeValue(elem);
        }
        endArray();
    } else if (const auto *obj = std::get_if<Object>(&value.value_)) {
        beginObject();
        for (const auto &[k, v] : *obj) {
            writeKey(k);
            writeValue(v);
        }
        endObject();
    }
}

std::string JsonWriter::take() &&
{
    stack_.clear();
    return std::move(buf_);
}

// ---------------------------------------------------------------------------
// Parsing and free helper functions
// ---------------------------------------------------------------------------

namespace detail {

bool jsonDepthWithinLimit(std::string_view input, size_t maxDepth) noexcept
{
    size_t depth = 0;
    bool inString = false;
    bool escaped = false;
    for (const char ch : input) {
        if (inString) {
            if (escaped) {
                escaped = false;
            } else if (ch == '\\') {
                escaped = true;
            } else if (ch == '"') {
                inString = false;
            }
            continue;
        }
        if (ch == '"') {
            inString = true;
        } else if (ch == '[' || ch == '{') {
            ++depth;
            if (depth > maxDepth) {
                return false;
            }
        } else if (ch == ']' || ch == '}') {
            if (depth > 0) {
                --depth;
            }
        }
    }
    return true;
}

} // namespace detail

std::expected<Json, std::string> parseJson(
    std::string_view input,
    size_t maxBytes,
    size_t maxDepth) noexcept
{
    if (input.size() > maxBytes) {
        return std::unexpected(
            "JSON input size " + std::to_string(input.size())
            + " exceeds limit " + std::to_string(maxBytes));
    }
    if (!detail::jsonDepthWithinLimit(input, maxDepth)) {
        return std::unexpected(
            "JSON nesting depth exceeds limit " + std::to_string(maxDepth));
    }
    try {
        yyjson_read_err err{};
        const char *dataPtr = input.empty() ? "" : input.data();
        std::unique_ptr<yyjson_doc, decltype(&yyjson_doc_free)> doc(
            yyjson_read_opts(
                const_cast<char *>(dataPtr),
                input.size(),
                YYJSON_READ_NOFLAG,
                nullptr,
                &err),
            &yyjson_doc_free);
        if (!doc) {
            std::string msg = err.msg ? std::string(err.msg) : std::string("Invalid JSON");
            if (err.pos > 0) {
                msg += " at byte " + std::to_string(err.pos);
            }
            return std::unexpected(std::move(msg));
        }
        auto convert = [maxDepth](this auto &&self, yyjson_val *val, std::size_t depth)
            -> std::expected<Json, std::string> {
            if (val == nullptr) {
                return Json(nullptr);
            }
            switch (yyjson_get_type(val)) {
            case YYJSON_TYPE_NULL:
                return Json(nullptr);
            case YYJSON_TYPE_BOOL:
                return Json(yyjson_get_bool(val));
            case YYJSON_TYPE_NUM:
                switch (yyjson_get_subtype(val)) {
                case YYJSON_SUBTYPE_SINT:
                    return Json(static_cast<std::int64_t>(yyjson_get_sint(val)));
                case YYJSON_SUBTYPE_UINT:
                    return Json(static_cast<std::uint64_t>(yyjson_get_uint(val)));
                case YYJSON_SUBTYPE_REAL:
                default:
                    return Json(yyjson_get_real(val));
                }
            case YYJSON_TYPE_STR: {
                const char *s = yyjson_get_str(val);
                const std::size_t len = yyjson_get_len(val);
                return Json(std::string(s ? s : "", len));
            }
            case YYJSON_TYPE_ARR: {
                if (depth >= maxDepth) {
                    return std::unexpected(
                        "JSON nesting depth exceeds limit " + std::to_string(maxDepth));
                }
                Array arr;
                arr.reserve(yyjson_arr_size(val));
                yyjson_arr_iter iter{};
                yyjson_arr_iter_init(val, &iter);
                while (yyjson_val *elem = yyjson_arr_iter_next(&iter)) {
                    auto converted = self(elem, depth + 1);
                    if (!converted.has_value()) {
                        return std::unexpected(std::move(converted.error()));
                    }
                    arr.push_back(std::move(*converted));
                }
                return Json(std::move(arr));
            }
            case YYJSON_TYPE_OBJ: {
                if (depth >= maxDepth) {
                    return std::unexpected(
                        "JSON nesting depth exceeds limit " + std::to_string(maxDepth));
                }
                Object obj;
                obj.reserve(yyjson_obj_size(val));
                yyjson_obj_iter iter{};
                yyjson_obj_iter_init(val, &iter);
                while (yyjson_val *k = yyjson_obj_iter_next(&iter)) {
                    yyjson_val *v = yyjson_obj_iter_get_val(k);
                    auto converted = self(v, depth + 1);
                    if (!converted.has_value()) {
                        return std::unexpected(std::move(converted.error()));
                    }
                    const char *ks = yyjson_get_str(k);
                    const std::size_t klen = yyjson_get_len(k);
                    obj.emplace_back(std::string(ks ? ks : "", klen), std::move(*converted));
                }
                sortAndDeduplicateLastWins(obj);
                return Json::fromSortedObject(std::move(obj));
            }
            default:
                return std::unexpected(std::string("Unsupported JSON value type"));
            }
        };
        return convert(yyjson_doc_get_root(doc.get()), 0);
    } catch (const std::exception &e) {
        return std::unexpected(std::string(e.what()));
    }
}

std::string dumpJson(const Json &value, int indent)
{
    return value.dump(indent);
}

std::string dumpJsonSafe(const Json &value, int indent)
{
    return value.dump(indent);
}

const Json *findField(const Json &obj, std::string_view key) noexcept
{
    return obj.findPtr(key);
}

const Json &getValue(const Json &obj, std::string_view key) noexcept
{
    if (const Json *field = findField(obj, key); field != nullptr) {
        return *field;
    }
    return nullSingleton();
}

std::optional<std::string> getString(const Json &value)
{
    if (!value.is_string()) {
        return std::nullopt;
    }
    return value.asString();
}

std::string getString(
    const Json &obj,
    std::string_view key,
    std::string_view fallback)
{
    if (const Json *field = findField(obj, key); field != nullptr && field->is_string()) {
        return field->asString();
    }
    return std::string(fallback);
}

std::optional<int64_t> getInt64(const Json &value) noexcept
{
    if (const auto *s = std::get_if<std::int64_t>(&value.value_)) {
        return *s;
    }
    if (const auto *u = std::get_if<std::uint64_t>(&value.value_)) {
        if (*u <= static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
            return static_cast<std::int64_t>(*u);
        }
        return std::nullopt;
    }
    if (const auto *d = std::get_if<double>(&value.value_)) {
        constexpr double kMaxExact = 9007199254740992.0; // 2^53
        if (std::isfinite(*d) && std::trunc(*d) == *d && *d >= -kMaxExact && *d <= kMaxExact) {
            return static_cast<std::int64_t>(*d);
        }
    }
    return std::nullopt;
}

int64_t getInt64(
    const Json &obj,
    std::string_view key,
    int64_t fallback) noexcept
{
    if (const Json *field = findField(obj, key); field != nullptr) {
        if (const auto parsed = getInt64(*field); parsed.has_value()) {
            return *parsed;
        }
    }
    return fallback;
}

std::optional<int> getInt(const Json &value) noexcept
{
    if (const auto parsed = getInt64(value); parsed.has_value()
        && *parsed >= std::numeric_limits<int>::min()
        && *parsed <= std::numeric_limits<int>::max()) {
        return static_cast<int>(*parsed);
    }
    return std::nullopt;
}

int getInt(
    const Json &obj,
    std::string_view key,
    int fallback) noexcept
{
    if (const Json *field = findField(obj, key); field != nullptr) {
        if (const auto parsed = getInt(*field); parsed.has_value()) {
            return *parsed;
        }
    }
    return fallback;
}

std::optional<double> getDouble(const Json &value) noexcept
{
    if (value.is_number()) {
        return value.asDouble();
    }
    return std::nullopt;
}

double getDouble(
    const Json &obj,
    std::string_view key,
    double fallback) noexcept
{
    if (const Json *field = findField(obj, key); field != nullptr) {
        if (const auto parsed = getDouble(*field); parsed.has_value()) {
            return *parsed;
        }
    }
    return fallback;
}

std::optional<bool> getBool(const Json &value) noexcept
{
    if (value.is_boolean()) {
        return value.asBool();
    }
    return std::nullopt;
}

bool getBool(
    const Json &obj,
    std::string_view key,
    bool fallback) noexcept
{
    if (const Json *field = findField(obj, key); field != nullptr && field->is_boolean()) {
        return field->asBool();
    }
    return fallback;
}

const Json *getObject(const Json &obj, std::string_view key) noexcept
{
    const Json *field = findField(obj, key);
    return (field != nullptr && field->is_object()) ? field : nullptr;
}

Json getObjectOrEmpty(const Json &obj, std::string_view key)
{
    if (const Json *field = getObject(obj, key); field != nullptr) {
        return *field;
    }
    return Json::object();
}

const Json *getArray(const Json &obj, std::string_view key) noexcept
{
    const Json *field = findField(obj, key);
    return (field != nullptr && field->is_array()) ? field : nullptr;
}

Json getArrayOrEmpty(const Json &obj, std::string_view key)
{
    if (const Json *field = getArray(obj, key); field != nullptr) {
        return *field;
    }
    return Json::array();
}

std::expected<Json, std::string> parseJsonObject(
    std::string_view input,
    size_t maxBytes,
    size_t maxDepth) noexcept
{
    auto parsed = parseJson(input, maxBytes, maxDepth);
    if (!parsed.has_value()) {
        return std::unexpected(std::move(parsed.error()));
    }
    if (!parsed->is_object()) {
        return std::unexpected(std::string("JSON value is not an object"));
    }
    return std::move(*parsed);
}

std::expected<Json, std::string> parseJsonArray(
    std::string_view input,
    size_t maxBytes,
    size_t maxDepth) noexcept
{
    auto parsed = parseJson(input, maxBytes, maxDepth);
    if (!parsed.has_value()) {
        return std::unexpected(std::move(parsed.error()));
    }
    if (!parsed->is_array()) {
        return std::unexpected(std::string("JSON value is not an array"));
    }
    return std::move(*parsed);
}

std::vector<std::string> getStringList(const Json &arr)
{
    std::vector<std::string> out;
    if (!arr.is_array()) {
        return out;
    }
    out.reserve(arr.size());
    for (const auto &entry : arr) {
        if (entry.is_string()) {
            out.push_back(entry.asString());
        }
    }
    return out;
}

std::vector<std::string> getStringList(const Json &obj, std::string_view key)
{
    if (const Json *arr = getArray(obj, key); arr != nullptr) {
        return getStringList(*arr);
    }
    return {};
}

bool hasField(const Json &obj, std::string_view key) noexcept
{
    return findField(obj, key) != nullptr;
}

std::vector<std::string> objectKeys(const Json &obj)
{
    std::vector<std::string> out;
    if (!obj.is_object()) {
        return out;
    }
    const auto &members = obj.asObject();
    out.reserve(members.size());
    for (const auto &[k, v] : members) {
        out.push_back(k);
    }
    return out;
}

std::string getStringOr(const Json &value, std::string_view fallback)
{
    if (value.is_string()) {
        return value.asString();
    }
    return std::string(fallback);
}

int getIntOr(const Json &value, int fallback) noexcept
{
    return getInt(value).value_or(fallback);
}

int64_t getInt64Or(const Json &value, int64_t fallback) noexcept
{
    return getInt64(value).value_or(fallback);
}

double getDoubleOr(const Json &value, double fallback) noexcept
{
    return getDouble(value).value_or(fallback);
}

bool getBoolOr(const Json &value, bool fallback) noexcept
{
    return getBool(value).value_or(fallback);
}

Json toJsonStringArray(const std::vector<std::string> &values)
{
    Json::Array arr;
    arr.reserve(values.size());
    for (const std::string &v : values) {
        arr.emplace_back(v);
    }
    return Json(std::move(arr));
}

} // namespace muzaiten::native

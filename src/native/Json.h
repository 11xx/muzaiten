#pragma once

#include <nlohmann/json.hpp>

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace muzaiten::native {

using Json = nlohmann::json;

inline constexpr size_t kDefaultMaxJsonBytes = 32 * 1024 * 1024;
inline constexpr size_t kDefaultMaxJsonDepth = 1024;

namespace detail {

[[nodiscard]] inline bool jsonDepthWithinLimit(std::string_view input, size_t maxDepth) noexcept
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

// Parses UTF-8 JSON with hard byte-size and nesting-depth limits. Never throws.
[[nodiscard]] inline std::expected<Json, std::string> parseJson(
    std::string_view input,
    size_t maxBytes = kDefaultMaxJsonBytes,
    size_t maxDepth = kDefaultMaxJsonDepth) noexcept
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
        return Json::parse(input.begin(), input.end());
    } catch (const Json::parse_error &e) {
        return std::unexpected(std::string(e.what()));
    } catch (const std::exception &e) {
        return std::unexpected(std::string(e.what()));
    }
}

// Serializes JSON deterministically. Invalid UTF-8 sequences are replaced
// rather than throwing.
[[nodiscard]] inline std::string dumpJson(const Json &value, int indent = -1)
{
    return value.dump(indent, ' ', false, Json::error_handler_t::replace);
}

[[nodiscard]] inline std::string dumpJsonSafe(const Json &value, int indent = -1)
{
    return dumpJson(value, indent);
}

[[nodiscard]] inline const Json *findField(const Json &obj, std::string_view key) noexcept
{
    if (!obj.is_object()) {
        return nullptr;
    }
    const auto it = obj.find(key);
    if (it == obj.end()) {
        return nullptr;
    }
    return &(*it);
}

[[nodiscard]] inline const Json &getValue(const Json &obj, std::string_view key) noexcept
{
    static const Json kNull = nullptr;
    if (const Json *field = findField(obj, key); field != nullptr) {
        return *field;
    }
    return kNull;
}

[[nodiscard]] inline std::optional<std::string> getString(const Json &value)
{
    if (!value.is_string()) {
        return std::nullopt;
    }
    return value.get<std::string>();
}

[[nodiscard]] inline std::string getString(
    const Json &obj,
    std::string_view key,
    std::string_view fallback = {})
{
    if (const Json *field = findField(obj, key); field != nullptr && field->is_string()) {
        return field->get<std::string>();
    }
    return std::string(fallback);
}

[[nodiscard]] inline std::optional<int64_t> getInt64(const Json &value) noexcept
{
    if (value.is_number_integer()) {
        return value.get<int64_t>();
    }
    if (value.is_number_unsigned()) {
        const auto u = value.get<uint64_t>();
        if (u <= static_cast<uint64_t>(std::numeric_limits<int64_t>::max())) {
            return static_cast<int64_t>(u);
        }
    }
    if (value.is_number_float()) {
        const double d = value.get<double>();
        constexpr double kMaxExact = 9007199254740992.0; // 2^53
        if (std::isfinite(d) && std::trunc(d) == d && d >= -kMaxExact && d <= kMaxExact) {
            return static_cast<int64_t>(d);
        }
    }
    return std::nullopt;
}

[[nodiscard]] inline int64_t getInt64(
    const Json &obj,
    std::string_view key,
    int64_t fallback = 0) noexcept
{
    if (const Json *field = findField(obj, key); field != nullptr) {
        if (const auto parsed = getInt64(*field); parsed.has_value()) {
            return *parsed;
        }
    }
    return fallback;
}

[[nodiscard]] inline std::optional<int> getInt(const Json &value) noexcept
{
    if (const auto parsed = getInt64(value); parsed.has_value()
        && *parsed >= std::numeric_limits<int>::min()
        && *parsed <= std::numeric_limits<int>::max()) {
        return static_cast<int>(*parsed);
    }
    return std::nullopt;
}

[[nodiscard]] inline int getInt(
    const Json &obj,
    std::string_view key,
    int fallback = 0) noexcept
{
    if (const Json *field = findField(obj, key); field != nullptr) {
        if (const auto parsed = getInt(*field); parsed.has_value()) {
            return *parsed;
        }
    }
    return fallback;
}

[[nodiscard]] inline std::optional<double> getDouble(const Json &value) noexcept
{
    if (value.is_number()) {
        return value.get<double>();
    }
    return std::nullopt;
}

[[nodiscard]] inline double getDouble(
    const Json &obj,
    std::string_view key,
    double fallback = 0.0) noexcept
{
    if (const Json *field = findField(obj, key); field != nullptr) {
        if (const auto parsed = getDouble(*field); parsed.has_value()) {
            return *parsed;
        }
    }
    return fallback;
}

[[nodiscard]] inline std::optional<bool> getBool(const Json &value) noexcept
{
    if (value.is_boolean()) {
        return value.get<bool>();
    }
    return std::nullopt;
}

[[nodiscard]] inline bool getBool(
    const Json &obj,
    std::string_view key,
    bool fallback = false) noexcept
{
    if (const Json *field = findField(obj, key); field != nullptr && field->is_boolean()) {
        return field->get<bool>();
    }
    return fallback;
}

[[nodiscard]] inline const Json *getObject(const Json &obj, std::string_view key) noexcept
{
    const Json *field = findField(obj, key);
    return (field != nullptr && field->is_object()) ? field : nullptr;
}

[[nodiscard]] inline Json getObjectOrEmpty(const Json &obj, std::string_view key)
{
    if (const Json *field = getObject(obj, key); field != nullptr) {
        return *field;
    }
    return Json::object();
}

[[nodiscard]] inline const Json *getArray(const Json &obj, std::string_view key) noexcept
{
    const Json *field = findField(obj, key);
    return (field != nullptr && field->is_array()) ? field : nullptr;
}

[[nodiscard]] inline Json getArrayOrEmpty(const Json &obj, std::string_view key)
{
    if (const Json *field = getArray(obj, key); field != nullptr) {
        return *field;
    }
    return Json::array();
}

[[nodiscard]] inline std::expected<Json, std::string> parseJsonObject(
    std::string_view input,
    size_t maxBytes = kDefaultMaxJsonBytes,
    size_t maxDepth = kDefaultMaxJsonDepth) noexcept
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

[[nodiscard]] inline std::expected<Json, std::string> parseJsonArray(
    std::string_view input,
    size_t maxBytes = kDefaultMaxJsonBytes,
    size_t maxDepth = kDefaultMaxJsonDepth) noexcept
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

[[nodiscard]] inline std::vector<std::string> getStringList(const Json &arr)
{
    std::vector<std::string> out;
    if (!arr.is_array()) {
        return out;
    }
    out.reserve(arr.size());
    for (const auto &entry : arr) {
        if (entry.is_string()) {
            out.push_back(entry.get<std::string>());
        }
    }
    return out;
}

[[nodiscard]] inline std::vector<std::string> getStringList(const Json &obj, std::string_view key)
{
    if (const Json *arr = getArray(obj, key); arr != nullptr) {
        return getStringList(*arr);
    }
    return {};
}

[[nodiscard]] inline bool hasField(const Json &obj, std::string_view key) noexcept
{
    return findField(obj, key) != nullptr;
}

[[nodiscard]] inline std::vector<std::string> objectKeys(const Json &obj)
{
    std::vector<std::string> out;
    if (!obj.is_object()) {
        return out;
    }
    out.reserve(obj.size());
    for (auto it = obj.begin(); it != obj.end(); ++it) {
        out.push_back(it.key());
    }
    return out;
}

[[nodiscard]] inline std::string getStringOr(const Json &value, std::string_view fallback = {})
{
    if (value.is_string()) {
        return value.get<std::string>();
    }
    return std::string(fallback);
}

[[nodiscard]] inline int getIntOr(const Json &value, int fallback = 0) noexcept
{
    return getInt(value).value_or(fallback);
}

[[nodiscard]] inline int64_t getInt64Or(const Json &value, int64_t fallback = 0) noexcept
{
    return getInt64(value).value_or(fallback);
}

[[nodiscard]] inline double getDoubleOr(const Json &value, double fallback = 0.0) noexcept
{
    return getDouble(value).value_or(fallback);
}

[[nodiscard]] inline bool getBoolOr(const Json &value, bool fallback = false) noexcept
{
    return getBool(value).value_or(fallback);
}

[[nodiscard]] inline Json toJsonStringArray(const std::vector<std::string> &values)
{
    Json arr = Json::array();
    for (const std::string &v : values) {
        arr.push_back(v);
    }
    return arr;
}

} // namespace muzaiten::native

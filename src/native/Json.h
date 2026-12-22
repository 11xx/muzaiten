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

namespace muzaiten::native {

using Json = nlohmann::json;

inline constexpr size_t kDefaultMaxJsonBytes = 32 * 1024 * 1024;

// Parses UTF-8 JSON with a hard byte-size limit. Never throws.
[[nodiscard]] inline std::expected<Json, std::string> parseJson(
    std::string_view input,
    size_t maxBytes = kDefaultMaxJsonBytes) noexcept
{
    if (input.size() > maxBytes) {
        return std::unexpected(
            "JSON input size " + std::to_string(input.size())
            + " exceeds limit " + std::to_string(maxBytes));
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

} // namespace muzaiten::native

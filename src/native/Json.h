#pragma once

#include "native/JsonFwd.h"

#ifdef private
#pragma push_macro("private")
#undef private
#include <nlohmann/json.hpp>
#pragma pop_macro("private")
#else
#include <nlohmann/json.hpp>
#endif

#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace muzaiten::native {

inline constexpr size_t kDefaultMaxJsonBytes = 32 * 1024 * 1024;
inline constexpr size_t kDefaultMaxJsonDepth = 1024;

namespace detail {

[[nodiscard]] bool jsonDepthWithinLimit(std::string_view input, size_t maxDepth) noexcept;

} // namespace detail

// Parses UTF-8 JSON with hard byte-size and nesting-depth limits. Never throws.
[[nodiscard]] std::expected<Json, std::string> parseJson(
    std::string_view input,
    size_t maxBytes = kDefaultMaxJsonBytes,
    size_t maxDepth = kDefaultMaxJsonDepth) noexcept;

// Serializes JSON deterministically. Invalid UTF-8 sequences are replaced
// rather than throwing.
[[nodiscard]] std::string dumpJson(const Json &value, int indent = -1);

[[nodiscard]] std::string dumpJsonSafe(const Json &value, int indent = -1);

[[nodiscard]] const Json *findField(const Json &obj, std::string_view key) noexcept;

[[nodiscard]] const Json &getValue(const Json &obj, std::string_view key) noexcept;

[[nodiscard]] std::optional<std::string> getString(const Json &value);

[[nodiscard]] std::string getString(
    const Json &obj,
    std::string_view key,
    std::string_view fallback = {});

[[nodiscard]] std::optional<int64_t> getInt64(const Json &value) noexcept;

[[nodiscard]] int64_t getInt64(
    const Json &obj,
    std::string_view key,
    int64_t fallback = 0) noexcept;

[[nodiscard]] std::optional<int> getInt(const Json &value) noexcept;

[[nodiscard]] int getInt(
    const Json &obj,
    std::string_view key,
    int fallback = 0) noexcept;

[[nodiscard]] std::optional<double> getDouble(const Json &value) noexcept;

[[nodiscard]] double getDouble(
    const Json &obj,
    std::string_view key,
    double fallback = 0.0) noexcept;

[[nodiscard]] std::optional<bool> getBool(const Json &value) noexcept;

[[nodiscard]] bool getBool(
    const Json &obj,
    std::string_view key,
    bool fallback = false) noexcept;

[[nodiscard]] const Json *getObject(const Json &obj, std::string_view key) noexcept;

[[nodiscard]] Json getObjectOrEmpty(const Json &obj, std::string_view key);

[[nodiscard]] const Json *getArray(const Json &obj, std::string_view key) noexcept;

[[nodiscard]] Json getArrayOrEmpty(const Json &obj, std::string_view key);

[[nodiscard]] std::expected<Json, std::string> parseJsonObject(
    std::string_view input,
    size_t maxBytes = kDefaultMaxJsonBytes,
    size_t maxDepth = kDefaultMaxJsonDepth) noexcept;

[[nodiscard]] std::expected<Json, std::string> parseJsonArray(
    std::string_view input,
    size_t maxBytes = kDefaultMaxJsonBytes,
    size_t maxDepth = kDefaultMaxJsonDepth) noexcept;

[[nodiscard]] std::vector<std::string> getStringList(const Json &arr);

[[nodiscard]] std::vector<std::string> getStringList(const Json &obj, std::string_view key);

[[nodiscard]] bool hasField(const Json &obj, std::string_view key) noexcept;

[[nodiscard]] std::vector<std::string> objectKeys(const Json &obj);

[[nodiscard]] std::string getStringOr(const Json &value, std::string_view fallback = {});

[[nodiscard]] int getIntOr(const Json &value, int fallback = 0) noexcept;

[[nodiscard]] int64_t getInt64Or(const Json &value, int64_t fallback = 0) noexcept;

[[nodiscard]] double getDoubleOr(const Json &value, double fallback = 0.0) noexcept;

[[nodiscard]] bool getBoolOr(const Json &value, bool fallback = false) noexcept;

[[nodiscard]] Json toJsonStringArray(const std::vector<std::string> &values);

} // namespace muzaiten::native

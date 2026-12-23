#pragma once

#include "native/Json.h"

#include <cstddef>
#include <cstdint>
#include <expected>
#include <string>
#include <vector>

enum class ExtensionSettingType : std::uint8_t {
    Bool,
    Choice,
    Int,
    Text,
};

struct ExtensionSettingChoice {
    std::string id;
    std::string label;
    bool operator==(const ExtensionSettingChoice &) const = default;
};

struct ExtensionSettingDefinition {
    std::string key;
    ExtensionSettingType type = ExtensionSettingType::Bool;
    std::string label;
    std::string description;
    muzaiten::native::Json defaultValue;
    std::vector<ExtensionSettingChoice> options;
    int min = 0;
    int max = 0;
    int step = 1;
    int maxLength = 256;
    bool operator==(const ExtensionSettingDefinition &) const = default;
};

namespace ExtensionSettings {

inline constexpr std::size_t kMaxFields = 24;
inline constexpr std::size_t kKeyMaxLength = 48;
inline constexpr std::size_t kLabelMaxBytes = 80;
inline constexpr std::size_t kDescriptionMaxBytes = 240;
inline constexpr std::size_t kChoiceMaxOptions = 24;
inline constexpr std::size_t kChoiceIdMaxLength = 64;
inline constexpr int kTextMaxBytes = 256;
inline constexpr std::int64_t kMaxStoreFileBytes = 64 * 1024;

std::string typeName(ExtensionSettingType type);
bool isValidExtensionId(const std::string &extensionId);

std::expected<std::vector<ExtensionSettingDefinition>, std::string> parseManifestSettings(const muzaiten::native::Json &raw);
bool isValidValue(const ExtensionSettingDefinition &definition, const muzaiten::native::Json &value,
                  muzaiten::native::Json *canonicalOut = nullptr);
std::expected<muzaiten::native::Json, std::string> validateUpdate(const std::vector<ExtensionSettingDefinition> &schema,
                                                                  const muzaiten::native::Json &updates);

muzaiten::native::Json effectiveValues(const std::vector<ExtensionSettingDefinition> &schema, const muzaiten::native::Json &stored);
muzaiten::native::Json mergeStoredValues(const std::vector<ExtensionSettingDefinition> &schema,
                                         const muzaiten::native::Json &existingStored,
                                         const muzaiten::native::Json &validatedUpdates);
muzaiten::native::Json schemaToJson(const std::vector<ExtensionSettingDefinition> &schema);

std::string storeFilePath(const std::string &settingsDir, const std::string &extensionId);
muzaiten::native::Json loadStoredValues(const std::string &settingsDir, const std::string &extensionId);
bool saveStoredValues(const std::string &settingsDir, const std::string &extensionId,
                      const muzaiten::native::Json &values, std::string *errorOut = nullptr);
bool resetStoredValues(const std::string &settingsDir, const std::string &extensionId,
                       std::string *errorOut = nullptr);

} // namespace ExtensionSettings

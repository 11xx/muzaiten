#include "extensions/ExtensionSettings.h"

#include "native/Fs.h"
#include "native/Utf8.h"

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <filesystem>
#include <limits>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>

#ifdef __unix__
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace ExtensionSettings {

namespace {

using muzaiten::native::Json;

constexpr auto kStoreFormat = "muzaiten-extension-settings/1";

bool readExactInt(const Json &value, int &out)
{
    if (!value.is_number()) return false;
    const auto parsed = muzaiten::native::getInt(value);
    if (!parsed.has_value()) return false;
    out = *parsed;
    return true;
}

bool hasDisallowedChars(std::string_view text)
{
    if (!muzaiten::native::isValidUtf8(text) || text.find('\0') != std::string_view::npos) return true;
    size_t offset = 0;
    char32_t cp = 0;
    while (offset < text.size()) {
        offset += muzaiten::native::decodeUtf8(text, offset, cp);
        if (cp <= 0x1Fu || (cp >= 0x7Fu && cp <= 0x9Fu) || cp == 0x2028u || cp == 0x2029u) {
            return true;
        }
    }
    return false;
}

bool isValidPlainText(std::string_view text, std::size_t maxBytes, bool allowEmpty)
{
    if (!allowEmpty && muzaiten::native::trimUnicode(text).empty()) return false;
    if (text.size() > maxBytes) return false;
    return !hasDisallowedChars(text);
}

bool isValidTextValue(std::string_view text, int maxUtf8Bytes)
{
    if (hasDisallowedChars(text)) return false;
    return text.size() <= static_cast<std::size_t>(maxUtf8Bytes);
}

bool isForbiddenSecretKey(std::string_view key)
{
    const std::string lower = muzaiten::native::toLowerAscii(key);
    static const std::unordered_set<std::string_view> forbiddenTokens{
        "password",
        "passwd",
        "passphrase",
        "secret",
        "secrets",
        "token",
        "tokens",
        "cookie",
        "cookies",
        "credential",
        "credentials",
        "apikey",
        "authorization",
    };
    std::size_t start = 0;
    const std::size_t len = lower.size();
    while (start < len) {
        while (start < len && (lower[start] == '_' || lower[start] == '-')) {
            ++start;
        }
        std::size_t end = start;
        while (end < len && lower[end] != '_' && lower[end] != '-') {
            ++end;
        }
        if (end > start && forbiddenTokens.contains(std::string_view(lower).substr(start, end - start))) {
            return true;
        }
        start = end;
    }
    std::string normalized = lower;
    std::ranges::replace(normalized, '-', '_');
    static const std::unordered_set<std::string_view> forbiddenCompounds{
        "api_key",
        "private_key",
        "access_key",
        "auth_header",
    };
    for (const std::string_view compound : forbiddenCompounds) {
        if (normalized == compound
            || normalized.starts_with(std::string(compound) + '_')
            || normalized.ends_with('_' + std::string(compound))
            || normalized.find('_' + std::string(compound) + '_') != std::string::npos) {
            return true;
        }
    }
    return false;
}

bool hasOnlyKeys(const Json &obj, const std::unordered_set<std::string_view> &allowed)
{
    if (!obj.is_object()) return false;
    for (auto it = obj.begin(); it != obj.end(); ++it) {
        if (!allowed.contains(it.key())) return false;
    }
    return true;
}

bool fsyncDirectory(const std::string &dirPath)
{
    return muzaiten::native::fsyncDir(std::filesystem::path(dirPath)).has_value();
}

bool isValidKeyToken(std::string_view s) noexcept
{
    if (s.empty() || s.size() > 48) return false;
    for (const char c : s) {
        const bool ok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z')
            || (c >= '0' && c <= '9') || c == '_' || c == '-';
        if (!ok) return false;
    }
    return true;
}

bool isValidChoiceIdToken(std::string_view s) noexcept
{
    if (s.empty() || s.size() > 64) return false;
    const auto isAlnum = [](char c) noexcept {
        return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9');
    };
    if (!isAlnum(s[0])) return false;
    for (std::size_t i = 1; i < s.size(); ++i) {
        const char c = s[i];
        if (!isAlnum(c) && c != '.' && c != '_' && c != '-') return false;
    }
    return true;
}

bool isPathSymlink(const std::filesystem::path &p) noexcept
{
    struct stat st{};
    return ::lstat(p.c_str(), &st) == 0 && S_ISLNK(st.st_mode);
}

} // namespace

std::string typeName(ExtensionSettingType type)
{
    switch (type) {
    case ExtensionSettingType::Bool: return "bool";
    case ExtensionSettingType::Choice: return "choice";
    case ExtensionSettingType::Int: return "int";
    case ExtensionSettingType::Text: return "text";
    }
    return "bool";
}

bool isValidExtensionId(const std::string &extensionId)
{
    if (extensionId.empty() || extensionId.size() > 64) return false;
    const auto isLowerAlnum = [](char c) noexcept {
        return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9');
    };
    if (!isLowerAlnum(extensionId[0])) return false;
    for (std::size_t i = 1; i < extensionId.size(); ++i) {
        const char c = extensionId[i];
        if (!isLowerAlnum(c) && c != '.' && c != '-') return false;
    }
    return true;
}

std::expected<std::vector<ExtensionSettingDefinition>, std::string> parseManifestSettings(const Json &raw)
{
    std::vector<ExtensionSettingDefinition> result;
    if (raw.is_null()) return result;
    if (!raw.is_array()) {
        return std::unexpected(std::string("Extension manifest settings must be an array"));
    }
    if (raw.size() > kMaxFields) {
        return std::unexpected(std::string("Extension manifest declares more than 24 settings"));
    }

    static const std::unordered_set<std::string_view> boolKeys{
        "key", "type", "label", "description", "default",
    };
    static const std::unordered_set<std::string_view> choiceKeys{
        "key", "type", "label", "description", "default", "options",
    };
    static const std::unordered_set<std::string_view> intKeys{
        "key", "type", "label", "description", "default", "min", "max", "step",
    };
    static const std::unordered_set<std::string_view> textKeys{
        "key", "type", "label", "description", "default", "max_length",
    };

    std::unordered_set<std::string> seenKeys;
    result.reserve(raw.size());
    for (const Json &obj : raw) {
        if (!obj.is_object()) {
            return std::unexpected(std::string("Extension setting definition must be an object"));
        }
        const Json *keyVal = muzaiten::native::findField(obj, "key");
        if (keyVal == nullptr || !keyVal->is_string()) {
            return std::unexpected(std::string("Extension setting key must be a string"));
        }
        const std::string &key = keyVal->get_ref<const std::string &>();
        if (key.size() > kKeyMaxLength || !isValidKeyToken(key)) {
            return std::unexpected(std::string("Invalid extension setting key"));
        }
        if (seenKeys.contains(key)) {
            return std::unexpected(std::string("Duplicate extension setting key"));
        }
        if (isForbiddenSecretKey(key)) {
            return std::unexpected(std::string("Secret or credential setting keys are not allowed"));
        }
        seenKeys.insert(key);

        const Json *labelVal = muzaiten::native::findField(obj, "label");
        if (labelVal == nullptr || !labelVal->is_string()
            || !isValidPlainText(labelVal->get_ref<const std::string &>(), kLabelMaxBytes, false)) {
            return std::unexpected(std::string("Invalid extension setting label"));
        }

        std::string description;
        if (const Json *descVal = muzaiten::native::findField(obj, "description"); descVal != nullptr) {
            if (!descVal->is_string()
                || !isValidPlainText(descVal->get_ref<const std::string &>(), kDescriptionMaxBytes, true)) {
                return std::unexpected(std::string("Invalid extension setting description"));
            }
            const std::string &descText = descVal->get_ref<const std::string &>();
            if (!muzaiten::native::trimUnicode(descText).empty()) {
                description = descText;
            }
        }

        const Json *typeVal = muzaiten::native::findField(obj, "type");
        if (typeVal == nullptr || !typeVal->is_string()) {
            return std::unexpected(std::string("Extension setting type must be a string"));
        }
        const std::string &typeStr = typeVal->get_ref<const std::string &>();
        const Json *defaultVal = muzaiten::native::findField(obj, "default");
        if (defaultVal == nullptr) {
            return std::unexpected(std::string("Extension setting requires a default value"));
        }

        ExtensionSettingDefinition def;
        def.key = key;
        def.label = labelVal->get_ref<const std::string &>();
        def.description = std::move(description);

        if (typeStr == "bool") {
            if (!hasOnlyKeys(obj, boolKeys)) {
                return std::unexpected(std::string("Unknown field in boolean extension setting"));
            }
            def.type = ExtensionSettingType::Bool;
            if (!isValidValue(def, *defaultVal, &def.defaultValue)) {
                return std::unexpected(std::string("Invalid default for boolean extension setting"));
            }
        } else if (typeStr == "choice") {
            if (!hasOnlyKeys(obj, choiceKeys)) {
                return std::unexpected(std::string("Unknown field in choice extension setting"));
            }
            def.type = ExtensionSettingType::Choice;
            const Json *optionsVal = muzaiten::native::findField(obj, "options");
            if (optionsVal == nullptr || !optionsVal->is_array()) {
                return std::unexpected(std::string("Choice extension setting requires an options array"));
            }
            if (optionsVal->empty() || optionsVal->size() > kChoiceMaxOptions) {
                return std::unexpected(std::string("Choice extension setting must declare 1 to 24 options"));
            }
            std::unordered_set<std::string> seenOptionIds;
            def.options.reserve(optionsVal->size());
            for (const Json &optObj : *optionsVal) {
                if (!optObj.is_object()) {
                    return std::unexpected(std::string("Choice option must be an object"));
                }
                const Json *optIdVal = muzaiten::native::findField(optObj, "id");
                const Json *optLabelVal = muzaiten::native::findField(optObj, "label");
                if (optObj.size() != 2 || optIdVal == nullptr || optLabelVal == nullptr
                    || !optIdVal->is_string() || !optLabelVal->is_string()) {
                    return std::unexpected(std::string("Choice option must contain only id and label strings"));
                }
                const std::string &optId = optIdVal->get_ref<const std::string &>();
                const std::string &optLabel = optLabelVal->get_ref<const std::string &>();
                if (optId.size() > kChoiceIdMaxLength || !isValidChoiceIdToken(optId)
                    || seenOptionIds.contains(optId)
                    || !isValidPlainText(optLabel, kLabelMaxBytes, false)) {
                    return std::unexpected(std::string("Invalid or duplicate choice option"));
                }
                seenOptionIds.insert(optId);
                def.options.push_back(ExtensionSettingChoice{optId, optLabel});
            }
            if (!isValidValue(def, *defaultVal, &def.defaultValue)) {
                return std::unexpected(std::string("Choice extension setting default must match a declared option id"));
            }
        } else if (typeStr == "int") {
            if (!hasOnlyKeys(obj, intKeys)) {
                return std::unexpected(std::string("Unknown field in integer extension setting"));
            }
            def.type = ExtensionSettingType::Int;
            if (!readExactInt(muzaiten::native::getValue(obj, "min"), def.min)
                || !readExactInt(muzaiten::native::getValue(obj, "max"), def.max)
                || def.min > def.max) {
                return std::unexpected(std::string("Integer extension setting requires valid min and max bounds"));
            }
            if (const Json *stepVal = muzaiten::native::findField(obj, "step"); stepVal != nullptr) {
                if (!readExactInt(*stepVal, def.step) || def.step < 1) {
                    return std::unexpected(std::string("Integer extension setting step must be a positive integer"));
                }
            }
            if (!isValidValue(def, *defaultVal, &def.defaultValue)) {
                return std::unexpected(std::string("Invalid default for integer extension setting"));
            }
        } else if (typeStr == "text") {
            if (!hasOnlyKeys(obj, textKeys)) {
                return std::unexpected(std::string("Unknown field in text extension setting"));
            }
            def.type = ExtensionSettingType::Text;
            if (const Json *maxLenVal = muzaiten::native::findField(obj, "max_length"); maxLenVal != nullptr) {
                if (!readExactInt(*maxLenVal, def.maxLength)
                    || def.maxLength < 1 || def.maxLength > kTextMaxBytes) {
                    return std::unexpected(std::string("Text extension setting max_length must be between 1 and 256"));
                }
            }
            if (!isValidValue(def, *defaultVal, &def.defaultValue)) {
                return std::unexpected(std::string("Invalid default for text extension setting"));
            }
        } else {
            return std::unexpected(std::string("Unsupported extension setting type"));
        }

        result.push_back(std::move(def));
    }

    return result;
}

bool isValidValue(const ExtensionSettingDefinition &definition, const Json &value,
                  Json *canonicalOut)
{
    switch (definition.type) {
    case ExtensionSettingType::Bool:
        if (!value.is_boolean()) return false;
        if (canonicalOut) *canonicalOut = value.get<bool>();
        return true;
    case ExtensionSettingType::Choice: {
        if (!value.is_string()) return false;
        const std::string &id = value.get_ref<const std::string &>();
        const bool found = std::ranges::any_of(definition.options, [&](const ExtensionSettingChoice &choice) {
            return choice.id == id;
        });
        if (!found) return false;
        if (canonicalOut) *canonicalOut = id;
        return true;
    }
    case ExtensionSettingType::Int: {
        int n = 0;
        if (!readExactInt(value, n)) return false;
        if (n < definition.min || n > definition.max) return false;
        const std::int64_t offset = static_cast<std::int64_t>(n) - static_cast<std::int64_t>(definition.min);
        if (definition.step < 1 || (offset % static_cast<std::int64_t>(definition.step)) != 0) return false;
        if (canonicalOut) *canonicalOut = n;
        return true;
    }
    case ExtensionSettingType::Text: {
        if (!value.is_string()) return false;
        const std::string &text = value.get_ref<const std::string &>();
        if (!isValidTextValue(text, definition.maxLength)) return false;
        if (canonicalOut) *canonicalOut = text;
        return true;
    }
    }
    return false;
}

std::expected<Json, std::string> validateUpdate(const std::vector<ExtensionSettingDefinition> &schema,
                                                const Json &updates)
{
    Json canonical = Json::object();
    if (!updates.is_object()) {
        return canonical;
    }
    for (auto it = updates.begin(); it != updates.end(); ++it) {
        const std::string &key = it.key();
        const auto found = std::ranges::find(schema, key, &ExtensionSettingDefinition::key);
        if (found == schema.end()) {
            return std::unexpected("Unknown extension setting key: " + key);
        }
        Json normalized;
        if (!isValidValue(*found, it.value(), &normalized)) {
            return std::unexpected("Invalid value for extension setting: " + key);
        }
        canonical[found->key] = std::move(normalized);
    }
    return canonical;
}

Json effectiveValues(const std::vector<ExtensionSettingDefinition> &schema, const Json &stored)
{
    Json effective = Json::object();
    for (const ExtensionSettingDefinition &def : schema) {
        Json normalized;
        if (const Json *existing = muzaiten::native::findField(stored, def.key);
            existing != nullptr && isValidValue(def, *existing, &normalized)) {
            effective[def.key] = std::move(normalized);
        } else {
            effective[def.key] = def.defaultValue;
        }
    }
    return effective;
}

Json mergeStoredValues(const std::vector<ExtensionSettingDefinition> &schema,
                       const Json &existingStored,
                       const Json &validatedUpdates)
{
    Json merged = Json::object();
    for (const ExtensionSettingDefinition &def : schema) {
        Json normalized;
        if (const Json *existing = muzaiten::native::findField(existingStored, def.key);
            existing != nullptr && isValidValue(def, *existing, &normalized)) {
            merged[def.key] = std::move(normalized);
        }
    }
    if (validatedUpdates.is_object()) {
        for (auto it = validatedUpdates.begin(); it != validatedUpdates.end(); ++it) {
            merged[it.key()] = it.value();
        }
    }
    return merged;
}

Json schemaToJson(const std::vector<ExtensionSettingDefinition> &schema)
{
    Json out = Json::array();
    for (const ExtensionSettingDefinition &def : schema) {
        Json item{
            {"key", def.key},
            {"type", typeName(def.type)},
            {"label", def.label},
            {"default", def.defaultValue},
        };
        if (!def.description.empty()) {
            item["description"] = def.description;
        }
        switch (def.type) {
        case ExtensionSettingType::Bool:
            break;
        case ExtensionSettingType::Choice: {
            Json opts = Json::array();
            for (const ExtensionSettingChoice &choice : def.options) {
                opts.push_back(Json{
                    {"id", choice.id},
                    {"label", choice.label},
                });
            }
            item["options"] = std::move(opts);
            break;
        }
        case ExtensionSettingType::Int:
            item["min"] = def.min;
            item["max"] = def.max;
            item["step"] = def.step;
            break;
        case ExtensionSettingType::Text:
            item["max_length"] = def.maxLength;
            break;
        }
        out.push_back(std::move(item));
    }
    return out;
}

std::string storeFilePath(const std::string &settingsDir, const std::string &extensionId)
{
    if (settingsDir.empty() || !isValidExtensionId(extensionId)) return {};
    const auto p = std::filesystem::path(settingsDir) / (extensionId + ".json");
    return p.string();
}

Json loadStoredValues(const std::string &settingsDir, const std::string &extensionId)
{
    const std::string path = storeFilePath(settingsDir, extensionId);
    if (path.empty()) return Json::object();
    const std::filesystem::path dirFs(settingsDir);
    if (isPathSymlink(dirFs)) return Json::object();
    const std::filesystem::path fileFs(path);
    struct stat st{};
    if (::lstat(fileFs.c_str(), &st) != 0 || !S_ISREG(st.st_mode) || st.st_size > kMaxStoreFileBytes) {
        return Json::object();
    }
    auto content = muzaiten::native::readFileText(fileFs, static_cast<size_t>(kMaxStoreFileBytes));
    if (!content || !muzaiten::native::isValidUtf8(*content)) return Json::object();
    auto parsed = muzaiten::native::parseJson(*content);
    if (!parsed || !parsed->is_object()) return Json::object();
    const Json &root = *parsed;
    const Json *values = muzaiten::native::getObject(root, "values");
    if (muzaiten::native::getString(root, "format") != kStoreFormat
        || muzaiten::native::getString(root, "extension_id") != extensionId
        || values == nullptr) {
        return Json::object();
    }
    return *values;
}

bool saveStoredValues(const std::string &settingsDir, const std::string &extensionId,
                      const Json &values, std::string *errorOut)
{
    const auto fail = [errorOut](const std::string &message) {
        if (errorOut) *errorOut = message;
        return false;
    };
    const std::string path = storeFilePath(settingsDir, extensionId);
    if (path.empty()) return fail("Invalid extension settings path");
    const std::filesystem::path dirFs(settingsDir);
    if (isPathSymlink(dirFs)) return fail("Refusing symlinked extension settings directory");
    if (!muzaiten::native::ensurePrivateDir(dirFs)) {
        return fail("Cannot create extension settings directory");
    }
    const std::filesystem::path fileFs(path);
    struct stat st{};
    if (::lstat(fileFs.c_str(), &st) == 0 && !S_ISREG(st.st_mode)) {
        return fail("Refusing non-regular extension settings file");
    }

    const Json payload{
        {"format", kStoreFormat},
        {"extension_id", extensionId},
        {"values", values.is_object() ? values : Json::object()},
    };
    const std::string bytes = muzaiten::native::dumpJson(payload);
    if (!muzaiten::native::atomicWriteFile(fileFs, std::string_view(bytes), 0600)) {
        return fail("Cannot atomically commit extension settings file");
    }
    return true;
}

bool resetStoredValues(const std::string &settingsDir, const std::string &extensionId, std::string *errorOut)
{
    const auto fail = [errorOut](const std::string &message) {
        if (errorOut) *errorOut = message;
        return false;
    };
    const std::string path = storeFilePath(settingsDir, extensionId);
    if (path.empty()) return fail("Invalid extension settings path");
    const std::filesystem::path dirFs(settingsDir);
    if (isPathSymlink(dirFs)) return fail("Refusing symlinked extension settings directory");
    const std::filesystem::path fileFs(path);
    struct stat st{};
    if (::lstat(fileFs.c_str(), &st) != 0) {
        if (errno == ENOENT) return true;
        return fail("Cannot remove extension settings file");
    }
    if (S_ISLNK(st.st_mode)) return fail("Refusing symlinked extension settings file");
    if (!S_ISREG(st.st_mode)) return fail("Refusing non-regular extension settings file");
    if (::unlink(fileFs.c_str()) != 0) {
        return fail("Cannot remove extension settings file");
    }
    if (!fsyncDirectory(settingsDir)) {
        return fail("Cannot sync extension settings directory");
    }
    return true;
}

} // namespace ExtensionSettings

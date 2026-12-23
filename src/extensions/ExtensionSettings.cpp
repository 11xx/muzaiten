#include "extensions/ExtensionSettings.h"

#include "runtime/JsonQt.h"
#include "native/Fs.h"
#include "native/Utf8.h"

#include <QSet>
#include <QStringList>

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <limits>
#include <string>
#include <string_view>
#include <utility>

#ifdef Q_OS_UNIX
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace ExtensionSettings {

namespace {

using muzaiten::native::Json;
namespace jsonqt = muzaiten::jsonqt;

constexpr auto kStoreFormat = "muzaiten-extension-settings/1";

bool readExactInt(const Json &value, int &out)
{
    if (!value.is_number()) return false;
    const auto parsed = muzaiten::native::getInt(value);
    if (!parsed.has_value()) return false;
    out = *parsed;
    return true;
}

bool hasDisallowedChars(const QString &text)
{
    if (!text.isValidUtf16() || text.contains(QChar::Null)) return true;
    return std::ranges::any_of(text, [](QChar character) {
        return character.category() == QChar::Other_Control
            || character.category() == QChar::Separator_Line
            || character.category() == QChar::Separator_Paragraph;
    });
}

bool isValidPlainText(const QString &text, qsizetype maxBytes, bool allowEmpty)
{
    if (!allowEmpty && text.trimmed().isEmpty()) return false;
    if (text.toUtf8().size() > maxBytes) return false;
    return !hasDisallowedChars(text);
}

bool isValidTextValue(const QString &text, int maxUtf8Bytes)
{
    if (hasDisallowedChars(text)) return false;
    return text.toUtf8().size() <= static_cast<qsizetype>(maxUtf8Bytes);
}

bool isForbiddenSecretKey(const QString &key)
{
    const QString lower = key.toLower();
    static const QSet<QString> forbiddenTokens{
        QStringLiteral("password"),
        QStringLiteral("passwd"),
        QStringLiteral("passphrase"),
        QStringLiteral("secret"),
        QStringLiteral("secrets"),
        QStringLiteral("token"),
        QStringLiteral("tokens"),
        QStringLiteral("cookie"),
        QStringLiteral("cookies"),
        QStringLiteral("credential"),
        QStringLiteral("credentials"),
        QStringLiteral("apikey"),
        QStringLiteral("authorization"),
    };
    qsizetype start = 0;
    const qsizetype len = lower.size();
    while (start < len) {
        while (start < len && (lower[start] == QLatin1Char('_') || lower[start] == QLatin1Char('-'))) {
            ++start;
        }
        qsizetype end = start;
        while (end < len && lower[end] != QLatin1Char('_') && lower[end] != QLatin1Char('-')) {
            ++end;
        }
        if (end > start && forbiddenTokens.contains(lower.mid(start, end - start))) {
            return true;
        }
        start = end;
    }
    QString normalized = lower;
    normalized.replace(QLatin1Char('-'), QLatin1Char('_'));
    static const QSet<QString> forbiddenCompounds{
        QStringLiteral("api_key"),
        QStringLiteral("private_key"),
        QStringLiteral("access_key"),
        QStringLiteral("auth_header"),
    };
    for (const QString &compound : forbiddenCompounds) {
        if (normalized == compound
            || normalized.startsWith(compound + QLatin1Char('_'))
            || normalized.endsWith(QLatin1Char('_') + compound)
            || normalized.contains(QLatin1Char('_') + compound + QLatin1Char('_'))) {
            return true;
        }
    }
    return false;
}

bool hasOnlyKeys(const Json &obj, const QSet<QString> &allowed)
{
    if (!obj.is_object()) return false;
    for (auto it = obj.begin(); it != obj.end(); ++it) {
        if (!allowed.contains(QString::fromStdString(it.key()))) return false;
    }
    return true;
}

bool fsyncDirectory(const QString &dirPath)
{
    return muzaiten::native::fsyncDir(std::filesystem::path(dirPath.toStdString())).has_value();
}

bool isValidKeyToken(QStringView s) noexcept
{
    if (s.isEmpty() || s.size() > 48) return false;
    for (const QChar c : s) {
        const char16_t u = c.unicode();
        const bool ok = (u >= u'A' && u <= u'Z') || (u >= u'a' && u <= u'z')
            || (u >= u'0' && u <= u'9') || u == u'_' || u == u'-';
        if (!ok) return false;
    }
    return true;
}

bool isValidChoiceIdToken(QStringView s) noexcept
{
    if (s.isEmpty() || s.size() > 64) return false;
    const auto isAlnum = [](char16_t u) noexcept {
        return (u >= u'A' && u <= u'Z') || (u >= u'a' && u <= u'z') || (u >= u'0' && u <= u'9');
    };
    if (!isAlnum(s[0].unicode())) return false;
    for (qsizetype i = 1; i < s.size(); ++i) {
        const char16_t u = s[i].unicode();
        if (!isAlnum(u) && u != u'.' && u != u'_' && u != u'-') return false;
    }
    return true;
}

bool isPathSymlink(const std::filesystem::path &p) noexcept
{
    struct stat st{};
    return ::lstat(p.c_str(), &st) == 0 && S_ISLNK(st.st_mode);
}

} // namespace

QString typeName(ExtensionSettingType type)
{
    switch (type) {
    case ExtensionSettingType::Bool: return QStringLiteral("bool");
    case ExtensionSettingType::Choice: return QStringLiteral("choice");
    case ExtensionSettingType::Int: return QStringLiteral("int");
    case ExtensionSettingType::Text: return QStringLiteral("text");
    }
    return QStringLiteral("bool");
}

bool isValidExtensionId(const QString &extensionId)
{
    if (extensionId.isEmpty() || extensionId.size() > 64) return false;
    const auto isLowerAlnum = [](char16_t u) noexcept {
        return (u >= u'a' && u <= u'z') || (u >= u'0' && u <= u'9');
    };
    if (!isLowerAlnum(extensionId[0].unicode())) return false;
    for (qsizetype i = 1; i < extensionId.size(); ++i) {
        const char16_t u = extensionId[i].unicode();
        if (!isLowerAlnum(u) && u != u'.' && u != u'-') return false;
    }
    return true;
}

std::expected<QVector<ExtensionSettingDefinition>, QString> parseManifestSettings(const Json &raw)
{
    QVector<ExtensionSettingDefinition> result;
    if (raw.is_null()) return result;
    if (!raw.is_array()) {
        return std::unexpected(QStringLiteral("Extension manifest settings must be an array"));
    }
    if (static_cast<qsizetype>(raw.size()) > kMaxFields) {
        return std::unexpected(QStringLiteral("Extension manifest declares more than 24 settings"));
    }

    static const QSet<QString> boolKeys{
        QStringLiteral("key"), QStringLiteral("type"), QStringLiteral("label"),
        QStringLiteral("description"), QStringLiteral("default"),
    };
    static const QSet<QString> choiceKeys{
        QStringLiteral("key"), QStringLiteral("type"), QStringLiteral("label"),
        QStringLiteral("description"), QStringLiteral("default"), QStringLiteral("options"),
    };
    static const QSet<QString> intKeys{
        QStringLiteral("key"), QStringLiteral("type"), QStringLiteral("label"),
        QStringLiteral("description"), QStringLiteral("default"),
        QStringLiteral("min"), QStringLiteral("max"), QStringLiteral("step"),
    };
    static const QSet<QString> textKeys{
        QStringLiteral("key"), QStringLiteral("type"), QStringLiteral("label"),
        QStringLiteral("description"), QStringLiteral("default"), QStringLiteral("max_length"),
    };

    QSet<QString> seenKeys;
    result.reserve(static_cast<qsizetype>(raw.size()));
    for (const Json &obj : raw) {
        if (!obj.is_object()) {
            return std::unexpected(QStringLiteral("Extension setting definition must be an object"));
        }
        const Json *keyVal = muzaiten::native::findField(obj, "key");
        if (keyVal == nullptr || !keyVal->is_string()) {
            return std::unexpected(QStringLiteral("Extension setting key must be a string"));
        }
        const QString key = jsonqt::qstrVal(*keyVal);
        if (key.size() > kKeyMaxLength || !isValidKeyToken(key)) {
            return std::unexpected(QStringLiteral("Invalid extension setting key"));
        }
        if (seenKeys.contains(key)) {
            return std::unexpected(QStringLiteral("Duplicate extension setting key"));
        }
        if (isForbiddenSecretKey(key)) {
            return std::unexpected(QStringLiteral("Secret or credential setting keys are not allowed"));
        }
        seenKeys.insert(key);

        const Json *labelVal = muzaiten::native::findField(obj, "label");
        if (labelVal == nullptr || !labelVal->is_string() || !isValidPlainText(jsonqt::qstrVal(*labelVal), kLabelMaxBytes, false)) {
            return std::unexpected(QStringLiteral("Invalid extension setting label"));
        }

        QString description;
        if (const Json *descVal = muzaiten::native::findField(obj, "description"); descVal != nullptr) {
            const QString descText = jsonqt::qstrVal(*descVal);
            if (!descVal->is_string() || !isValidPlainText(descText, kDescriptionMaxBytes, true)) {
                return std::unexpected(QStringLiteral("Invalid extension setting description"));
            }
            if (!descText.trimmed().isEmpty()) {
                description = descText;
            }
        }

        const Json *typeVal = muzaiten::native::findField(obj, "type");
        if (typeVal == nullptr || !typeVal->is_string()) {
            return std::unexpected(QStringLiteral("Extension setting type must be a string"));
        }
        const QString typeStr = jsonqt::qstrVal(*typeVal);
        const Json *defaultVal = muzaiten::native::findField(obj, "default");
        if (defaultVal == nullptr) {
            return std::unexpected(QStringLiteral("Extension setting requires a default value"));
        }

        ExtensionSettingDefinition def;
        def.key = key;
        def.label = jsonqt::qstrVal(*labelVal);
        def.description = std::move(description);

        if (typeStr == QLatin1String("bool")) {
            if (!hasOnlyKeys(obj, boolKeys)) {
                return std::unexpected(QStringLiteral("Unknown field in boolean extension setting"));
            }
            def.type = ExtensionSettingType::Bool;
            if (!isValidValue(def, *defaultVal, &def.defaultValue)) {
                return std::unexpected(QStringLiteral("Invalid default for boolean extension setting"));
            }
        } else if (typeStr == QLatin1String("choice")) {
            if (!hasOnlyKeys(obj, choiceKeys)) {
                return std::unexpected(QStringLiteral("Unknown field in choice extension setting"));
            }
            def.type = ExtensionSettingType::Choice;
            const Json *optionsVal = muzaiten::native::findField(obj, "options");
            if (optionsVal == nullptr || !optionsVal->is_array()) {
                return std::unexpected(QStringLiteral("Choice extension setting requires an options array"));
            }
            if (optionsVal->empty() || static_cast<qsizetype>(optionsVal->size()) > kChoiceMaxOptions) {
                return std::unexpected(QStringLiteral("Choice extension setting must declare 1 to 24 options"));
            }
            QSet<QString> seenOptionIds;
            def.options.reserve(static_cast<qsizetype>(optionsVal->size()));
            for (const Json &optObj : *optionsVal) {
                if (!optObj.is_object()) {
                    return std::unexpected(QStringLiteral("Choice option must be an object"));
                }
                const Json *optIdVal = muzaiten::native::findField(optObj, "id");
                const Json *optLabelVal = muzaiten::native::findField(optObj, "label");
                if (optObj.size() != 2 || optIdVal == nullptr || optLabelVal == nullptr
                    || !optIdVal->is_string() || !optLabelVal->is_string()) {
                    return std::unexpected(QStringLiteral("Choice option must contain only id and label strings"));
                }
                const QString optId = jsonqt::qstrVal(*optIdVal);
                const QString optLabel = jsonqt::qstrVal(*optLabelVal);
                if (optId.size() > kChoiceIdMaxLength || !isValidChoiceIdToken(optId)
                    || seenOptionIds.contains(optId)
                    || !isValidPlainText(optLabel, kLabelMaxBytes, false)) {
                    return std::unexpected(QStringLiteral("Invalid or duplicate choice option"));
                }
                seenOptionIds.insert(optId);
                def.options.append(ExtensionSettingChoice{optId, optLabel});
            }
            if (!isValidValue(def, *defaultVal, &def.defaultValue)) {
                return std::unexpected(QStringLiteral("Choice extension setting default must match a declared option id"));
            }
        } else if (typeStr == QLatin1String("int")) {
            if (!hasOnlyKeys(obj, intKeys)) {
                return std::unexpected(QStringLiteral("Unknown field in integer extension setting"));
            }
            def.type = ExtensionSettingType::Int;
            if (!readExactInt(jsonqt::fieldValue(obj, "min"), def.min)
                || !readExactInt(jsonqt::fieldValue(obj, "max"), def.max)
                || def.min > def.max) {
                return std::unexpected(QStringLiteral("Integer extension setting requires valid min and max bounds"));
            }
            if (const Json *stepVal = muzaiten::native::findField(obj, "step"); stepVal != nullptr) {
                if (!readExactInt(*stepVal, def.step) || def.step < 1) {
                    return std::unexpected(QStringLiteral("Integer extension setting step must be a positive integer"));
                }
            }
            if (!isValidValue(def, *defaultVal, &def.defaultValue)) {
                return std::unexpected(QStringLiteral("Invalid default for integer extension setting"));
            }
        } else if (typeStr == QLatin1String("text")) {
            if (!hasOnlyKeys(obj, textKeys)) {
                return std::unexpected(QStringLiteral("Unknown field in text extension setting"));
            }
            def.type = ExtensionSettingType::Text;
            if (const Json *maxLenVal = muzaiten::native::findField(obj, "max_length"); maxLenVal != nullptr) {
                if (!readExactInt(*maxLenVal, def.maxLength)
                    || def.maxLength < 1 || def.maxLength > kTextMaxBytes) {
                    return std::unexpected(QStringLiteral("Text extension setting max_length must be between 1 and 256"));
                }
            }
            if (!isValidValue(def, *defaultVal, &def.defaultValue)) {
                return std::unexpected(QStringLiteral("Invalid default for text extension setting"));
            }
        } else {
            return std::unexpected(QStringLiteral("Unsupported extension setting type"));
        }

        result.append(std::move(def));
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
        const QString id = jsonqt::qstrVal(value);
        const bool found = std::ranges::any_of(definition.options, [&](const ExtensionSettingChoice &choice) {
            return choice.id == id;
        });
        if (!found) return false;
        if (canonicalOut) *canonicalOut = jsonqt::jstr(id);
        return true;
    }
    case ExtensionSettingType::Int: {
        int n = 0;
        if (!readExactInt(value, n)) return false;
        if (n < definition.min || n > definition.max) return false;
        const qint64 offset = static_cast<qint64>(n) - static_cast<qint64>(definition.min);
        if (definition.step < 1 || (offset % static_cast<qint64>(definition.step)) != 0) return false;
        if (canonicalOut) *canonicalOut = n;
        return true;
    }
    case ExtensionSettingType::Text: {
        if (!value.is_string()) return false;
        const QString text = jsonqt::qstrVal(value);
        if (!isValidTextValue(text, definition.maxLength)) return false;
        if (canonicalOut) *canonicalOut = jsonqt::jstr(text);
        return true;
    }
    }
    return false;
}

std::expected<Json, QString> validateUpdate(const QVector<ExtensionSettingDefinition> &schema,
                                            const Json &updates)
{
    Json canonical = Json::object();
    if (!updates.is_object()) {
        return canonical;
    }
    for (auto it = updates.begin(); it != updates.end(); ++it) {
        const QString key = QString::fromStdString(it.key());
        const auto found = std::ranges::find(schema, key, &ExtensionSettingDefinition::key);
        if (found == schema.end()) {
            return std::unexpected(QStringLiteral("Unknown extension setting key: %1").arg(key));
        }
        Json normalized;
        if (!isValidValue(*found, it.value(), &normalized)) {
            return std::unexpected(QStringLiteral("Invalid value for extension setting: %1").arg(key));
        }
        canonical[jsonqt::jstr(found->key)] = std::move(normalized);
    }
    return canonical;
}

Json effectiveValues(const QVector<ExtensionSettingDefinition> &schema, const Json &stored)
{
    Json effective = Json::object();
    for (const ExtensionSettingDefinition &def : schema) {
        const std::string key = jsonqt::jstr(def.key);
        Json normalized;
        if (const Json *existing = muzaiten::native::findField(stored, key);
            existing != nullptr && isValidValue(def, *existing, &normalized)) {
            effective[key] = std::move(normalized);
        } else {
            effective[key] = def.defaultValue;
        }
    }
    return effective;
}

Json mergeStoredValues(const QVector<ExtensionSettingDefinition> &schema,
                       const Json &existingStored,
                       const Json &validatedUpdates)
{
    Json merged = Json::object();
    for (const ExtensionSettingDefinition &def : schema) {
        const std::string key = jsonqt::jstr(def.key);
        Json normalized;
        if (const Json *existing = muzaiten::native::findField(existingStored, key);
            existing != nullptr && isValidValue(def, *existing, &normalized)) {
            merged[key] = std::move(normalized);
        }
    }
    if (validatedUpdates.is_object()) {
        for (auto it = validatedUpdates.begin(); it != validatedUpdates.end(); ++it) {
            merged[it.key()] = it.value();
        }
    }
    return merged;
}

Json schemaToJson(const QVector<ExtensionSettingDefinition> &schema)
{
    Json out = Json::array();
    for (const ExtensionSettingDefinition &def : schema) {
        Json item{
            {"key", jsonqt::jstr(def.key)},
            {"type", jsonqt::jstr(typeName(def.type))},
            {"label", jsonqt::jstr(def.label)},
            {"default", def.defaultValue},
        };
        if (!def.description.isEmpty()) {
            item["description"] = jsonqt::jstr(def.description);
        }
        switch (def.type) {
        case ExtensionSettingType::Bool:
            break;
        case ExtensionSettingType::Choice: {
            Json opts = Json::array();
            for (const ExtensionSettingChoice &choice : def.options) {
                opts.push_back(Json{
                    {"id", jsonqt::jstr(choice.id)},
                    {"label", jsonqt::jstr(choice.label)},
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

QString storeFilePath(const QString &settingsDir, const QString &extensionId)
{
    if (settingsDir.isEmpty() || !isValidExtensionId(extensionId)) return {};
    const auto p = std::filesystem::path(settingsDir.toStdString()) / (extensionId.toStdString() + ".json");
    return QString::fromStdString(p.string());
}

Json loadStoredValues(const QString &settingsDir, const QString &extensionId)
{
    const QString path = storeFilePath(settingsDir, extensionId);
    if (path.isEmpty()) return Json::object();
    const std::filesystem::path dirFs(settingsDir.toStdString());
    if (isPathSymlink(dirFs)) return Json::object();
    const std::filesystem::path fileFs(path.toStdString());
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
        || jsonqt::qstr(root, "extension_id") != extensionId
        || values == nullptr) {
        return Json::object();
    }
    return *values;
}

bool saveStoredValues(const QString &settingsDir, const QString &extensionId,
                      const Json &values, QString *errorOut)
{
    const auto fail = [errorOut](const QString &message) {
        if (errorOut) *errorOut = message;
        return false;
    };
    const QString path = storeFilePath(settingsDir, extensionId);
    if (path.isEmpty()) return fail(QStringLiteral("Invalid extension settings path"));
    const std::filesystem::path dirFs(settingsDir.toStdString());
    if (isPathSymlink(dirFs)) return fail(QStringLiteral("Refusing symlinked extension settings directory"));
    if (!muzaiten::native::ensurePrivateDir(dirFs)) {
        return fail(QStringLiteral("Cannot create extension settings directory"));
    }
    const std::filesystem::path fileFs(path.toStdString());
    struct stat st{};
    if (::lstat(fileFs.c_str(), &st) == 0 && !S_ISREG(st.st_mode)) {
        return fail(QStringLiteral("Refusing non-regular extension settings file"));
    }

    const Json payload{
        {"format", kStoreFormat},
        {"extension_id", jsonqt::jstr(extensionId)},
        {"values", values.is_object() ? values : Json::object()},
    };
    const std::string bytes = muzaiten::native::dumpJson(payload);
    if (!muzaiten::native::atomicWriteFile(fileFs, std::string_view(bytes), 0600)) {
        return fail(QStringLiteral("Cannot atomically commit extension settings file"));
    }
    return true;
}

bool resetStoredValues(const QString &settingsDir, const QString &extensionId, QString *errorOut)
{
    const auto fail = [errorOut](const QString &message) {
        if (errorOut) *errorOut = message;
        return false;
    };
    const QString path = storeFilePath(settingsDir, extensionId);
    if (path.isEmpty()) return fail(QStringLiteral("Invalid extension settings path"));
    const std::filesystem::path dirFs(settingsDir.toStdString());
    if (isPathSymlink(dirFs)) return fail(QStringLiteral("Refusing symlinked extension settings directory"));
    const std::filesystem::path fileFs(path.toStdString());
    struct stat st{};
    if (::lstat(fileFs.c_str(), &st) != 0) {
        if (errno == ENOENT) return true;
        return fail(QStringLiteral("Cannot remove extension settings file"));
    }
    if (S_ISLNK(st.st_mode)) return fail(QStringLiteral("Refusing symlinked extension settings file"));
    if (!S_ISREG(st.st_mode)) return fail(QStringLiteral("Refusing non-regular extension settings file"));
    if (::unlink(fileFs.c_str()) != 0) {
        return fail(QStringLiteral("Cannot remove extension settings file"));
    }
    if (!fsyncDirectory(settingsDir)) {
        return fail(QStringLiteral("Cannot sync extension settings directory"));
    }
    return true;
}

} // namespace ExtensionSettings

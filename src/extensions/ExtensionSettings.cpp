#include "extensions/ExtensionSettings.h"

#include "native/Fs.h"
#include "native/Utf8.h"

#include <QJsonDocument>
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

constexpr auto kStoreFormat = "muzaiten-extension-settings/1";

bool readExactInt(const QJsonValue &value, int &out)
{
    if (!value.isDouble()) return false;
    const double raw = value.toDouble();
    if (!std::isfinite(raw)) return false;
    const qint64 integer = value.toInteger(std::numeric_limits<qint64>::min());
    if (static_cast<double>(integer) != raw) return false;
    if (integer < static_cast<qint64>(std::numeric_limits<int>::min())
        || integer > static_cast<qint64>(std::numeric_limits<int>::max())) {
        return false;
    }
    out = static_cast<int>(integer);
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

bool hasOnlyKeys(const QJsonObject &obj, const QSet<QString> &allowed)
{
    for (auto it = obj.constBegin(); it != obj.constEnd(); ++it) {
        if (!allowed.contains(it.key())) return false;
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

std::expected<QVector<ExtensionSettingDefinition>, QString> parseManifestSettings(const QJsonValue &raw)
{
    QVector<ExtensionSettingDefinition> result;
    if (raw.isUndefined()) return result;
    if (!raw.isArray()) {
        return std::unexpected(QStringLiteral("Extension manifest settings must be an array"));
    }
    const QJsonArray array = raw.toArray();
    if (array.size() > kMaxFields) {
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
    result.reserve(array.size());
    for (const QJsonValue &entryValue : array) {
        if (!entryValue.isObject()) {
            return std::unexpected(QStringLiteral("Extension setting definition must be an object"));
        }
        const QJsonObject obj = entryValue.toObject();
        const QJsonValue keyVal = obj.value(QStringLiteral("key"));
        if (!keyVal.isString()) {
            return std::unexpected(QStringLiteral("Extension setting key must be a string"));
        }
        const QString key = keyVal.toString();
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

        const QJsonValue labelVal = obj.value(QStringLiteral("label"));
        if (!labelVal.isString() || !isValidPlainText(labelVal.toString(), kLabelMaxBytes, false)) {
            return std::unexpected(QStringLiteral("Invalid extension setting label"));
        }

        QString description;
        const QJsonValue descVal = obj.value(QStringLiteral("description"));
        if (!descVal.isUndefined()) {
            if (!descVal.isString() || !isValidPlainText(descVal.toString(), kDescriptionMaxBytes, true)) {
                return std::unexpected(QStringLiteral("Invalid extension setting description"));
            }
            if (!descVal.toString().trimmed().isEmpty()) {
                description = descVal.toString();
            }
        }

        const QJsonValue typeVal = obj.value(QStringLiteral("type"));
        if (!typeVal.isString()) {
            return std::unexpected(QStringLiteral("Extension setting type must be a string"));
        }
        const QString typeStr = typeVal.toString();
        const QJsonValue defaultVal = obj.value(QStringLiteral("default"));
        if (defaultVal.isUndefined()) {
            return std::unexpected(QStringLiteral("Extension setting requires a default value"));
        }

        ExtensionSettingDefinition def;
        def.key = key;
        def.label = labelVal.toString();
        def.description = std::move(description);

        if (typeStr == QLatin1String("bool")) {
            if (!hasOnlyKeys(obj, boolKeys)) {
                return std::unexpected(QStringLiteral("Unknown field in boolean extension setting"));
            }
            def.type = ExtensionSettingType::Bool;
            if (!isValidValue(def, defaultVal, &def.defaultValue)) {
                return std::unexpected(QStringLiteral("Invalid default for boolean extension setting"));
            }
        } else if (typeStr == QLatin1String("choice")) {
            if (!hasOnlyKeys(obj, choiceKeys)) {
                return std::unexpected(QStringLiteral("Unknown field in choice extension setting"));
            }
            def.type = ExtensionSettingType::Choice;
            const QJsonValue optionsVal = obj.value(QStringLiteral("options"));
            if (!optionsVal.isArray()) {
                return std::unexpected(QStringLiteral("Choice extension setting requires an options array"));
            }
            const QJsonArray optionsArr = optionsVal.toArray();
            if (optionsArr.isEmpty() || optionsArr.size() > kChoiceMaxOptions) {
                return std::unexpected(QStringLiteral("Choice extension setting must declare 1 to 24 options"));
            }
            QSet<QString> seenOptionIds;
            def.options.reserve(optionsArr.size());
            for (const QJsonValue &optVal : optionsArr) {
                if (!optVal.isObject()) {
                    return std::unexpected(QStringLiteral("Choice option must be an object"));
                }
                const QJsonObject optObj = optVal.toObject();
                const QJsonValue optIdVal = optObj.value(QStringLiteral("id"));
                const QJsonValue optLabelVal = optObj.value(QStringLiteral("label"));
                if (optObj.size() != 2 || !optIdVal.isString() || !optLabelVal.isString()) {
                    return std::unexpected(QStringLiteral("Choice option must contain only id and label strings"));
                }
                const QString optId = optIdVal.toString();
                const QString optLabel = optLabelVal.toString();
                if (optId.size() > kChoiceIdMaxLength || !isValidChoiceIdToken(optId)
                    || seenOptionIds.contains(optId)
                    || !isValidPlainText(optLabel, kLabelMaxBytes, false)) {
                    return std::unexpected(QStringLiteral("Invalid or duplicate choice option"));
                }
                seenOptionIds.insert(optId);
                def.options.append(ExtensionSettingChoice{optId, optLabel});
            }
            if (!isValidValue(def, defaultVal, &def.defaultValue)) {
                return std::unexpected(QStringLiteral("Choice extension setting default must match a declared option id"));
            }
        } else if (typeStr == QLatin1String("int")) {
            if (!hasOnlyKeys(obj, intKeys)) {
                return std::unexpected(QStringLiteral("Unknown field in integer extension setting"));
            }
            def.type = ExtensionSettingType::Int;
            if (!readExactInt(obj.value(QStringLiteral("min")), def.min)
                || !readExactInt(obj.value(QStringLiteral("max")), def.max)
                || def.min > def.max) {
                return std::unexpected(QStringLiteral("Integer extension setting requires valid min and max bounds"));
            }
            const QJsonValue stepVal = obj.value(QStringLiteral("step"));
            if (!stepVal.isUndefined()) {
                if (!readExactInt(stepVal, def.step) || def.step < 1) {
                    return std::unexpected(QStringLiteral("Integer extension setting step must be a positive integer"));
                }
            }
            if (!isValidValue(def, defaultVal, &def.defaultValue)) {
                return std::unexpected(QStringLiteral("Invalid default for integer extension setting"));
            }
        } else if (typeStr == QLatin1String("text")) {
            if (!hasOnlyKeys(obj, textKeys)) {
                return std::unexpected(QStringLiteral("Unknown field in text extension setting"));
            }
            def.type = ExtensionSettingType::Text;
            const QJsonValue maxLenVal = obj.value(QStringLiteral("max_length"));
            if (!maxLenVal.isUndefined()) {
                if (!readExactInt(maxLenVal, def.maxLength)
                    || def.maxLength < 1 || def.maxLength > kTextMaxBytes) {
                    return std::unexpected(QStringLiteral("Text extension setting max_length must be between 1 and 256"));
                }
            }
            if (!isValidValue(def, defaultVal, &def.defaultValue)) {
                return std::unexpected(QStringLiteral("Invalid default for text extension setting"));
            }
        } else {
            return std::unexpected(QStringLiteral("Unsupported extension setting type"));
        }

        result.append(std::move(def));
    }

    return result;
}

bool isValidValue(const ExtensionSettingDefinition &definition, const QJsonValue &value,
                  QJsonValue *canonicalOut)
{
    switch (definition.type) {
    case ExtensionSettingType::Bool:
        if (!value.isBool()) return false;
        if (canonicalOut) *canonicalOut = QJsonValue(value.toBool());
        return true;
    case ExtensionSettingType::Choice: {
        if (!value.isString()) return false;
        const QString id = value.toString();
        const bool found = std::ranges::any_of(definition.options, [&](const ExtensionSettingChoice &choice) {
            return choice.id == id;
        });
        if (!found) return false;
        if (canonicalOut) *canonicalOut = QJsonValue(id);
        return true;
    }
    case ExtensionSettingType::Int: {
        int n = 0;
        if (!readExactInt(value, n)) return false;
        if (n < definition.min || n > definition.max) return false;
        const qint64 offset = static_cast<qint64>(n) - static_cast<qint64>(definition.min);
        if (definition.step < 1 || (offset % static_cast<qint64>(definition.step)) != 0) return false;
        if (canonicalOut) *canonicalOut = QJsonValue(n);
        return true;
    }
    case ExtensionSettingType::Text: {
        if (!value.isString()) return false;
        const QString text = value.toString();
        if (!isValidTextValue(text, definition.maxLength)) return false;
        if (canonicalOut) *canonicalOut = QJsonValue(text);
        return true;
    }
    }
    return false;
}

std::expected<QJsonObject, QString> validateUpdate(const QVector<ExtensionSettingDefinition> &schema,
                                                   const QJsonObject &updates)
{
    QJsonObject canonical;
    for (auto it = updates.constBegin(); it != updates.constEnd(); ++it) {
        const auto found = std::ranges::find(schema, it.key(), &ExtensionSettingDefinition::key);
        if (found == schema.end()) {
            return std::unexpected(QStringLiteral("Unknown extension setting key: %1").arg(it.key()));
        }
        QJsonValue normalized;
        if (!isValidValue(*found, it.value(), &normalized)) {
            return std::unexpected(QStringLiteral("Invalid value for extension setting: %1").arg(it.key()));
        }
        canonical.insert(found->key, normalized);
    }
    return canonical;
}

QJsonObject effectiveValues(const QVector<ExtensionSettingDefinition> &schema, const QJsonObject &stored)
{
    QJsonObject effective;
    for (const ExtensionSettingDefinition &def : schema) {
        QJsonValue normalized;
        if (stored.contains(def.key) && isValidValue(def, stored.value(def.key), &normalized)) {
            effective.insert(def.key, normalized);
        } else {
            effective.insert(def.key, def.defaultValue);
        }
    }
    return effective;
}

QJsonObject mergeStoredValues(const QVector<ExtensionSettingDefinition> &schema,
                              const QJsonObject &existingStored,
                              const QJsonObject &validatedUpdates)
{
    QJsonObject merged;
    for (const ExtensionSettingDefinition &def : schema) {
        QJsonValue normalized;
        if (existingStored.contains(def.key) && isValidValue(def, existingStored.value(def.key), &normalized)) {
            merged.insert(def.key, normalized);
        }
    }
    for (auto it = validatedUpdates.constBegin(); it != validatedUpdates.constEnd(); ++it) {
        merged.insert(it.key(), it.value());
    }
    return merged;
}

QJsonArray schemaToJson(const QVector<ExtensionSettingDefinition> &schema)
{
    QJsonArray out;
    for (const ExtensionSettingDefinition &def : schema) {
        QJsonObject item{
            {QStringLiteral("key"), def.key},
            {QStringLiteral("type"), typeName(def.type)},
            {QStringLiteral("label"), def.label},
            {QStringLiteral("default"), def.defaultValue},
        };
        if (!def.description.isEmpty()) {
            item.insert(QStringLiteral("description"), def.description);
        }
        switch (def.type) {
        case ExtensionSettingType::Bool:
            break;
        case ExtensionSettingType::Choice: {
            QJsonArray opts;
            for (const ExtensionSettingChoice &choice : def.options) {
                opts.append(QJsonObject{
                    {QStringLiteral("id"), choice.id},
                    {QStringLiteral("label"), choice.label},
                });
            }
            item.insert(QStringLiteral("options"), opts);
            break;
        }
        case ExtensionSettingType::Int:
            item.insert(QStringLiteral("min"), def.min);
            item.insert(QStringLiteral("max"), def.max);
            item.insert(QStringLiteral("step"), def.step);
            break;
        case ExtensionSettingType::Text:
            item.insert(QStringLiteral("max_length"), def.maxLength);
            break;
        }
        out.append(item);
    }
    return out;
}

QString storeFilePath(const QString &settingsDir, const QString &extensionId)
{
    if (settingsDir.isEmpty() || !isValidExtensionId(extensionId)) return {};
    const auto p = std::filesystem::path(settingsDir.toStdString()) / (extensionId.toStdString() + ".json");
    return QString::fromStdString(p.string());
}

QJsonObject loadStoredValues(const QString &settingsDir, const QString &extensionId)
{
    const QString path = storeFilePath(settingsDir, extensionId);
    if (path.isEmpty()) return {};
    const std::filesystem::path dirFs(settingsDir.toStdString());
    if (isPathSymlink(dirFs)) return {};
    const std::filesystem::path fileFs(path.toStdString());
    struct stat st{};
    if (::lstat(fileFs.c_str(), &st) != 0 || !S_ISREG(st.st_mode) || st.st_size > kMaxStoreFileBytes) {
        return {};
    }
    auto content = muzaiten::native::readFileText(fileFs, static_cast<size_t>(kMaxStoreFileBytes));
    if (!content || !muzaiten::native::isValidUtf8(*content)) return {};
    QJsonParseError parseError;
    const QJsonDocument doc = QJsonDocument::fromJson(
        QByteArray(content->data(), static_cast<qsizetype>(content->size())), &parseError);
    if (parseError.error != QJsonParseError::NoError || !doc.isObject()) return {};
    const QJsonObject root = doc.object();
    if (root.value(QStringLiteral("format")).toString() != QLatin1String(kStoreFormat)
        || root.value(QStringLiteral("extension_id")).toString() != extensionId
        || !root.value(QStringLiteral("values")).isObject()) {
        return {};
    }
    return root.value(QStringLiteral("values")).toObject();
}

bool saveStoredValues(const QString &settingsDir, const QString &extensionId,
                      const QJsonObject &values, QString *errorOut)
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

    const QJsonObject payload{
        {QStringLiteral("format"), QString::fromLatin1(kStoreFormat)},
        {QStringLiteral("extension_id"), extensionId},
        {QStringLiteral("values"), values},
    };
    const QByteArray bytes = QJsonDocument(payload).toJson(QJsonDocument::Compact);
    if (!muzaiten::native::atomicWriteFile(
            fileFs,
            std::string_view(bytes.constData(), static_cast<size_t>(bytes.size())),
            0600)) {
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

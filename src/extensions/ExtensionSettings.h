#pragma once

#include "native/Json.h"

#include <QString>
#include <QVector>

#include <cstdint>
#include <expected>

enum class ExtensionSettingType : std::uint8_t {
    Bool,
    Choice,
    Int,
    Text,
};

struct ExtensionSettingChoice {
    QString id;
    QString label;
    bool operator==(const ExtensionSettingChoice &) const = default;
};

struct ExtensionSettingDefinition {
    QString key;
    ExtensionSettingType type = ExtensionSettingType::Bool;
    QString label;
    QString description;
    muzaiten::native::Json defaultValue;
    QVector<ExtensionSettingChoice> options;
    int min = 0;
    int max = 0;
    int step = 1;
    int maxLength = 256;
    bool operator==(const ExtensionSettingDefinition &) const = default;
};

namespace ExtensionSettings {

inline constexpr qsizetype kMaxFields = 24;
inline constexpr qsizetype kKeyMaxLength = 48;
inline constexpr qsizetype kLabelMaxBytes = 80;
inline constexpr qsizetype kDescriptionMaxBytes = 240;
inline constexpr qsizetype kChoiceMaxOptions = 24;
inline constexpr qsizetype kChoiceIdMaxLength = 64;
inline constexpr int kTextMaxBytes = 256;
inline constexpr qint64 kMaxStoreFileBytes = 64 * 1024;

QString typeName(ExtensionSettingType type);
bool isValidExtensionId(const QString &extensionId);

std::expected<QVector<ExtensionSettingDefinition>, QString> parseManifestSettings(const muzaiten::native::Json &raw);
bool isValidValue(const ExtensionSettingDefinition &definition, const muzaiten::native::Json &value,
                  muzaiten::native::Json *canonicalOut = nullptr);
std::expected<muzaiten::native::Json, QString> validateUpdate(const QVector<ExtensionSettingDefinition> &schema,
                                                              const muzaiten::native::Json &updates);

muzaiten::native::Json effectiveValues(const QVector<ExtensionSettingDefinition> &schema, const muzaiten::native::Json &stored);
muzaiten::native::Json mergeStoredValues(const QVector<ExtensionSettingDefinition> &schema,
                                         const muzaiten::native::Json &existingStored,
                                         const muzaiten::native::Json &validatedUpdates);
muzaiten::native::Json schemaToJson(const QVector<ExtensionSettingDefinition> &schema);

QString storeFilePath(const QString &settingsDir, const QString &extensionId);
muzaiten::native::Json loadStoredValues(const QString &settingsDir, const QString &extensionId);
bool saveStoredValues(const QString &settingsDir, const QString &extensionId,
                      const muzaiten::native::Json &values, QString *errorOut = nullptr);
bool resetStoredValues(const QString &settingsDir, const QString &extensionId,
                       QString *errorOut = nullptr);

} // namespace ExtensionSettings

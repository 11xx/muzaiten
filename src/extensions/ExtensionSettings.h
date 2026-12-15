#pragma once

#include <QJsonArray>
#include <QJsonObject>
#include <QJsonValue>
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
    QJsonValue defaultValue;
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
inline constexpr qsizetype kLabelMaxChars = 80;
inline constexpr qsizetype kDescriptionMaxChars = 240;
inline constexpr qsizetype kChoiceMaxOptions = 24;
inline constexpr qsizetype kChoiceIdMaxLength = 64;
inline constexpr int kTextMaxBytes = 256;
inline constexpr qint64 kMaxStoreFileBytes = 64 * 1024;

QString typeName(ExtensionSettingType type);
bool isValidExtensionId(const QString &extensionId);

std::expected<QVector<ExtensionSettingDefinition>, QString> parseManifestSettings(const QJsonValue &raw);
bool isValidValue(const ExtensionSettingDefinition &definition, const QJsonValue &value,
                  QJsonValue *canonicalOut = nullptr);
std::expected<QJsonObject, QString> validateUpdate(const QVector<ExtensionSettingDefinition> &schema,
                                                   const QJsonObject &updates);

QJsonObject effectiveValues(const QVector<ExtensionSettingDefinition> &schema, const QJsonObject &stored);
QJsonObject mergeStoredValues(const QVector<ExtensionSettingDefinition> &schema,
                              const QJsonObject &existingStored,
                              const QJsonObject &validatedUpdates);
QJsonArray schemaToJson(const QVector<ExtensionSettingDefinition> &schema);

QString storeFilePath(const QString &settingsDir, const QString &extensionId);
QJsonObject loadStoredValues(const QString &settingsDir, const QString &extensionId);
bool saveStoredValues(const QString &settingsDir, const QString &extensionId,
                      const QJsonObject &values, QString *errorOut = nullptr);
bool resetStoredValues(const QString &settingsDir, const QString &extensionId,
                       QString *errorOut = nullptr);

} // namespace ExtensionSettings

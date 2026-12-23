#pragma once

#include "core/ConsoleWriter.h"
#include "native/Json.h"

#include <QByteArray>
#include <QByteArrayView>
#include <QLatin1StringView>
#include <QString>
#include <QStringList>
#include <QStringView>
#include <QtTypes>

#include <cstdint>
#include <expected>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace muzaiten::jsonqt {

using Json = muzaiten::native::Json;

[[nodiscard]] inline std::string jstr(const QString &value)
{
    return value.toStdString();
}

[[nodiscard]] inline std::string jstr(QStringView value)
{
    const QByteArray utf8 = value.toUtf8();
    return std::string(utf8.constData(), static_cast<size_t>(utf8.size()));
}

[[nodiscard]] inline std::string jstr(const QByteArray &value)
{
    return std::string(value.constData(), static_cast<size_t>(value.size()));
}

[[nodiscard]] inline std::string jstr(QByteArrayView value)
{
    return std::string(value.constData(), static_cast<size_t>(value.size()));
}

[[nodiscard]] inline std::string jstr(QLatin1StringView value)
{
    return std::string(value.data(), static_cast<size_t>(value.size()));
}

[[nodiscard]] inline std::string jstr(std::string_view value)
{
    return std::string(value);
}

[[nodiscard]] inline std::string jstr(const std::string &value)
{
    return value;
}

[[nodiscard]] inline std::string jstr(const char *value)
{
    return value ? std::string(value) : std::string{};
}

[[nodiscard]] inline QString qstrFromUtf8Exact(std::string_view sv)
{
    if (sv.size() >= 3
        && static_cast<unsigned char>(sv[0]) == 0xEF
        && static_cast<unsigned char>(sv[1]) == 0xBB
        && static_cast<unsigned char>(sv[2]) == 0xBF) {
        return QString(QChar(0xFEFF))
            + QString::fromUtf8(sv.data() + 3, static_cast<qsizetype>(sv.size() - 3));
    }
    return QString::fromUtf8(sv.data(), static_cast<qsizetype>(sv.size()));
}

[[nodiscard]] inline QString qstrFromStd(std::string_view sv)
{
    return QString::fromUtf8(sv.data(), static_cast<qsizetype>(sv.size()));
}

[[nodiscard]] inline QByteArray qbytesFromVec(std::span<const std::uint8_t> bytes)
{
    return QByteArray(reinterpret_cast<const char *>(bytes.data()), static_cast<qsizetype>(bytes.size()));
}

[[nodiscard]] inline std::vector<std::uint8_t> vecFromQBytes(QByteArrayView bytes)
{
    const auto *p = reinterpret_cast<const std::uint8_t *>(bytes.constData());
    return std::vector<std::uint8_t>(p, p + static_cast<size_t>(bytes.size()));
}

[[nodiscard]] inline QStringList qstrListFromStd(const std::vector<std::string> &values)
{
    QStringList out;
    out.reserve(static_cast<qsizetype>(values.size()));
    for (const auto &v : values) {
        out.append(qstrFromStd(v));
    }
    return out;
}

[[nodiscard]] inline std::vector<std::string> stdListFromQStrList(const QStringList &values)
{
    std::vector<std::string> out;
    out.reserve(static_cast<size_t>(values.size()));
    for (const auto &v : values) {
        out.push_back(v.toStdString());
    }
    return out;
}

[[nodiscard]] inline QString qstrVal(const Json &value, const QString &fallback = {})
{
    if (!value.is_string()) {
        return fallback;
    }
    return qstrFromUtf8Exact(value.get_ref<const std::string &>());
}

[[nodiscard]] inline QString qstr(
    const Json &obj,
    std::string_view key,
    const QString &fallback = {})
{
    if (const Json *field = muzaiten::native::findField(obj, key);
        field != nullptr && field->is_string()) {
        return qstrFromUtf8Exact(field->get_ref<const std::string &>());
    }
    return fallback;
}

[[nodiscard]] inline QByteArray qbytesVal(const Json &value, const QByteArray &fallback = {})
{
    if (!value.is_string()) {
        return fallback;
    }
    const auto &s = value.get_ref<const std::string &>();
    return QByteArray(s.data(), static_cast<qsizetype>(s.size()));
}

[[nodiscard]] inline QByteArray qbytes(
    const Json &obj,
    std::string_view key,
    const QByteArray &fallback = {})
{
    if (const Json *field = muzaiten::native::findField(obj, key);
        field != nullptr && field->is_string()) {
        const auto &s = field->get_ref<const std::string &>();
        return QByteArray(s.data(), static_cast<qsizetype>(s.size()));
    }
    return fallback;
}

[[nodiscard]] inline QStringList qstrList(const Json &arr)
{
    QStringList out;
    if (!arr.is_array()) {
        return out;
    }
    out.reserve(static_cast<qsizetype>(arr.size()));
    for (const auto &entry : arr) {
        if (entry.is_string()) {
            out.append(QString::fromStdString(entry.get<std::string>()));
        }
    }
    return out;
}

[[nodiscard]] inline QStringList qstrList(const Json &obj, std::string_view key)
{
    if (const Json *arr = muzaiten::native::getArray(obj, key); arr != nullptr) {
        return qstrList(*arr);
    }
    return {};
}

[[nodiscard]] inline Json toJsonStringArray(const QStringList &values)
{
    Json arr = Json::array();
    for (const QString &v : values) {
        arr.push_back(v.toStdString());
    }
    return arr;
}

[[nodiscard]] inline Json toJsonStringArray(const std::vector<std::string> &values)
{
    Json arr = Json::array();
    for (const std::string &v : values) {
        arr.push_back(v);
    }
    return arr;
}

[[nodiscard]] inline QByteArray toJsonBytes(const Json &value, int indent = -1)
{
    const std::string dumped = muzaiten::native::dumpJson(value, indent);
    return QByteArray(dumped.data(), static_cast<qsizetype>(dumped.size()));
}

[[nodiscard]] inline QString toJsonQString(const Json &value, int indent = -1)
{
    return QString::fromStdString(muzaiten::native::dumpJson(value, indent));
}

[[nodiscard]] inline std::expected<Json, QString> parseJsonBytes(
    QByteArrayView bytes,
    size_t maxBytes = muzaiten::native::kDefaultMaxJsonBytes)
{
    auto parsed = muzaiten::native::parseJson(
        std::string_view(bytes.constData(), static_cast<size_t>(bytes.size())),
        maxBytes);
    if (!parsed.has_value()) {
        return std::unexpected(QString::fromStdString(parsed.error()));
    }
    return std::move(*parsed);
}

[[nodiscard]] inline std::expected<Json, QString> parseJsonString(
    const QString &text,
    size_t maxBytes = muzaiten::native::kDefaultMaxJsonBytes)
{
    return parseJsonBytes(text.toUtf8(), maxBytes);
}

[[nodiscard]] inline std::expected<Json, QString> parseJsonObject(
    QByteArrayView bytes,
    size_t maxBytes = muzaiten::native::kDefaultMaxJsonBytes)
{
    auto parsed = parseJsonBytes(bytes, maxBytes);
    if (!parsed.has_value()) {
        return std::unexpected(parsed.error());
    }
    if (!parsed->is_object()) {
        return std::unexpected(QStringLiteral("JSON value is not an object"));
    }
    return std::move(*parsed);
}

[[nodiscard]] inline std::expected<Json, QString> parseJsonArray(
    QByteArrayView bytes,
    size_t maxBytes = muzaiten::native::kDefaultMaxJsonBytes)
{
    auto parsed = parseJsonBytes(bytes, maxBytes);
    if (!parsed.has_value()) {
        return std::unexpected(parsed.error());
    }
    if (!parsed->is_array()) {
        return std::unexpected(QStringLiteral("JSON value is not an array"));
    }
    return std::move(*parsed);
}

[[nodiscard]] inline bool hasField(const Json &obj, std::string_view key) noexcept
{
    return obj.is_object() && obj.contains(key);
}

[[nodiscard]] inline const Json *findField(const Json &obj, std::string_view key) noexcept
{
    return muzaiten::native::findField(obj, key);
}

[[nodiscard]] inline const Json &fieldValue(const Json &obj, std::string_view key) noexcept
{
    return muzaiten::native::getValue(obj, key);
}

[[nodiscard]] inline Json fieldObject(const Json &obj, std::string_view key)
{
    return muzaiten::native::getObjectOrEmpty(obj, key);
}

[[nodiscard]] inline Json fieldArray(const Json &obj, std::string_view key)
{
    return muzaiten::native::getArrayOrEmpty(obj, key);
}

[[nodiscard]] inline QStringList objectKeys(const Json &obj)
{
    QStringList out;
    if (!obj.is_object()) {
        return out;
    }
    out.reserve(static_cast<qsizetype>(obj.size()));
    for (auto it = obj.begin(); it != obj.end(); ++it) {
        out.append(QString::fromStdString(it.key()));
    }
    return out;
}

[[nodiscard]] inline int intVal(const Json &v, int fallback = 0) noexcept
{
    return muzaiten::native::getInt(v).value_or(fallback);
}

[[nodiscard]] inline qint64 int64Val(const Json &v, qint64 fallback = 0) noexcept
{
    return static_cast<qint64>(muzaiten::native::getInt64(v).value_or(fallback));
}

[[nodiscard]] inline double doubleVal(const Json &v, double fallback = 0.0) noexcept
{
    return muzaiten::native::getDouble(v).value_or(fallback);
}

[[nodiscard]] inline bool boolVal(const Json &v, bool fallback = false) noexcept
{
    return muzaiten::native::getBool(v).value_or(fallback);
}

[[nodiscard]] inline int intField(
    const Json &obj,
    std::string_view key,
    int fallback = 0) noexcept
{
    return muzaiten::native::getInt(obj, key, fallback);
}

[[nodiscard]] inline qint64 int64Field(
    const Json &obj,
    std::string_view key,
    qint64 fallback = 0) noexcept
{
    return static_cast<qint64>(muzaiten::native::getInt64(obj, key, fallback));
}

[[nodiscard]] inline double doubleField(
    const Json &obj,
    std::string_view key,
    double fallback = 0.0) noexcept
{
    return muzaiten::native::getDouble(obj, key, fallback);
}

[[nodiscard]] inline bool boolField(
    const Json &obj,
    std::string_view key,
    bool fallback = false) noexcept
{
    return muzaiten::native::getBool(obj, key, fallback);
}

} // namespace muzaiten::jsonqt

namespace muzaiten::core {

inline ConsoleWriter &operator<<(ConsoleWriter &out, const QByteArray &bytes) noexcept
{
    return out << std::string_view(bytes.constData(), static_cast<std::size_t>(bytes.size()));
}

inline ConsoleWriter &operator<<(ConsoleWriter &out, const QString &text)
{
    const QByteArray utf8 = text.toUtf8();
    return out << std::string_view(utf8.constData(), static_cast<std::size_t>(utf8.size()));
}

inline ConsoleWriter &operator<<(ConsoleWriter &out, QStringView text)
{
    const QByteArray utf8 = text.toUtf8();
    return out << std::string_view(utf8.constData(), static_cast<std::size_t>(utf8.size()));
}

inline ConsoleWriter &operator<<(ConsoleWriter &out, QLatin1StringView text) noexcept
{
    return out << std::string_view(text.data(), static_cast<std::size_t>(text.size()));
}

} // namespace muzaiten::core

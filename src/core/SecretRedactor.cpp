#include "core/SecretRedactor.h"

#include "core/JsonQt.h"
#include "native/Fs.h"

#include <QSet>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <regex>
#include <string>
#include <string_view>
#include <utility>

namespace muzaiten {

namespace {

constexpr int kMaxJsonDepth = 32;
constexpr qsizetype kMinSecretLength = 6;

QString normalizeKey(QStringView key)
{
    QString out;
    out.reserve(key.size());
    for (const QChar ch : key) {
        if (ch == QLatin1Char('-') || ch == QLatin1Char('.') || ch == QLatin1Char(' ')) {
            out.append(QLatin1Char('_'));
        } else {
            out.append(ch.toLower());
        }
    }
    return out;
}

bool isMetadataAllowlistedKey(const QString &normalized)
{
    if (normalized == QLatin1String("secret_storage")
        || normalized == QLatin1String("credential_fingerprint")
        || normalized == QLatin1String("has_secret")
        || normalized == QLatin1String("has_password")
        || normalized == QLatin1String("has_token")) {
        return true;
    }
    if (normalized.startsWith(QLatin1String("credential_cleanup_"))) {
        return true;
    }
    if (normalized.endsWith(QLatin1String("_count"))
        || normalized.endsWith(QLatin1String("_available"))
        || normalized.endsWith(QLatin1String("_enabled"))
        || normalized.endsWith(QLatin1String("_backend"))
        || normalized.endsWith(QLatin1String("_state"))
        || normalized.endsWith(QLatin1String("_mode"))) {
        return true;
    }
    return false;
}

bool isProtectedContainerObject(const native::Json &obj)
{
    return jsonqt::boolField(obj, "protected", false)
        || jsonqt::boolField(obj, "sensitive", false)
        || jsonqt::boolField(obj, "is_secret", false)
        || jsonqt::qstr(obj, "echo_mode").compare(QStringLiteral("password"), Qt::CaseInsensitive) == 0;
}

bool isProtectedContentField(const QString &normalized)
{
    return normalized == QLatin1String("value")
        || normalized == QLatin1String("text")
        || normalized == QLatin1String("content")
        || normalized == QLatin1String("input")
        || normalized == QLatin1String("raw")
        || normalized == QLatin1String("payload")
        || normalized == QLatin1String("buffer");
}

bool isPemLabelChar(char ch) noexcept
{
    return (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') || ch == ' ';
}

std::string redactPemPrivateKeys(std::string input)
{
    constexpr std::string_view kBeginPrefix = "-----BEGIN ";
    constexpr std::string_view kBeginSuffix = "PRIVATE KEY-----";
    constexpr std::string_view kEndPrefix = "-----END ";
    constexpr std::string_view kEndSuffix = "PRIVATE KEY-----";

    std::string out;
    size_t pos = 0;
    while (pos < input.size()) {
        const size_t beginPos = input.find(kBeginPrefix, pos);
        if (beginPos == std::string::npos) {
            if (!out.empty()) {
                out.append(input, pos, std::string::npos);
            }
            break;
        }
        size_t p = beginPos + kBeginPrefix.size();
        const size_t beginEnd = input.find(kBeginSuffix, p);
        bool validBegin = beginEnd != std::string::npos;
        if (validBegin) {
            for (size_t i = p; i < beginEnd; ++i) {
                if (!isPemLabelChar(input[i])) {
                    validBegin = false;
                    break;
                }
            }
        }
        if (!validBegin) {
            if (!out.empty()) {
                out.append(input, pos, (beginPos + kBeginPrefix.size()) - pos);
            }
            pos = beginPos + kBeginPrefix.size();
            continue;
        }
        const size_t bodyStart = beginEnd + kBeginSuffix.size();
        size_t searchEnd = bodyStart;
        size_t matchedEnd = std::string::npos;
        while (searchEnd < input.size()) {
            const size_t endPos = input.find(kEndPrefix, searchEnd);
            if (endPos == std::string::npos) {
                break;
            }
            const size_t endClose = input.find(kEndSuffix, endPos + kEndPrefix.size());
            bool validEnd = endClose != std::string::npos;
            if (validEnd) {
                for (size_t i = endPos + kEndPrefix.size(); i < endClose; ++i) {
                    if (!isPemLabelChar(input[i])) {
                        validEnd = false;
                        break;
                    }
                }
            }
            if (validEnd) {
                matchedEnd = endClose + kEndSuffix.size();
                break;
            }
            searchEnd = endPos + kEndPrefix.size();
        }
        if (matchedEnd == std::string::npos) {
            if (!out.empty()) {
                out.append(input, pos, std::string::npos);
            }
            break;
        }
        if (out.empty()) {
            out.reserve(input.size());
        }
        out.append(input, pos, beginPos - pos);
        out.append("[redacted private key]");
        pos = matchedEnd;
    }
    return out.empty() ? input : out;
}

QString redactPatterns(QString text)
{
    if (text.isEmpty()) {
        return text;
    }

    std::string utf8 = text.toStdString();

    // PEM private key blocks.
    utf8 = redactPemPrivateKeys(std::move(utf8));

    // Authorization / Proxy-Authorization headers (including scheme + credentials).
    static const std::regex authHeader(
        R"(\b((?:Proxy-)?Authorization)\s*:\s*(?:(?:Bearer|Basic|Digest|OAuth|Token)\s+[^\s,;"'\r\n]+|[^\r\n,;"']+))",
        std::regex::ECMAScript | std::regex::icase);
    utf8 = std::regex_replace(utf8, authHeader, "$1: [redacted]");

    // Standalone Bearer / Basic credentials.
    static const std::regex bearerOrBasic(
        R"(\b(Bearer|Basic)\s+[A-Za-z0-9._~+/=-]{8,})",
        std::regex::ECMAScript | std::regex::icase);
    utf8 = std::regex_replace(utf8, bearerOrBasic, "$1 [redacted]");

    // Cookie / Set-Cookie headers.
    static const std::regex cookieHeader(
        R"(\b(Set-Cookie|Cookie)\s*:\s*[^\r\n]+)",
        std::regex::ECMAScript | std::regex::icase);
    utf8 = std::regex_replace(utf8, cookieHeader, "$1: [redacted]");

    // Common browser/service auth cookies embedded in free text.
    static const std::regex cookieAssignments(
        R"(\b(__Secure-3PAPISID|__Secure-3PSID|__Secure-1PSID|SAPISID|APISID|HSID|SSID|SID|sessionid|auth_cookie|csrftoken)\s*=\s*[^\s,;\"'\r\n]+)",
        std::regex::ECMAScript | std::regex::icase);
    utf8 = std::regex_replace(utf8, cookieAssignments, "$1=[redacted]");

    // Well-known OAuth/API token prefixes and JWTs.
    static const std::regex wellKnownTokens(
        R"((?:ya29\.[A-Za-z0-9._-]{8,}|AIza[0-9A-Za-z_-]{20,}|gh[pousr]_[A-Za-z0-9_]{16,}|sk-(?:live_|test_|proj-)?[A-Za-z0-9_-]{16,}|eyJ[A-Za-z0-9_-]{10,}\.eyJ[A-Za-z0-9_-]{10,}\.[A-Za-z0-9_-]{10,}))",
        std::regex::ECMAScript);
    utf8 = std::regex_replace(utf8, wellKnownTokens, "[redacted]");

    // URL userinfo credentials (`scheme://user:pass@host`).
    static const std::regex urlUserInfo(
        R"(\b((?:https?|wss?|ftp)://)[^/\s:@]+:[^/\s@]+@)",
        std::regex::ECMAScript | std::regex::icase);
    utf8 = std::regex_replace(utf8, urlUserInfo, "$1[redacted]@");

    // Key/value assignments and URL query parameters carrying secrets.
    static const std::regex secretAssignments(
        R"(\b(access_token|refresh_token|id_token|oauth_token|bearer_token|auth_token|session_token|token|api_key|apikey|x-api-key|x_api_key|client_secret|shared_secret|session_key|session_secret|secret_value|secret|vault_passphrase|passphrase|password|passwd|private_key|signing_key|cookie)\s*([:=])\s*(?:"[^"]*"|'[^']*'|[^\s&,;}\]\)\r\n]+))",
        std::regex::ECMAScript | std::regex::icase);
    utf8 = std::regex_replace(utf8, secretAssignments, "$1$2[redacted]");

    return QString::fromStdString(utf8);
}

} // namespace

SecretRedactor::ScopedSecret::ScopedSecret(SecretRedactor &redactor, QByteArrayView value)
    : m_redactor(&redactor)
    , m_handle(redactor.registerProtectedValue(value))
{
}

SecretRedactor::ScopedSecret::~ScopedSecret()
{
    reset();
}

SecretRedactor::ScopedSecret::ScopedSecret(ScopedSecret &&other) noexcept
    : m_redactor(std::exchange(other.m_redactor, nullptr))
    , m_handle(std::exchange(other.m_handle, 0))
{
}

SecretRedactor::ScopedSecret &SecretRedactor::ScopedSecret::operator=(ScopedSecret &&other) noexcept
{
    if (this != &other) {
        reset();
        m_redactor = std::exchange(other.m_redactor, nullptr);
        m_handle = std::exchange(other.m_handle, 0);
    }
    return *this;
}

void SecretRedactor::ScopedSecret::reset()
{
    if (m_redactor != nullptr && m_handle != 0) {
        m_redactor->unregisterProtectedValue(m_handle);
    }
    m_redactor = nullptr;
    m_handle = 0;
}

SecretRedactor::~SecretRedactor()
{
    std::scoped_lock lock(m_mutex);
    for (auto it = m_secrets.begin(); it != m_secrets.end(); ++it) {
        wipeEntry(it.value());
    }
    m_secrets.clear();
    m_handleToEntry.clear();
}

SecretRedactor &SecretRedactor::global()
{
    static SecretRedactor instance;
    return instance;
}

void SecretRedactor::wipeBytes(QByteArray &bytes)
{
    if (!bytes.isEmpty()) {
        volatile char *ptr = bytes.data();
        for (qsizetype i = 0; i < bytes.size(); ++i) {
            ptr[i] = 0;
        }
        std::atomic_signal_fence(std::memory_order_seq_cst);
    }
    bytes.clear();
}

void SecretRedactor::wipeString(QString &text)
{
    if (!text.isEmpty()) {
        auto *ptr = reinterpret_cast<volatile unsigned char *>(text.data());
        const qsizetype byteCount = text.size() * static_cast<qsizetype>(sizeof(QChar));
        for (qsizetype i = 0; i < byteCount; ++i) {
            ptr[i] = 0;
        }
        std::atomic_signal_fence(std::memory_order_seq_cst);
    }
    text.clear();
}

void SecretRedactor::wipeEntry(RegisteredSecret &entry)
{
    wipeBytes(entry.raw);
    wipeString(entry.utf8);
    wipeString(entry.percentEncoded);
    wipeString(entry.base64);
    wipeString(entry.base64Url);
}

quint64 SecretRedactor::registerProtectedValue(QByteArrayView value)
{
    if (value.size() < kMinSecretLength) {
        return 0;
    }
    qsizetype first = 0;
    qsizetype last = value.size();
    while (first < last && std::isspace(static_cast<unsigned char>(value[first])) != 0) {
        ++first;
    }
    while (last > first && std::isspace(static_cast<unsigned char>(value[last - 1])) != 0) {
        --last;
    }
    if (last - first < kMinSecretLength) {
        return 0;
    }

    {
        std::scoped_lock lock(m_mutex);
        for (auto it = m_secrets.begin(); it != m_secrets.end(); ++it) {
            if (QByteArrayView(it.value().raw) == value) {
                ++it.value().refCount;
                const quint64 handle = ++m_nextHandle;
                m_handleToEntry.insert(handle, it.key());
                return handle;
            }
        }
    }

    RegisteredSecret entry;
    entry.raw = value.toByteArray();
    entry.utf8 = QString::fromUtf8(entry.raw);

    QByteArray utf8ForPercent = entry.utf8.toUtf8();
    std::string percentStr = muzaiten::native::urlEncodeComponent(
        std::string_view(utf8ForPercent.constData(), static_cast<size_t>(utf8ForPercent.size())));
    wipeBytes(utf8ForPercent);
    QString encoded = QString::fromLatin1(percentStr.data(), static_cast<qsizetype>(percentStr.size()));
    if (!percentStr.empty()) {
        volatile char *ptr = percentStr.data();
        for (size_t i = 0; i < percentStr.size(); ++i) {
            ptr[i] = 0;
        }
        std::atomic_signal_fence(std::memory_order_seq_cst);
        percentStr.clear();
    }
    if (encoded != entry.utf8 && encoded.size() >= kMinSecretLength) {
        entry.percentEncoded = std::move(encoded);
    } else {
        wipeString(encoded);
    }

    QByteArray b64Bytes = entry.raw.toBase64(QByteArray::OmitTrailingEquals);
    entry.base64 = QString::fromLatin1(b64Bytes);
    wipeBytes(b64Bytes);

    QByteArray b64UrlBytes = entry.raw.toBase64(QByteArray::Base64UrlEncoding | QByteArray::OmitTrailingEquals);
    QString b64Url = QString::fromLatin1(b64UrlBytes);
    wipeBytes(b64UrlBytes);
    if (b64Url != entry.base64) {
        entry.base64Url = std::move(b64Url);
    } else {
        wipeString(b64Url);
    }

    std::scoped_lock lock(m_mutex);
    for (auto it = m_secrets.begin(); it != m_secrets.end(); ++it) {
        if (it.value().raw == entry.raw) {
            wipeEntry(entry);
            ++it.value().refCount;
            const quint64 handle = ++m_nextHandle;
            m_handleToEntry.insert(handle, it.key());
            return handle;
        }
    }
    const quint64 entryId = ++m_nextEntryId;
    const quint64 handle = ++m_nextHandle;
    m_secrets.insert(entryId, std::move(entry));
    m_handleToEntry.insert(handle, entryId);
    return handle;
}

void SecretRedactor::unregisterProtectedValue(quint64 handle)
{
    if (handle == 0) {
        return;
    }
    std::scoped_lock lock(m_mutex);
    auto handleIt = m_handleToEntry.find(handle);
    if (handleIt == m_handleToEntry.end()) {
        return;
    }
    const quint64 entryId = handleIt.value();
    m_handleToEntry.erase(handleIt);
    auto secretIt = m_secrets.find(entryId);
    if (secretIt != m_secrets.end()) {
        --secretIt.value().refCount;
        if (secretIt.value().refCount <= 0) {
            wipeEntry(secretIt.value());
            m_secrets.erase(secretIt);
        }
    }
}

int SecretRedactor::registeredCount() const
{
    std::scoped_lock lock(m_mutex);
    return static_cast<int>(m_handleToEntry.size());
}

bool SecretRedactor::isSensitiveKey(QStringView key)
{
    const QString normalized = normalizeKey(key);
    if (normalized.isEmpty() || isMetadataAllowlistedKey(normalized)) {
        return false;
    }
    static const QSet<QString> exactKeys{
        QStringLiteral("token"),
        QStringLiteral("access_token"),
        QStringLiteral("refresh_token"),
        QStringLiteral("id_token"),
        QStringLiteral("oauth_token"),
        QStringLiteral("bearer_token"),
        QStringLiteral("auth_token"),
        QStringLiteral("session_token"),
        QStringLiteral("csrf_token"),
        QStringLiteral("api_token"),
        QStringLiteral("authorization"),
        QStringLiteral("proxy_authorization"),
        QStringLiteral("cookie"),
        QStringLiteral("cookies"),
        QStringLiteral("set_cookie"),
        QStringLiteral("api_key"),
        QStringLiteral("apikey"),
        QStringLiteral("x_api_key"),
        QStringLiteral("shared_secret"),
        QStringLiteral("client_secret"),
        QStringLiteral("secret"),
        QStringLiteral("secret_value"),
        QStringLiteral("secret_payload"),
        QStringLiteral("password"),
        QStringLiteral("passwd"),
        QStringLiteral("passphrase"),
        QStringLiteral("vault_passphrase"),
        QStringLiteral("private_key"),
        QStringLiteral("signing_key"),
        QStringLiteral("master_key"),
        QStringLiteral("vault_key"),
        QStringLiteral("vault_payload"),
        QStringLiteral("keyring_payload"),
        QStringLiteral("session_key"),
        QStringLiteral("session_secret"),
        QStringLiteral("session_memory_value"),
        QStringLiteral("session_memory_secret"),
        QStringLiteral("credentials"),
        QStringLiteral("credential"),
        QStringLiteral("credential_value"),
        QStringLiteral("protected_field"),
        QStringLiteral("protected_text"),
        QStringLiteral("protected_value"),
        QStringLiteral("sensitive_value"),
    };
    if (exactKeys.contains(normalized)) {
        return true;
    }
    static const QStringList sensitiveSuffixes{
        QStringLiteral("_secret"),
        QStringLiteral("_password"),
        QStringLiteral("_passphrase"),
        QStringLiteral("_api_key"),
        QStringLiteral("_access_token"),
        QStringLiteral("_refresh_token"),
        QStringLiteral("_oauth_token"),
        QStringLiteral("_bearer_token"),
        QStringLiteral("_auth_token"),
        QStringLiteral("_cookie"),
        QStringLiteral("_cookies"),
        QStringLiteral("_private_key"),
        QStringLiteral("_auth_header"),
        QStringLiteral("_session_key"),
        QStringLiteral("_vault_payload"),
        QStringLiteral("_keyring_payload"),
    };
    for (const QString &suffix : sensitiveSuffixes) {
        if (normalized.endsWith(suffix)) {
            return true;
        }
    }
    return false;
}

QString SecretRedactor::redactString(QString text) const
{
    if (text.isEmpty()) {
        return text;
    }
    const QString placeholder = QStringLiteral("[redacted]");
    {
        QVector<QString> tokens;
        {
            std::scoped_lock lock(m_mutex);
            tokens.reserve(m_secrets.size() * 4);
            for (auto it = m_secrets.constBegin(); it != m_secrets.constEnd(); ++it) {
                const RegisteredSecret &entry = it.value();
                if (!entry.utf8.isEmpty()) tokens.push_back(entry.utf8);
                if (!entry.percentEncoded.isEmpty()) tokens.push_back(entry.percentEncoded);
                if (!entry.base64.isEmpty()) tokens.push_back(entry.base64);
                if (!entry.base64Url.isEmpty()) tokens.push_back(entry.base64Url);
            }
        }
        std::sort(tokens.begin(), tokens.end(), [](const QString &a, const QString &b) {
            return a.size() > b.size();
        });
        for (const QString &token : tokens) {
            if (text.contains(token)) {
                text.replace(token, placeholder);
            }
        }
    }
    return redactPatterns(std::move(text));
}

native::Json SecretRedactor::redactValue(const native::Json &value, int depth) const
{
    if (depth >= kMaxJsonDepth) {
        return std::string("[redacted]");
    }
    if (value.is_string()) {
        return jsonqt::jstr(redactString(jsonqt::qstrVal(value)));
    }
    if (value.is_object()) {
        return redactJson(value, depth);
    }
    if (value.is_array()) {
        return redactArray(value, depth);
    }
    return value;
}

native::Json SecretRedactor::redactJson(const native::Json &object, int depth) const
{
    if (!object.is_object()) {
        return native::Json::object();
    }
    if (depth >= kMaxJsonDepth) {
        return native::Json{{"redacted", true}};
    }
    const bool protectedContainer = isProtectedContainerObject(object);
    native::Json sanitized = native::Json::object();
    for (auto it = object.begin(); it != object.end(); ++it) {
        const QString key = QString::fromStdString(it.key());
        const QString normalized = normalizeKey(key);
        const std::string safeKey = jsonqt::jstr(redactString(key));
        const bool allowBoolMetadata = it.value().is_boolean()
            && normalized == QLatin1String("prompt_secret");
        if ((!allowBoolMetadata && isSensitiveKey(key))
            || (protectedContainer && isProtectedContentField(normalized))) {
            sanitized[safeKey] = "[redacted]";
            continue;
        }
        sanitized[safeKey] = redactValue(it.value(), depth + 1);
    }
    return sanitized;
}

native::Json SecretRedactor::redactArray(const native::Json &array, int depth) const
{
    if (!array.is_array()) {
        return native::Json::array();
    }
    if (depth >= kMaxJsonDepth) {
        return native::Json::array({"[redacted]"});
    }
    native::Json sanitized = native::Json::array();
    for (const auto &item : array) {
        sanitized.push_back(redactValue(item, depth + 1));
    }
    return sanitized;
}

} // namespace muzaiten

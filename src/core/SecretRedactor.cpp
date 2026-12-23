#include "core/SecretRedactor.h"

#include "native/Fs.h"
#include "native/Utf8.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <regex>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

namespace muzaiten {

namespace {

constexpr int kMaxJsonDepth = 32;
constexpr std::size_t kMinSecretLength = 6;

std::string normalizeKey(std::string_view key)
{
    std::string out;
    out.reserve(key.size());
    for (const unsigned char ch : key) {
        if (ch == '-' || ch == '.' || ch == ' ') {
            out.push_back('_');
        } else if (ch >= 'A' && ch <= 'Z') {
            out.push_back(static_cast<char>(ch - 'A' + 'a'));
        } else {
            out.push_back(static_cast<char>(ch));
        }
    }
    return out;
}

bool isMetadataAllowlistedKey(std::string_view normalized)
{
    if (normalized == "secret_storage"
        || normalized == "credential_fingerprint"
        || normalized == "has_secret"
        || normalized == "has_password"
        || normalized == "has_token") {
        return true;
    }
    if (normalized.starts_with("credential_cleanup_")) {
        return true;
    }
    if (normalized.ends_with("_count")
        || normalized.ends_with("_available")
        || normalized.ends_with("_enabled")
        || normalized.ends_with("_backend")
        || normalized.ends_with("_state")
        || normalized.ends_with("_mode")) {
        return true;
    }
    return false;
}

bool isProtectedContainerObject(const native::Json &obj)
{
    return native::getBool(obj, "protected", false)
        || native::getBool(obj, "sensitive", false)
        || native::getBool(obj, "is_secret", false)
        || native::toLowerAscii(native::getString(obj, "echo_mode")) == "password";
}

bool isProtectedContentField(std::string_view normalized)
{
    return normalized == "value"
        || normalized == "text"
        || normalized == "content"
        || normalized == "input"
        || normalized == "raw"
        || normalized == "payload"
        || normalized == "buffer";
}

bool isPemLabelChar(char ch) noexcept
{
    return (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') || ch == ' ';
}

std::string encodeBase64NoPad(std::string_view input, bool urlSafe)
{
    static constexpr char kStdAlphabet[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    static constexpr char kUrlAlphabet[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
    const char *alphabet = urlSafe ? kUrlAlphabet : kStdAlphabet;

    std::string out;
    out.reserve(((input.size() + 2) / 3) * 4);
    std::size_t i = 0;
    while (i + 3 <= input.size()) {
        const std::uint32_t triple =
            (static_cast<std::uint32_t>(static_cast<unsigned char>(input[i])) << 16)
            | (static_cast<std::uint32_t>(static_cast<unsigned char>(input[i + 1])) << 8)
            | static_cast<std::uint32_t>(static_cast<unsigned char>(input[i + 2]));
        out.push_back(alphabet[(triple >> 18) & 0x3Fu]);
        out.push_back(alphabet[(triple >> 12) & 0x3Fu]);
        out.push_back(alphabet[(triple >> 6) & 0x3Fu]);
        out.push_back(alphabet[triple & 0x3Fu]);
        i += 3;
    }
    const std::size_t rem = input.size() - i;
    if (rem == 1) {
        const std::uint32_t b0 = static_cast<unsigned char>(input[i]);
        out.push_back(alphabet[(b0 >> 2) & 0x3Fu]);
        out.push_back(alphabet[(b0 & 0x03u) << 4]);
    } else if (rem == 2) {
        const std::uint32_t b0 = static_cast<unsigned char>(input[i]);
        const std::uint32_t b1 = static_cast<unsigned char>(input[i + 1]);
        out.push_back(alphabet[(b0 >> 2) & 0x3Fu]);
        out.push_back(alphabet[((b0 & 0x03u) << 4) | ((b1 >> 4) & 0x0Fu)]);
        out.push_back(alphabet[(b1 & 0x0Fu) << 2]);
    }
    return out;
}

void replaceAllInPlace(std::string &text, std::string_view needle, std::string_view replacement)
{
    if (needle.empty()) {
        return;
    }
    std::size_t pos = 0;
    while ((pos = text.find(needle, pos)) != std::string::npos) {
        text.replace(pos, needle.size(), replacement);
        pos += replacement.size();
    }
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

std::string redactPatterns(std::string utf8)
{
    if (utf8.empty()) {
        return utf8;
    }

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

    return utf8;
}

} // namespace

SecretRedactor::ScopedSecret::ScopedSecret(SecretRedactor &redactor, std::string_view value)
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
    for (auto &[id, entry] : m_secrets) {
        (void)id;
        wipeEntry(entry);
    }
    m_secrets.clear();
    m_handleToEntry.clear();
}

SecretRedactor &SecretRedactor::global()
{
    static SecretRedactor instance;
    return instance;
}

void SecretRedactor::wipeString(std::string &text)
{
    if (!text.empty()) {
        volatile char *ptr = text.data();
        for (std::size_t i = 0; i < text.size(); ++i) {
            ptr[i] = 0;
        }
        std::atomic_signal_fence(std::memory_order_seq_cst);
    }
    text.clear();
}

void SecretRedactor::wipeEntry(RegisteredSecret &entry)
{
    wipeString(entry.raw);
    wipeString(entry.percentEncoded);
    wipeString(entry.base64);
    wipeString(entry.base64Url);
}

std::uint64_t SecretRedactor::registerProtectedValue(std::string_view value)
{
    if (value.size() < kMinSecretLength) {
        return 0;
    }
    std::size_t first = 0;
    std::size_t last = value.size();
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
        for (auto &[entryId, entry] : m_secrets) {
            if (entry.raw == value) {
                ++entry.refCount;
                const std::uint64_t handle = ++m_nextHandle;
                m_handleToEntry.emplace(handle, entryId);
                return handle;
            }
        }
    }

    RegisteredSecret entry;
    entry.raw.assign(value.data(), value.size());

    std::string encoded = native::urlEncodeComponent(entry.raw);
    if (encoded != entry.raw && encoded.size() >= kMinSecretLength) {
        entry.percentEncoded = std::move(encoded);
    } else {
        wipeString(encoded);
    }

    entry.base64 = encodeBase64NoPad(entry.raw, false);

    std::string b64Url = encodeBase64NoPad(entry.raw, true);
    if (b64Url != entry.base64) {
        entry.base64Url = std::move(b64Url);
    } else {
        wipeString(b64Url);
    }

    std::scoped_lock lock(m_mutex);
    for (auto &[entryId, existing] : m_secrets) {
        if (existing.raw == entry.raw) {
            wipeEntry(entry);
            ++existing.refCount;
            const std::uint64_t handle = ++m_nextHandle;
            m_handleToEntry.emplace(handle, entryId);
            return handle;
        }
    }
    const std::uint64_t entryId = ++m_nextEntryId;
    const std::uint64_t handle = ++m_nextHandle;
    m_secrets.emplace(entryId, std::move(entry));
    m_handleToEntry.emplace(handle, entryId);
    return handle;
}

void SecretRedactor::unregisterProtectedValue(std::uint64_t handle)
{
    if (handle == 0) {
        return;
    }
    std::scoped_lock lock(m_mutex);
    auto handleIt = m_handleToEntry.find(handle);
    if (handleIt == m_handleToEntry.end()) {
        return;
    }
    const std::uint64_t entryId = handleIt->second;
    m_handleToEntry.erase(handleIt);
    auto secretIt = m_secrets.find(entryId);
    if (secretIt != m_secrets.end()) {
        --secretIt->second.refCount;
        if (secretIt->second.refCount <= 0) {
            wipeEntry(secretIt->second);
            m_secrets.erase(secretIt);
        }
    }
}

int SecretRedactor::registeredCount() const
{
    std::scoped_lock lock(m_mutex);
    return static_cast<int>(m_handleToEntry.size());
}

bool SecretRedactor::isSensitiveKey(std::string_view key)
{
    const std::string normalized = normalizeKey(key);
    if (normalized.empty() || isMetadataAllowlistedKey(normalized)) {
        return false;
    }
    static const std::unordered_set<std::string_view> exactKeys{
        "token",
        "access_token",
        "refresh_token",
        "id_token",
        "oauth_token",
        "bearer_token",
        "auth_token",
        "session_token",
        "csrf_token",
        "api_token",
        "authorization",
        "proxy_authorization",
        "cookie",
        "cookies",
        "set_cookie",
        "api_key",
        "apikey",
        "x_api_key",
        "shared_secret",
        "client_secret",
        "secret",
        "secret_value",
        "secret_payload",
        "password",
        "passwd",
        "passphrase",
        "vault_passphrase",
        "private_key",
        "signing_key",
        "master_key",
        "vault_key",
        "vault_payload",
        "keyring_payload",
        "session_key",
        "session_secret",
        "session_memory_value",
        "session_memory_secret",
        "credentials",
        "credential",
        "credential_value",
        "protected_field",
        "protected_text",
        "protected_value",
        "sensitive_value",
    };
    if (exactKeys.contains(normalized)) {
        return true;
    }
    static constexpr std::array<std::string_view, 16> sensitiveSuffixes{
        "_secret",
        "_password",
        "_passphrase",
        "_api_key",
        "_access_token",
        "_refresh_token",
        "_oauth_token",
        "_bearer_token",
        "_auth_token",
        "_cookie",
        "_cookies",
        "_private_key",
        "_auth_header",
        "_session_key",
        "_vault_payload",
        "_keyring_payload",
    };
    for (const std::string_view suffix : sensitiveSuffixes) {
        if (normalized.ends_with(suffix)) {
            return true;
        }
    }
    return false;
}

std::string SecretRedactor::redactString(std::string text) const
{
    if (text.empty()) {
        return text;
    }
    constexpr std::string_view kPlaceholder = "[redacted]";
    {
        std::vector<std::string> tokens;
        {
            std::scoped_lock lock(m_mutex);
            tokens.reserve(m_secrets.size() * 4);
            for (const auto &[entryId, entry] : m_secrets) {
                (void)entryId;
                if (!entry.raw.empty()) tokens.push_back(entry.raw);
                if (!entry.percentEncoded.empty()) tokens.push_back(entry.percentEncoded);
                if (!entry.base64.empty()) tokens.push_back(entry.base64);
                if (!entry.base64Url.empty()) tokens.push_back(entry.base64Url);
            }
        }
        std::sort(tokens.begin(), tokens.end(), [](const std::string &a, const std::string &b) {
            return a.size() > b.size();
        });
        for (const std::string &token : tokens) {
            replaceAllInPlace(text, token, kPlaceholder);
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
        return redactString(value.get<std::string>());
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
        const std::string &key = it.key();
        const std::string normalized = normalizeKey(key);
        const std::string safeKey = redactString(key);
        const bool allowBoolMetadata = it.value().is_boolean()
            && normalized == "prompt_secret";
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

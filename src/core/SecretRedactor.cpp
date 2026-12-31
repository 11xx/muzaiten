#include "core/SecretRedactor.h"

#include "native/Fs.h"
#include "native/Json.h"
#include "native/Utf8.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

namespace muzaiten {

namespace {

constexpr int kMaxJsonDepth = 32;
constexpr std::size_t kMinSecretLength = 6;

constexpr unsigned char toLowerAsciiByte(unsigned char ch) noexcept
{
    return (ch >= 'A' && ch <= 'Z') ? static_cast<unsigned char>(ch - 'A' + 'a') : ch;
}

constexpr bool isAsciiSpace(unsigned char ch) noexcept
{
    return ch == ' ' || ch == '\t' || ch == '\n' || ch == '\r' || ch == '\f' || ch == '\v';
}

constexpr bool isWordChar(unsigned char ch) noexcept
{
    return (ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z')
        || (ch >= '0' && ch <= '9') || ch == '_';
}

constexpr bool isBearerTokenChar(unsigned char ch) noexcept
{
    return (ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9')
        || ch == '.' || ch == '_' || ch == '~' || ch == '+' || ch == '/' || ch == '=' || ch == '-';
}

constexpr bool isUrlSafeTokenChar(unsigned char ch) noexcept
{
    return (ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9')
        || ch == '_' || ch == '-';
}

constexpr bool isYa29Char(unsigned char ch) noexcept
{
    return isUrlSafeTokenChar(ch) || ch == '.';
}

constexpr bool isGhTokenChar(unsigned char ch) noexcept
{
    return (ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9')
        || ch == '_';
}

constexpr bool isAuthValueChar(unsigned char ch) noexcept
{
    return ch != '\r' && ch != '\n' && ch != ',' && ch != ';' && ch != '"' && ch != '\'';
}

constexpr bool isNoSpaceDelimValueChar(unsigned char ch) noexcept
{
    return !isAsciiSpace(ch) && ch != ',' && ch != ';' && ch != '"' && ch != '\'';
}

constexpr bool isAssignValueChar(unsigned char ch) noexcept
{
    return !isAsciiSpace(ch) && ch != '&' && ch != ',' && ch != ';'
        && ch != '}' && ch != ']' && ch != ')';
}

bool equalsAsciiIcase(std::string_view a, std::string_view b) noexcept
{
    if (a.size() != b.size()) {
        return false;
    }
    for (std::size_t i = 0; i < a.size(); ++i) {
        if (toLowerAsciiByte(static_cast<unsigned char>(a[i]))
            != toLowerAsciiByte(static_cast<unsigned char>(b[i]))) {
            return false;
        }
    }
    return true;
}

bool startsWithIcase(std::string_view sv, std::size_t pos, std::string_view prefix) noexcept
{
    if (pos + prefix.size() > sv.size()) {
        return false;
    }
    return equalsAsciiIcase(sv.substr(pos, prefix.size()), prefix);
}

// Matches `keyword` case-insensitively ending at `endPos` with an ECMAScript
// word boundary (`\b`) before `keyword` and start >= `minStart`.
bool matchesSuffixIcaseWord(std::string_view sv, std::size_t endPos, std::size_t minStart,
                            std::string_view keyword, std::size_t &startOut) noexcept
{
    if (endPos < keyword.size()) {
        return false;
    }
    const std::size_t start = endPos - keyword.size();
    if (start < minStart) {
        return false;
    }
    if (start > 0 && isWordChar(static_cast<unsigned char>(sv[start - 1]))) {
        return false;
    }
    if (!equalsAsciiIcase(sv.substr(start, keyword.size()), keyword)) {
        return false;
    }
    startOut = start;
    return true;
}

struct PatternPrefilter {
    bool hasColon = false;
    bool hasEquals = false;
    bool hasDash = false;
    bool hasDot = false;
    bool hasUnderscore = false;
    bool hasAt = false;
    bool hasSpace = false;
    bool hasUpperA = false;
    bool hasB = false;
    bool hasLowerG = false;
    bool hasLowerS = false;
    bool hasLowerY = false;
    bool hasLowerE = false;

    static PatternPrefilter scan(std::string_view sv) noexcept
    {
        PatternPrefilter f;
        for (const unsigned char ch : sv) {
            switch (ch) {
            case ':': f.hasColon = true; break;
            case '=': f.hasEquals = true; break;
            case '-': f.hasDash = true; break;
            case '.': f.hasDot = true; break;
            case '_': f.hasUnderscore = true; break;
            case '@': f.hasAt = true; break;
            case ' ':
            case '\t':
            case '\n':
            case '\r':
            case '\f':
            case '\v': f.hasSpace = true; break;
            case 'A': f.hasUpperA = true; break;
            case 'b':
            case 'B': f.hasB = true; break;
            case 'g': f.hasLowerG = true; break;
            case 's': f.hasLowerS = true; break;
            case 'y': f.hasLowerY = true; break;
            case 'e': f.hasLowerE = true; break;
            default: break;
            }
        }
        return f;
    }

    bool mayMatchPem(std::size_t len) const noexcept
    {
        return hasDash && len >= 30;
    }

    bool mayMatchAuthHeader(std::size_t len) const noexcept
    {
        return hasColon && len >= 15;
    }

    bool mayMatchBearerOrBasic(std::size_t len) const noexcept
    {
        return hasSpace && hasB && len >= 14;
    }

    bool mayMatchCookieHeader(std::size_t len) const noexcept
    {
        return hasColon && len >= 8;
    }

    bool mayMatchCookieAssignments(std::size_t len) const noexcept
    {
        return hasEquals && len >= 5;
    }

    bool mayMatchWellKnownTokens(std::size_t len) const noexcept
    {
        return (hasDot && hasLowerY && len >= 13)
            || (hasDot && hasLowerE && len >= 38)
            || (hasUpperA && len >= 24)
            || (hasUnderscore && hasLowerG && len >= 20)
            || (hasDash && hasLowerS && len >= 19);
    }

    bool mayMatchUrlUserInfo(std::size_t len) const noexcept
    {
        return hasColon && hasAt && len >= 9;
    }

    bool mayMatchSecretAssignments(std::size_t len) const noexcept
    {
        return (hasColon || hasEquals) && len >= 7;
    }

    bool mayMatchAny(std::size_t len) const noexcept
    {
        return mayMatchPem(len)
            || mayMatchAuthHeader(len)
            || mayMatchBearerOrBasic(len)
            || mayMatchCookieHeader(len)
            || mayMatchCookieAssignments(len)
            || mayMatchWellKnownTokens(len)
            || mayMatchUrlUserInfo(len)
            || mayMatchSecretAssignments(len);
    }
};

template <std::size_t StackCap>
std::string_view normalizeKeyInto(std::string_view key, char (&stackBuf)[StackCap], std::string &heapBuf)
{
    char *dst = stackBuf;
    if (key.size() > StackCap) {
        heapBuf.resize(key.size());
        dst = heapBuf.data();
    }
    for (std::size_t i = 0; i < key.size(); ++i) {
        const unsigned char ch = static_cast<unsigned char>(key[i]);
        if (ch == '-' || ch == '.' || ch == ' ') {
            dst[i] = '_';
        } else if (ch >= 'A' && ch <= 'Z') {
            dst[i] = static_cast<char>(ch - 'A' + 'a');
        } else {
            dst[i] = static_cast<char>(ch);
        }
    }
    return std::string_view(dst, key.size());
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

bool isNormalizedKeySensitive(std::string_view normalized)
{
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

bool endsWithAny(std::string_view normalized, std::span<const std::string_view> suffixes)
{
    return std::ranges::any_of(suffixes, [&](std::string_view suffix) { return normalized.ends_with(suffix); });
}

// Fields that name music wherever they appear.
bool isMusicField(std::string_view normalized)
{
    static constexpr std::array<std::string_view, 9> suffixes{
        "artist", "artists", "album", "albums", "genre", "genres", "composer", "source_text", "selection_key",
    };
    return endsWithAny(normalized, suffixes);
}

// Fields that carry library text: titles, music names and local paths. Names,
// labels, comments and search text count only inside a row of the library,
// because other objects use the same keys.
bool isLibraryTextField(std::string_view normalized, bool libraryRow)
{
    static constexpr std::array<std::string_view, 11> anywhere{
        "title", "path", "paths", "dir", "directory", "directories", "folder", "folders", "file", "files", "root",
    };
    static constexpr std::array<std::string_view, 5> rowOnly{"name", "label", "comment", "query", "uri"};
    return isMusicField(normalized) || endsWithAny(normalized, anywhere)
        || (libraryRow && endsWithAny(normalized, rowOnly));
}

// Keys whose value is one library row or a list of them.
bool holdsLibraryRows(std::string_view normalized)
{
    static constexpr std::array<std::string_view, 14> suffixes{
        "track", "tracks", "playlist", "playlists", "queue", "folders", "albums", "artists", "genres",
        "album", "artist", "genre", "items", "rows",
    };
    return endsWithAny(normalized, suffixes);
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

bool replaceAllInPlace(std::string &text, std::string_view needle, std::string_view replacement)
{
    if (needle.empty()) {
        return false;
    }
    bool changed = false;
    std::size_t pos = 0;
    while ((pos = text.find(needle, pos)) != std::string::npos) {
        text.replace(pos, needle.size(), replacement);
        pos += replacement.size();
        changed = true;
    }
    return changed;
}

bool redactPemPrivateKeysInPlace(std::string &input)
{
    constexpr std::string_view kBeginPrefix = "-----BEGIN ";
    constexpr std::string_view kBeginSuffix = "PRIVATE KEY-----";
    constexpr std::string_view kEndPrefix = "-----END ";
    constexpr std::string_view kEndSuffix = "PRIVATE KEY-----";

    if (input.find(kBeginPrefix) == std::string::npos) {
        return false;
    }

    std::string out;
    std::size_t pos = 0;
    while (pos < input.size()) {
        const std::size_t beginPos = input.find(kBeginPrefix, pos);
        if (beginPos == std::string::npos) {
            if (!out.empty()) {
                out.append(input, pos, std::string::npos);
            }
            break;
        }
        const std::size_t p = beginPos + kBeginPrefix.size();
        const std::size_t beginEnd = input.find(kBeginSuffix, p);
        bool validBegin = beginEnd != std::string::npos;
        if (validBegin) {
            for (std::size_t i = p; i < beginEnd; ++i) {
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
        const std::size_t bodyStart = beginEnd + kBeginSuffix.size();
        std::size_t searchEnd = bodyStart;
        std::size_t matchedEnd = std::string::npos;
        while (searchEnd < input.size()) {
            const std::size_t endPos = input.find(kEndPrefix, searchEnd);
            if (endPos == std::string::npos) {
                break;
            }
            const std::size_t endClose = input.find(kEndSuffix, endPos + kEndPrefix.size());
            bool validEnd = endClose != std::string::npos;
            if (validEnd) {
                for (std::size_t i = endPos + kEndPrefix.size(); i < endClose; ++i) {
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
    if (out.empty()) {
        return false;
    }
    input = std::move(out);
    return true;
}

// Pass 2: Authorization / Proxy-Authorization headers (including scheme + credentials).
// Equivalent to:
//   \b((?:Proxy-)?Authorization)\s*:\s*(?:(?:Bearer|Basic|Digest|OAuth|Token)\s+[^\s,;"'\r\n]+|[^\r\n,;"']+)
// Replacement: "$1: [redacted]"
bool redactAuthHeadersInPlace(std::string &utf8)
{
    static constexpr std::array<std::string_view, 2> kHeaders{
        "Proxy-Authorization",
        "Authorization",
    };
    static constexpr std::array<std::string_view, 5> kSchemes{
        "Bearer",
        "Basic",
        "Digest",
        "OAuth",
        "Token",
    };

    const std::string_view sv(utf8);
    const std::size_t len = sv.size();
    std::string out;
    std::size_t copyFrom = 0;
    std::size_t searchPos = 0;

    while (searchPos < len) {
        const std::size_t colonPos = sv.find(':', searchPos);
        if (colonPos == std::string_view::npos) {
            break;
        }
        std::size_t keyEnd = colonPos;
        while (keyEnd > copyFrom && isAsciiSpace(static_cast<unsigned char>(sv[keyEnd - 1]))) {
            --keyEnd;
        }
        std::size_t keyStart = 0;
        bool matchedKey = false;
        for (const std::string_view header : kHeaders) {
            if (matchesSuffixIcaseWord(sv, keyEnd, copyFrom, header, keyStart)) {
                matchedKey = true;
                break;
            }
        }
        if (!matchedKey) {
            searchPos = colonPos + 1;
            continue;
        }

        const std::size_t wsStart = colonPos + 1;
        std::size_t valStart = wsStart;
        while (valStart < len && isAsciiSpace(static_cast<unsigned char>(sv[valStart]))) {
            ++valStart;
        }

        std::size_t matchEnd = std::string_view::npos;
        // Branch A: (?:Bearer|Basic|Digest|OAuth|Token)\s+[^\s,;"'\r\n]+
        for (const std::string_view scheme : kSchemes) {
            if (startsWithIcase(sv, valStart, scheme)) {
                std::size_t p = valStart + scheme.size();
                if (p < len && isAsciiSpace(static_cast<unsigned char>(sv[p]))) {
                    while (p < len && isAsciiSpace(static_cast<unsigned char>(sv[p]))) {
                        ++p;
                    }
                    const std::size_t tokStart = p;
                    while (p < len && isNoSpaceDelimValueChar(static_cast<unsigned char>(sv[p]))) {
                        ++p;
                    }
                    if (p > tokStart) {
                        matchEnd = p;
                    }
                }
                break;
            }
        }
        // Branch B: [^\r\n,;"']+
        if (matchEnd == std::string_view::npos) {
            if (valStart < len && isAuthValueChar(static_cast<unsigned char>(sv[valStart]))) {
                std::size_t p = valStart;
                while (p < len && isAuthValueChar(static_cast<unsigned char>(sv[p]))) {
                    ++p;
                }
                matchEnd = p;
            } else {
                for (std::size_t k = valStart; k > wsStart; --k) {
                    if (isAuthValueChar(static_cast<unsigned char>(sv[k - 1]))) {
                        matchEnd = k;
                        break;
                    }
                }
            }
        }
        if (matchEnd == std::string_view::npos) {
            searchPos = colonPos + 1;
            continue;
        }

        if (out.empty()) {
            out.reserve(len);
        }
        out.append(sv.substr(copyFrom, keyStart - copyFrom));
        out.append(sv.substr(keyStart, keyEnd - keyStart));
        out.append(": [redacted]");
        copyFrom = matchEnd;
        searchPos = matchEnd;
    }

    if (out.empty()) {
        return false;
    }
    out.append(sv.substr(copyFrom));
    utf8 = std::move(out);
    return true;
}

// Pass 3: Standalone Bearer / Basic credentials.
// Equivalent to: \b(Bearer|Basic)\s+[A-Za-z0-9._~+/=-]{8,}
// Replacement: "$1 [redacted]"
bool redactBearerOrBasicInPlace(std::string &utf8)
{
    const std::string_view sv(utf8);
    const std::size_t len = sv.size();
    std::string out;
    std::size_t copyFrom = 0;

    for (std::size_t i = 0; i < len; ) {
        const unsigned char ch = static_cast<unsigned char>(sv[i]);
        if ((ch == 'B' || ch == 'b')
            && (i == 0 || !isWordChar(static_cast<unsigned char>(sv[i - 1])))) {
            std::size_t kwLen = 0;
            if (startsWithIcase(sv, i, "Bearer")) {
                kwLen = 6;
            } else if (startsWithIcase(sv, i, "Basic")) {
                kwLen = 5;
            }
            if (kwLen > 0) {
                std::size_t p = i + kwLen;
                if (p < len && isAsciiSpace(static_cast<unsigned char>(sv[p]))) {
                    while (p < len && isAsciiSpace(static_cast<unsigned char>(sv[p]))) {
                        ++p;
                    }
                    const std::size_t tokStart = p;
                    while (p < len && isBearerTokenChar(static_cast<unsigned char>(sv[p]))) {
                        ++p;
                    }
                    if (p - tokStart >= 8) {
                        if (out.empty()) {
                            out.reserve(len);
                        }
                        out.append(sv.substr(copyFrom, i - copyFrom));
                        out.append(sv.substr(i, kwLen));
                        out.append(" [redacted]");
                        copyFrom = p;
                        i = p;
                        continue;
                    }
                }
            }
        }
        ++i;
    }

    if (out.empty()) {
        return false;
    }
    out.append(sv.substr(copyFrom));
    utf8 = std::move(out);
    return true;
}

// Pass 4: Cookie / Set-Cookie headers.
// Equivalent to: \b(Set-Cookie|Cookie)\s*:\s*[^\r\n]+
// Replacement: "$1: [redacted]"
bool redactCookieHeadersInPlace(std::string &utf8)
{
    static constexpr std::array<std::string_view, 2> kHeaders{
        "Set-Cookie",
        "Cookie",
    };

    const std::string_view sv(utf8);
    const std::size_t len = sv.size();
    std::string out;
    std::size_t copyFrom = 0;
    std::size_t searchPos = 0;

    while (searchPos < len) {
        const std::size_t colonPos = sv.find(':', searchPos);
        if (colonPos == std::string_view::npos) {
            break;
        }
        std::size_t keyEnd = colonPos;
        while (keyEnd > copyFrom && isAsciiSpace(static_cast<unsigned char>(sv[keyEnd - 1]))) {
            --keyEnd;
        }
        std::size_t keyStart = 0;
        bool matchedKey = false;
        for (const std::string_view header : kHeaders) {
            if (matchesSuffixIcaseWord(sv, keyEnd, copyFrom, header, keyStart)) {
                matchedKey = true;
                break;
            }
        }
        if (!matchedKey) {
            searchPos = colonPos + 1;
            continue;
        }

        const std::size_t wsStart = colonPos + 1;
        std::size_t valStart = wsStart;
        while (valStart < len && isAsciiSpace(static_cast<unsigned char>(sv[valStart]))) {
            ++valStart;
        }

        std::size_t matchEnd = std::string_view::npos;
        if (valStart < len && sv[valStart] != '\r' && sv[valStart] != '\n') {
            std::size_t p = valStart;
            while (p < len && sv[p] != '\r' && sv[p] != '\n') {
                ++p;
            }
            matchEnd = p;
        } else {
            for (std::size_t k = valStart; k > wsStart; --k) {
                if (sv[k - 1] != '\r' && sv[k - 1] != '\n') {
                    matchEnd = k;
                    break;
                }
            }
        }
        if (matchEnd == std::string_view::npos) {
            searchPos = colonPos + 1;
            continue;
        }

        if (out.empty()) {
            out.reserve(len);
        }
        out.append(sv.substr(copyFrom, keyStart - copyFrom));
        out.append(sv.substr(keyStart, keyEnd - keyStart));
        out.append(": [redacted]");
        copyFrom = matchEnd;
        searchPos = matchEnd;
    }

    if (out.empty()) {
        return false;
    }
    out.append(sv.substr(copyFrom));
    utf8 = std::move(out);
    return true;
}

// Pass 5: Common browser/service auth cookies embedded in free text.
// Equivalent to:
//   \b(__Secure-3PAPISID|__Secure-3PSID|__Secure-1PSID|SAPISID|APISID|HSID|SSID|SID|sessionid|auth_cookie|csrftoken)\s*=\s*[^\s,;"'\r\n]+
// Replacement: "$1=[redacted]"
bool redactCookieAssignmentsInPlace(std::string &utf8)
{
    static constexpr std::array<std::string_view, 11> kCookies{
        "__Secure-3PAPISID",
        "__Secure-3PSID",
        "__Secure-1PSID",
        "auth_cookie",
        "sessionid",
        "csrftoken",
        "SAPISID",
        "APISID",
        "HSID",
        "SSID",
        "SID",
    };

    const std::string_view sv(utf8);
    const std::size_t len = sv.size();
    std::string out;
    std::size_t copyFrom = 0;
    std::size_t searchPos = 0;

    while (searchPos < len) {
        const std::size_t eqPos = sv.find('=', searchPos);
        if (eqPos == std::string_view::npos) {
            break;
        }
        std::size_t keyEnd = eqPos;
        while (keyEnd > copyFrom && isAsciiSpace(static_cast<unsigned char>(sv[keyEnd - 1]))) {
            --keyEnd;
        }
        std::size_t keyStart = 0;
        bool matchedKey = false;
        for (const std::string_view cookie : kCookies) {
            if (matchesSuffixIcaseWord(sv, keyEnd, copyFrom, cookie, keyStart)) {
                matchedKey = true;
                break;
            }
        }
        if (!matchedKey) {
            searchPos = eqPos + 1;
            continue;
        }

        std::size_t valStart = eqPos + 1;
        while (valStart < len && isAsciiSpace(static_cast<unsigned char>(sv[valStart]))) {
            ++valStart;
        }
        std::size_t p = valStart;
        while (p < len && isNoSpaceDelimValueChar(static_cast<unsigned char>(sv[p]))) {
            ++p;
        }
        if (p == valStart) {
            searchPos = eqPos + 1;
            continue;
        }

        if (out.empty()) {
            out.reserve(len);
        }
        out.append(sv.substr(copyFrom, keyStart - copyFrom));
        out.append(sv.substr(keyStart, keyEnd - keyStart));
        out.append("=[redacted]");
        copyFrom = p;
        searchPos = p;
    }

    if (out.empty()) {
        return false;
    }
    out.append(sv.substr(copyFrom));
    utf8 = std::move(out);
    return true;
}

// Pass 6: Well-known OAuth/API token prefixes and JWTs (case-sensitive).
// Equivalent to:
//   (?:ya29\.[A-Za-z0-9._-]{8,}|AIza[0-9A-Za-z_-]{20,}|gh[pousr]_[A-Za-z0-9_]{16,}|sk-(?:live_|test_|proj-)?[A-Za-z0-9_-]{16,}|eyJ[A-Za-z0-9_-]{10,}\.eyJ[A-Za-z0-9_-]{10,}\.[A-Za-z0-9_-]{10,})
// Replacement: "[redacted]"
bool redactWellKnownTokensInPlace(std::string &utf8)
{
    const std::string_view sv(utf8);
    const std::size_t len = sv.size();
    std::string out;
    std::size_t copyFrom = 0;

    for (std::size_t i = 0; i < len; ) {
        std::size_t matchEnd = std::string_view::npos;
        switch (sv[i]) {
        case 'y':
            if (i + 13 <= len && sv.substr(i, 5) == "ya29.") {
                std::size_t p = i + 5;
                while (p < len && isYa29Char(static_cast<unsigned char>(sv[p]))) {
                    ++p;
                }
                if (p - (i + 5) >= 8) {
                    matchEnd = p;
                }
            }
            break;
        case 'A':
            if (i + 24 <= len && sv.substr(i, 4) == "AIza") {
                std::size_t p = i + 4;
                while (p < len && isUrlSafeTokenChar(static_cast<unsigned char>(sv[p]))) {
                    ++p;
                }
                if (p - (i + 4) >= 20) {
                    matchEnd = p;
                }
            }
            break;
        case 'g':
            if (i + 20 <= len && sv[i + 1] == 'h' && sv[i + 3] == '_') {
                const char kind = sv[i + 2];
                if (kind == 'p' || kind == 'o' || kind == 'u' || kind == 's' || kind == 'r') {
                    std::size_t p = i + 4;
                    while (p < len && isGhTokenChar(static_cast<unsigned char>(sv[p]))) {
                        ++p;
                    }
                    if (p - (i + 4) >= 16) {
                        matchEnd = p;
                    }
                }
            }
            break;
        case 's':
            if (i + 19 <= len && sv.substr(i, 3) == "sk-") {
                std::size_t p = i + 3;
                while (p < len && isUrlSafeTokenChar(static_cast<unsigned char>(sv[p]))) {
                    ++p;
                }
                if (p - (i + 3) >= 16) {
                    matchEnd = p;
                }
            }
            break;
        case 'e':
            if (i + 38 <= len && sv.substr(i, 3) == "eyJ") {
                std::size_t p = i + 3;
                while (p < len && isUrlSafeTokenChar(static_cast<unsigned char>(sv[p]))) {
                    ++p;
                }
                if (p - (i + 3) >= 10 && p + 4 <= len && sv.substr(p, 4) == ".eyJ") {
                    const std::size_t seg2Start = p + 4;
                    p = seg2Start;
                    while (p < len && isUrlSafeTokenChar(static_cast<unsigned char>(sv[p]))) {
                        ++p;
                    }
                    if (p - seg2Start >= 10 && p < len && sv[p] == '.') {
                        const std::size_t seg3Start = p + 1;
                        p = seg3Start;
                        while (p < len && isUrlSafeTokenChar(static_cast<unsigned char>(sv[p]))) {
                            ++p;
                        }
                        if (p - seg3Start >= 10) {
                            matchEnd = p;
                        }
                    }
                }
            }
            break;
        default:
            break;
        }

        if (matchEnd != std::string_view::npos) {
            if (out.empty()) {
                out.reserve(len);
            }
            out.append(sv.substr(copyFrom, i - copyFrom));
            out.append("[redacted]");
            copyFrom = matchEnd;
            i = matchEnd;
            continue;
        }
        ++i;
    }

    if (out.empty()) {
        return false;
    }
    out.append(sv.substr(copyFrom));
    utf8 = std::move(out);
    return true;
}

// Pass 7: URL userinfo credentials (`scheme://user:pass@host`).
// Equivalent to: \b((?:https?|wss?|ftp)://)[^/\s:@]+:[^/\s@]+@
// Replacement: "$1[redacted]@"
bool redactUrlUserInfoInPlace(std::string &utf8)
{
    static constexpr std::array<std::string_view, 5> kSchemes{
        "https",
        "http",
        "wss",
        "ftp",
        "ws",
    };

    const std::string_view sv(utf8);
    const std::size_t len = sv.size();
    std::string out;
    std::size_t copyFrom = 0;
    std::size_t searchPos = 0;

    while (searchPos < len) {
        const std::size_t sepPos = sv.find("://", searchPos);
        if (sepPos == std::string_view::npos) {
            break;
        }
        std::size_t schemeStart = 0;
        bool matchedScheme = false;
        for (const std::string_view scheme : kSchemes) {
            if (matchesSuffixIcaseWord(sv, sepPos, copyFrom, scheme, schemeStart)) {
                matchedScheme = true;
                break;
            }
        }
        if (!matchedScheme) {
            searchPos = sepPos + 3;
            continue;
        }

        const std::size_t userStart = sepPos + 3;
        std::size_t p = userStart;
        while (p < len) {
            const unsigned char ch = static_cast<unsigned char>(sv[p]);
            if (ch == '/' || ch == ':' || ch == '@' || isAsciiSpace(ch)) {
                break;
            }
            ++p;
        }
        if (p == userStart || p >= len || sv[p] != ':') {
            searchPos = sepPos + 3;
            continue;
        }
        const std::size_t passStart = p + 1;
        p = passStart;
        while (p < len) {
            const unsigned char ch = static_cast<unsigned char>(sv[p]);
            if (ch == '/' || ch == '@' || isAsciiSpace(ch)) {
                break;
            }
            ++p;
        }
        if (p == passStart || p >= len || sv[p] != '@') {
            searchPos = sepPos + 3;
            continue;
        }
        const std::size_t matchEnd = p + 1;

        if (out.empty()) {
            out.reserve(len);
        }
        out.append(sv.substr(copyFrom, schemeStart - copyFrom));
        out.append(sv.substr(schemeStart, userStart - schemeStart));
        out.append("[redacted]@");
        copyFrom = matchEnd;
        searchPos = matchEnd;
    }

    if (out.empty()) {
        return false;
    }
    out.append(sv.substr(copyFrom));
    utf8 = std::move(out);
    return true;
}

// Pass 8: Key/value assignments and URL query parameters carrying secrets.
// Equivalent to:
//   \b(access_token|refresh_token|...|cookie)\s*([:=])\s*(?:"[^"]*"|'[^']*'|[^\s&,;}\]\)\r\n]+)
// Replacement: "$1$2[redacted]"
bool redactSecretAssignmentsInPlace(std::string &utf8)
{
    static constexpr std::array<std::string_view, 25> kKeys{
        "vault_passphrase",
        "session_secret",
        "refresh_token",
        "session_token",
        "client_secret",
        "shared_secret",
        "access_token",
        "bearer_token",
        "secret_value",
        "oauth_token",
        "session_key",
        "private_key",
        "signing_key",
        "auth_token",
        "passphrase",
        "x-api-key",
        "x_api_key",
        "id_token",
        "password",
        "api_key",
        "apikey",
        "secret",
        "passwd",
        "cookie",
        "token",
    };

    const std::string_view sv(utf8);
    const std::size_t len = sv.size();
    std::string out;
    std::size_t copyFrom = 0;
    std::size_t searchPos = 0;

    while (searchPos < len) {
        const std::size_t sepPos = sv.find_first_of(":=", searchPos);
        if (sepPos == std::string_view::npos) {
            break;
        }
        std::size_t keyEnd = sepPos;
        while (keyEnd > copyFrom && isAsciiSpace(static_cast<unsigned char>(sv[keyEnd - 1]))) {
            --keyEnd;
        }
        std::size_t keyStart = 0;
        bool matchedKey = false;
        for (const std::string_view key : kKeys) {
            if (matchesSuffixIcaseWord(sv, keyEnd, copyFrom, key, keyStart)) {
                matchedKey = true;
                break;
            }
        }
        if (!matchedKey) {
            searchPos = sepPos + 1;
            continue;
        }

        std::size_t valStart = sepPos + 1;
        while (valStart < len && isAsciiSpace(static_cast<unsigned char>(sv[valStart]))) {
            ++valStart;
        }
        if (valStart >= len) {
            searchPos = sepPos + 1;
            continue;
        }

        std::size_t matchEnd = std::string_view::npos;
        if (sv[valStart] == '"') {
            const std::size_t closeQuote = sv.find('"', valStart + 1);
            if (closeQuote != std::string_view::npos) {
                matchEnd = closeQuote + 1;
            }
        } else if (sv[valStart] == '\'') {
            const std::size_t closeQuote = sv.find('\'', valStart + 1);
            if (closeQuote != std::string_view::npos) {
                matchEnd = closeQuote + 1;
            }
        }
        if (matchEnd == std::string_view::npos) {
            std::size_t p = valStart;
            while (p < len && isAssignValueChar(static_cast<unsigned char>(sv[p]))) {
                ++p;
            }
            if (p == valStart) {
                searchPos = sepPos + 1;
                continue;
            }
            matchEnd = p;
        }

        if (out.empty()) {
            out.reserve(len);
        }
        out.append(sv.substr(copyFrom, keyStart - copyFrom));
        out.append(sv.substr(keyStart, keyEnd - keyStart));
        out.push_back(sv[sepPos]);
        out.append("[redacted]");
        copyFrom = matchEnd;
        searchPos = matchEnd;
    }

    if (out.empty()) {
        return false;
    }
    out.append(sv.substr(copyFrom));
    utf8 = std::move(out);
    return true;
}

bool redactPatternsInPlace(std::string &utf8)
{
    if (utf8.empty()) {
        return false;
    }
    const PatternPrefilter filter = PatternPrefilter::scan(utf8);
    if (!filter.mayMatchAny(utf8.size())) {
        return false;
    }

    bool changed = false;
    if (filter.mayMatchPem(utf8.size())) {
        changed = redactPemPrivateKeysInPlace(utf8) || changed;
    }
    if (filter.mayMatchAuthHeader(utf8.size())) {
        changed = redactAuthHeadersInPlace(utf8) || changed;
    }
    if (filter.mayMatchBearerOrBasic(utf8.size())) {
        changed = redactBearerOrBasicInPlace(utf8) || changed;
    }
    if (filter.mayMatchCookieHeader(utf8.size())) {
        changed = redactCookieHeadersInPlace(utf8) || changed;
    }
    if (filter.mayMatchCookieAssignments(utf8.size())) {
        changed = redactCookieAssignmentsInPlace(utf8) || changed;
    }
    if (filter.mayMatchWellKnownTokens(utf8.size())) {
        changed = redactWellKnownTokensInPlace(utf8) || changed;
    }
    if (filter.mayMatchUrlUserInfo(utf8.size())) {
        changed = redactUrlUserInfoInPlace(utf8) || changed;
    }
    if (filter.mayMatchSecretAssignments(utf8.size())) {
        changed = redactSecretAssignmentsInPlace(utf8) || changed;
    }
    return changed;
}

} // namespace

SecretRedactor::TokenSnapshot::~TokenSnapshot()
{
    for (std::string &token : tokens) {
        SecretRedactor::wipeString(token);
    }
    tokens.clear();
}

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
    m_sortedTokens.reset();
    m_hasSecrets.store(false, std::memory_order_release);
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

void SecretRedactor::rebuildTokenSnapshotLocked()
{
    if (m_secrets.empty()) {
        m_sortedTokens.reset();
        m_hasSecrets.store(false, std::memory_order_release);
        return;
    }
    auto snap = std::make_shared<TokenSnapshot>();
    snap->tokens.reserve(m_secrets.size() * 4);
    for (const auto &[entryId, entry] : m_secrets) {
        (void)entryId;
        if (!entry.raw.empty()) snap->tokens.push_back(entry.raw);
        if (!entry.percentEncoded.empty()) snap->tokens.push_back(entry.percentEncoded);
        if (!entry.base64.empty()) snap->tokens.push_back(entry.base64);
        if (!entry.base64Url.empty()) snap->tokens.push_back(entry.base64Url);
    }
    std::sort(snap->tokens.begin(), snap->tokens.end(), [](const std::string &a, const std::string &b) {
        return a.size() > b.size();
    });
    m_sortedTokens = std::move(snap);
    m_hasSecrets.store(true, std::memory_order_release);
}

bool SecretRedactor::mightRedactString(std::string_view text) const noexcept
{
    if (text.empty()) {
        return false;
    }
    if (m_hasSecrets.load(std::memory_order_acquire)) {
        return true;
    }
    return PatternPrefilter::scan(text).mayMatchAny(text.size());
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
    rebuildTokenSnapshotLocked();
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
            rebuildTokenSnapshotLocked();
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
    char stackBuf[128];
    std::string heapBuf;
    const std::string_view normalized = normalizeKeyInto(key, stackBuf, heapBuf);
    return isNormalizedKeySensitive(normalized);
}

bool SecretRedactor::redactLiveSecretsInPlace(std::string &text) const
{
    constexpr std::string_view kPlaceholder = "[redacted]";
    bool changed = false;
    if (m_hasSecrets.load(std::memory_order_acquire)) {
        std::shared_ptr<const TokenSnapshot> snapshot;
        {
            std::scoped_lock lock(m_mutex);
            snapshot = m_sortedTokens;
        }
        if (snapshot != nullptr) {
            for (const std::string &token : snapshot->tokens) {
                if (replaceAllInPlace(text, token, kPlaceholder)) {
                    changed = true;
                }
            }
        }
    }
    return changed;
}

bool SecretRedactor::redactStringInPlace(std::string &text) const
{
    if (text.empty()) {
        return false;
    }
    const bool live = redactLiveSecretsInPlace(text);
    return redactPatternsInPlace(text) || live;
}

std::string SecretRedactor::redactString(std::string text) const
{
    redactStringInPlace(text);
    return text;
}

void SecretRedactor::redactValueInPlace(native::Json &value, int depth) const
{
    redactFieldInPlace(value, depth, false);
}

void SecretRedactor::redactFieldInPlace(native::Json &value, int depth, bool libraryText, bool libraryRows) const
{
    if (depth >= kMaxJsonDepth) {
        value = std::string("[redacted]");
        return;
    }
    if (value.is_string()) {
        std::string &text = value.get_ref<std::string &>();
        if (libraryText && text.find("://") == std::string::npos) {
            redactLiveSecretsInPlace(text);
            redactAuthHeadersInPlace(text);
        } else {
            redactStringInPlace(text);
        }
        return;
    }
    if (value.is_object()) {
        redactObjectInPlace(value, depth, libraryRows);
        return;
    }
    if (value.is_array()) {
        for (auto &item : value) {
            redactFieldInPlace(item, depth + 1, libraryText, libraryRows);
        }
        return;
    }
}

void SecretRedactor::redactJsonInPlace(native::Json &object, int depth) const
{
    redactObjectInPlace(object, depth, false);
}

void SecretRedactor::redactObjectInPlace(native::Json &object, int depth, bool libraryRow) const
{
    if (!object.is_object()) {
        object = native::Json::object();
        return;
    }
    if (depth >= kMaxJsonDepth) {
        object = native::Json{{"redacted", true}};
        return;
    }
    const bool protectedContainer = isProtectedContainerObject(object);

    bool hasKeyToRename = false;
    for (auto it = object.begin(); it != object.end(); ++it) {
        if (mightRedactString(it.key())) {
            std::string candidate(it.key());
            if (redactStringInPlace(candidate)) {
                hasKeyToRename = true;
                break;
            }
        }
    }

    char stackBuf[128];
    std::string heapBuf;
    for (auto it = object.begin(); !libraryRow && it != object.end(); ++it) {
        libraryRow = isMusicField(normalizeKeyInto(it.key(), stackBuf, heapBuf));
    }
    if (!hasKeyToRename) {
        for (auto it = object.begin(); it != object.end(); ++it) {
            const std::string_view normalized = normalizeKeyInto(it.key(), stackBuf, heapBuf);
            const bool allowBoolMetadata = it.value().is_boolean()
                && normalized == "prompt_secret";
            if ((!allowBoolMetadata && isNormalizedKeySensitive(normalized))
                || (protectedContainer && isProtectedContentField(normalized))) {
                it.value() = "[redacted]";
                continue;
            }
            redactFieldInPlace(it.value(), depth + 1, isLibraryTextField(normalized, libraryRow),
                               holdsLibraryRows(normalized));
        }
        return;
    }

    native::Json sanitized = native::Json::object();
    for (auto it = object.begin(); it != object.end(); ++it) {
        const std::string_view normalized = normalizeKeyInto(it.key(), stackBuf, heapBuf);
        std::string safeKey = redactString(it.key());
        const bool allowBoolMetadata = it.value().is_boolean()
            && normalized == "prompt_secret";
        if ((!allowBoolMetadata && isNormalizedKeySensitive(normalized))
            || (protectedContainer && isProtectedContentField(normalized))) {
            sanitized[std::move(safeKey)] = "[redacted]";
            continue;
        }
        redactFieldInPlace(it.value(), depth + 1, isLibraryTextField(normalized, libraryRow),
                           holdsLibraryRows(normalized));
        sanitized[std::move(safeKey)] = std::move(it.value());
    }
    object = std::move(sanitized);
}

void SecretRedactor::redactArrayInPlace(native::Json &array, int depth) const
{
    if (!array.is_array()) {
        array = native::Json::array();
        return;
    }
    if (depth >= kMaxJsonDepth) {
        array = native::Json::array({"[redacted]"});
        return;
    }
    for (auto &item : array) {
        redactValueInPlace(item, depth + 1);
    }
}

native::Json SecretRedactor::redactValue(const native::Json &value, int depth) const
{
    native::Json copy = value;
    redactValueInPlace(copy, depth);
    return copy;
}

native::Json SecretRedactor::redactJson(const native::Json &object, int depth) const
{
    if (!object.is_object()) {
        return native::Json::object();
    }
    if (depth >= kMaxJsonDepth) {
        return native::Json{{"redacted", true}};
    }
    native::Json copy = object;
    redactJsonInPlace(copy, depth);
    return copy;
}

native::Json SecretRedactor::redactArray(const native::Json &array, int depth) const
{
    if (!array.is_array()) {
        return native::Json::array();
    }
    if (depth >= kMaxJsonDepth) {
        return native::Json::array({"[redacted]"});
    }
    native::Json copy = array;
    redactArrayInPlace(copy, depth);
    return copy;
}

} // namespace muzaiten

#pragma once

#include "native/JsonFwd.h"

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace muzaiten {

// Redaction barrier for projections, traces, status/diagnostic payloads, and
// error messages. Combines three layers:
//   1. Exact-match scrubbing of live registered secrets (session-memory values,
//      vault passphrases, keyring payloads, protected-field text) in raw,
//      URL-encoded, and Base64 forms.
//   2. Pattern scrubbing of embedded credentials (Bearer/Basic headers, OAuth
//      tokens, cookies, API keys, JWTs, PEM keys, URL userinfo).
//   3. Structural scrubbing of sensitive JSON keys and protected-field objects.
// JSON fields that carry titles, names and paths skip layer 2 unless the value
// is a URL: an album called "Cookie: ..." or a folder with "Disk-..." in its
// name is not a credential, and clients send paths back to select a track.
class SecretRedactor final {
public:
    class ScopedSecret final {
    public:
        ScopedSecret() = default;
        ScopedSecret(SecretRedactor &redactor, std::string_view value);
        ~ScopedSecret();

        ScopedSecret(const ScopedSecret &) = delete;
        ScopedSecret &operator=(const ScopedSecret &) = delete;
        ScopedSecret(ScopedSecret &&other) noexcept;
        ScopedSecret &operator=(ScopedSecret &&other) noexcept;

        void reset();
        bool active() const { return m_redactor != nullptr && m_handle != 0; }

    private:
        SecretRedactor *m_redactor = nullptr;
        std::uint64_t m_handle = 0;
    };

    SecretRedactor() = default;
    ~SecretRedactor();

    SecretRedactor(const SecretRedactor &) = delete;
    SecretRedactor &operator=(const SecretRedactor &) = delete;

    static SecretRedactor &global();

    // Registers a live sensitive value so any subsequent output redaction scrubs
    // it verbatim as well as in percent-encoded and Base64 forms. Values shorter
    // than 6 bytes or containing only whitespace are ignored (returns 0).
    std::uint64_t registerProtectedValue(std::string_view value);
    void unregisterProtectedValue(std::uint64_t handle);
    int registeredCount() const;

    std::string redactString(std::string text) const;
    bool redactStringInPlace(std::string &text) const;
    native::Json redactValue(const native::Json &value, int depth = 0) const;
    native::Json redactJson(const native::Json &object, int depth = 0) const;
    native::Json redactArray(const native::Json &array, int depth = 0) const;
    void redactValueInPlace(native::Json &value, int depth = 0) const;
    void redactJsonInPlace(native::Json &object, int depth = 0) const;
    void redactArrayInPlace(native::Json &array, int depth = 0) const;

    static bool isSensitiveKey(std::string_view key);

private:
    struct RegisteredSecret {
        std::string raw;
        std::string percentEncoded;
        std::string base64;
        std::string base64Url;
        int refCount = 1;
    };

    struct TokenSnapshot {
        std::vector<std::string> tokens;
        ~TokenSnapshot();
    };

    static void wipeString(std::string &text);
    static void wipeEntry(RegisteredSecret &entry);
    void rebuildTokenSnapshotLocked();
    bool mightRedactString(std::string_view text) const noexcept;
    bool redactLiveSecretsInPlace(std::string &text) const;
    void redactFieldInPlace(native::Json &value, int depth, bool libraryText, bool libraryRows = false) const;
    void redactObjectInPlace(native::Json &object, int depth, bool libraryRow) const;

    mutable std::mutex m_mutex;
    std::uint64_t m_nextHandle = 0;
    std::uint64_t m_nextEntryId = 0;
    std::unordered_map<std::uint64_t, std::uint64_t> m_handleToEntry;
    std::unordered_map<std::uint64_t, RegisteredSecret> m_secrets;
    std::atomic<bool> m_hasSecrets{false};
    std::shared_ptr<const TokenSnapshot> m_sortedTokens;
};

} // namespace muzaiten

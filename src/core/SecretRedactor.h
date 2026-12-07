#pragma once

#include <QByteArray>
#include <QByteArrayView>
#include <QHash>
#include <QJsonArray>
#include <QJsonObject>
#include <QJsonValue>
#include <QString>
#include <QStringView>
#include <QtTypes>

#include <mutex>

namespace muzaiten {

// Redaction barrier for projections, traces, status/diagnostic payloads, and
// error messages. Combines three layers:
//   1. Exact-match scrubbing of live registered secrets (session-memory values,
//      vault passphrases, keyring payloads, protected-field text) in raw,
//      URL-encoded, and Base64 forms.
//   2. Pattern scrubbing of embedded credentials (Bearer/Basic headers, OAuth
//      tokens, cookies, API keys, JWTs, PEM keys, URL userinfo).
//   3. Structural scrubbing of sensitive JSON keys and protected-field objects.
class SecretRedactor final {
public:
    class ScopedSecret final {
    public:
        ScopedSecret() = default;
        ScopedSecret(SecretRedactor &redactor, QByteArrayView value);
        ~ScopedSecret();

        ScopedSecret(const ScopedSecret &) = delete;
        ScopedSecret &operator=(const ScopedSecret &) = delete;
        ScopedSecret(ScopedSecret &&other) noexcept;
        ScopedSecret &operator=(ScopedSecret &&other) noexcept;

        void reset();
        bool active() const { return m_redactor != nullptr && m_handle != 0; }

    private:
        SecretRedactor *m_redactor = nullptr;
        quint64 m_handle = 0;
    };

    SecretRedactor() = default;
    ~SecretRedactor();

    SecretRedactor(const SecretRedactor &) = delete;
    SecretRedactor &operator=(const SecretRedactor &) = delete;

    static SecretRedactor &global();

    // Registers a live sensitive value so any subsequent output redaction scrubs
    // it verbatim as well as in percent-encoded and Base64 forms. Values shorter
    // than 6 bytes or containing only whitespace are ignored (returns 0).
    quint64 registerProtectedValue(QByteArrayView value);
    void unregisterProtectedValue(quint64 handle);
    int registeredCount() const;

    QString redactString(QString text) const;
    QJsonValue redactValue(const QJsonValue &value, int depth = 0) const;
    QJsonObject redactJson(const QJsonObject &object, int depth = 0) const;
    QJsonArray redactArray(const QJsonArray &array, int depth = 0) const;

    static bool isSensitiveKey(QStringView key);

private:
    struct RegisteredSecret {
        QByteArray raw;
        QString utf8;
        QString percentEncoded;
        QString base64;
        QString base64Url;
        int refCount = 1;
    };

    static void wipeBytes(QByteArray &bytes);
    static void wipeString(QString &text);
    static void wipeEntry(RegisteredSecret &entry);

    mutable std::mutex m_mutex;
    quint64 m_nextHandle = 0;
    quint64 m_nextEntryId = 0;
    QHash<quint64, quint64> m_handleToEntry;
    QHash<quint64, RegisteredSecret> m_secrets;
};

} // namespace muzaiten

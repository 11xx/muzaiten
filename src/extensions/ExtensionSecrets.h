#pragma once

#include "extensions/ExtensionTypes.h"
#include "native/Deadline.h"
#include <optional>
#include <functional>
#include <memory>

class ExtensionSecrets final {
public:
    enum class Operation { Get, Put, Delete, PutIfMissing, DeleteIfEqual };
    enum class Result {
        Ok, Missing, Locked, Denied, Unavailable, Busy, Cancelled, ReadOnly,
        Damaged, Unsupported, AuthenticationFailed, InvalidPassphrase, WrongProfile, Conflict, VolatileDestination
    };
    static inline const QString capability = QStringLiteral("secrets");
    static constexpr qsizetype maxValueBytes = 16 * 1024;
    static constexpr qsizetype maxPassphraseBytes = 1024;

    struct Sensitive {
        explicit Sensitive(QByteArray value);
        explicit Sensitive(QByteArrayView value);
        ~Sensitive();
        Sensitive(const Sensitive &) = delete;
        Sensitive &operator=(const Sensitive &) = delete;
        QByteArray bytes;
        quint64 redactionHandle = 0;
    private:
        unsigned char *lockedData = nullptr;
        qsizetype lockedSize = 0;
        void initFromView(QByteArrayView value);
    };
    using Value = std::shared_ptr<const Sensitive>;
    static void wipe(QByteArray &bytes);
    static void wipe(QString &text);
    static Value passphrase(QString text);

    struct VaultState {
        Result result = Result::Locked;
        bool unlocked = false;
        bool opening = false;
    };
    struct SlotTransfer {
        QString slot;
        Result result;
        std::optional<Result> sourceRemoval;
    };
    struct TransferReport {
        Result result = Result::Ok;
        QList<SlotTransfer> entries;
    };

    using Active = std::function<bool()>;
    using Reply = std::function<void(Result, QByteArrayView)>;
    using TransferReply = std::function<void(TransferReport)>;

    explicit ExtensionSecrets(QStringList profilePaths, QString stateRoot, ExtensionSecretBackend backend);
    ~ExtensionSecrets();

    ExtensionSecrets(const ExtensionSecrets &) = delete;
    ExtensionSecrets &operator=(const ExtensionSecrets &) = delete;
    ExtensionSecretStatus status() const;
    void selectBackend(ExtensionSecretBackend backend);
    VaultState vaultState() const;
    bool vaultExists() const;
    void openVault(bool create, Value passphrase);
    void lockVault();
    void transfer(const QString &extension, const QByteArray &fingerprint, const QString &connection,
                  const QStringList &registeredSlots, ExtensionSecretBackend source, ExtensionSecretBackend destination,
                  bool removeVaultSource, Active active, TransferReply reply);
    void request(const QString &extension, const QByteArray &fingerprint, const QString &connection,
                 const QString &slot, Operation operation, QByteArray value, muzaiten::native::Deadline deadline,
                 Active active, Reply reply);
    enum class HostOperation { Get, Copy, Delete, Probe };
    void requestScrobbler(ExtensionSecretBackend backend, const QString &destination, const QString &incarnation,
                          HostOperation operation, Value value, Active active, Reply reply);
    void discard(const QString &extension, const QByteArray &fingerprint, const QString &connection,
                 const QString &slot, ExtensionSecretBackend backend, Reply reply);
    void stop();
    bool idle() const;

    std::function<void()> changed;
    std::function<void()> vaultChanged;

private:
    class Impl;
    std::unique_ptr<Impl> d;
};

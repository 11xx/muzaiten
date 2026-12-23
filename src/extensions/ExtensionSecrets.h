#pragma once

#include "extensions/SecretTypes.h"
#include "native/Deadline.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

class ExtensionSecrets final {
public:
    enum class Operation { Get, Put, Delete, PutIfMissing, DeleteIfEqual };
    enum class Result {
        Ok, Missing, Locked, Denied, Unavailable, Busy, Cancelled, ReadOnly,
        Damaged, Unsupported, AuthenticationFailed, InvalidPassphrase, WrongProfile, Conflict, VolatileDestination
    };
    static inline const std::string capability = "secrets";
    static constexpr std::size_t maxValueBytes = 16 * 1024;
    static constexpr std::size_t maxPassphraseBytes = 1024;

    struct Sensitive {
        explicit Sensitive(std::string value);
        explicit Sensitive(std::string_view value);
        ~Sensitive();
        Sensitive(const Sensitive &) = delete;
        Sensitive &operator=(const Sensitive &) = delete;
        std::string_view bytes;
        std::uint64_t redactionHandle = 0;
    private:
        unsigned char *lockedData = nullptr;
        std::size_t lockedSize = 0;
        std::string fallbackStorage;
        void initFromView(std::string_view value);
    };
    using Value = std::shared_ptr<const Sensitive>;
    static void wipe(std::string &bytes);
    static Value passphrase(std::string text);

    struct VaultState {
        Result result = Result::Locked;
        bool unlocked = false;
        bool opening = false;
    };
    struct SlotTransfer {
        std::string slot;
        Result result;
        std::optional<Result> sourceRemoval;
    };
    struct TransferReport {
        Result result = Result::Ok;
        std::vector<SlotTransfer> entries;
    };

    using Active = std::function<bool()>;
    using Reply = std::function<void(Result, std::string_view)>;
    using TransferReply = std::function<void(TransferReport)>;

    explicit ExtensionSecrets(std::vector<std::string> profilePaths, std::string stateRoot,
                              ExtensionSecretBackend backend);
    ~ExtensionSecrets();

    ExtensionSecrets(const ExtensionSecrets &) = delete;
    ExtensionSecrets &operator=(const ExtensionSecrets &) = delete;
    ExtensionSecretStatus status() const;
    void selectBackend(ExtensionSecretBackend backend);
    VaultState vaultState() const;
    bool vaultExists() const;
    void openVault(bool create, Value passphrase);
    void lockVault();
    void transfer(const std::string &extension, std::string_view fingerprint, const std::string &connection,
                  const std::vector<std::string> &registeredSlots, ExtensionSecretBackend source,
                  ExtensionSecretBackend destination, bool removeVaultSource, Active active, TransferReply reply);
    void request(const std::string &extension, std::string_view fingerprint, const std::string &connection,
                 const std::string &slot, Operation operation, std::string value,
                 muzaiten::native::Deadline deadline, Active active, Reply reply);
    enum class HostOperation { Get, Copy, Delete, Probe };
    void requestScrobbler(ExtensionSecretBackend backend, const std::string &destination,
                          const std::string &incarnation, HostOperation operation, Value value,
                          Active active, Reply reply);
    void discard(const std::string &extension, std::string_view fingerprint, const std::string &connection,
                 const std::string &slot, ExtensionSecretBackend backend, Reply reply);
    void stop();
    bool idle() const;

    std::function<void()> changed;
    std::function<void()> vaultChanged;

private:
    class Impl;
    std::unique_ptr<Impl> d;
};

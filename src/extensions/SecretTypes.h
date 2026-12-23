#pragma once

#include "native/JsonFwd.h"

#include <string>

enum class ExtensionSecretBackend { Keyring = 0, SessionMemory = 1, Passphrase = 2 };

inline std::string extensionSecretBackendName(ExtensionSecretBackend backend)
{
    switch (backend) {
    case ExtensionSecretBackend::Keyring: return "keyring";
    case ExtensionSecretBackend::SessionMemory: return "session-memory";
    case ExtensionSecretBackend::Passphrase: return "passphrase";
    }
    return "keyring";
}

enum class ExtensionSecretHealth {
    Unchecked, Ready, Locked, Denied, Unavailable, ReadOnly, Damaged,
    Unsupported, AuthenticationFailed, WrongProfile
};

struct ExtensionSecretStatus {
    ExtensionSecretBackend backend = ExtensionSecretBackend::Keyring;
    ExtensionSecretHealth health = ExtensionSecretHealth::Unchecked;

    muzaiten::native::Json toJson() const;
};

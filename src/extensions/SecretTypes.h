#pragma once

#include "native/Json.h"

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

    muzaiten::native::Json toJson() const
    {
        const char *state = "unchecked";
        switch (health) {
        case ExtensionSecretHealth::Unchecked: state = "unchecked"; break;
        case ExtensionSecretHealth::Ready: state = "ready"; break;
        case ExtensionSecretHealth::Locked: state = "locked"; break;
        case ExtensionSecretHealth::Denied: state = "denied"; break;
        case ExtensionSecretHealth::Unavailable: state = "unavailable"; break;
        case ExtensionSecretHealth::ReadOnly: state = "read-only"; break;
        case ExtensionSecretHealth::Damaged: state = "damaged"; break;
        case ExtensionSecretHealth::Unsupported: state = "unsupported"; break;
        case ExtensionSecretHealth::AuthenticationFailed: state = "authentication-failed"; break;
        case ExtensionSecretHealth::WrongProfile: state = "wrong-profile"; break;
        }
        const bool session = backend == ExtensionSecretBackend::SessionMemory;
        return {{"backend", extensionSecretBackendName(backend)},
                {"state", state}, {"persistent", !session}};
    }
};

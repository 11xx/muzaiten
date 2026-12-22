#pragma once

#include "extensions/ExtensionSecrets.h"
#include <QByteArrayView>

namespace ExtensionSecretVault {

class Key;
using Unlocked = std::shared_ptr<const Key>;

struct Opened {
    ExtensionSecrets::Result result;
    Unlocked key;
};

ExtensionSecrets::Result lockedSlotStatus(const QString &stateRoot);
Opened open(const QString &stateRoot, QByteArrayView scope, bool create, QByteArrayView passphrase,
            const ExtensionSecrets::Active &current);
ExtensionSecrets::Result access(const QString &stateRoot, QByteArrayView scope, const Unlocked &key,
                                QByteArrayView slot, ExtensionSecrets::Operation operation, QByteArrayView value,
                                QByteArray &output, const ExtensionSecrets::Active &current);
ExtensionSecrets::Result access(const QString &stateRoot, QByteArrayView scope, const Unlocked &key,
                                QByteArrayView slot, ExtensionSecrets::Operation operation, QByteArrayView value,
                                ExtensionSecrets::Value &output, const ExtensionSecrets::Active &current);

}

#pragma once

#include "extensions/ExtensionSecrets.h"

#include <string>
#include <string_view>

namespace ExtensionSecretVault {

class Key;
using Unlocked = std::shared_ptr<const Key>;

struct Opened {
    ExtensionSecrets::Result result;
    Unlocked key;
};

ExtensionSecrets::Result lockedSlotStatus(const std::string &stateRoot);
Opened open(const std::string &stateRoot, std::string_view scope, bool create, std::string_view passphrase,
            const ExtensionSecrets::Active &current);
ExtensionSecrets::Result access(const std::string &stateRoot, std::string_view scope, const Unlocked &key,
                                std::string_view slot, ExtensionSecrets::Operation operation, std::string_view value,
                                std::string &output, const ExtensionSecrets::Active &current);
ExtensionSecrets::Result access(const std::string &stateRoot, std::string_view scope, const Unlocked &key,
                                std::string_view slot, ExtensionSecrets::Operation operation, std::string_view value,
                                ExtensionSecrets::Value &output, const ExtensionSecrets::Active &current);

}

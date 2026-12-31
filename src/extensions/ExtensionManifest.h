#pragma once

#include "extensions/ExtensionTypes.h"

#include <string>
#include <vector>

namespace ExtensionProtocol {
inline const muzaiten::native::Json versions = muzaiten::native::Json::array({1});
// Recognized wire features outside the supported host registry have safe diagnostic names.
inline const std::vector<std::string> unavailableFeatures{"presentation"};
inline const std::string prefetch = "prefetch";
inline const std::string activationCheck = "activation-check";
inline const std::vector<std::string> features{"stream-transport", "streaming-capacity",
                                               prefetch, "services", activationCheck};
}

struct ExtensionActivationCheck {
    bool declared = false;
    std::vector<std::string> arguments;
    int timeoutMs = 15000;
    bool requiresNetwork = false;
    bool operator==(const ExtensionActivationCheck &) const = default;
};

struct ExtensionManifest {
    ExtensionStatus status;
    std::string path;
    std::vector<std::string> arguments, secretSlots;
    muzaiten::native::Json protocolVersions = muzaiten::native::Json::array();
    std::vector<std::string> negotiatedFeatures;
    ExtensionActivationCheck activationCheck;
    std::string fingerprint;
    bool valid = false;
};
namespace ExtensionManifestReader {
// dataRoot holds each extension's working directory, where launch resolves relative arguments.
ExtensionManifest read(const std::string &path, const std::string &dataRoot);
// Discovery returns descriptors. Approval and launch use a fully fingerprinted read.
std::vector<ExtensionManifest> discover(const std::vector<std::string> &directories);
}

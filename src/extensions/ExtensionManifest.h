#pragma once

#include "extensions/ExtensionTypes.h"
#include "native/FileAccessLimit.h"

#include <expected>
#include <filesystem>
#include <memory>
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
// For a program of an extension that promises to work with its own files: its
// package and the system to read, and `own` to write.
std::expected<std::shared_ptr<const muzaiten::native::FileAccessLimit>, std::string> limitToOwnFiles(
    const ExtensionManifest &manifest, std::vector<std::filesystem::path> own);

namespace ExtensionManifestReader {
ExtensionManifest read(const std::string &path);
// Discovery returns descriptors. Approval and launch use a fully fingerprinted read.
std::vector<ExtensionManifest> discover(const std::vector<std::string> &directories);
}

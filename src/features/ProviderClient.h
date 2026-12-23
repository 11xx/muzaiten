#pragma once

#include "native/Json.h"

#include <functional>
#include <optional>
#include <string>

namespace FeatureProvider {

struct Resolved {
    std::string path;
    std::string source;
    muzaiten::native::Json capabilities = muzaiten::native::Json::object();
};

struct Invocation {
    int exitCode = 4;
    muzaiten::native::Json result = muzaiten::native::Json::object();
    std::string errorCode;
    std::string errorMessage;
};

std::optional<Resolved> discover(const std::string &explicitPath, const std::string &savedPath);

// First candidate that exists and is executable, WITHOUT the capabilities
// handshake (capabilities left empty). Interactive one-shot operations use
// this to avoid paying a full provider process just to probe; callers must
// fall back to discover() when the trusted invocation fails.
std::optional<Resolved> resolveTrusted(const std::string &explicitPath, const std::string &savedPath);

Invocation invoke(const std::string &path,
                  const std::string &operation,
                  const muzaiten::native::Json &parameters,
                  bool relayJsonl,
                  const std::function<bool()> &canceled,
                  int operationTimeoutMs = 5'000,
                  int idleTimeoutMs = 0);

} // namespace FeatureProvider

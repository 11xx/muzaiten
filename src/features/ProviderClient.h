#pragma once

#include "native/Json.h"

#include <QString>

#include <functional>
#include <optional>

namespace FeatureProvider {

struct Resolved {
    QString path;
    QString source;
    muzaiten::native::Json capabilities = muzaiten::native::Json::object();
};

struct Invocation {
    int exitCode = 4;
    muzaiten::native::Json result = muzaiten::native::Json::object();
    QString errorCode;
    QString errorMessage;
};

std::optional<Resolved> discover(const QString &explicitPath, const QString &savedPath);

// First candidate that exists and is executable, WITHOUT the capabilities
// handshake (capabilities left empty). Interactive one-shot operations use
// this to avoid paying a full provider process just to probe; callers must
// fall back to discover() when the trusted invocation fails.
std::optional<Resolved> resolveTrusted(const QString &explicitPath, const QString &savedPath);

Invocation invoke(const QString &path,
                  const QString &operation,
                  const muzaiten::native::Json &parameters,
                  bool relayJsonl,
                  const std::function<bool()> &canceled,
                  int operationTimeoutMs = 5'000,
                  int idleTimeoutMs = 0);

} // namespace FeatureProvider

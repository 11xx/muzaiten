#pragma once

#include "extensions/ExtensionTypes.h"
#include <QByteArray>

namespace ExtensionProtocol {
inline const muzaiten::native::Json versions = muzaiten::native::Json::array({1});
// Recognized wire features outside the supported host registry have safe diagnostic names.
inline const QStringList unavailableFeatures{QStringLiteral("presentation")};
inline const QString prefetch = QStringLiteral("prefetch");
inline const QString activationCheck = QStringLiteral("activation-check");
inline const QStringList features{QStringLiteral("stream-transport"), QStringLiteral("streaming-capacity"),
                                  prefetch, QStringLiteral("services"), activationCheck};
}

struct ExtensionActivationCheck {
    bool declared = false;
    QStringList arguments;
    int timeoutMs = 15000;
    bool requiresNetwork = false;
    bool operator==(const ExtensionActivationCheck &) const = default;
};

struct ExtensionManifest {
    ExtensionStatus status;
    QString path;
    QStringList arguments, secretSlots;
    muzaiten::native::Json protocolVersions = muzaiten::native::Json::array();
    QStringList negotiatedFeatures;
    ExtensionActivationCheck activationCheck;
    QByteArray fingerprint;
    bool valid = false;
};
namespace ExtensionManifestReader {
ExtensionManifest read(const QString &path);
// Discovery returns descriptors. Approval and launch use a fully fingerprinted read.
QVector<ExtensionManifest> discover(const QStringList &directories);
}

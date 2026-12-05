#pragma once

#include "extensions/ExtensionTypes.h"
#include <QByteArray>

namespace ExtensionProtocol {
inline const QJsonArray versions{1};
// Recognized wire features outside the supported host registry have safe diagnostic names.
inline const QStringList unavailableFeatures{QStringLiteral("presentation")};
inline const QString prefetch = QStringLiteral("prefetch");
inline const QStringList features{QStringLiteral("stream-transport"), QStringLiteral("streaming-capacity"),
                                  prefetch, QStringLiteral("services")};
}

struct ExtensionManifest {
    ExtensionStatus status;
    QString path;
    QStringList arguments, secretSlots;
    QJsonArray protocolVersions;
    QStringList negotiatedFeatures;
    QByteArray fingerprint;
    bool valid = false;
};
namespace ExtensionManifestReader {
ExtensionManifest read(const QString &path);
// Discovery returns descriptors. Approval and launch use a fully fingerprinted read.
QVector<ExtensionManifest> discover(const QStringList &directories);
}

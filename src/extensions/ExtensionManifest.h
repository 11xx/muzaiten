#pragma once

#include "extensions/ExtensionTypes.h"
#include <QByteArray>

struct ExtensionManifest {
    ExtensionStatus status;
    QString path;
    QStringList arguments, secretSlots;
    QByteArray fingerprint;
    bool valid = false;
};
namespace ExtensionManifestReader {
ExtensionManifest read(const QString &path);
// Discovery returns descriptors. Approval and launch use a fully fingerprinted read.
QVector<ExtensionManifest> discover(const QStringList &directories);
}

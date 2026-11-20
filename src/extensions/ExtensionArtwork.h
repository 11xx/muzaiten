#pragma once

#include "extensions/ExtensionCatalogue.h"

namespace ExtensionArtwork {
inline const QString capability = QStringLiteral("resource.fetch");
inline constexpr int maxPending = 2;
inline constexpr int deadlineMs = 8000;
inline constexpr qsizetype maxEncoded = 8 * 1024 * 1024;
inline constexpr qsizetype maxPixelsBytes = 64 * 1024 * 1024;
inline constexpr int maxDimension = 32768;

struct Image {
    QByteArray encoded, sha256, rgba;
    QString mime;
    int width = 0, height = 0;
};

struct Result {
    ExtensionCatalogue::Session session;
    QUuid artwork;
    Image image;
};
using Reply = std::function<void(Async::Result<Result>)>;
}

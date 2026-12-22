#pragma once

#include "core/Track.h"

#include <QSet>
#include <QString>
#include <QVector>

class LibraryScanner final {
public:
    LibraryScanner() = default;

    QVector<Track> scan(const QString &rootPath) const;
    static bool isSupportedAudioFile(const QString &path);
    // Lowercased audio file suffixes (without the dot). Exposed so the parallel
    // walker can classify entries without extra path metadata queries per file.
    static const QSet<QString> &supportedAudioExtensions();
};

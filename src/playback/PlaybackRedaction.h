#pragma once

#include <QRegularExpression>
#include <QString>
#include <QStringList>
#include <QUrl>

namespace PlaybackRedaction {

inline bool isRemote(const QString &uri)
{
    const QUrl url(uri);
    return !url.scheme().isEmpty() && !url.isLocalFile();
}

// GStreamer and transport helpers can embed resolved URLs in error strings.
inline QString text(QString message)
{
    static const QRegularExpression urls(QStringLiteral(R"([A-Za-z][A-Za-z0-9+.-]*://[^\s<>"']+)"));
    message.replace(urls, QStringLiteral("[media URL]"));
    return message;
}

inline QString error(const QString &message, const QStringList &sourceUris, bool privateSource = false)
{
    bool sensitive = privateSource;
    for (const QString &uri : sourceUris)
        sensitive = sensitive || (!uri.isEmpty() && isRemote(uri));
    if (sensitive) {
        for (const char *marker : {"internal data stream", "could not open audio device", "device is being used",
                                   "resource busy", "device or resource busy", "failed to open"}) {
            if (message.contains(QLatin1String(marker), Qt::CaseInsensitive))
                return QStringLiteral("Could not open audio device (it may be busy)");
        }
        // Partial URLs, query fragments and credentials are not safe to retain.
        return QStringLiteral("Stream playback failed");
    }
    return text(message);
}

} // namespace PlaybackRedaction

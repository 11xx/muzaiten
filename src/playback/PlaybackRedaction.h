#pragma once

#include <QString>
#include <QStringList>

namespace PlaybackRedaction {

inline bool isAsciiAlpha(char16_t u) noexcept
{
    return (u >= u'A' && u <= u'Z') || (u >= u'a' && u <= u'z');
}

inline bool isSchemeChar(char16_t u) noexcept
{
    return isAsciiAlpha(u) || (u >= u'0' && u <= u'9') || u == u'+' || u == u'-' || u == u'.';
}

inline bool isRemote(const QString &uri)
{
    if (uri.isEmpty() || !isAsciiAlpha(uri[0].unicode())) {
        return false;
    }
    qsizetype colon = -1;
    for (qsizetype i = 1; i < uri.size(); ++i) {
        const char16_t u = uri[i].unicode();
        if (u == u':') {
            colon = i;
            break;
        }
        if (!isSchemeChar(u)) {
            return false;
        }
    }
    if (colon <= 0) {
        return false;
    }
    const QStringView scheme = QStringView(uri).left(colon);
    return scheme.compare(QLatin1StringView("file"), Qt::CaseInsensitive) != 0;
}

// GStreamer and transport helpers can embed resolved URLs in error strings.
inline QString text(QString message)
{
    QString out;
    qsizetype pos = 0;
    const qsizetype len = message.size();
    while (pos < len) {
        const qsizetype sep = message.indexOf(QLatin1StringView("://"), pos);
        if (sep < 0) {
            if (!out.isEmpty()) {
                out.append(QStringView(message).mid(pos));
            }
            break;
        }
        qsizetype start = sep;
        while (start > pos && isSchemeChar(message[start - 1].unicode())) {
            --start;
        }
        // Trim leading non-alpha scheme characters (RFC 3986 scheme starts with ALPHA).
        while (start < sep && !isAsciiAlpha(message[start].unicode())) {
            ++start;
        }
        const qsizetype afterSep = sep + 3;
        qsizetype end = afterSep;
        while (end < len) {
            const QChar ch = message[end];
            if (ch.isSpace() || ch == u'<' || ch == u'>' || ch == u'"' || ch == u'\'') {
                break;
            }
            ++end;
        }
        if (start < sep && end > afterSep) {
            if (out.isEmpty()) {
                out.reserve(len);
            }
            out.append(QStringView(message).mid(pos, start - pos));
            out.append(QStringLiteral("[media URL]"));
            pos = end;
        } else {
            if (!out.isEmpty()) {
                out.append(QStringView(message).mid(pos, afterSep - pos));
            }
            pos = afterSep;
        }
    }
    return out.isEmpty() ? message : out;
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

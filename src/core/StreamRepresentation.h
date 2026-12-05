#pragma once

#include <QString>
#include <QtGlobal>

struct StreamRepresentation {
    enum class Mode { Sequential, Ranged };

    Mode mode = Mode::Sequential;
    qint64 contentLength = 0;
    QString etag;
    QString identity;

    bool acceptsInitialResponse(int status, qint64 responseContentLength, const QString &contentRange,
                                const QString &responseEtag, const QString &responseIdentity) const;
    bool acceptsContinuation(qint64 start, int status, const QString &contentRange,
                             const QString &responseEtag, const QString &responseIdentity) const;

    bool operator==(const StreamRepresentation &) const = default;
};

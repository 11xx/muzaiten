#include "core/StreamRepresentation.h"

#include <QRegularExpression>

namespace {

bool parseContentRange(const QString &contentRange, qint64 &first, qint64 &last, qint64 &total)
{
    static const QRegularExpression range(QStringLiteral("\\Abytes ([0-9]+)-([0-9]+)/([0-9]+)\\z"));
    const auto match = range.match(contentRange.trimmed());
    if (!match.hasMatch()) return false;
    bool startOk = false, endOk = false, totalOk = false;
    first = match.captured(1).toLongLong(&startOk);
    last = match.captured(2).toLongLong(&endOk);
    total = match.captured(3).toLongLong(&totalOk);
    return startOk && endOk && totalOk && first >= 0 && last >= first && last < total;
}

} // namespace

bool StreamRepresentation::acceptsInitialResponse(int status, qint64 responseContentLength,
                                                  const QString &contentRange,
                                                  const QString &responseEtag,
                                                  const QString &responseIdentity) const
{
    if (mode == Mode::Sequential) {
        return status == 200;
    }
    if (contentLength <= 0) return false;
    const auto validatorMatchesIfPresent = [&]() {
        if (!etag.isEmpty()) return responseEtag.isEmpty() || responseEtag == etag;
        return responseIdentity.isEmpty() || responseIdentity == identity;
    };
    if (status == 200) {
        if (responseContentLength >= 0 && responseContentLength != contentLength) return false;
        return validatorMatchesIfPresent();
    }
    if (status == 206) {
        qint64 first = 0, last = 0, total = 0;
        if (!parseContentRange(contentRange, first, last, total)) return false;
        if (first != 0 || total != contentLength) return false;
        return !etag.isEmpty() ? responseEtag == etag : responseIdentity == identity;
    }
    return false;
}

bool StreamRepresentation::acceptsContinuation(qint64 start, int status, const QString &contentRange,
                                               const QString &responseEtag,
                                               const QString &responseIdentity) const
{
    if (mode != Mode::Ranged || start <= 0 || start >= contentLength || status != 206) return false;
    qint64 first = 0, last = 0, total = 0;
    if (!parseContentRange(contentRange, first, last, total)) return false;
    if (first != start || total != contentLength) return false;
    return !etag.isEmpty() ? responseEtag == etag : responseIdentity == identity;
}

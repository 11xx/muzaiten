#include "core/TrackDisplay.h"

#include "core/Track.h"

#include <QDate>
#include <QFileInfo>
#include <QRegularExpression>

namespace trackdisplay {

namespace {

bool isAllAsciiDigits(QStringView s)
{
    if (s.isEmpty()) return false;
    for (const QChar c : s) {
        if (c < QLatin1Char('0') || c > QLatin1Char('9')) return false;
    }
    return true;
}

} // namespace

QString title(const Track &track)
{
    if (!track.title.trimmed().isEmpty()) {
        return track.title;
    }
    const QString file = track.filename.isEmpty() ? track.path : track.filename;
    const QString base = QFileInfo(file).completeBaseName();
    return base.isEmpty() ? file : base;
}

QString artist(const Track &track)
{
    return track.albumArtistName.trimmed().isEmpty() ? track.artistName : track.albumArtistName;
}

QString year(const Track &track)
{
    for (const QString &candidate : {track.originalDate, track.date}) {
        const QString trimmed = candidate.trimmed();
        if (!trimmed.isEmpty()) {
            return trimmed.left(4);
        }
    }
    return {};
}

QString isoDate(const QString &raw)
{
    const QString trimmed = raw.trimmed();
    if (trimmed.isEmpty()) {
        return {};
    }

    static const QRegularExpression kIsoPattern(
        QStringLiteral(R"(^(\d{4})(?:[-/.](\d{1,2})(?:[-/.](\d{1,2}))?)?(?:$|[T\s].*))"));
    if (const QRegularExpressionMatch m = kIsoPattern.match(trimmed); m.hasMatch()) {
        const int y = m.captured(1).toInt();
        const int mo = m.captured(2).isEmpty() ? 0 : m.captured(2).toInt();
        const int d = m.captured(3).isEmpty() ? 0 : m.captured(3).toInt();
        if (y >= 1000 && y <= 9999) {
            if (mo >= 1 && mo <= 12) {
                if (d >= 1 && d <= 31 && QDate(y, mo, d).isValid()) {
                    return QStringLiteral("%1-%2-%3")
                        .arg(y, 4, 10, QLatin1Char('0'))
                        .arg(mo, 2, 10, QLatin1Char('0'))
                        .arg(d, 2, 10, QLatin1Char('0'));
                }
                return QStringLiteral("%1-%2")
                    .arg(y, 4, 10, QLatin1Char('0'))
                    .arg(mo, 2, 10, QLatin1Char('0'));
            }
            return QStringLiteral("%1").arg(y, 4, 10, QLatin1Char('0'));
        }
    }

    if (trimmed.size() == 8 && isAllAsciiDigits(trimmed)) {
        const int y = trimmed.mid(0, 4).toInt();
        const int mo = trimmed.mid(4, 2).toInt();
        const int d = trimmed.mid(6, 2).toInt();
        if (y >= 1000 && y <= 9999) {
            if (mo >= 1 && mo <= 12) {
                if (d >= 1 && d <= 31 && QDate(y, mo, d).isValid()) {
                    return QStringLiteral("%1-%2-%3")
                        .arg(y, 4, 10, QLatin1Char('0'))
                        .arg(mo, 2, 10, QLatin1Char('0'))
                        .arg(d, 2, 10, QLatin1Char('0'));
                }
                return QStringLiteral("%1-%2")
                    .arg(y, 4, 10, QLatin1Char('0'))
                    .arg(mo, 2, 10, QLatin1Char('0'));
            }
            return QStringLiteral("%1").arg(y, 4, 10, QLatin1Char('0'));
        }
    }

    if (trimmed.size() >= 4 && isAllAsciiDigits(QStringView(trimmed).left(4))) {
        return trimmed.left(4);
    }
    return trimmed;
}

QString displayDate(const QString &originalDate, const QString &fallbackDate)
{
    const QString orig = isoDate(originalDate);
    const QString fallback = isoDate(fallbackDate);
    if (orig.isEmpty()) {
        return fallback;
    }
    if (fallback.size() > orig.size() && orig.size() >= 4 && fallback.startsWith(orig.left(4) + QLatin1Char('-'))) {
        return fallback;
    }
    return orig;
}

QString date(const Track &track)
{
    return displayDate(track.originalDate, track.date);
}

} // namespace trackdisplay

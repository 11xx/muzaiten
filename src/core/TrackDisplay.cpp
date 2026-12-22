#include "core/TrackDisplay.h"

#include "core/Track.h"

#include <chrono>

namespace trackdisplay {

namespace {

bool isAsciiDigit(QChar c) noexcept
{
    return c >= QLatin1Char('0') && c <= QLatin1Char('9');
}

bool isAllAsciiDigits(QStringView s) noexcept
{
    if (s.isEmpty()) return false;
    for (const QChar c : s) {
        if (!isAsciiDigit(c)) return false;
    }
    return true;
}

bool isValidCalendarDate(int year, int month, int day) noexcept
{
    if (month < 1 || month > 12 || day < 1 || day > 31) {
        return false;
    }
    const std::chrono::year_month_day ymd{
        std::chrono::year{year},
        std::chrono::month{static_cast<unsigned>(month)},
        std::chrono::day{static_cast<unsigned>(day)},
    };
    return ymd.ok();
}

QString completeBaseNameOf(const QString &filePath)
{
    const qsizetype slash = filePath.lastIndexOf(QLatin1Char('/'));
    const QString name = slash >= 0 ? filePath.mid(slash + 1) : filePath;
    const qsizetype dot = name.lastIndexOf(QLatin1Char('.'));
    if (dot < 0) {
        return name;
    }
    return name.left(dot);
}

bool isDateSeparator(QChar c) noexcept
{
    return c == QLatin1Char('-') || c == QLatin1Char('/') || c == QLatin1Char('.');
}

bool parseIsoDatePrefix(QStringView trimmed, int &yearOut, int &monthOut, int &dayOut) noexcept
{
    if (trimmed.size() < 4 || !isAllAsciiDigits(trimmed.left(4))) {
        return false;
    }
    int y = 0;
    for (qsizetype i = 0; i < 4; ++i) {
        y = y * 10 + (trimmed[i].unicode() - u'0');
    }
    qsizetype pos = 4;
    int mo = 0;
    int d = 0;

    if (pos < trimmed.size() && isDateSeparator(trimmed[pos])) {
        const qsizetype moStart = pos + 1;
        qsizetype moEnd = moStart;
        while (moEnd < trimmed.size() && moEnd - moStart < 2 && isAsciiDigit(trimmed[moEnd])) {
            ++moEnd;
        }
        if (moEnd > moStart) {
            for (qsizetype i = moStart; i < moEnd; ++i) {
                mo = mo * 10 + (trimmed[i].unicode() - u'0');
            }
            pos = moEnd;
            if (pos < trimmed.size() && isDateSeparator(trimmed[pos])) {
                const qsizetype dStart = pos + 1;
                qsizetype dEnd = dStart;
                while (dEnd < trimmed.size() && dEnd - dStart < 2 && isAsciiDigit(trimmed[dEnd])) {
                    ++dEnd;
                }
                if (dEnd > dStart) {
                    for (qsizetype i = dStart; i < dEnd; ++i) {
                        d = d * 10 + (trimmed[i].unicode() - u'0');
                    }
                    pos = dEnd;
                }
            }
        }
    }

    if (pos < trimmed.size() && trimmed[pos] != QLatin1Char('T') && !trimmed[pos].isSpace()) {
        return false;
    }
    yearOut = y;
    monthOut = mo;
    dayOut = d;
    return true;
}

} // namespace

QString title(const Track &track)
{
    if (!track.title.trimmed().isEmpty()) {
        return track.title;
    }
    const QString file = track.filename.isEmpty() ? track.path : track.filename;
    const QString base = completeBaseNameOf(file);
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

    int y = 0;
    int mo = 0;
    int d = 0;
    if (parseIsoDatePrefix(trimmed, y, mo, d)) {
        if (y >= 1000 && y <= 9999) {
            if (mo >= 1 && mo <= 12) {
                if (d >= 1 && d <= 31 && isValidCalendarDate(y, mo, d)) {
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
        y = trimmed.mid(0, 4).toInt();
        mo = trimmed.mid(4, 2).toInt();
        d = trimmed.mid(6, 2).toInt();
        if (y >= 1000 && y <= 9999) {
            if (mo >= 1 && mo <= 12) {
                if (d >= 1 && d <= 31 && isValidCalendarDate(y, mo, d)) {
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

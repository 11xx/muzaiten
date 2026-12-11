#include "playlist/PlaylistExport.h"

#include <QSaveFile>
#include <QTextStream>

namespace PlaylistExport {

QString write(const QString &path, const QVector<PlaylistItem> &items, Format format)
{
    QSaveFile file(path);
    if (!file.open(QIODevice::WriteOnly | QIODevice::Text)) return file.errorString();
    QTextStream out(&file);
    if (format == Format::Csv) {
        const auto field = [](QString value) {
            value.replace(QLatin1Char('"'), QStringLiteral("\"\""));
            return QStringLiteral("\"%1\"").arg(value);
        };
        out << "ordinal,title,artist,album,duration_ms,path,status,query,comment,external_id,source_text\n";
        for (const auto &item : items) {
            const auto status = [&] {
                switch (item.status) {
                case PlaylistItemStatus::Matched: return "matched";
                case PlaylistItemStatus::Missing: return "missing";
                case PlaylistItemStatus::Pending: return "pending";
                case PlaylistItemStatus::MultiMatch: return "multi";
                case PlaylistItemStatus::Approximate: return "approx";
                }
                return "";
            }();
            out << item.ordinal + 1 << ',' << field(item.titleSnapshot) << ',' << field(item.artistSnapshot)
                << ',' << field(item.albumSnapshot) << ',' << item.durationMs << ',' << field(item.trackPath)
                << ',' << field(QString::fromLatin1(status)) << ',' << field(item.query) << ',' << field(item.comment)
                << ',' << field(item.externalId) << ',' << field(item.sourceText) << '\n';
        }
    } else {
        out << "#EXTM3U\n";
        for (const auto &item : items) {
            if ((item.status != PlaylistItemStatus::Matched && item.status != PlaylistItemStatus::Approximate)
                || item.routeIssue.kind != ListingRouteFailure::Kind::None || item.trackPath.isEmpty()
                || item.trackPath.contains(QLatin1Char('\n')) || item.trackPath.contains(QLatin1Char('\r')))
                continue;
            auto display = QStringLiteral("%1 - %2").arg(item.artistSnapshot, item.titleSnapshot);
            display.replace(QLatin1Char('\n'), QLatin1Char(' ')).replace(QLatin1Char('\r'), QLatin1Char(' '));
            out << "#EXTINF:" << item.durationMs / 1000 << ',' << display << '\n' << item.trackPath << '\n';
        }
    }
    out.flush();
    if (out.status() != QTextStream::Ok) return QStringLiteral("Could not write the playlist");
    return file.commit() ? QString{} : file.errorString();
}

}

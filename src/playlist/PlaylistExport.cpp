#include "playlist/PlaylistExport.h"

#include "native/Fs.h"

#include <filesystem>
#include <string>

namespace PlaylistExport {

namespace {

void appendUtf8(std::string &out, const QString &text)
{
    const QByteArray bytes = text.toUtf8();
    out.append(bytes.constData(), static_cast<std::size_t>(bytes.size()));
}

} // namespace

QString write(const QString &path, const QVector<PlaylistItem> &items, Format format)
{
    std::string out;
    if (format == Format::Csv) {
        const auto field = [](QString value) {
            value.replace(QLatin1Char('"'), QStringLiteral("\"\""));
            return QStringLiteral("\"%1\"").arg(value);
        };
        out += "ordinal,title,artist,album,duration_ms,path,status,query,comment,external_id,source_text\n";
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
            out += std::to_string(item.ordinal + 1);
            out.push_back(',');
            appendUtf8(out, field(item.titleSnapshot));
            out.push_back(',');
            appendUtf8(out, field(item.artistSnapshot));
            out.push_back(',');
            appendUtf8(out, field(item.albumSnapshot));
            out.push_back(',');
            out += std::to_string(item.durationMs);
            out.push_back(',');
            appendUtf8(out, field(item.trackPath));
            out.push_back(',');
            appendUtf8(out, field(QString::fromLatin1(status)));
            out.push_back(',');
            appendUtf8(out, field(item.query));
            out.push_back(',');
            appendUtf8(out, field(item.comment));
            out.push_back(',');
            appendUtf8(out, field(item.externalId));
            out.push_back(',');
            appendUtf8(out, field(item.sourceText));
            out.push_back('\n');
        }
    } else {
        out += "#EXTM3U\n";
        for (const auto &item : items) {
            if ((item.status != PlaylistItemStatus::Matched && item.status != PlaylistItemStatus::Approximate)
                || item.routeIssue.kind != ListingRouteFailure::Kind::None || item.trackPath.isEmpty()
                || item.trackPath.contains(QLatin1Char('\n')) || item.trackPath.contains(QLatin1Char('\r')))
                continue;
            auto display = QStringLiteral("%1 - %2").arg(item.artistSnapshot, item.titleSnapshot);
            display.replace(QLatin1Char('\n'), QLatin1Char(' ')).replace(QLatin1Char('\r'), QLatin1Char(' '));
            out += "#EXTINF:";
            out += std::to_string(item.durationMs / 1000);
            out.push_back(',');
            appendUtf8(out, display);
            out.push_back('\n');
            appendUtf8(out, item.trackPath);
            out.push_back('\n');
        }
    }
    const QByteArray pathBytes = path.toUtf8();
    const std::filesystem::path fsPath(
        std::string(pathBytes.constData(), static_cast<std::size_t>(pathBytes.size())));
    const auto written = muzaiten::native::atomicWriteFile(fsPath, out);
    if (!written) {
        return QString::fromUtf8(written.error().data(), static_cast<qsizetype>(written.error().size()));
    }
    return {};
}

}

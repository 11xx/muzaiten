#include "playlist/PlaylistExport.h"

#include "fs/FilePublish.h"

#include <cstdint>
#include <span>
#include <string>
#include <string_view>

namespace PlaylistExport {

namespace {

void appendCsvField(std::string &out, std::string_view value)
{
    out.push_back('"');
    for (const char ch : value) {
        if (ch == '"') {
            out += "\"\"";
        } else {
            out.push_back(ch);
        }
    }
    out.push_back('"');
}

} // namespace

std::string write(const std::string &path, const std::vector<PlaylistItem> &items, Format format)
{
    std::string out;
    if (format == Format::Csv) {
        out += "ordinal,title,artist,album,duration_ms,path,status,query,comment,external_id,source_text\n";
        for (const auto &item : items) {
            const std::string_view status = [&]() -> std::string_view {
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
            appendCsvField(out, item.titleSnapshot);
            out.push_back(',');
            appendCsvField(out, item.artistSnapshot);
            out.push_back(',');
            appendCsvField(out, item.albumSnapshot);
            out.push_back(',');
            out += std::to_string(item.durationMs);
            out.push_back(',');
            appendCsvField(out, item.trackPath);
            out.push_back(',');
            appendCsvField(out, status);
            out.push_back(',');
            appendCsvField(out, item.query);
            out.push_back(',');
            appendCsvField(out, item.comment);
            out.push_back(',');
            appendCsvField(out, item.externalId);
            out.push_back(',');
            appendCsvField(out, item.sourceText);
            out.push_back('\n');
        }
    } else {
        out += "#EXTM3U\n";
        for (const auto &item : items) {
            if ((item.status != PlaylistItemStatus::Matched && item.status != PlaylistItemStatus::Approximate)
                || item.routeIssue.kind != ListingRouteFailure::Kind::None || item.trackPath.empty()
                || item.trackPath.find('\n') != std::string::npos
                || item.trackPath.find('\r') != std::string::npos) {
                continue;
            }
            std::string display = item.artistSnapshot.empty()
                ? item.titleSnapshot : item.artistSnapshot + " - " + item.titleSnapshot;
            for (char &ch : display) {
                if (ch == '\n' || ch == '\r') {
                    ch = ' ';
                }
            }
            out += "#EXTINF:";
            out += std::to_string(item.durationMs / 1000);
            out.push_back(',');
            out += display;
            out.push_back('\n');
            out += item.trackPath;
            out.push_back('\n');
        }
    }
    // An export never replaces a file. A mistyped path can name a song.
    const auto outcome = FilePublish::publish(
        path,
        std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t *>(out.data()), out.size()),
        /*replace=*/false);
    if (outcome == FilePublish::Outcome::Exists) {
        return "A file already exists at " + path + ". Choose a new name.";
    }
    if (outcome == FilePublish::Outcome::Failed) {
        return "Could not write " + path + ". Check that the folder exists and has free space.";
    }
    return {};
}

} // namespace PlaylistExport

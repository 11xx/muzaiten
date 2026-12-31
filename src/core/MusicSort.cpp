#include "core/MusicSort.h"

#include "core/Album.h"
#include "core/Track.h"
#include "native/Utf8.h"

#include <algorithm>
#include <charconv>
#include <cstdint>
#include <numeric>
#include <string_view>
#include <unordered_map>
#include <utility>

namespace MusicSort {

namespace {

// Parse the best available year (originalDate preferred, then date) to an int.
// Unknown years return 0 so they cluster together at one end.
int yearOf(std::string_view originalDate, std::string_view date)
{
    for (const std::string_view candidate : {originalDate, date}) {
        const std::string_view trimmed = muzaiten::native::trim(candidate);
        const std::string_view y = trimmed.substr(0, std::min<std::size_t>(4, trimmed.size()));
        if (!y.empty()) {
            int year = 0;
            const auto [ptr, ec] = std::from_chars(y.data(), y.data() + y.size(), year);
            if (ec == std::errc{} && ptr == y.data() + y.size() && year > 0) {
                return year;
            }
        }
    }
    return 0;
}

int cmpInt(std::int64_t a, std::int64_t b)
{
    return a < b ? -1 : (a > b ? 1 : 0);
}

int cmpStr(std::string_view a, std::string_view b)
{
    if (a == b) {
        return 0;
    }
    return muzaiten::native::compareNaturalCaseInsensitive(a, b);
}

std::string_view textOf(SortField field, const TrackKeys &track)
{
    switch (field) {
    case SortField::Title:       return track.title;
    case SortField::AlbumTitle:  return track.albumTitle;
    case SortField::AlbumArtist: return track.albumArtistName;
    case SortField::Artist:      return track.artistName;
    case SortField::FileName:    return track.filename;
    default:                     return {};
    }
}

bool isText(SortField field)
{
    return field == SortField::Title || field == SortField::AlbumTitle || field == SortField::AlbumArtist
        || field == SortField::Artist || field == SortField::FileName;
}

std::int64_t numberOf(SortField field, const TrackKeys &track)
{
    switch (field) {
    case SortField::Year:        return yearOf(track.originalDate, track.date);
    case SortField::DiscNumber:  return track.discNumber;
    case SortField::TrackNumber: return track.trackNumber;
    case SortField::Rating:      return track.effectiveRating0To100;
    case SortField::Duration:    return track.durationMs;
    case SortField::DateAdded:   return track.fileMtime;
    case SortField::FileSize:    return track.fileSize;
    default:                     return 0;
    }
}

// One number for each track whose order is the order of its text. Texts that
// compare equal share a number.
std::vector<std::int64_t> textRanks(SortField field, const std::vector<TrackKeys> &tracks)
{
    std::unordered_map<std::string_view, std::int64_t> ranks;
    for (const TrackKeys &track : tracks) ranks.try_emplace(textOf(field, track), 0);
    std::vector<std::pair<std::string, std::int64_t *>> distinct;
    distinct.reserve(ranks.size());
    for (auto &[text, rank] : ranks) distinct.emplace_back(muzaiten::native::naturalSortKey(text), &rank);
    std::ranges::sort(distinct, [](const auto &a, const auto &b) {
        return muzaiten::native::compareNaturalSortKeys(a.first, b.first) < 0;
    });
    std::int64_t rank = 0;
    for (std::size_t i = 0; i < distinct.size(); ++i) {
        if (i > 0 && muzaiten::native::compareNaturalSortKeys(distinct[i - 1].first, distinct[i].first) != 0) ++rank;
        *distinct[i].second = rank;
    }
    std::vector<std::int64_t> result;
    result.reserve(tracks.size());
    for (const TrackKeys &track : tracks) result.push_back(ranks.find(textOf(field, track))->second);
    return result;
}

} // namespace

int compareField(SortField field, const Track &a, const Track &b)
{
    switch (field) {
    case SortField::Year:
        return cmpInt(yearOf(a.originalDate, a.date), yearOf(b.originalDate, b.date));
    case SortField::Title:
        return cmpStr(a.title, b.title);
    case SortField::AlbumTitle:
        return cmpStr(a.albumTitle, b.albumTitle);
    case SortField::AlbumArtist:
        return cmpStr(a.albumArtistName, b.albumArtistName);
    case SortField::Artist:
        return cmpStr(a.artistName, b.artistName);
    case SortField::DiscNumber:
        return cmpInt(a.discNumber, b.discNumber);
    case SortField::TrackNumber:
        return cmpInt(a.trackNumber, b.trackNumber);
    case SortField::Rating:
        return cmpInt(a.effectiveRating0To100, b.effectiveRating0To100);
    case SortField::Duration:
        return cmpInt(a.durationMs, b.durationMs);
    case SortField::DateAdded:
        return cmpInt(a.fileMtime, b.fileMtime);
    case SortField::FileName:
        return cmpStr(a.filename, b.filename);
    case SortField::FileSize:
        return cmpInt(a.fileSize, b.fileSize);
    case SortField::TrackCount:
        return 0; // not applicable to a single track
    }
    return 0;
}

int compareField(SortField field, const Album &a, const Album &b)
{
    switch (field) {
    case SortField::Year:
        return cmpInt(yearOf(a.originalDate, a.date), yearOf(b.originalDate, b.date));
    case SortField::Title:
    case SortField::AlbumTitle:
        return cmpStr(a.title, b.title);
    case SortField::AlbumArtist:
    case SortField::Artist:
        return cmpStr(a.albumArtistName, b.albumArtistName);
    case SortField::Rating:
        return cmpInt(a.effectiveRating0To100, b.effectiveRating0To100);
    case SortField::TrackCount:
        return cmpInt(a.trackCount, b.trackCount);
    case SortField::DateAdded:
        return cmpInt(a.addedMtime, b.addedMtime);
    case SortField::DiscNumber:
    case SortField::TrackNumber:
    case SortField::Duration:
    case SortField::FileName:
    case SortField::FileSize:
        return 0; // not applicable at album granularity
    }
    return 0;
}

const std::vector<SortField> &tiebreakChainFor(SortField primary)
{
    using S = SortField;
    static const std::vector<SortField> kYear        = {S::AlbumArtist, S::AlbumTitle, S::DiscNumber, S::TrackNumber, S::Title};
    static const std::vector<SortField> kRating      = {S::Year, S::AlbumArtist, S::AlbumTitle, S::DiscNumber, S::TrackNumber, S::Title};
    static const std::vector<SortField> kTrackNumber = {S::Year, S::AlbumTitle, S::DiscNumber, S::Title};
    static const std::vector<SortField> kAlbumTitle  = {S::Year, S::DiscNumber, S::TrackNumber, S::Title};
    static const std::vector<SortField> kArtist      = {S::Year, S::AlbumTitle, S::DiscNumber, S::TrackNumber, S::Title};
    static const std::vector<SortField> kTitle       = {S::Year, S::AlbumTitle, S::TrackNumber};
    static const std::vector<SortField> kGeneric     = {S::Year, S::AlbumTitle, S::Title};

    switch (primary) {
    case S::Year:                          return kYear;
    case S::Rating:                        return kRating;
    case S::TrackNumber:                   return kTrackNumber;
    case S::AlbumTitle:                    return kAlbumTitle;
    case S::Artist:
    case S::AlbumArtist:                   return kArtist;
    case S::Title:                         return kTitle;
    case S::Duration:
    case S::TrackCount:
    case S::DateAdded:
    case S::FileName:
    case S::FileSize:                      return kGeneric;
    case S::DiscNumber:                    return kAlbumTitle;
    }
    return kGeneric;
}

std::vector<std::uint32_t> sortedOrder(const std::vector<TrackKeys> &tracks, SortField primary, SortDirection dir)
{
    struct Column {
        SortField field;
        std::vector<std::int64_t> keys; // empty when the text is compared directly
    };
    std::vector<Column> columns;
    const auto add = [&](SortField field, bool rankText) {
        Column column{field, {}};
        if (isText(field)) {
            if (rankText) column.keys = textRanks(field, tracks);
        } else {
            column.keys.reserve(tracks.size());
            for (const TrackKeys &track : tracks) column.keys.push_back(numberOf(field, track));
        }
        columns.push_back(std::move(column));
    };
    add(primary, true);
    // Titles are nearly all distinct and seldom decide a tie.
    for (const SortField field : tiebreakChainFor(primary)) add(field, field != SortField::Title);

    std::vector<std::uint32_t> order(tracks.size());
    std::iota(order.begin(), order.end(), std::uint32_t{0});
    const int sign = dir == SortDirection::Descending ? -1 : 1;
    std::sort(order.begin(), order.end(), [&](std::uint32_t a, std::uint32_t b) {
        for (std::size_t i = 0; i < columns.size(); ++i) {
            const Column &column = columns[i];
            const int c = column.keys.empty()
                ? cmpStr(textOf(column.field, tracks[a]), textOf(column.field, tracks[b]))
                : cmpInt(column.keys[a], column.keys[b]);
            if (c != 0) return (i == 0 ? sign * c : c) < 0;
        }
        return a < b;
    });
    return order;
}

std::string sortFieldToString(SortField field)
{
    switch (field) {
    case SortField::Year:        return "year";
    case SortField::Title:       return "title";
    case SortField::AlbumTitle:  return "album";
    case SortField::AlbumArtist: return "albumArtist";
    case SortField::Artist:      return "artist";
    case SortField::DiscNumber:  return "disc";
    case SortField::TrackNumber: return "track";
    case SortField::Rating:      return "rating";
    case SortField::Duration:    return "duration";
    case SortField::TrackCount:  return "trackCount";
    case SortField::DateAdded:   return "dateAdded";
    case SortField::FileName:    return "name";
    case SortField::FileSize:    return "size";
    }
    return "year";
}

SortField sortFieldFromString(std::string_view value, SortField fallback)
{
    if (value == "year")        return SortField::Year;
    if (value == "title")       return SortField::Title;
    if (value == "album")       return SortField::AlbumTitle;
    if (value == "albumArtist") return SortField::AlbumArtist;
    if (value == "artist")      return SortField::Artist;
    if (value == "disc")        return SortField::DiscNumber;
    if (value == "track")       return SortField::TrackNumber;
    if (value == "rating")      return SortField::Rating;
    if (value == "duration")    return SortField::Duration;
    if (value == "trackCount")  return SortField::TrackCount;
    if (value == "dateAdded")   return SortField::DateAdded;
    if (value == "name")        return SortField::FileName;
    if (value == "size")        return SortField::FileSize;
    return fallback;
}

} // namespace MusicSort

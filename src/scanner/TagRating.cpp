#include "scanner/TagRating.h"

#include "native/Utf8.h"

#include <charconv>
#include <cmath>
#include <initializer_list>
#include <string>
#include <string_view>

#include <taglib/tstring.h>
#include <taglib/tstringlist.h>

namespace {

std::string firstProperty(const TagLib::PropertyMap &properties, std::initializer_list<std::string_view> keys)
{
    for (const std::string_view key : keys) {
        const TagLib::String tagKey(std::string(key), TagLib::String::UTF8);
        const auto values = properties[tagKey];
        if (!values.isEmpty()) {
            const std::string value = muzaiten::native::trimUnicode(values.front().to8Bit(true));
            if (!value.empty()) {
                return value;
            }
        }
    }
    return {};
}

} // namespace

TagRatingReadResult readRating(const TagLib::PropertyMap &properties)
{
    TagRatingReadResult result;

    const std::string rating = firstProperty(properties, {"RATING"});
    if (!rating.empty()) {
        int parsed = 0;
        const auto [ptr, ec] = std::from_chars(rating.data(), rating.data() + rating.size(), parsed);
        if (ec == std::errc() && ptr == rating.data() + rating.size()) {
            result.rating0To100 = Rating::normalized0To100(parsed);
            result.source = Rating::Source::MusicBeeCompatible;
            return result;
        }
    }

    const std::string fmps = firstProperty(properties, {"FMPS_RATING"});
    if (!fmps.empty()) {
        double parsed = 0.0;
        const auto [ptr, ec] = std::from_chars(fmps.data(), fmps.data() + fmps.size(), parsed);
        if (ec == std::errc() && ptr == fmps.data() + fmps.size()
            && std::isfinite(parsed) && parsed >= -1000.0 && parsed <= 1000.0) {
            result.rating0To100 = Rating::normalized0To100(static_cast<int>(std::lround(parsed * 100.0)));
            result.source = Rating::Source::VorbisRating;
        }
    }

    return result;
}

void setMusicBeeRating(TagLib::PropertyMap &properties, int rating0To100)
{
    const int normalized = Rating::normalized0To100(rating0To100);
    properties.replace(TagLib::String("RATING", TagLib::String::UTF8),
                       TagLib::StringList(TagLib::String(std::to_string(normalized), TagLib::String::UTF8)));
}

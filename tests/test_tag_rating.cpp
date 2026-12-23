#include "NativeTest.h"
#include "scanner/TagRating.h"

#include <taglib/tstring.h>
#include <taglib/tstringlist.h>

#include <string>

namespace {

void putProperty(TagLib::PropertyMap &properties, const char *key, const char *value)
{
    properties.replace(TagLib::String(key, TagLib::String::UTF8),
                       TagLib::StringList(TagLib::String(value, TagLib::String::UTF8)));
}

} // namespace

class TagRatingTest final {
public:
    NT_SUITE(TagRatingTest)
        NT_CASE(ratingReadsAsInteger)
        NT_CASE(ratingNormalizesToNearestTen)
        NT_CASE(fmpsRatingNormalizes)
        NT_CASE(ratingWinsOverFmpsRating)
        NT_CASE(invalidRatingFallsBackToFmpsRating)
        NT_CASE(setMusicBeeRatingWritesRatingProperty)
    NT_END_SUITE()

    void ratingReadsAsInteger()
    {
        TagLib::PropertyMap properties;
        putProperty(properties, "RATING", "80");
        const TagRatingReadResult rating = readRating(properties);
        NT_COMPARE(rating.rating0To100, 80);
        NT_COMPARE(rating.source, Rating::Source::MusicBeeCompatible);
    }

    void ratingNormalizesToNearestTen()
    {
        TagLib::PropertyMap properties;
        putProperty(properties, "RATING", "87");
        NT_COMPARE(readRating(properties).rating0To100, 90);
    }

    void fmpsRatingNormalizes()
    {
        TagLib::PropertyMap properties;
        putProperty(properties, "FMPS_RATING", "0.75");
        const TagRatingReadResult rating = readRating(properties);
        NT_COMPARE(rating.rating0To100, 80);
        NT_COMPARE(rating.source, Rating::Source::VorbisRating);
    }

    void ratingWinsOverFmpsRating()
    {
        TagLib::PropertyMap properties;
        putProperty(properties, "RATING", "60");
        putProperty(properties, "FMPS_RATING", "0.90");
        const TagRatingReadResult rating = readRating(properties);
        NT_COMPARE(rating.rating0To100, 60);
        NT_COMPARE(rating.source, Rating::Source::MusicBeeCompatible);
    }

    void invalidRatingFallsBackToFmpsRating()
    {
        TagLib::PropertyMap properties;
        putProperty(properties, "RATING", "not-a-rating");
        putProperty(properties, "FMPS_RATING", "0.90");
        const TagRatingReadResult rating = readRating(properties);
        NT_COMPARE(rating.rating0To100, 90);
        NT_COMPARE(rating.source, Rating::Source::VorbisRating);
    }

    void setMusicBeeRatingWritesRatingProperty()
    {
        TagLib::PropertyMap properties;
        setMusicBeeRating(properties, 70);
        const TagLib::StringList values = properties[TagLib::String("RATING", TagLib::String::UTF8)];
        NT_VERIFY(!values.isEmpty());
        NT_COMPARE(values.front().to8Bit(true), std::string("70"));
    }
};

NT_MAIN(TagRatingTest)

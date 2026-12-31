#include "NativeTest.h"
#include "core/MetadataBlob.h"

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <vector>

class MetadataBlobTest final {
public:
    NT_SUITE(MetadataBlobTest)
        NT_CASE(roundTripsTagsAndTech)
        NT_CASE(preservesMultiValuedTags)
        NT_CASE(emptyMetadataIsEmpty)
        NT_CASE(decodeRejectsGarbage)
        NT_CASE(totalsAreReadFromTheNumberFields)
    NT_END_SUITE()

    void roundTripsTagsAndTech();
    void preservesMultiValuedTags();
    void emptyMetadataIsEmpty();
    void decodeRejectsGarbage();
    void totalsAreReadFromTheNumberFields();
};

void MetadataBlobTest::totalsAreReadFromTheNumberFields()
{
    const auto totals = [](std::vector<std::pair<std::string, std::string>> tags) {
        MetadataBlob::FullMetadata metadata;
        for (auto &[key, value] : tags) metadata.tags.emplace(key, std::vector<std::string>{value});
        const auto summary = MetadataBlob::summarizeCaptured(metadata, "song.mp3");
        return std::pair{summary.trackTotal, summary.discTotal};
    };
    NT_VERIFY(totals({{"TRACKNUMBER", "3/12"}, {"DISCNUMBER", "1/2"}}) == std::pair(12, 2));
    NT_VERIFY(totals({{"TRACKNUMBER", "3/12"}, {"TRACKTOTAL", "14"}, {"DISCNUMBER", "1"}}) == std::pair(14, 0));
    NT_VERIFY(totals({{"TRACKNUMBER", "3/12x"}, {"DISCNUMBER", "1/"}}) == std::pair(0, 0));
}

void MetadataBlobTest::roundTripsTagsAndTech()
{
    MetadataBlob::FullMetadata original;
    original.tags.emplace("TITLE", std::vector<std::string>{"Björk - Jóga"});
    original.tags.emplace("ALBUMARTIST", std::vector<std::string>{"Björk"});
    original.tags.emplace("MUSICBRAINZ_TRACKID", std::vector<std::string>{"abc-123"});
    original.bitrateKbps = 1024;
    original.sampleRateHz = 44100;
    original.channels = 2;
    original.bitDepth = 24;
    original.codec = "flac";

    const MetadataBlob::Encoded encoded = MetadataBlob::encode(original);
    NT_VERIFY(!encoded.data.empty());
    NT_VERIFY(encoded.rawSize > 0);

    const MetadataBlob::FullMetadata decoded = MetadataBlob::decode(encoded.data, encoded.rawSize);
    NT_COMPARE(decoded.tags.at("TITLE"), (std::vector<std::string>{"Björk - Jóga"}));
    NT_COMPARE(decoded.tags.at("ALBUMARTIST"), (std::vector<std::string>{"Björk"}));
    NT_COMPARE(decoded.tags.at("MUSICBRAINZ_TRACKID"), (std::vector<std::string>{"abc-123"}));
    NT_COMPARE(decoded.bitrateKbps, 1024);
    NT_COMPARE(decoded.sampleRateHz, 44100);
    NT_COMPARE(decoded.channels, 2);
    NT_COMPARE(decoded.bitDepth, 24);
    NT_COMPARE(decoded.codec, std::string("flac"));
}

void MetadataBlobTest::preservesMultiValuedTags()
{
    MetadataBlob::FullMetadata original;
    original.tags.emplace("ARTIST", std::vector<std::string>{"A", "B", "C"});
    original.tags.emplace("GENRE", std::vector<std::string>{"Electronic", "Ambient"});

    const MetadataBlob::Encoded encoded = MetadataBlob::encode(original);
    const MetadataBlob::FullMetadata decoded = MetadataBlob::decode(encoded.data, encoded.rawSize);

    NT_COMPARE(decoded.tags.at("ARTIST").size(), std::size_t{3});
    NT_COMPARE(decoded.tags.at("ARTIST").at(2), std::string("C"));
    NT_COMPARE(decoded.tags.at("GENRE").size(), std::size_t{2});
}

void MetadataBlobTest::emptyMetadataIsEmpty()
{
    MetadataBlob::FullMetadata empty;
    NT_VERIFY(MetadataBlob::isEmpty(empty));

    MetadataBlob::FullMetadata withTech;
    withTech.sampleRateHz = 48000;
    NT_VERIFY(!MetadataBlob::isEmpty(withTech));

    MetadataBlob::FullMetadata withBitDepth;
    withBitDepth.bitDepth = 24;
    NT_VERIFY(!MetadataBlob::isEmpty(withBitDepth));
}

void MetadataBlobTest::decodeRejectsGarbage()
{
    const std::string garbage = "not a zstd frame";
    const MetadataBlob::FullMetadata decoded = MetadataBlob::decode(
        std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t *>(garbage.data()), garbage.size()), 100);
    NT_VERIFY(MetadataBlob::isEmpty(decoded));
}

NT_MAIN(MetadataBlobTest)

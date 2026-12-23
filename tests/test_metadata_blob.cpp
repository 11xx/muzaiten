#include "core/MetadataBlob.h"

#include <QTest>

class MetadataBlobTest final : public QObject {
    Q_OBJECT

private slots:
    void roundTripsTagsAndTech();
    void preservesMultiValuedTags();
    void emptyMetadataIsEmpty();
    void decodeRejectsGarbage();
};

void MetadataBlobTest::roundTripsTagsAndTech()
{
    MetadataBlob::FullMetadata original;
    original.tags.emplace("TITLE", std::vector<std::string>{"Björk — Jóga"});
    original.tags.emplace("ALBUMARTIST", std::vector<std::string>{"Björk"});
    original.tags.emplace("MUSICBRAINZ_TRACKID", std::vector<std::string>{"abc-123"});
    original.bitrateKbps = 1024;
    original.sampleRateHz = 44100;
    original.channels = 2;
    original.bitDepth = 24;
    original.codec = "flac";

    const MetadataBlob::Encoded encoded = MetadataBlob::encode(original);
    QVERIFY(!encoded.data.empty());
    QVERIFY(encoded.rawSize > 0);

    const MetadataBlob::FullMetadata decoded = MetadataBlob::decode(encoded.data, encoded.rawSize);
    QCOMPARE(decoded.tags.at("TITLE"), (std::vector<std::string>{"Björk — Jóga"}));
    QCOMPARE(decoded.tags.at("ALBUMARTIST"), (std::vector<std::string>{"Björk"}));
    QCOMPARE(decoded.tags.at("MUSICBRAINZ_TRACKID"), (std::vector<std::string>{"abc-123"}));
    QCOMPARE(decoded.bitrateKbps, 1024);
    QCOMPARE(decoded.sampleRateHz, 44100);
    QCOMPARE(decoded.channels, 2);
    QCOMPARE(decoded.bitDepth, 24);
    QCOMPARE(decoded.codec, std::string("flac"));
}

void MetadataBlobTest::preservesMultiValuedTags()
{
    MetadataBlob::FullMetadata original;
    original.tags.emplace("ARTIST", std::vector<std::string>{"A", "B", "C"});
    original.tags.emplace("GENRE", std::vector<std::string>{"Electronic", "Ambient"});

    const MetadataBlob::Encoded encoded = MetadataBlob::encode(original);
    const MetadataBlob::FullMetadata decoded = MetadataBlob::decode(encoded.data, encoded.rawSize);

    QCOMPARE(decoded.tags.at("ARTIST").size(), std::size_t{3});
    QCOMPARE(decoded.tags.at("ARTIST").at(2), std::string("C"));
    QCOMPARE(decoded.tags.at("GENRE").size(), std::size_t{2});
}

void MetadataBlobTest::emptyMetadataIsEmpty()
{
    MetadataBlob::FullMetadata empty;
    QVERIFY(MetadataBlob::isEmpty(empty));

    MetadataBlob::FullMetadata withTech;
    withTech.sampleRateHz = 48000;
    QVERIFY(!MetadataBlob::isEmpty(withTech));

    MetadataBlob::FullMetadata withBitDepth;
    withBitDepth.bitDepth = 24;
    QVERIFY(!MetadataBlob::isEmpty(withBitDepth));
}

void MetadataBlobTest::decodeRejectsGarbage()
{
    const std::string garbage = "not a zstd frame";
    const MetadataBlob::FullMetadata decoded = MetadataBlob::decode(
        std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t *>(garbage.data()), garbage.size()), 100);
    QVERIFY(MetadataBlob::isEmpty(decoded));
}

QTEST_MAIN(MetadataBlobTest)
#include "test_metadata_blob.moc"

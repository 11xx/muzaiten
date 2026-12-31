#include "NativeTest.h"
#include "NativeTestSupport.h"
#include "native/BinaryStream.h"
#include "search/IndexCache.h"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

using namespace Search;

class TestIndexCache final {
public:
    NT_SUITE(TestIndexCache)
        NT_CASE(stagedWritePublishesOnlyWhenAccepted)
        NT_CASE(canceledPreparationPreservesPublishedCache)
        NT_DATA_CASE(roundTrip)
        NT_CASE(namesThatAreNotUtf8SurviveTheCache)
        NT_CASE(largeRecordsSplitBySize)
        NT_CASE(recordsSplitBeforeOverflow)
        NT_CASE(oversizedHeaderStringRejected)
        NT_DATA_CASE(corruption)
    NT_END_SUITE()

private:
    static CacheSignature signature()
    {
        CacheSignature sig{};
        sig.formatVersion = IndexCache::kFormatVersion;
        sig.foldVersion = 7;
        sig.schemaVersion = 19;
        sig.databaseId = "db";
        sig.databasePath = "/isolated/library.sqlite";
        sig.contentRevision = 42;
        return sig;
    }

    static SearchRecord record(int i)
    {
        SearchRecord r;
        r.title = "Title " + std::to_string(i);
        r.artistName = "Artist";
        r.albumArtistName = "Album artist";
        r.albumTitle = "Album";
        r.date = "2026";
        r.filename = "track-" + std::to_string(i) + ".flac";
        r.path = "/music/" + r.filename;
        r.normTitle = "title " + std::to_string(i);
        r.normArtist = "artist";
        r.normAlbumArtist = "album artist";
        r.normAlbum = "album";
        r.normFilename = r.filename;
        r.normPath = r.path;
        r.durationMs = 123456 + i;
        r.rating0To100 = i;
        r.sampleRateHz = 48000;
        r.bitrateKbps = 900;
        r.channels = 2;
        r.bitDepth = 24;
        r.codec = "flac";
        r.trackNumber = i + 1;
        r.discNumber = 2;
        r.fileMtime = 100000 + i;
        r.fileSize = 500000 + i;
        r.source = i % 2 ? TrackSource::Mpd : TrackSource::Local;
        return r;
    }

    static void equal(const SearchRecord &a, const SearchRecord &b)
    {
#define FIELD(name) NT_COMPARE(a.name, b.name)
        FIELD(title); FIELD(artistName); FIELD(albumArtistName); FIELD(albumTitle);
        FIELD(date); FIELD(filename); FIELD(path); FIELD(normTitle); FIELD(normArtist);
        FIELD(normAlbumArtist); FIELD(normAlbum); FIELD(normFilename); FIELD(normPath);
        FIELD(durationMs); FIELD(rating0To100); FIELD(sampleRateHz); FIELD(bitrateKbps);
        FIELD(channels); FIELD(bitDepth); FIELD(codec); FIELD(trackNumber); FIELD(discNumber);
        FIELD(fileMtime); FIELD(fileSize); FIELD(source);
#undef FIELD
    }

    static std::vector<std::uint8_t> bytes(const std::filesystem::path &path)
    {
        return nt::readFileBytes(path).value_or(std::vector<std::uint8_t>{});
    }

    static std::size_t fileCount(const std::filesystem::path &dir)
    {
        std::size_t count = 0;
        for (const auto &entry : std::filesystem::directory_iterator(dir)) {
            if (entry.is_regular_file()) ++count;
        }
        return count;
    }

    static bool skipString(muzaiten::native::BinaryReader &r)
    {
        std::uint32_t byteLen = 0;
        if (!r.readBe32(byteLen)) return false;
        if (byteLen == 0xFFFFFFFFu || byteLen == 0) return true;
        return r.skip(byteLen);
    }

    static void writeString(muzaiten::native::BinaryWriter &w, std::string_view utf8)
    {
        w.writeBe32(static_cast<std::uint32_t>(utf8.size()));
        w.writeBytes(utf8);
    }

    static bool readHeader(muzaiten::native::BinaryReader &r)
    {
        std::uint32_t magic = 0, version = 0, schema = 0;
        std::uint64_t fold = 0, revision = 0, catalogueRevision = 0;
        return r.readBe32(magic)
            && r.readBe32(version)
            && r.readBe64(fold)
            && r.readBe32(schema)
            && skipString(r) // id
            && skipString(r) // dbPath
            && r.readBe64(revision)
            && skipString(r) // contentToken
            && skipString(r) // generation
            && skipString(r) // origin
            && skipString(r) // scope
            && r.readBe64(catalogueRevision);
    }

    // The raw size of every chunk in a cache file, in order.
    static std::vector<std::uint64_t> chunkRawSizes(const std::filesystem::path &path)
    {
        const auto data = bytes(path);
        muzaiten::native::BinaryReader r(data);
        if (!readHeader(r)) return {};
        std::uint64_t total = 0;
        if (!r.readBe64(total)) return {};
        std::vector<std::uint64_t> sizes;
        while (r.ok()) {
            std::uint32_t count = 0;
            if (!r.readBe32(count) || count == 0) break;
            std::uint64_t raw = 0, compressed = 0;
            if (!r.readBe64(raw) || !r.readBe64(compressed)) break;
            if (!r.skip(static_cast<std::size_t>(compressed))) break;
            sizes.push_back(raw);
        }
        return sizes;
    }

    static bool replace(const std::filesystem::path &path, const std::vector<std::uint8_t> &data)
    {
        return nt::writeFile(path, data);
    }

public:
    void stagedWritePublishesOnlyWhenAccepted()
    {
        nt::TempDir temp;
        NT_VERIFY(temp.isValid());
        const std::filesystem::path path = temp.filePath("index.cache");
        const std::string pathStd = path.string();
        NT_VERIFY(IndexCache::write(pathStd, signature(), {record(0)}));
        const auto original = bytes(path);
        {
            auto discarded = IndexCache::prepare(pathStd, signature(), {record(1)});
            NT_VERIFY(discarded != nullptr);
            NT_COMPARE(bytes(path), original);
        }
        NT_COMPARE(bytes(path), original);
        NT_COMPARE(fileCount(temp.path()), std::size_t{1});
        auto accepted = IndexCache::prepare(pathStd, signature(), {record(2)}, {}, {1});
        NT_VERIFY(accepted != nullptr);
        NT_COMPARE(bytes(path), original);
        NT_VERIFY(accepted->publish());
        NT_VERIFY(!accepted->publish());
        const auto loaded = IndexCache::read(pathStd);
        NT_VERIFY(loaded.ok);
        NT_COMPARE(loaded.records.size(), std::size_t{1});
        equal(loaded.records.front(), record(2));
        NT_COMPARE(fileCount(temp.path()), std::size_t{1});
    }

    void canceledPreparationPreservesPublishedCache()
    {
        nt::TempDir temp;
        NT_VERIFY(temp.isValid());
        const std::filesystem::path path = temp.filePath("index.cache");
        const std::string pathStd = path.string();
        NT_VERIFY(IndexCache::write(pathStd, signature(), {record(0)}));
        const auto original = bytes(path);
        int checks = 0;
        auto canceled = IndexCache::prepare(pathStd, signature(), {record(1), record(2)},
            [&checks] { return ++checks >= 3; }, {1});
        NT_VERIFY(canceled == nullptr);
        NT_COMPARE(bytes(path), original);
        NT_COMPARE(fileCount(temp.path()), std::size_t{1});
    }

    void roundTrip_data()
    {
        nt::addRow("empty", 0);
        nt::addRow("partial", 7);
        nt::addRow("exact-multiple", 6);
    }

    void roundTrip()
    {
        const int count = nt::fetch<int>();
        nt::TempDir dir;
        NT_VERIFY(dir.isValid());
        const std::string pathStd = dir.filePathString("index.cache");
        std::vector<SearchRecord> original;
        for (int i = 0; i < count; ++i) original.push_back(record(i));
        NT_VERIFY(IndexCache::write(pathStd, signature(), original, {3}));
        std::vector<SearchRecord> streamed;
        CacheSignature stored;
        NT_VERIFY(IndexCache::forEachRecord(pathStd, &stored,
            [&streamed](SearchRecord r) { streamed.push_back(std::move(r)); }, &signatureValue));
        NT_COMPARE(stored, signature());
        NT_COMPARE(streamed.size(), original.size());
        for (int i = 0; i < count; ++i) {
            equal(streamed[static_cast<std::size_t>(i)], original[static_cast<std::size_t>(i)]);
        }
        std::vector<SearchRecord> ephemeral;
        NT_VERIFY(IndexCache::forEachRecord(pathStd, nullptr,
            [&ephemeral](SearchRecord r) { ephemeral.push_back(std::move(r)); },
            &signatureValue, IndexCache::ReadMode::Ephemeral));
        NT_COMPARE(ephemeral.size(), original.size());
        for (int i = 0; i < count; ++i) {
            equal(ephemeral[static_cast<std::size_t>(i)], original[static_cast<std::size_t>(i)]);
        }

        CacheSignature stale = signatureValue;
        ++stale.contentRevision;
        int staleRows = 0;
        NT_VERIFY(!IndexCache::forEachRecord(pathStd, nullptr,
            [&staleRows](SearchRecord) { ++staleRows; },
            &stale, IndexCache::ReadMode::Ephemeral));
        NT_COMPARE(staleRows, 0);

        const auto loaded = IndexCache::read(pathStd);
        NT_VERIFY(loaded.ok);
        NT_COMPARE(loaded.signature, signature());
        NT_COMPARE(loaded.records.size(), original.size());
        for (int i = 0; i < count; ++i) {
            equal(loaded.records[static_cast<std::size_t>(i)], original[static_cast<std::size_t>(i)]);
        }
    }

    void namesThatAreNotUtf8SurviveTheCache()
    {
        nt::TempDir dir;
        NT_VERIFY(dir.isValid());
        const std::string path = dir.filePathString("names.cache");
        CacheSignature sig = signature();
        sig.databasePath = "/isolated/caf\xe9/library.sqlite";
        SearchRecord latin1 = record(0);
        latin1.filename = "caf\xe9.flac";
        latin1.path = "/music/" + latin1.filename;
        SearchRecord unicode = record(1);
        unicode.title = "caf\u00e9 \U0001d11e";
        NT_VERIFY(IndexCache::write(path, sig, {latin1, unicode}));
        const auto loaded = IndexCache::read(path);
        NT_VERIFY(loaded.ok);
        NT_VERIFY(loaded.signature == sig);
        NT_COMPARE(loaded.records.size(), std::size_t{2});
        NT_VERIFY(loaded.records[0].path == latin1.path);
        NT_VERIFY(loaded.records[0].filename == latin1.filename);
        NT_COMPARE(loaded.records[1].title, unicode.title);
    }

    // Large records close a chunk by size before the record count is reached,
    // so no chunk grows toward the reader's per-chunk limit.
    void largeRecordsSplitBySize()
    {
        nt::TempDir dir;
        NT_VERIFY(dir.isValid());
        const std::filesystem::path path = dir.filePath("large.cache");
        const std::string pathStd = path.string();
        std::vector<SearchRecord> original;
        for (int i = 0; i < 3; ++i) {
            SearchRecord r = record(i);
            r.title = std::string(3'000'000, static_cast<char>('a' + i));
            r.normTitle = r.title;
            original.push_back(std::move(r));
        }
        NT_VERIFY(IndexCache::write(pathStd, signature(), original));
        // Each record serializes to about 6 MB, so the first chunk must close
        // after one record although the default count limit is far higher.
        const auto data = bytes(path);
        muzaiten::native::BinaryReader r(data);
        NT_VERIFY(readHeader(r));
        std::uint64_t total = 0;
        std::uint32_t firstCount = 0;
        NT_VERIFY(r.readBe64(total));
        NT_VERIFY(r.readBe32(firstCount));
        NT_COMPARE(total, std::uint64_t{3});
        NT_COMPARE(firstCount, std::uint32_t{1});
        const auto loaded = IndexCache::read(pathStd);
        NT_VERIFY(loaded.ok);
        NT_COMPARE(loaded.records.size(), original.size());
        for (std::size_t i = 0; i < original.size(); ++i) equal(loaded.records[i], original[i]);
    }

    // A record that fits a chunk alone but not beside the previous one starts
    // a new chunk; only a record larger than a whole chunk is refused.
    void recordsSplitBeforeOverflow()
    {
        nt::TempDir dir;
        NT_VERIFY(dir.isValid());
        const std::filesystem::path path = dir.filePath("split.cache");
        const std::string pathStd = path.string();
        const IndexCache::ChunkLimits limits{4096, 100'000, 100'000};
        std::vector<SearchRecord> records{record(0), record(1)};
        records[0].title = std::string(40'000, 'a');
        records[1].title = std::string(70'000, 'b');
        NT_VERIFY(IndexCache::write(pathStd, signature(), records, limits));
        const std::vector<std::uint64_t> sizes = chunkRawSizes(path);
        NT_COMPARE(sizes.size(), std::size_t{2});
        for (const std::uint64_t size : sizes) NT_VERIFY(size <= limits.maxBytes);
        const auto loaded = IndexCache::read(pathStd);
        NT_VERIFY(loaded.ok);
        NT_COMPARE(loaded.records.size(), records.size());
        for (std::size_t i = 0; i < records.size(); ++i) equal(loaded.records[i], records[i]);

        records.push_back(record(2));
        records.back().title = std::string(120'000, 'c');
        NT_VERIFY(!IndexCache::write(pathStd, signature(), records, limits));
    }

    // The header's identity strings are bounded before they are decoded.
    void oversizedHeaderStringRejected()
    {
        nt::TempDir dir;
        NT_VERIFY(dir.isValid());
        const std::filesystem::path path = dir.filePath("header.cache");
        const std::string pathStd = path.string();
        CacheSignature sig = signature();
        sig.databaseId = std::string(70'000, 'x');
        NT_VERIFY(!IndexCache::write(pathStd, sig, {record(0)}));

        muzaiten::native::BinaryWriter out;
        out.writeBe32(0x4D5A5349U);
        out.writeBe32(sig.formatVersion);
        out.writeBe64(sig.foldVersion);
        out.writeBe32(static_cast<std::uint32_t>(sig.schemaVersion));
        writeString(out, sig.databaseId);
        writeString(out, sig.databasePath);
        out.writeBe64(static_cast<std::uint64_t>(sig.contentRevision));
        out.writeBe64(0);
        out.writeBe32(0);
        NT_VERIFY(replace(path, out.bytes()));
        NT_VERIFY(!IndexCache::read(pathStd).ok);
    }

    void corruption_data()
    {
        for (const char *name : {"truncated-chunk", "oversized-raw", "wrong-total",
                                 "missing-end", "trailing", "format-2"}) {
            nt::addRow(name, std::string(name));
        }
    }

    void corruption()
    {
        const auto &kind = nt::fetch<std::string>();
        nt::TempDir dir;
        NT_VERIFY(dir.isValid());
        const std::filesystem::path path = dir.filePath("index.cache");
        const std::string pathStd = path.string();
        std::vector<SearchRecord> records;
        for (int i = 0; i < 5; ++i) records.push_back(record(i));
        NT_VERIFY(IndexCache::write(pathStd, signature(), records, {2}));
        std::vector<std::uint8_t> data = bytes(path);
        NT_VERIFY(!data.empty());
        muzaiten::native::BinaryReader r(data);
        NT_VERIFY(readHeader(r));
        const std::size_t totalOffset = r.pos();
        std::uint64_t total = 0;
        NT_VERIFY(r.readBe64(total));
        const std::size_t chunkOffset = r.pos();
        std::uint32_t count = 0;
        NT_VERIFY(r.readBe32(count));
        const std::size_t rawOffset = r.pos();
        if (kind == "truncated-chunk") {
            data.resize(data.size() / 2);
        } else if (kind == "oversized-raw") {
            muzaiten::native::writeBe64(data.data() + rawOffset, 65ULL * 1024ULL * 1024ULL);
        } else if (kind == "wrong-total") {
            muzaiten::native::writeBe64(data.data() + totalOffset, total + 1);
        } else if (kind == "missing-end") {
            data.resize(data.size() - sizeof(std::uint32_t));
        } else if (kind == "trailing") {
            data.push_back(static_cast<std::uint8_t>('x'));
        } else if (kind == "format-2") {
            muzaiten::native::writeBe32(data.data() + sizeof(std::uint32_t), 2U);
        }
        NT_VERIFY(chunkOffset > totalOffset);
        NT_VERIFY(replace(path, data));
        int internedRows = 0;
        NT_VERIFY(!IndexCache::forEachRecord(pathStd, nullptr,
            [&internedRows](SearchRecord) { ++internedRows; }));
        int ephemeralRows = 0;
        NT_VERIFY(!IndexCache::forEachRecord(pathStd, nullptr,
            [&ephemeralRows](SearchRecord) { ++ephemeralRows; },
            nullptr, IndexCache::ReadMode::Ephemeral));
        NT_COMPARE(ephemeralRows, internedRows);
        NT_VERIFY(!IndexCache::read(pathStd).ok);
    }

private:
    const CacheSignature signatureValue = signature();
};

NT_MAIN(TestIndexCache)

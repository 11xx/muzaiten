#include "musicdata/Cbor.h"
#include "musicdata/CodecError.h"
#include "musicdata/DocumentStructure.h"
#include "musicdata/Framing.h"
#include "musicdata/ReaderRules.h"
#include "musicdata/Twin.h"
#include "musicdata/TypeId.h"

#include <algorithm>
#include <charconv>
#include <chrono>
#include <iostream>
#include <iterator>
#include <set>
#include <source_location>
#include <sstream>
#include <zstd.h>

using namespace muzaiten::musicdata;

namespace {

void require(bool condition, std::string_view message,
             std::source_location location = std::source_location::current())
{
    if (!condition)
        throw std::runtime_error(std::to_string(location.line()) + ": " + std::string(message));
}

template<class Call>
void rejects(std::string_view code, Call call,
             std::source_location location = std::source_location::current())
{
    try {
        call();
    } catch (const CodecError &error) {
        require(error.what() == code, std::string(code) + " expected, got " + error.what(), location);
        return;
    }
    require(false, std::string(code) + " expected, got success", location);
}

std::string hex(ByteView bytes)
{
    constexpr std::string_view digits = "0123456789abcdef";
    std::string result;
    for (auto byte : bytes) {
        result += digits[byte >> 4];
        result += digits[byte & 15];
    }
    return result;
}

Bytes unhex(std::string_view text)
{
    constexpr std::string_view digits = "0123456789abcdef";
    require(text.size() % 2 == 0, "bad test hex length");
    Bytes result;
    for (std::size_t i = 0; i < text.size(); i += 2) {
        const auto hi = digits.find(text[i]);
        const auto lo = digits.find(text[i + 1]);
        require(hi != digits.npos && lo != digits.npos, "bad test hex");
        result.push_back(static_cast<std::uint8_t>((hi << 4) | lo));
    }
    return result;
}

std::string binary(ByteView bytes)
{
    if (bytes.empty())
        return {};
    return {reinterpret_cast<const char *>(bytes.data()), bytes.size()};
}

std::string readInput()
{
    return {std::istreambuf_iterator<char>(std::cin), std::istreambuf_iterator<char>()};
}

ByteView view(std::string_view text)
{
    return {reinterpret_cast<const std::uint8_t *>(text.data()), text.size()};
}

void golden(std::string_view rawHex, std::string_view twin,
            std::source_location location = std::source_location::current())
{
    const auto raw = unhex(rawHex);
    require(recordSize(raw) == raw.size(), "record scan", location);
    require(encodeRecord(decodeRecord(raw)) == raw, "CBOR bytes changed", location);
    require(dumpTwinRecord(raw) == twin, "unexpected twin", location);
    require(buildTwinRecord(twin) == raw, "twin changed CBOR bytes", location);
}

void typeIds()
{
    using namespace std::chrono;
    const auto millis = [] { return duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count(); };
    const auto before = millis();
    const auto id = TypeId::mint("release_group");
    const auto after = millis();
    require(id.prefix == "release_group", "minted prefix");
    require((id.uuid[6] & 0xf0) == 0x70 && (id.uuid[8] & 0xc0) == 0x80, "UUIDv7 layout");
    std::int64_t timestamp = 0;
    for (std::size_t i = 0; i < 6; ++i)
        timestamp = (timestamp << 8) | id.uuid[i];
    require(before <= timestamp && timestamp <= after, "UUIDv7 allocation timestamp");
    std::set<TypeId::Uuid> minted;
    for (unsigned i = 0; i < 256; ++i) {
        const auto next = TypeId::mint("");
        require(TypeId::parse(next.format()).uuid == next.uuid, "minted UUID changed");
        require(minted.insert(next.uuid).second, "minted UUID reused");
    }
    const TypeId longest{std::string(63, 'p'), {}};
    require(TypeId::parse(longest.format()).prefix == longest.prefix, "63-character prefix");
    const TypeId adjacentUnderscores{"pre__fix", {}};
    require(TypeId::parse(adjacentUnderscores.format()).prefix == adjacentUnderscores.prefix,
            "interior underscores");
    rejects("TYPEID-PREFIX", [] { (void)TypeId::mint("_bad"); });
    rejects("TYPEID-PREFIX", [] { (void)TypeId{"Bad", {}}.format(); });
}

void writerIdentities()
{
    const TypeId::Entropy entropy{0x1a, 0xbc, 0xff, 1, 2, 3, 4, 5, 6, 7};
    const auto assigned = TypeId::mint("recording", 0x010203040506, entropy);
    require(hex(assigned.uuid) == "0102030405067abcbf01020304050607", "UUIDv7 clock and entropy bits");
    require(TypeId::mint("recording", (std::int64_t{1} << 48) - 1, {}).uuid.front() == 255,
            "last valid UUIDv7 millisecond");
    rejects("UUIDV7-CLOCK", [&] { (void)TypeId::mint("recording", -1, entropy); });
    rejects("UUIDV7-CLOCK", [&] { (void)TypeId::mint("recording", std::int64_t{1} << 48, entropy); });

    constexpr std::string_view mbid = "00000000-0000-4000-8000-000000000001";
    constexpr std::pair<std::string_view, std::string_view> examples[] = {
        {"artist", "artist_0b2jqm7mxghay8tscg9xfqxr62"},
        {"work", "work_0bstj59a49gtdvptb5d4hvb4kh"},
        {"release-group", "release_group_60eq4h0hzygpca8k1csyb2t9dx"},
        {"release", "release_3nybbj5j32hb5skt5my6htnfth"},
        {"recording", "recording_435n2cn7mnhjtt9pstqbkqgymp"},
        {"release-track", "track_06dd7pj8nbgy0a1tdqxmh83ymk"},
    };
    for (const auto &[kind, expected] : examples) {
        const auto key = "musicbrainz-" + std::string(kind) + ":" + std::string(mbid);
        require(TypeId::forAuthorityRecord(key).format() == expected, "authority key known answer");
    }
    for (const auto key : {
             "musicbrainz-recording:00000000-0000-0000-0000-000000000000",
             "musicbrainz-recording:00000000-0000-4000-8000-00000000000A",
             "musicbrainz-recording:00000000000040008000000000000001",
             "MusicBrainz-Artist:00000000-0000-4000-8000-000000000001",
             "service/track:00000000-0000-4000-8000-000000000001", "isrc:USABC1200001", ""}) {
        rejects("IDENTIFIER-PROFILE", [&] { (void)TypeId::forAuthorityRecord(key); });
    }
}

void cborAndTwin()
{
    golden("1bffffffffffffffff", "18446744073709551615\n");
    golden("3bffffffffffffffff", "-18446744073709551616\n");
    golden("3b8000000000000000", "-9223372036854775809\n");
    golden("1b8000000000000000", "9223372036854775808\n");
    golden("1b0020000000000001", "9007199254740993\n");
    golden("3b0020000000000000", "-9007199254740993\n");
    golden("20", "-1\n");
    golden("00", "0\n");
    constexpr std::string_view map = "{\"$map\":[[24,null],[-1,null]]}\n";
    golden("a21818f620f6", map);
    require(buildTwinRecord("{\"$map\":[[-1,null],[24,null]]}\n") == unhex("a21818f620f6"),
            "builder must order by encoded bytes");
    rejects("CBOR-MAP-ORDER", [] { (void)recordSize(unhex("a220f61818f6")); });
    rejects("CBOR-MAP-DUP", [] { (void)recordSize(unhex("a21818f61818f6")); });
    rejects("CBOR-MAP-DUP", [] { (void)buildTwinRecord("{\"$map\":[[0,null],[-0,false]]}\n"); });
    golden("a200f660f6", "{\"$map\":[[0,null],[\"\",null]]}\n");
    golden("a1622478f6", "{\"$map\":[[\"$x\",null]]}\n");
    golden("a181f5f4", "{\"$map\":[[[true],false]]}\n");
    golden("a2647a7a7a7af666616161616161f6", "{\"zzzz\":null,\"aaaaaa\":null}\n");
    require(buildTwinRecord("{\"$map\":[[\"a\",1]]}\n") == unhex("a1616101"), "alternative map");

    golden("c24101", "{\"$tag\":[2,{\"$bytes\":\"01\"}]}\n");
    golden("c2420001", "{\"$tag\":[2,{\"$bytes\":\"0001\"}]}\n");
    golden("c3f6", "{\"$tag\":[3,null]}\n");
    golden("c5822003", "{\"$tag\":[5,[-1,3]]}\n");
    golden("dbffffffffffffffffc4c5f6",
           "{\"$tag\":[18446744073709551615,{\"$tag\":[4,{\"$tag\":[5,null]}]}]}\n");
    golden("da6d64776811", "{\"$withheld\":17}\n");
    require(buildTwinRecord("{\"$tag\":[1835300712,17]}\n") == unhex("da6d64776811"),
            "alternative withheld");
    golden("6365cc81", "\"é\"\n");
    golden("62c3a9", "\"é\"\n");
    golden("660008090a0c0d", "\"\\u0000\\b\\t\\n\\f\\r\"\n");
    golden("64f48fbfbf", "\"\U0010ffff\"\n");
    require(buildTwinRecord("\"\\udbff\\udfff\"\n") == unhex("64f48fbfbf"), "surrogate pair");
    for (auto invalid : {"62c080", "63eda080", "64f4908080", "64f0808080", "62e282", "6180"}) {
        rejects("CBOR-UTF8", [&] { (void)recordSize(unhex(invalid)); });
    }
    rejects("CBOR-UTF8", [] { (void)encodeRecord(Value{std::string("\xc0\x80")}); });
    rejects("CBOR-TRAILING", [] { (void)decodeRecord(unhex("00f6")); });
    rejects("CBOR-TRAILING", [] { (void)dumpTwinRecord(unhex("00f6")); });
    rejects("CBOR-SIMPLE", [] { (void)recordSize(unhex("f814")); });
    rejects("CBOR-FLOAT", [] { (void)recordSize(unhex("fa00000000")); });
    rejects("CBOR-INDEFINITE", [] { (void)recordSize(unhex("9fff")); });
    rejects("CBOR-NONSHORTEST", [] { (void)recordSize(unhex("d801f6")); });
    rejects("CBOR-TRUNCATED", [] { (void)recordSize(unhex("9bffffffffffffffff")); });

    for (auto item : {"18446744073709551616\n", "-18446744073709551617\n"})
        rejects("CBOR-INTEGER", [&] { (void)buildTwinRecord(item); });
    for (auto item : {"1e0\n", "[-1.0]\n", "{\"$json\":1.5}\n", "Infinity\n", "NaN\n"})
        rejects("CBOR-FLOAT", [&] { (void)buildTwinRecord(item); });
    for (auto item : {"01\n", "+1\n", "null\ntrue\n", "\"\\ud800\"\n", "\"\xed\xa0\x80\"\n", "\xef\xbb\xbf" "0\n"})
        rejects("TWIN-JSON", [&] { (void)buildTwinRecord(item); });
    rejects("TWIN-DUP", [] { (void)buildTwinRecord("{\"a\":1,\"\\u0061\":2}\n"); });
    rejects("TWIN-DUP", [] { (void)buildTwinRecord("{\"$json\":{\"a\":1,\"a\":2}}\n"); });
    rejects("TWIN-LF", [] { (void)buildTwinRecord("0"); });
    rejects("TWIN-RESERVED", [] { (void)buildTwinRecord("{\"$x\":0}\n"); });
    rejects("TWIN-TAG", [] { (void)buildTwinRecord("{\"$tag\":[true,0]}\n"); });
    rejects("TWIN-TAG", [] { (void)buildTwinRecord("{\"$tag\":[-1,0]}\n"); });
    rejects("TWIN-TAG", [] { (void)buildTwinRecord("{\"$tag\":[18446744073709551616,0]}\n"); });
    rejects("TWIN-BYTES", [] { (void)buildTwinRecord("{\"$bytes\":\"0A\"}\n"); });
    rejects("TWIN-MAP", [] { (void)buildTwinRecord("{\"$map\":[[0]]}\n"); });
}

void depthAndOpaqueJson()
{
    for (auto prefix : {unhex("81"), unhex("c2"), unhex("a100")}) {
        Bytes nested;
        for (unsigned i = 0; i < maxCborDepth; ++i)
            nested.insert(nested.end(), prefix.begin(), prefix.end());
        nested.insert(nested.end(), {0x41, 0x01});
        require(buildTwinRecord(dumpTwinRecord(nested)) == nested, "64 CBOR edges round trip");
        nested.insert(nested.begin(), prefix.begin(), prefix.end());
        rejects("CBOR-DEPTH", [&] { (void)recordSize(nested); });
        rejects("CBOR-DEPTH", [&] { (void)decodeRecord(nested); });
    }
    std::string tooDeep = std::string(64, '[') + "{\"$json\":0}" + std::string(64, ']') + '\n';
    rejects("CBOR-DEPTH", [&] { (void)buildTwinRecord(tooDeep); });
    Value nested;
    for (unsigned i = 0; i <= maxCborDepth; ++i) {
        Value::Array array;
        array.push_back(std::move(nested));
        nested = Value{std::move(array)};
    }
    rejects("CBOR-DEPTH", [&] { (void)encodeRecord(nested); });

    const std::string compact = R"({"$json":{"z":184467440737095516160,"a":"é/\u0000\n","b":-123}})" "\n";
    const auto canonical = buildTwinRecord(compact);
    require(dumpTwinRecord(canonical) == compact, "compact JSON spelling and insertion order");
    golden("d901064131", "{\"$json\":1}\n");
    golden("d9010601", "{\"$tag\":[262,1]}\n");
    golden("d9010640", "{\"$tag\":[262,{\"$bytes\":\"\"}]}\n");
    require(buildTwinRecord("{\"$json\": {\"a\": -0, \"z\": \"\\u00e9\"}}\r\n")
            == buildTwinRecord("{\"$json\":{\"a\":0,\"z\":\"é\"}}\n"), "compact JSON builder");
    const std::string deepJson = std::string(200, '[') + '0' + std::string(200, ']');
    for (std::string_view raw : {"1.0", "1e0", "-0", "\"\\u00e9\"", "\"\\/\"", "1 ",
                                 "{\"a\":0,\"a\":1}", "0\n", "\"\xc0\x80\""}) {
        const auto general = "{\"$tag\":[262,{\"$bytes\":\"" + hex(view(raw)) + "\"}]}\n";
        require(dumpTwinRecord(buildTwinRecord(general)) == general, "retained opaque JSON bytes");
    }
    const auto general = "{\"$tag\":[262,{\"$bytes\":\"" + hex(view(deepJson)) + "\"}]}\n";
    require(dumpTwinRecord(buildTwinRecord(general)) == general, "deep opaque JSON fallback");
    rejects("TWIN-JSON", [&] { (void)buildTwinRecord("{\"$json\":" + deepJson + "}\n"); });
}

std::string uncheckedFrame(ByteView contents)
{
    const auto check = [](std::size_t result) {
        require(!ZSTD_isError(result), ZSTD_getErrorName(result));
        return result;
    };
    std::unique_ptr<ZSTD_CCtx, decltype(&ZSTD_freeCCtx)> encoder(ZSTD_createCCtx(), ZSTD_freeCCtx);
    require(bool(encoder), "allocate test encoder");
    check(ZSTD_CCtx_setParameter(encoder.get(), ZSTD_c_checksumFlag, 1));
    std::string result(ZSTD_compressBound(contents.size()), '\0');
    result.resize(check(ZSTD_compress2(encoder.get(), result.data(), result.size(),
                                      contents.data(), contents.size())));
    return result;
}

std::string carrierBytes(Carrier carrier, const Bytes &header, const std::vector<Bytes> &records, int level = 3)
{
    std::ostringstream output;
    FrameWriter writer(output, carrier, level);
    writer.writeRecord(header);
    for (const auto &record : records)
        writer.writeRecord(record);
    writer.finish();
    writer.finish();
    rejects("FRAME-WRITER-CLOSED", [&] { writer.writeRecord(header); });
    return output.str();
}

void exhaust(std::string_view bytes)
{
    std::istringstream input{std::string(bytes)};
    FrameReader reader(input);
    while (reader.nextFrame()) {
    }
}

void frames()
{
    const auto header = buildTwinRecord("{\"header\":{\"format\":\"mzt\",\"version\":1,\"draft\":999}}\n");
    const auto label = binary(unhex("d9d9f8da6d7a743143424f52"));
    const auto firstFrame = carrierBytes(Carrier::Mzt, header, {});
    require(firstFrame.starts_with(label), "wire label");
    exhaust(firstFrame);
    std::istringstream throwing(firstFrame);
    throwing.exceptions(std::ios::failbit | std::ios::badbit);
    FrameReader throwsOnIo(throwing);
    require(throwsOnIo.nextFrame() == header && !throwsOnIo.nextFrame(), "EOF with stream exceptions");
    std::istringstream unreadable(firstFrame);
    unreadable.setstate(std::ios::badbit);
    rejects("FRAME-IO", [&] { FrameReader broken(unreadable); });
    rejects("FRAME-FIRST-NOT-HEADER", [&] { exhaust(label); });
    rejects("FRAME-FIRST-NOT-HEADER", [&] { exhaust(label + uncheckedFrame(unhex("f6"))); });
    rejects("FRAME-TRUNCATED", [&] { exhaust(firstFrame + "x"); });
    rejects("FRAME-NOT-ZSTD", [&] { exhaust(firstFrame + "junk"); });
    rejects("FRAME-NOT-ZSTD", [&] { exhaust(firstFrame + binary(unhex("502a4d1800000000"))); });
    rejects("CBOR-TRUNCATED", [&] {
        exhaust(firstFrame + uncheckedFrame(unhex("6361")) + uncheckedFrame(unhex("6162")));
    });
    rejects("CBOR-NONSHORTEST", [&] { exhaust(firstFrame + uncheckedFrame(unhex("f61800"))); });

    std::ostringstream sink;
    FrameWriter writer(sink, Carrier::Mzt);
    rejects("FRAME-FIRST-NOT-HEADER", [&] { writer.finish(); });
    const auto wrongHeader = buildTwinRecord("{\"header\":{\"format\":\"mhm\",\"version\":1}}\n");
    rejects("FRAME-MAGIC-HEADER", [&] { writer.writeRecord(wrongHeader); });
    const auto booleanMajor = buildTwinRecord("{\"header\":{\"format\":\"mzt\",\"version\":true}}\n");
    rejects("FRAME-MAGIC-HEADER", [&] { writer.writeRecord(booleanMajor); });
    auto bundledHeader = header;
    bundledHeader.push_back(0xf6);
    rejects("CBOR-TRAILING", [&] { writer.writeRecord(bundledHeader); });
    require(sink.str().empty(), "rejected header emitted bytes");
    writer.writeRecord(header);
    rejects("CBOR-TRAILING", [&] { writer.writeRecord(unhex("00f6")); });
    rejects("FRAME-EMPTY", [&] { writer.writeRecord({}); });
    rejects("FRAME-OVER-BOUND", [&] { writer.writeRecord(Bytes(maxFrameBytes + 1, 0xf6)); });
    writer.finish();
    std::ostream unwritable(nullptr);
    FrameWriter brokenWriter(unwritable, Carrier::Mzt);
    rejects("FRAME-IO", [&] { brokenWriter.writeRecord(header); });
    rejects("FRAME-WRITER-CLOSED", [&] { brokenWriter.writeRecord(header); });

    const auto tiny = unhex("f6");
    const auto sizable = encodeRecord(Value{Bytes(65 * 1024, 3)});
    const auto document = carrierBytes(Carrier::Mzt, header, {tiny, tiny, sizable, tiny});
    std::istringstream input(document);
    FrameReader reader(input, header.size() + 3 + sizable.size());
    require(reader.nextFrame() == header, "exact first frame");
    require(reader.nextFrame() == unhex("f6f6"), "group whole small records");
    require(reader.nextFrame() == sizable && reader.nextFrame() == tiny, "large record remains whole");
    require(!reader.nextFrame() && !reader.nextFrame(), "clean EOF is stable");

    std::istringstream limited(document);
    FrameReader lowBudget(limited, header.size() + 1);
    require(lowBudget.nextFrame() == header, "prefix frame");
    rejects("RESOURCE-REFUSED", [&] { (void)lowBudget.nextFrame(); });
    require(limited.tellg() == static_cast<std::streamoff>(firstFrame.size() + 6),
            "refuse by declared frame budget before reading payload");
    rejects("FRAME-READER-FAILED", [&] { (void)lowBudget.nextFrame(); });

    const auto maxRecord = encodeRecord(Value{Bytes(maxFrameBytes - 5, 7)});
    require(maxRecord.size() == maxFrameBytes, "synthetic frame limit");
    const auto maxFrame = carrierBytes(Carrier::Mzt, header, {maxRecord});
    exhaust(maxFrame);
    auto withWindow = uncheckedFrame(maxRecord);
    const auto descriptor = static_cast<unsigned char>(withWindow[4]);
    require((descriptor & 0xc0) == 0x80, "test frame must have 4-byte content size");
    if (descriptor & 0x20) {
        withWindow[4] = static_cast<char>(descriptor & ~0x20);
        withWindow.insert(5, 1, '\x68');
    } else {
        withWindow[5] = '\x68';
    }
    exhaust(firstFrame + withWindow);
    withWindow[5] = '\x69';
    rejects("FRAME-WINDOW", [&] { exhaust(firstFrame + withWindow); });

    Bytes sample;
    for (unsigned i = 0; i < 4096; ++i)
        sample.insert(sample.end(), {static_cast<std::uint8_t>("aaabbbcccddd"[i % 12]),
                                     static_cast<std::uint8_t>(i % 137)});
    const auto record = encodeRecord(Value{sample});
    const auto fast = carrierBytes(Carrier::Mzt, header, {record}, -5);
    const auto dense = carrierBytes(Carrier::Mzt, header, {record}, 9);
    require(fast != dense, "test must change compressed bytes");
    for (const auto &compressed : {fast, dense}) {
        std::istringstream recompressed(compressed);
        FrameReader rereader(recompressed);
        require(rereader.nextFrame() == header && rereader.nextFrame() == record && !rereader.nextFrame(),
                "compression levels preserve canonical record bytes");
    }
}

void outputRecords()
{
    FrameReader reader(std::cin);
    std::ostringstream recompressed;
    FrameWriter alternate(recompressed, reader.carrier(), 7);
    std::string all;
    while (auto frame = reader.nextFrame()) {
        ByteView pending(*frame);
        while (!pending.empty()) {
            const auto record = pending.first(recordSize(pending));
            const auto rebuilt = buildTwinRecord(dumpTwinRecord(record));
            require(std::ranges::equal(record, rebuilt), "twin changed a carrier record");
            alternate.writeRecord(rebuilt);
            all += binary(record);
            pending = pending.subspan(record.size());
        }
    }
    alternate.finish();
    std::istringstream compressed(recompressed.str());
    FrameReader decoded(compressed);
    std::string rebuilt;
    while (auto frame = decoded.nextFrame())
        rebuilt += binary(*frame);
    require(rebuilt == all, "recompressed carrier changed its record stream");
    std::cout << all;
}

constexpr std::string_view carrierNames[]{"mzt", "mhm", "mlb"};

void packRecords(std::string_view name)
{
    const auto carrier = std::ranges::find(carrierNames, name);
    require(carrier != std::end(carrierNames), "unknown carrier");
    FrameWriter writer(std::cout, static_cast<Carrier>(carrier - std::begin(carrierNames)));
    const auto data = readInput();
    auto pending = view(data);
    while (!pending.empty()) {
        const auto raw = pending.first(recordSize(pending));
        writer.writeRecord(raw);
        pending = pending.subspan(raw.size());
    }
    writer.finish();
}

std::uint64_t budget(std::string_view amount)
{
    std::uint64_t number{};
    const auto [end, error] = std::from_chars(amount.begin(), amount.end(), number);
    require(error == std::errc{} && end == amount.end(), "invalid test budget");
    return number;
}

void checkStructure(int argc, char **argv)
{
    StructureOptions options;
    if (argc > 2 && std::string_view(argv[2]) == "muzaiten")
        options.profile = ValueProfile::Muzaiten;
    if (argc > 3 && std::string_view(argv[3]) != "-")
        options.decodedBudget = budget(argv[3]);
    if (argc > 4)
        options.recordValueBudget = static_cast<std::size_t>(budget(argv[4]));
    const auto carrier = checkDocumentStructure(std::cin, options);
    std::cout << carrierNames[static_cast<unsigned>(carrier)] << '\n';
}

void serviceRegistry()
{
    require(isRegisteredService("youtube"), "youtube must be registered");
    require(isRegisteredService("youtube-music"), "youtube-music must be registered");
    require(isRegisteredService("qobuz"), "qobuz must be registered");
    require(isRegisteredService("musicbrainz"), "musicbrainz must be registered");
    require(isRegisteredService("acoustid"), "acoustid must be registered");
    require(!isRegisteredService("ytm"), "unregistered service ytm must be rejected");
    require(!isRegisteredService("example"), "unregistered service example must be rejected");

    const auto ytVideo = registeredServiceItem("youtube", "video");
    require(ytVideo && ytVideo->subject == "listing", "youtube/video must map to listing");
    require(!registeredServiceItem("youtube-music", "video").has_value(),
        "youtube-music/video must remain absent from advisory registry");
    const auto ytmAlbum = registeredServiceItem("youtube-music", "album");
    require(ytmAlbum && ytmAlbum->subject == "release", "youtube-music/album must map to release");
    const auto acoustId = registeredServiceItem("acoustid", "track");
    require(acoustId && acoustId->subject == "recording", "acoustid/track must map to recording");

    require(matchesRegisteredServiceKey("youtube", "video", "dQw4w9WgXcQ"), "valid 11-char video id");
    require(!matchesRegisteredServiceKey("youtube", "video", "short"), "short video id must fail");
    require(!matchesRegisteredServiceKey("youtube", "video", "dQw4w9WgXcQ\n"), "trailing newline must fail");
    require(matchesRegisteredServiceKey("youtube", "channel", "UCuAXFkgsw1L7xaCfnd5JJOw"), "valid channel id");
    require(!matchesRegisteredServiceKey("youtube", "channel", "name-0123456789abcdef"), "fabricated name key must fail");
    require(matchesRegisteredServiceKey("youtube-music", "album", "MPREb_abc12345678"), "valid MPREb album id");
    require(!matchesRegisteredServiceKey("youtube-music", "album", "OLAK5uy_1234567890"), "OLAK5uy playlist id must fail album pattern");
    require(matchesRegisteredServiceKey("qobuz", "track", "123456789"), "valid qobuz track id");
    require(!matchesRegisteredServiceKey("qobuz", "track", "0123"), "leading zero qobuz track must fail");
    require(matchesRegisteredServiceKey("qobuz", "album", "0825646910328"), "valid qobuz album id");
    require(matchesRegisteredServiceKey("acoustid", "track", "550e8400-e29b-41d4-a716-446655440000"), "valid acoustid track uuid");
    require(!matchesRegisteredServiceKey("acoustid", "track", "550E8400-E29B-41D4-A716-446655440000"), "uppercase acoustid must fail");
    require(matchesRegisteredServiceKey("musicbrainz", "recording", "550e8400-e29b-41d4-a716-446655440000"), "valid musicbrainz uuid");
    require(!matchesRegisteredServiceKey("musicbrainz", "recording", "00000000-0000-0000-0000-000000000000"), "nil musicbrainz uuid must fail");
    require(!matchesRegisteredServiceKey("musicbrainz", "recording", "not-a-uuid"), "malformed musicbrainz key must fail");

    std::string_view key;
    const auto matched = matchRegisteredServiceIdentifier("youtube/video:dQw4w9WgXcQ", &key);
    require(matched && matched->service == "youtube" && matched->item == "video" && matched->subject == "listing"
        && key == "dQw4w9WgXcQ", "registered service identifier must match and extract key");
    require(!matchRegisteredServiceIdentifier("youtube-music/video:dQw4w9WgXcQ").has_value(),
        "unregistered service item identifier must not match");
    require(!matchRegisteredServiceIdentifier("youtube/video:too_short").has_value(),
        "invalid key pattern identifier must not match");
    require(!matchRegisteredServiceIdentifier("isrc:GBARL9300135").has_value(),
        "standard bare identifier is not a service/item identifier");
}

}

int main(int argc, char **argv)
{
    try {
        const std::string_view command = argc > 1 ? argv[1] : "";
        if (command == "typeid") {
            const auto id = TypeId::parse(readInput());
            std::cout << id.format() << '\n' << id.prefix << '\n' << hex(id.uuid) << '\n';
        } else if (command == "dump") {
            std::cout << dumpTwinRecord(view(readInput()));
        } else if (command == "build") {
            std::cout << binary(buildTwinRecord(readInput()));
        } else if (command == "frames") {
            outputRecords();
        } else if (command == "structure") {
            checkStructure(argc, argv);
        } else if (command == "pack") {
            require(argc == 3, "pack requires a carrier name");
            packRecords(argv[2]);
        } else {
            require(command.empty(), "unknown test command");
            typeIds();
            writerIdentities();
            cborAndTwin();
            depthAndOpaqueJson();
            frames();
            serviceRegistry();
        }
        return 0;
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}

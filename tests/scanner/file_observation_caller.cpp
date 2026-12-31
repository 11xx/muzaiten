#include "core/MetadataBlob.h"
#include "db/Database.h"
#include "domain/ProcessCoordinator.h"
#include "musicdata/TransformRecords.h"
#include "musicdata/Twin.h"
#include "musicdata/TypeId.h"
#include "native/EventLoop.h"
#include "native/SqliteDb.h"
#include "scanner/FileTagCapture.h"
#include "scanner/FileTagObservation.h"
#include "scanner/ScanPipeline.h"

#include <taglib/fileref.h>
#include <taglib/tpropertymap.h>

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <map>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

using namespace muzaiten::musicdata;
using namespace muzaiten::scanner;
using namespace muzaiten::domain;

namespace {

void require(bool condition, const char *message)
{
    if (!condition)
        throw std::runtime_error(message);
}

template<class T>
T take(CoreResult<T> result)
{
    if (!result)
        throw std::runtime_error(result.error().detail);
    if constexpr (!std::is_void_v<T>)
        return std::move(*result);
}

template<class T, class Start>
T await(Start start)
{
    auto &loop = muzaiten::native::EventLoop::requireCurrent();
    std::optional<T> answer;
    start([&](T result) { answer.emplace(std::move(result)); });
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (!answer && std::chrono::steady_clock::now() < deadline) {
        const auto rem = std::chrono::duration_cast<std::chrono::milliseconds>(
            deadline - std::chrono::steady_clock::now()).count();
        const int slice = static_cast<int>(std::min<long long>(std::max<long long>(1, rem), 20));
        loop.runOnce(slice);
    }
    require(answer.has_value(), "Coordinator callback did not arrive");
    return std::move(*answer);
}

using TagMap = std::map<std::string, std::vector<std::string>>;

void tag(const std::filesystem::path &path, const TagMap &tags)
{
    TagLib::FileRef file(path.c_str(), false);
    require(!file.isNull(), "Fixture file could not be opened for tagging");
    TagLib::PropertyMap properties;
    for (const auto &[key, values] : tags) {
        TagLib::StringList list;
        for (const auto &text : values)
            list.append(TagLib::String(text, TagLib::String::UTF8));
        properties.insert(TagLib::String(key, TagLib::String::UTF8), list);
    }
    require(file.file()->setProperties(properties).isEmpty() && file.file()->save(), "Fixture tags could not be written");
}

void writeFixtureTags(const std::filesystem::path &music)
{
    const std::string recording = "00000000-0000-4000-8000-000000000020";
    const std::string performer = "00000000-0000-4000-8000-000000000021";
    const std::string albumArtist = "00000000-0000-4000-8000-000000000022";
    const std::string releaseTrack = "00000000-0000-4000-8000-000000000023";
    const TagMap h0{
        {"TITLE", {"Credits witness"}}, {"ARTIST", {"Fixture Performer"}},
        {"ALBUMARTIST", {"Fixture Album Artist"}}, {"ALBUM", {"Fixture Edition"}},
        {"MUSICBRAINZ_TRACKID", {recording}}, {"MUSICBRAINZ_ARTISTID", {performer}},
        {"MUSICBRAINZ_ALBUMARTISTID", {albumArtist}},
    };
    tag(music / "H0.wav", h0);

    auto b0 = h0;
    b0["TITLE"] = {"Fixture Track"};
    b0["TRACKNUMBER"] = {"3/11"};
    b0["DISCNUMBER"] = {"2/3"};
    b0["DATE"] = {"2024-02-29"};
    b0["ORIGINALDATE"] = {"2023-02-29"};
    b0["GENRE"] = {"Pop", "Jazz", "Pop"};
    b0["LABEL"] = {"Fixture Label"};
    b0["MUSICBRAINZ_RELEASETRACKID"] = {releaseTrack};
    b0["RATING"] = {"87"};
    b0["MYSTERY_TAG"] = {"raw-only fixture"};
    tag(music / "B0.mp3", b0);
    b0["RATING"] = {"85", "bad", "87"};
    b0["FMPS_RATING"] = {"0.850001"};
    auto opus = b0;
    opus["ISWC"] = {"T-034.524.680-1"};
    tag(music / "B0.opus", opus);

    b0["ARTIST"] = {"First feat. Second & First"};
    b0["ARTISTS"] = {"First", "Second", "First"};
    b0["MUSICBRAINZ_ARTISTID"] = {performer, albumArtist};
    b0["MUSICBRAINZ_RELEASEID"] = {"00000000-0000-4000-8000-000000000024"};
    b0["MUSICBRAINZ_RELEASEGROUPID"] = {"00000000-0000-4000-8000-00000000002A"};
    b0["ISRC"] = {"US-ABC-24-00001", "USABC2400002", "usabc2400001", "malformed"};
    b0["BARCODE"] = {"036000291452"};
    b0["REPLAYGAIN_TRACK_GAIN"] = {"+2.50 dB"};
    b0["REPLAYGAIN_TRACK_PEAK"] = {"0.89"};
    b0["REPLAYGAIN_ALBUM_GAIN"] = {"-3.125 dB"};
    b0["REPLAYGAIN_ALBUM_PEAK"] = {"1.02"};
    b0["WORK"] = {"Fixture Work"};
    b0["COMPOSER"] = {"Name A", "Name B"};
    b0["PERFORMER"] = {"Guest (viola)", "Guest (keys)"};
    b0["MEDIA"] = {"Digital Media"};
    b0["MYSTERY_TAG"] = {"raw-only fixture", "second", "raw-only fixture"};
    tag(music / "B0.flac", b0);
    b0["MYSTERY_TAG"] = {std::string(96 * 1024, 'x')};
    tag(music / "large.flac", b0);

    tag(music / "ambiguous.flac", {
        {"ALBUM", {"Anchor"}}, {"TITLE", {"Version A", "Version B"}},
        {"TRACKNUMBER", {"9/2"}}, {"DISCNUMBER", {"1"}}, {"DISC", {"2"}},
        {"MUSICBRAINZ_RELEASETRACKID", {releaseTrack}}, {"MUSICBRAINZ_ARTISTID", {performer}},
        {"ISWC", {"T-034.524.680-1", "T0000000010"}},
        {"RATING", {"unrated"}},
    });
}

std::string mint(std::string_view prefix, unsigned &ordinal, unsigned fixture = 0)
{
    TypeId::Entropy entropy{};
    entropy[8] = static_cast<std::uint8_t>(fixture);
    entropy.back() = static_cast<std::uint8_t>(++ordinal);
    return TypeId::mint(prefix, 1000, entropy).format();
}

FileObservationIds fixtureIds(const PreparedFileObservation &prepared, const std::string &origin, unsigned fixture = 0)
{
    unsigned ordinal = 0;
    FileObservationIds ids;
    ids.file = mint("file", ordinal, fixture);
    ids.origin = origin;
    ids.at = -123;
    const auto subject = [&](std::string_view prefix) {
        return FileSubjectIds{mint(prefix, ordinal, fixture), mint("evidence", ordinal, fixture)};
    };
    ids.recording = subject("recording");
    if (prepared.releaseFields()) ids.release = subject("release");
    if (prepared.trackFields()) ids.releaseTrack = subject("track");
    if (prepared.releaseGroupFields()) ids.releaseGroup = subject("release_group");
    if (prepared.workFields()) ids.work = subject("work");
    const auto bindArtists = [&](const auto &credits, auto &assigned) {
        for (std::size_t i = 0; i < credits.credits.size(); ++i) {
            assigned.push_back(FileArtistIds{mint("artist", ordinal, fixture),
                credits.statedIdentifier ? mint("evidence", ordinal, fixture) : std::string{}});
        }
    };
    bindArtists(prepared.performers(), ids.performers);
    if (prepared.releaseFields())
        bindArtists(prepared.albumArtists(), ids.albumArtists);
    return ids;
}

void document(const AdmitCatalogue &batch, const FileObservationIds &ids, const std::filesystem::path &out)
{
    unsigned ordinal = 0;
    auto header = object();
    setMember(header, "format", stringValue("mzt"));
    setMember(header, "kind", stringValue("playlist"));
    setMember(header, "profile", stringValue("private"));
    setMember(header, "version", Value{std::uint64_t{1}});
    setMember(header, "draft", Value{std::uint64_t{6}});
    setMember(header, "playlist", stringValue(mint("playlist", ordinal)));
    setMember(header, "revision", stringValue(mint("revision", ordinal)));
    const TransformOptions options;
    TransformContext context(options);
    std::map<std::pair<RecordKind, std::string>, Bytes> named;
    for (const auto &record : batch.records) {
        auto body = decodeRecord(record.body);
        const auto id = std::string(textMember(body, "id"));
        require(named.emplace(std::pair{record.kind, id}, encodeNamed(record.kind, body)).second,
            "Duplicate record in file batch");
    }
    TransformRecords records(&context.memory);
    for (const auto &[key, raw] : named)
        records.emplace_back(key.first, raw, &context.memory);
    auto occurrence = object();
    setMember(occurrence, "id", stringValue(mint("occurrence", ordinal)));
    setMember(occurrence, "recording", stringValue(ids.recording.subject));
    setMember(occurrence, "status", stringValue("resolved"));
    setMember(occurrence, "display", object());
    records.emplace_back(RecordKind::Occurrence, encodeNamed(RecordKind::Occurrence, occurrence), &context.memory);
    writeCheckedDocument(Carrier::Mzt, header, records, out, context, true);
    require(readDocumentFile(out).carrier == Carrier::Mzt, "Native read of private document failed");
    auto share = out;
    share += ".share";
    (void)projectSharingDocument(out, share);
    require(readDocumentFile(share).carrier == Carrier::Mzt, "Native read of sharing projection failed");

    auto twin = out;
    twin += ".jsonl";
    (void)dumpDocumentTwin(out, twin, std::cout);
    twin = share;
    twin += ".jsonl";
    (void)dumpDocumentTwin(share, twin, std::cout);
}

void expectFailure(const PreparedFileObservation &prepared, const FileObservationIds &ids,
                   FileObservationError::Code code)
{
    const auto result = prepared.materialize(ids);
    require(!result && result.error().code == code, "Assignment refusal differed");
}

void controls(const ::Track &completed, const std::string &origin)
{
    auto noArchive = completed;
    noArchive.fullMetadataBlob.clear();
    noArchive.fullMetadataRawSize = 0;
    auto prepared = prepareFileObservation(fileTagCaptureFromTrack(noArchive));
    require(prepared.has_value() && !prepared->releaseFields() && prepared->performers().credits.empty(),
        "Unavailable archive used a display fallback");
    auto ids = fixtureIds(*prepared, origin);
    const auto batch = prepared->materialize(ids);
    require(batch.has_value(), "Archive-free read could not be materialized");
    const auto body = decodeRecord(batch->records.back().body);
    const auto *value = member(body, "value");
    const auto *fields = member(value, "fields");
    require(member(fields, "duration_ms") && !member(fields, "title"), "Unavailable archive lost duration or observed title");
    const auto *extension = member(member(value, "extensions"), "org.muzaiten.file-tags");
    require(asText(*member(extension, "capture")) == "unavailable" && !member(extension, "tags"),
        "Unavailable and empty captures were conflated");
    ids.recording.evidence.clear();
    expectFailure(*prepared, ids, FileObservationError::MissingAssignment);
    ids = fixtureIds(*prepared, origin);
    ids.file = ids.recording.subject;
    expectFailure(*prepared, ids, FileObservationError::InvalidAssignment);
    ids = fixtureIds(*prepared, origin);
    ids.recording.subject = TypeId::forAuthorityRecord("musicbrainz-recording:00000000-0000-4000-8000-000000000020").format();
    expectFailure(*prepared, ids, FileObservationError::InvalidAssignment);
    ids = fixtureIds(*prepared, origin);
    ids.release = ids.recording;
    expectFailure(*prepared, ids, FileObservationError::UnexpectedAssignment);

    auto corrupt = completed;
    if (!corrupt.fullMetadataBlob.empty()) corrupt.fullMetadataBlob.pop_back();
    const auto invalid = prepareFileObservation(fileTagCaptureFromTrack(corrupt));
    require(!invalid && invalid.error().code == FileObservationError::InvalidArchive, "Truncated archive was admitted");
    MetadataBlob::FullMetadata huge;
    huge.tags.emplace("LARGE", std::vector<std::string>{std::string(257 * 1024, 'x')});
    const auto encoded = MetadataBlob::encode(huge);
    corrupt.fullMetadataBlob = encoded.data;
    corrupt.fullMetadataRawSize = 0;
    const auto oversized = prepareFileObservation(fileTagCaptureFromTrack(corrupt));
    require(!oversized && oversized.error().code == FileObservationError::TooLarge, "Oversized archive was admitted");
}

void coverageGrid(const ::Track &completed, const std::filesystem::path &out, const std::string &origin)
{
    auto local = MetadataBlob::decode(
        std::span<const std::uint8_t>(completed.fullMetadataBlob.data(), completed.fullMetadataBlob.size()),
        completed.fullMetadataRawSize);
    require(local.tags.contains("GENRE")
        && local.tags.at("GENRE") == std::vector<std::string>{"Pop", "Jazz", "Pop"}
        && local.tags.contains("MUSICBRAINZ_TRACKID")
        && local.tags.at("MUSICBRAINZ_TRACKID").size() == 1, "Local TagLib archive was narrowed");
    const auto emitGrid = [&](std::string_view name) {
        auto track = completed;
        const auto encoded = MetadataBlob::encode(local);
        track.fullMetadataBlob = encoded.data;
        track.fullMetadataRawSize = encoded.rawSize;
        const auto prepared = prepareFileObservation(fileTagCaptureFromTrack(track));
        require(prepared.has_value(), "Could not prepare coverage fixture");
        const auto ids = fixtureIds(*prepared, origin);
        const auto batch = prepared->materialize(ids);
        require(batch.has_value(), "Could not materialize coverage fixture");
        document(*batch, ids, out / (std::string(name) + ".mzt"));
    };

    local.tags = {
        {"TITLE", {"Track"}}, {"ALBUM", {"Release"}},
        {"VERSION", {"Version"}}, {"COPYRIGHT", {"Rights"}},
        {"EXPLICIT", {" TRUE "}}, {"LANGUAGE", {" ENG "}},
        {"RELEASECOUNTRY", {" gb "}}, {"DATE", {" 2020-02 "}},
        {"ORIGINALYEAR", {"1999"}}, {"PUBLISHER", {"Imprint"}},
        {"ALBUMGENRE", {"First", "Second", "First"}},
        {"CATALOGNUMBER", {"CAT-2", "CAT-1"}}, {"RELEASETYPE", {"album", "compilation"}},
        {"TITLESORT", {"Track sort", "Track sort"}}, {"TITLESORTEN", {"Track alt"}},
        {"ALBUMSORT", {"Release sort"}}, {"ALBUMSORTEN", {"Release alt"}},
        {"DISCNUMBER", {" 02 "}}, {"TRACKNUMBER", {"03"}}, {"TRACK", {"3"}},
        {"DISCTOTAL", {"3"}}, {"TOTALTRACKS", {"11"}}, {"MEDIA", {"CD"}},
        {"UPC", {"036000291452"}}, {"EAN", {"0036000291452"}},
        {"ISRC", {"US-ABC-24-00001", "USABC2400002"}},
        {"MUSICBRAINZ_WORKID", {"00000000-0000-4000-8000-000000000025"}},
        {"LYRICIST", {"Lyricist"}}, {"WRITER", {"Writer"}},
        {"CONDUCTOR", {"Conductor"}}, {"ARRANGER", {"Arranger"}},
        {"PRODUCER", {"Producer"}}, {"ENGINEER", {"Engineer"}},
        {"MIXER", {"Mixer"}}, {"MASTERING", {"Mastering"}}, {"REMIXER", {"Remixer"}},
    };
    emitGrid("covered");

    local.tags["VERSION"] = {};
    local.tags["LANGUAGE"] = {"bad-length"};
    local.tags["ORIGINALDATE"] = {"2001-06-12"};
    local.tags["LABEL"] = {"Label"};
    local.tags["GENRE"] = {"Pop", "", "Pop"};
    local.tags["CATALOGNUMBER"] = {"CAT-2", "CAT-1", "CAT-2"};
    local.tags["RELEASETYPE"] = {"album", " ", "album"};
    local.tags["TITLESORT"] = {"Track sort", "", "Track sort"};
    local.tags["ISRC"] = {"USABC2400002", "US-ABC-24-00001"};
    local.tags["MUSICBRAINZ_TRACKID"] = {"00000000-0000-4000-8000-000000000020"};
    local.tags["MUSICBRAINZ_RECORDINGID"] = {"00000000-0000-4000-8000-000000000021"};
    local.tags["MUSICBRAINZ_RELEASEGROUPID"] = {
        "00000000-0000-4000-8000-00000000002a", "00000000-0000-4000-8000-00000000002b"};
    local.tags["REPLAYGAIN_TRACK_GAIN"] = {"+1.0 dB"};
    local.tags["REPLAYGAIN_TRACK_PEAK"] = {"-0.1"};
    local.tags["DISCTOTAL"] = {"1"};
    local.tags["RATING"] = {""};
    local.tags["FMPS_RATING"] = {};
    local.tags["MUSICBRAINZ_ARTISTID"] = {};
    local.tags["PERFORMER"] = {"Guest (keys)", "", "Guest (keys)"};
    local.tags["ALBUMARTISTS"] = {"Album artist"};
    local.tags["ALBUMARTIST"] = {"Album artist"};
    local.tags["ALBUM ARTIST"] = {"Different display"};
    local.tags["MUSICBRAINZ_ALBUMARTISTID"] = {"00000000-0000-4000-8000-000000000022"};
    emitGrid("residual");
}

void measure(const ::Track &track, const FileObservationIds &ids, int repeats)
{
    std::int64_t prepareNs = 0;
    std::int64_t materializeNs = 0;
    std::size_t bytes = 0;
    for (int i = 0; i < repeats; ++i) {
        auto start = std::chrono::steady_clock::now();
        auto prepared = prepareFileObservation(fileTagCaptureFromTrack(track));
        prepareNs += std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now() - start).count();
        require(prepared.has_value(), "Measurement prepare failed");
        start = std::chrono::steady_clock::now();
        const auto batch = prepared->materialize(ids);
        materializeNs += std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now() - start).count();
        require(batch.has_value(), "Measurement materialize failed");
        bytes = 0;
        for (const auto &record : batch->records)
            bytes += record.body.size();
    }
    std::cout << "cost " << track.filename << " repeats " << repeats
              << " archive-json " << track.fullMetadataRawSize << " archive-zstd " << track.fullMetadataBlob.size()
              << " cbor " << bytes << " prepare-us " << static_cast<double>(prepareNs) / repeats / 1000.0
              << " materialize-us " << static_cast<double>(materializeNs) / repeats / 1000.0 << '\n';
}

std::size_t countRegularFiles(const std::filesystem::path &dir)
{
    std::size_t count = 0;
    std::error_code ec;
    for (const auto &entry : std::filesystem::directory_iterator(dir, ec)) {
        if (entry.is_regular_file(ec)) {
            ++count;
        }
    }
    return count;
}

void scan(const std::filesystem::path &music, const std::filesystem::path &out, bool benchmark)
{
    std::error_code ec;
    const auto root = std::filesystem::absolute(out / "profile", ec);
    require(!ec && (std::filesystem::create_directories(root, ec) || std::filesystem::is_directory(root)),
            "Create isolated profile");
    require(::setenv("MUZAITEN_STATE_ROOT", root.c_str(), 1) == 0, "Set MUZAITEN_STATE_ROOT");
    const auto generation = GenerationId::mint();
    const auto path = take(HistoryPath::checked(AppPaths::resolveProfile(), generation));
    muzaiten::test::ProcessCoordinator owner;
    take(await<CoreResult<void>>([&](auto ready) {
        owner = muzaiten::test::makeProcessCoordinator(path, DomainOpen::InitializePair, std::move(ready));
    }));
    const auto corePath = take(CorePath::checked(AppPaths::resolveProfile(), generation));
    const auto origin = take(take(CoreStore::open(corePath)).installation()).writerOrigin;

    const std::string connection = "file-observations-legacy";
    Database legacy(connection);
    require(legacy.open((out / "legacy.sqlite").string()), "Open isolated legacy library");
    ScanPipeline::Options options;
    options.lowPriority = false;
    options.walkerThreads = options.tagThreads = 1;
    options.guessPlaceholders = true;
    const auto paths = countRegularFiles(music);
    const std::string musicPathStd = music.string();
    ScanPipeline first(musicPathStd, 0, legacy.trackFingerprints().value(), options);
    first.enumeratedReady.connect([&](const std::vector<::Track> &rows) {
        for (const auto &track : rows) {
            const auto result = prepareFileObservation(fileTagCaptureFromTrack(track));
            require(!result && result.error().code == FileObservationError::NotCompleted, "Placeholder accepted");
        }
        legacy.insertEnumeratedPlaceholders(rows);
    });
    first.run();
    const auto pending = legacy.enumeratedOnlyPaths();
    require(pending.size() == paths && paths > 0, "Foreground did not queue lazy-fill placeholders");

    std::vector<::Track> completed;
    ScanPipeline fill(musicPathStd, pending, options);
    fill.batchReady.connect([&](const std::vector<::Track> &batch) {
        for (const auto &row : batch) {
            legacy.upsertTrack(row);
            completed.push_back(row);
        }
    });
    fill.run();
    require(completed.size() == paths && legacy.enumeratedOnlyPaths().empty(), "Lazy fill missed audio files");

    // The library keeps an ID for the album artist only. The performer's ID
    // reaches the observation from the tags alone.
    auto artistCodes = legacy.sqliteDb().prepare(
        "SELECT group_concat(name || ' ' || musicbrainz_artist_id) FROM artists WHERE musicbrainz_artist_id IN ("
        "'00000000-0000-4000-8000-000000000021','00000000-0000-4000-8000-000000000022')");
    require(artistCodes.has_value(), "H0 legacy artist ID query prepare failed");
    auto artistRow = artistCodes->step();
    require(artistRow.has_value() && *artistRow
                && artistCodes->columnTextView(0) == "Fixture Album Artist 00000000-0000-4000-8000-000000000022",
            "H0 legacy artist ID premise changed");

    std::size_t remapped = 0;
    ScanPipeline rescan(musicPathStd, 0, legacy.trackFingerprints().value(), options);
    rescan.batchReady.connect([&](const auto &batch) { remapped += batch.size(); });
    rescan.run();
    require(remapped == 0, "Unchanged files reached the mapper again");

    unsigned fixture = 0;
    for (const auto &track : completed) {
        const auto prepared = prepareFileObservation(fileTagCaptureFromTrack(track));
        require(prepared.has_value(), "Could not prepare a completed tag result");
        const auto ids = fixtureIds(*prepared, origin, ++fixture);
        auto batch = prepared->materialize(ids);
        if (!batch)
            throw std::runtime_error("Could not materialize " + track.filename + " (error "
                + std::to_string(batch.error().code) + " " + std::string(batch.error().coordinate) + ")");
        const auto &filename = track.filename;
        document(*batch, ids, out / (filename + ".mzt"));
        std::cout << filename << " legacy-rating " << track.rating0To100 << '\n';
        if (benchmark && (filename.starts_with("B0.") || filename == "large.flac"))
            measure(track, ids, filename == "large.flac" ? 40 : 200);

        const auto rematerialize = [&](const FileObservationIds &bindings, std::string_view variant) {
            const auto candidate = prepared->materialize(bindings);
            require(candidate.has_value(), "Rebinding the same prepared capture failed");
            document(*candidate, bindings, out / (filename + std::string(variant) + ".mzt"));
        };
        if (filename == "H0.wav") {
            auto bindings = ids;
            bindings.albumArtists.clear();
            rematerialize(bindings, ".performer");
            bindings.performers.clear();
            rematerialize(bindings, ".unbound");
        }
        if (filename == "B0.flac") {
            require(prepared->releasePosition() && prepared->releasePosition()->medium == 2
                && prepared->releasePosition()->track == 3, "Prepared positions differ");
            controls(track, origin);
            coverageGrid(track, out, origin);
            const auto replay = prepared->materialize(ids);
            require(replay.has_value() && std::ranges::equal(batch->records, replay->records, [](const auto &left, const auto &right) {
                return left.kind == right.kind && left.body == right.body;
            }), "Materialization changed for identical bindings");
            auto reused = ids;
            reused.release->evidence = ids.recording.evidence;
            expectFailure(*prepared, reused, FileObservationError::ReusedEvidence);
            auto unresolved = ids;
            unresolved.performers[1].reset();
            rematerialize(unresolved, ".partial");

            const auto outcome = take(await<CoreResult<CoreCommandOutcome>>([&](auto reply) {
                take(owner->submit({}, CoreCommand{"synthetic-file-observation", std::move(*batch), {}},
                    std::move(reply)));
            }));
            const auto core = take(CoreStore::open(corePath));
            require(outcome.changed && take(core.find(ids.recording.evidence)).has_value()
                && take(core.find(ids.file)).has_value(), "Synthetic coordinator admission did not persist evidence");
        }
    }
}

} // namespace

int main(int argc, char **argv)
{
    muzaiten::native::EventLoop loop;
    muzaiten::native::EventLoopScope loopScope(&loop);
    try {
        require(argc >= 3, "Expected tag MUSIC or scan MUSIC OUT [--measure]");
        const auto mode = std::string_view(argv[1]);
        const std::filesystem::path music(argv[2]);
        if (mode == "tag" && argc == 3)
            writeFixtureTags(music);
        else if (mode == "scan" && (argc == 4 || (argc == 5 && std::string_view(argv[4]) == "--measure")))
            scan(music, std::filesystem::path(argv[3]), argc == 5);
        else
            throw std::runtime_error("Invalid fixture mode");
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}

#include "core/MetadataBlob.h"
#include "db/Database.h"
#include "db/SqlUtilQt.h"
#include "domain/ProcessCoordinator.h"
#include "musicdata/TransformRecords.h"
#include "musicdata/Twin.h"
#include "musicdata/TypeId.h"
#include "scanner/FileTagCaptureQt.h"
#include "scanner/FileTagObservation.h"
#include "scanner/ScanPipeline.h"

#include <QCoreApplication>
#include <QDir>
#include <QElapsedTimer>
#include <QFileInfo>
#include <QTimer>

#include <taglib/fileref.h>
#include <taglib/tpropertymap.h>

#include <algorithm>
#include <iostream>
#include <map>
#include <stdexcept>

using namespace muzaiten::musicdata;
using namespace muzaiten::scanner;
using namespace muzaiten::domain;
using namespace Qt::StringLiterals;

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
    QEventLoop loop;
    std::optional<T> answer;
    start([&](T result) { answer.emplace(std::move(result)); loop.quit(); });
    if (!answer) {
        QTimer::singleShot(10000, &loop, &QEventLoop::quit);
        loop.exec();
    }
    require(answer.has_value(), "Coordinator callback did not arrive");
    return std::move(*answer);
}

void tag(const QString &path, const QMap<QString, QStringList> &tags)
{
    TagLib::FileRef file(path.toUtf8().constData(), false);
    require(!file.isNull(), "Fixture file could not be opened for tagging");
    TagLib::PropertyMap properties;
    for (auto it = tags.cbegin(); it != tags.cend(); ++it) {
        TagLib::StringList list;
        for (const auto &text : it.value())
            list.append(TagLib::String(text.toStdString(), TagLib::String::UTF8));
        properties.insert(TagLib::String(it.key().toStdString(), TagLib::String::UTF8), list);
    }
    require(file.file()->setProperties(properties).isEmpty() && file.file()->save(), "Fixture tags could not be written");
}

void writeFixtureTags(const QDir &music)
{
    const auto recording = u"00000000-0000-4000-8000-000000000020"_s;
    const auto performer = u"00000000-0000-4000-8000-000000000021"_s;
    const auto albumArtist = u"00000000-0000-4000-8000-000000000022"_s;
    const auto releaseTrack = u"00000000-0000-4000-8000-000000000023"_s;
    const QMap<QString, QStringList> h0{
        {u"TITLE"_s, {u"Credits witness"_s}}, {u"ARTIST"_s, {u"Fixture Performer"_s}},
        {u"ALBUMARTIST"_s, {u"Fixture Album Artist"_s}}, {u"ALBUM"_s, {u"Fixture Edition"_s}},
        {u"MUSICBRAINZ_TRACKID"_s, {recording}}, {u"MUSICBRAINZ_ARTISTID"_s, {performer}},
        {u"MUSICBRAINZ_ALBUMARTISTID"_s, {albumArtist}},
    };
    tag(music.filePath(u"H0.wav"_s), h0);

    auto b0 = h0;
    b0.insert(u"TITLE"_s, {u"Fixture Track"_s});
    b0.insert(u"TRACKNUMBER"_s, {u"3/11"_s});
    b0.insert(u"DISCNUMBER"_s, {u"2/3"_s});
    b0.insert(u"DATE"_s, {u"2024-02-29"_s});
    b0.insert(u"ORIGINALDATE"_s, {u"2023-02-29"_s});
    b0.insert(u"GENRE"_s, {u"Pop"_s, u"Jazz"_s, u"Pop"_s});
    b0.insert(u"LABEL"_s, {u"Fixture Label"_s});
    b0.insert(u"MUSICBRAINZ_RELEASETRACKID"_s, {releaseTrack});
    b0.insert(u"RATING"_s, {u"87"_s});
    b0.insert(u"MYSTERY_TAG"_s, {u"raw-only fixture"_s});
    tag(music.filePath(u"B0.mp3"_s), b0);
    b0.insert(u"RATING"_s, {u"85"_s, u"bad"_s, u"87"_s});
    b0.insert(u"FMPS_RATING"_s, {u"0.850001"_s});
    auto opus = b0;
    opus.insert(u"ISWC"_s, {u"T-034.524.680-1"_s});
    tag(music.filePath(u"B0.opus"_s), opus);

    b0.insert(u"ARTIST"_s, {u"First feat. Second & First"_s});
    b0.insert(u"ARTISTS"_s, {u"First"_s, u"Second"_s, u"First"_s});
    b0.insert(u"MUSICBRAINZ_ARTISTID"_s, {performer, albumArtist});
    b0.insert(u"MUSICBRAINZ_RELEASEID"_s, {u"00000000-0000-4000-8000-000000000024"_s});
    b0.insert(u"MUSICBRAINZ_RELEASEGROUPID"_s, {u"00000000-0000-4000-8000-00000000002A"_s});
    b0.insert(u"ISRC"_s, {u"US-ABC-24-00001"_s, u"USABC2400002"_s, u"usabc2400001"_s, u"malformed"_s});
    b0.insert(u"BARCODE"_s, {u"036000291452"_s});
    b0.insert(u"REPLAYGAIN_TRACK_GAIN"_s, {u"+2.50 dB"_s});
    b0.insert(u"REPLAYGAIN_TRACK_PEAK"_s, {u"0.89"_s});
    b0.insert(u"REPLAYGAIN_ALBUM_GAIN"_s, {u"-3.125 dB"_s});
    b0.insert(u"REPLAYGAIN_ALBUM_PEAK"_s, {u"1.02"_s});
    b0.insert(u"WORK"_s, {u"Fixture Work"_s});
    b0.insert(u"COMPOSER"_s, {u"Name A"_s, u"Name B"_s});
    b0.insert(u"PERFORMER"_s, {u"Guest (viola)"_s, u"Guest (keys)"_s});
    b0.insert(u"MEDIA"_s, {u"Digital Media"_s});
    b0.insert(u"MYSTERY_TAG"_s, {u"raw-only fixture"_s, u"second"_s, u"raw-only fixture"_s});
    tag(music.filePath(u"B0.flac"_s), b0);
    b0.insert(u"MYSTERY_TAG"_s, {QString(96 * 1024, u'x')});
    tag(music.filePath(u"large.flac"_s), b0);

    tag(music.filePath(u"ambiguous.flac"_s), {
        {u"ALBUM"_s, {u"Anchor"_s}}, {u"TITLE"_s, {u"Version A"_s, u"Version B"_s}},
        {u"TRACKNUMBER"_s, {u"9/2"_s}}, {u"DISCNUMBER"_s, {u"1"_s}}, {u"DISC"_s, {u"2"_s}},
        {u"MUSICBRAINZ_RELEASETRACKID"_s, {releaseTrack}}, {u"MUSICBRAINZ_ARTISTID"_s, {performer}},
        {u"ISWC"_s, {u"T-034.524.680-1"_s, u"T0000000010"_s}},
        {u"RATING"_s, {u"unrated"_s}},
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
    corrupt.fullMetadataBlob.chop(1);
    const auto invalid = prepareFileObservation(fileTagCaptureFromTrack(corrupt));
    require(!invalid && invalid.error().code == FileObservationError::InvalidArchive, "Truncated archive was admitted");
    MetadataBlob::FullMetadata huge;
    huge.tags.emplace("LARGE", std::vector<std::string>{std::string(257 * 1024, 'x')});
    const auto encoded = MetadataBlob::encode(huge);
    corrupt.fullMetadataBlob = QByteArray(
        reinterpret_cast<const char *>(encoded.data.data()), static_cast<qsizetype>(encoded.data.size()));
    corrupt.fullMetadataRawSize = 0;
    const auto oversized = prepareFileObservation(fileTagCaptureFromTrack(corrupt));
    require(!oversized && oversized.error().code == FileObservationError::TooLarge, "Oversized archive was admitted");
}

void coverageGrid(const ::Track &completed, const QDir &out, const std::string &origin)
{
    auto local = MetadataBlob::decode(
        std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t *>(completed.fullMetadataBlob.constData()),
                                      static_cast<std::size_t>(completed.fullMetadataBlob.size())),
        completed.fullMetadataRawSize);
    require(local.tags.contains("GENRE")
        && local.tags.at("GENRE") == std::vector<std::string>{"Pop", "Jazz", "Pop"}
        && local.tags.contains("MUSICBRAINZ_TRACKID")
        && local.tags.at("MUSICBRAINZ_TRACKID").size() == 1, "Local TagLib archive was narrowed");
    const auto emitGrid = [&](QStringView name) {
        auto track = completed;
        const auto encoded = MetadataBlob::encode(local);
        track.fullMetadataBlob = QByteArray(
            reinterpret_cast<const char *>(encoded.data.data()), static_cast<qsizetype>(encoded.data.size()));
        track.fullMetadataRawSize = encoded.rawSize;
        const auto prepared = prepareFileObservation(fileTagCaptureFromTrack(track));
        require(prepared.has_value(), "Could not prepare coverage fixture");
        const auto ids = fixtureIds(*prepared, origin);
        const auto batch = prepared->materialize(ids);
        require(batch.has_value(), "Could not materialize coverage fixture");
        document(*batch, ids, out.filePath(name.toString() + u".mzt"_s).toStdString());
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
    emitGrid(u"covered");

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
    emitGrid(u"residual");
}

void measure(const ::Track &track, const FileObservationIds &ids, int repeats)
{
    qint64 prepareNs = 0;
    qint64 materializeNs = 0;
    std::size_t bytes = 0;
    for (int i = 0; i < repeats; ++i) {
        QElapsedTimer timer;
        timer.start();
        auto prepared = prepareFileObservation(fileTagCaptureFromTrack(track));
        prepareNs += timer.nsecsElapsed();
        require(prepared.has_value(), "Measurement prepare failed");
        timer.start();
        const auto batch = prepared->materialize(ids);
        materializeNs += timer.nsecsElapsed();
        require(batch.has_value(), "Measurement materialize failed");
        bytes = 0;
        for (const auto &record : batch->records)
            bytes += record.body.size();
    }
    std::cout << "cost " << track.filename.toStdString() << " repeats " << repeats
              << " archive-json " << track.fullMetadataRawSize << " archive-zstd " << track.fullMetadataBlob.size()
              << " cbor " << bytes << " prepare-us " << static_cast<double>(prepareNs) / repeats / 1000.0
              << " materialize-us " << static_cast<double>(materializeNs) / repeats / 1000.0 << '\n';
}

void scan(const QDir &music, const QDir &out, bool benchmark)
{
    const auto root = QFileInfo(out.filePath(u"profile"_s)).absoluteFilePath();
    require(QDir().mkpath(root), "Create isolated profile");
    qputenv("MUZAITEN_STATE_ROOT", root.toUtf8());
    const auto generation = GenerationId::mint();
    const auto path = take(HistoryPath::checked(AppPaths::resolveProfile(), generation));
    muzaiten::test::ProcessCoordinator owner;
    take(await<CoreResult<void>>([&](auto ready) {
        owner = muzaiten::test::makeProcessCoordinator(path, DomainOpen::InitializePair, std::move(ready));
    }));
    const auto corePath = take(CorePath::checked(AppPaths::resolveProfile(), generation));
    const auto origin = take(take(CoreStore::open(corePath)).installation()).writerOrigin;

    const auto connection = u"file-observations-legacy"_s;
    Database legacy(connection);
    require(legacy.open(out.filePath(u"legacy.sqlite"_s)), "Open isolated legacy library");
    ScanPipeline::Options options;
    options.lowPriority = false;
    options.walkerThreads = options.tagThreads = 1;
    options.guessPlaceholders = true;
    const auto paths = music.entryList(QDir::Files).size();
    ScanPipeline first(music.path(), 0, legacy.trackFingerprints().value(), options);
    first.enumeratedReady.connect([&](const QVector<::Track> &rows) {
        for (const auto &track : rows) {
            const auto result = prepareFileObservation(fileTagCaptureFromTrack(track));
            require(!result && result.error().code == FileObservationError::NotCompleted, "Placeholder accepted");
        }
        legacy.insertEnumeratedPlaceholders(rows);
    });
    first.run();
    const auto pending = legacy.enumeratedOnlyPaths();
    require(pending.size() == paths && paths > 0, "Foreground did not queue lazy-fill placeholders");

    QVector<::Track> completed;
    ScanPipeline fill(music.path(), pending, options);
    fill.batchReady.connect([&](const QVector<::Track> &batch) {
        for (const auto &row : batch) {
            legacy.upsertTrack(row);
            completed.push_back(row);
        }
    });
    fill.run();
    require(completed.size() == paths && legacy.enumeratedOnlyPaths().empty(), "Lazy fill missed audio files");

    auto artistCodes = legacy.sqliteDb().prepare(
        "SELECT count(*) FROM artists WHERE musicbrainz_artist_id IN ("
        "'00000000-0000-4000-8000-000000000021','00000000-0000-4000-8000-000000000022')");
    require(artistCodes.has_value(), "H0 legacy artist ID query prepare failed");
    auto artistRow = artistCodes->step();
    require(artistRow.has_value() && *artistRow && artistCodes->columnInt(0) == 0,
            "H0 legacy artist ID premise changed");

    qsizetype remapped = 0;
    ScanPipeline rescan(music.path(), 0, legacy.trackFingerprints().value(), options);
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
            throw std::runtime_error("Could not materialize " + track.filename.toStdString() + " (error "
                + std::to_string(batch.error().code) + " " + std::string(batch.error().coordinate) + ")");
        const auto filename = track.filename.toStdString();
        document(*batch, ids, out.filePath(track.filename + u".mzt"_s).toStdString());
        std::cout << filename << " legacy-rating " << track.rating0To100 << '\n';
        if (benchmark && (filename.starts_with("B0.") || filename == "large.flac"))
            measure(track, ids, filename == "large.flac" ? 40 : 200);

        const auto rematerialize = [&](const FileObservationIds &bindings, QStringView variant) {
            const auto candidate = prepared->materialize(bindings);
            require(candidate.has_value(), "Rebinding the same prepared capture failed");
            document(*candidate, bindings, out.filePath(track.filename + variant.toString() + u".mzt"_s).toStdString());
        };
        if (filename == "H0.wav") {
            auto bindings = ids;
            bindings.albumArtists.clear();
            rematerialize(bindings, u".performer");
            bindings.performers.clear();
            rematerialize(bindings, u".unbound");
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
            rematerialize(unresolved, u".partial");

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

}

int main(int argc, char **argv)
{
    QCoreApplication app(argc, argv);
    try {
        require(argc >= 3, "Expected tag MUSIC or scan MUSIC OUT [--measure]");
        const auto mode = std::string_view(argv[1]);
        const QDir music(QString::fromLocal8Bit(argv[2]));
        if (mode == "tag" && argc == 3)
            writeFixtureTags(music);
        else if (mode == "scan" && (argc == 4 || (argc == 5 && std::string_view(argv[4]) == "--measure")))
            scan(music, QDir(QString::fromLocal8Bit(argv[3])), argc == 5);
        else
            throw std::runtime_error("Invalid fixture mode");
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}

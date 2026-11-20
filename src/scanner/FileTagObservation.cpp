#include "scanner/FileTagObservation.h"

#include "core/MediaRef.h"
#include "core/MetadataBlob.h"
#include "core/Track.h"
#include "musicdata/ReaderRules.h"
#include "musicdata/TransformRecords.h"
#include "musicdata/TypeId.h"

#include <QDate>
#include <QDir>
#include <QRegularExpression>
#include <algorithm>
#include <set>

namespace muzaiten::scanner {
namespace {
using namespace musicdata;
using enum RecordKind;
using namespace Qt::StringLiterals;
using Tags = QMap<QString, QStringList>;
using TagKeys = std::initializer_list<QLatin1StringView>;
using CreditList = PreparedFileObservation::CreditList;

constexpr auto extensionName = "org.muzaiten.file-tags";
constexpr qsizetype maxArchiveBytes = 256 * 1024;
constexpr qsizetype maxLocatorLength = 16 * 1024;
constexpr std::size_t maxCreditSlots = 128;

Value value(const QString &text) { return {text.toStdString()}; }

// Prepared values are bounded and use the same wire representation as the batch.
Value copy(const Value &input) { return decodeRecord(encodeRecord(input)); }

Value integer(std::int64_t number)
{
    return number >= 0 ? Value{std::uint64_t(number)} : Value{Negative{std::uint64_t(-(number + 1))}};
}

Value reference(std::string_view key, std::string_view id)
{
    auto body = object();
    setMember(body, key, stringValue(id));
    return body;
}

const QStringList &values(const Tags &tags, QLatin1StringView key)
{
    static const QStringList empty;
    const auto found = tags.constFind(key.toString());
    return found == tags.cend() ? empty : found.value();
}

QString single(const Tags &tags, TagKeys keys)
{
    QString result;
    for (const auto key : keys) {
        const auto &list = values(tags, key);
        if (list.empty())
            continue;
        if (list.size() != 1 || list.front().trimmed().isEmpty() || (!result.isEmpty() && result != list.front()))
            return {};
        result = list.front();
    }
    return result;
}

void putText(Value &fields, std::string_view name, const QString &text)
{
    if (!text.isEmpty())
        setMember(fields, name, value(text));
}

Value textList(const QStringList &strings)
{
    Value::Array result;
    result.reserve(static_cast<std::size_t>(strings.size()));
    for (const auto &text : strings)
        result.push_back(value(text));
    return {std::move(result)};
}

void putList(Value &fields, std::string_view name, const QStringList &strings, bool distinct = false)
{
    std::set<QString> seen;
    Value::Array result;
    for (const auto &text : strings) {
        if (!text.trimmed().isEmpty() && (!distinct || seen.insert(text).second))
            result.push_back(value(text));
    }
    if (!result.empty())
        setMember(fields, name, Value{std::move(result)});
}

void putDate(Value &fields, std::string_view name, QString text)
{
    static const QRegularExpression shape(u"\\A[0-9]{4}(?:-[0-9]{2}(?:-[0-9]{2})?)?\\z"_s);
    text = text.trimmed();
    if (!shape.match(text).hasMatch())
        return;
    const int year = text.first(4).toInt();
    const int month = text.size() >= 7 ? text.sliced(5, 2).toInt() : 1;
    const int day = text.size() == 10 ? text.sliced(8, 2).toInt() : 1;
    if (year > 0 && QDate::isValid(year, month, day))
        putText(fields, name, text);
}

enum class CodeCase { Upper, Lower };

void putCode(Value &fields, std::string_view name, QString text, qsizetype length, CodeCase casing)
{
    text = text.trimmed();
    if (text.size() != length || !std::ranges::all_of(text, [](QChar c) {
            return (c >= u'a' && c <= u'z') || (c >= u'A' && c <= u'Z');
        }))
        return;
    putText(fields, name, casing == CodeCase::Upper ? text.toUpper() : text.toLower());
}

void putReplayGain(Value &fields, QString gain, QString peak)
{
    static const QRegularExpression decimal(u"\\A-?(?:0|[1-9][0-9]*)(?:\\.[0-9]+)?(?:[eE][-+]?[0-9]+)?\\z"_s);
    gain = gain.trimmed();
    if (gain.endsWith(u"dB", Qt::CaseInsensitive))
        gain.chop(2);
    gain = gain.trimmed();
    if (gain.startsWith(u'+'))
        gain.remove(0, 1);
    peak = peak.trimmed();
    if (!decimal.match(gain).hasMatch() || !decimal.match(peak).hasMatch() || peak.startsWith(u'-'))
        return;
    auto pair = object();
    putText(pair, "gain_db", gain);
    putText(pair, "peak", peak);
    setMember(fields, "replaygain", std::move(pair));
}

void alternates(Value &fields, const Tags &tags, QLatin1StringView sort, QLatin1StringView transliteration)
{
    Value::Array result;
    for (const auto &[key, kind] : {std::pair{sort, "sort"}, {transliteration, "transliteration"}}) {
        for (const auto &text : values(tags, key)) {
            if (text.trimmed().isEmpty())
                continue;
            auto entry = reference("kind", kind);
            putText(entry, "text", text);
            result.push_back(std::move(entry));
        }
    }
    if (!result.empty())
        setMember(fields, "alternates", Value{std::move(result)});
}

using Codes = std::set<std::string>;

void addCodes(Codes &result, const Tags &tags, TagKeys keys, std::string_view scheme)
{
    for (const auto key : keys) {
        for (const auto &tag : values(tags, key)) {
            std::string text(scheme);
            text += ':';
            text += tag.trimmed().toStdString();
            if (const auto canonical = normalizeIdentifier(text, false))
                result.insert(*canonical);
        }
    }
}

Codes codes(const Tags &tags, TagKeys keys, std::string_view scheme)
{
    Codes result;
    addCodes(result, tags, keys, scheme);
    return result;
}

void putIdentifiers(Value &fields, const Codes &codes)
{
    if (codes.empty())
        return;
    Value::Array result;
    result.reserve(codes.size());
    for (const auto &code : codes)
        result.push_back(stringValue(code));
    setMember(fields, "identifiers", Value{std::move(result)});
}

std::optional<unsigned> positive(QStringView text)
{
    if (text.isEmpty() || !std::ranges::all_of(text, [](QChar c) { return c >= u'0' && c <= u'9'; }))
        return {};
    bool ok = false;
    const auto number = text.toUInt(&ok);
    return ok && number > 0 ? std::optional{number} : std::nullopt;
}

unsigned position(const Tags &tags, TagKeys numbers, TagKeys totals)
{
    std::optional<unsigned> number, total;
    const auto merge = [](std::optional<unsigned> &target, std::optional<unsigned> observed) {
        if (!observed || (target && target != observed))
            return false;
        target = observed;
        return true;
    };
    for (const auto key : numbers) {
        for (const auto &raw : values(tags, key)) {
            const auto parts = QStringView(raw).trimmed().split(u'/');
            if (parts.size() > 2 || !merge(number, positive(parts.front().trimmed())))
                return 0;
            if (parts.size() == 2 && !merge(total, positive(parts.back().trimmed())))
                return 0;
        }
    }
    for (const auto key : totals)
        for (const auto &raw : values(tags, key))
            if (!merge(total, positive(QStringView(raw).trimmed())))
                return 0;
    return number && (!total || *number <= *total) ? *number : 0;
}

void transcribeJoins(std::vector<FileCredit> &credits, const QString &display)
{
    if (credits.size() < 2 || !display.startsWith(credits.front().name))
        return;
    qsizetype end = 0;
    std::vector<qsizetype> starts;
    for (const auto &credit : credits) {
        const auto start = display.indexOf(credit.name, end, Qt::CaseSensitive);
        if (start < 0)
            return;
        starts.push_back(start);
        end = start + credit.name.size();
    }
    if (end != display.size())
        return;
    // A join is known only if matching from the other end gives the same spans.
    for (std::size_t i = credits.size(); i-- > 0;) {
        const auto &name = credits[i].name;
        if (display.lastIndexOf(name, end - name.size(), Qt::CaseSensitive) != starts[i])
            return;
        end = starts[i];
    }
    for (std::size_t i = 1; i < credits.size(); ++i) {
        auto &previous = credits[i - 1];
        const auto start = starts[i - 1] + previous.name.size();
        previous.join = display.mid(start, starts[i] - start);
    }
}

CreditList creditList(const Tags &tags, QLatin1StringView plural, TagKeys displayKeys, QLatin1StringView codeKey)
{
    CreditList result;
    const auto display = single(tags, displayKeys);
    const auto &rawCodes = values(tags, codeKey);
    result.identifierTagsPresent = !rawCodes.empty();
    auto names = values(tags, plural);
    if (names.empty()) {
        for (const auto key : displayKeys) {
            const auto &observed = values(tags, key);
            if (observed.empty())
                continue;
            if (!names.empty() && names != observed) {
                result.unusableNames = true;
                return result;
            }
            names = observed;
        }
    }
    if (static_cast<std::size_t>(names.size()) > maxCreditSlots
        || std::ranges::any_of(names, [](const QString &name) { return name.trimmed().isEmpty(); })) {
        result.unusableNames = true;
        return result;
    }
    for (const auto &name : names)
        result.credits.push_back({name, std::nullopt});
    transcribeJoins(result.credits, display);
    if (names.size() == 1 && rawCodes.size() == 1 && std::ranges::all_of(displayKeys, [&](auto key) {
            const auto &observed = values(tags, key);
            return observed.empty() || (observed.size() == 1 && observed.front() == names.front());
        })) {
        const auto normalized = codes(tags, {codeKey}, "musicbrainz-artist");
        if (!normalized.empty())
            result.statedIdentifier = *normalized.begin();
    }
    return result;
}

struct RoleTag {
    QLatin1StringView tag;
    std::string_view role;
};

void contributors(Value &fields, const Tags &tags, std::initializer_list<RoleTag> keys)
{
    Value::Array list;
    for (const auto &[key, role] : keys) {
        for (const auto &raw : values(tags, key)) {
            QString name = raw;
            QString detail;
            if (key == "PERFORMER"_L1 && raw.endsWith(u')')) {
                const auto split = raw.lastIndexOf(u" ("_s);
                if (split > 0 && split + 3 < raw.size()) {
                    name = raw.left(split);
                    detail = raw.sliced(split + 2, raw.size() - split - 3);
                }
            }
            if (name.trimmed().isEmpty())
                continue;
            auto entry = reference("name", name.toStdString());
            auto roleValue = reference("role", role);
            putText(roleValue, "text", detail);
            Value::Array roles;
            roles.push_back(std::move(roleValue));
            setMember(entry, "roles", Value{std::move(roles)});
            list.push_back(std::move(entry));
        }
    }
    if (!list.empty())
        setMember(fields, "contributors", Value{std::move(list)});
}

Value rawArchive(const Tags &tags, bool captured)
{
    auto archive = reference("capture", captured ? "taglib-property-map" : "unavailable");
    setMember(archive, "version", integer(1));
    if (captured) {
        Value::Map map;
        map.reserve(static_cast<std::size_t>(tags.size()));
        for (auto it = tags.cbegin(); it != tags.cend(); ++it)
            map.emplace_back(value(it.key()), textList(it.value()));
        setMember(archive, "tags", Value{std::move(map)});
    }
    return archive;
}

Value fileRecord(const ::Track &track)
{
    auto body = object();
    putText(body, "locator", track.path);
    setMember(body, "size", integer(track.fileSize));
    setMember(body, "mtime", integer(track.fileMtime));
    auto audio = object();
    for (const auto &[key, number] : {std::pair{"sample_rate_hz", track.sampleRateHz},
             {"channels", track.channels}, {"bit_depth", track.bitDepth}, {"bitrate_kbps", track.bitrateKbps}}) {
        if (number > 0)
            setMember(audio, key, integer(number));
    }
    putText(audio, "codec_hint", track.codec);
    auto format = object();
    setMember(format, "org.muzaiten.scanner-audio", std::move(audio));
    setMember(body, "format", std::move(format));
    return body;
}

} // namespace

std::expected<PreparedFileObservation, FileObservationError> prepareFileObservation(const ::Track &track)
{
    using E = FileObservationError;
    if (!track.scanError.isEmpty() || track.missing || track.path.isEmpty() || isExtensionMedia(track.path)
        || !QDir::isAbsolutePath(track.path) || track.fileSize < 0 || (track.sampleRateHz <= 0 && track.channels <= 0))
        return std::unexpected(E{E::NotCompleted});
    if (track.path.size() > maxLocatorLength || track.codec.size() > maxLocatorLength)
        return std::unexpected(E{E::TooLarge, "file"});

    const bool captured = !track.fullMetadataBlob.isEmpty();
    if (!captured && track.fullMetadataRawSize != 0)
        return std::unexpected(E{E::InvalidArchive, "archive"});
    Tags tags;
    if (captured) {
        auto archive = MetadataBlob::decodeChecked(track.fullMetadataBlob, track.fullMetadataRawSize, maxArchiveBytes);
        if (!archive)
            return std::unexpected(E{archive.error() == MetadataBlob::DecodeError::TooLarge
                ? E::TooLarge : E::InvalidArchive, "archive"});
        tags = std::move(archive->tags);
    }

    PreparedFileObservation prepared;
    prepared.file = fileRecord(track);
    prepared.archive = rawArchive(tags, captured);

    auto &recording = prepared.recording;
    putText(recording, "title", single(tags, {"TITLE"_L1}));
    if (track.durationMs > 0)
        setMember(recording, "duration_ms", integer(track.durationMs));
    putList(recording, "genres", values(tags, "GENRE"_L1));
    putText(recording, "version", single(tags, {"VERSION"_L1}));
    putText(recording, "copyright", single(tags, {"COPYRIGHT"_L1}));
    const auto explicitText = single(tags, {"EXPLICIT"_L1}).trimmed().toLower();
    if (explicitText == u"1" || explicitText == u"true" || explicitText == u"0" || explicitText == u"false")
        setMember(recording, "explicit", Value{explicitText == u"1" || explicitText == u"true"});
    putCode(recording, "language", single(tags, {"LANGUAGE"_L1}), 3, CodeCase::Lower);
    putReplayGain(recording, single(tags, {"REPLAYGAIN_TRACK_GAIN"_L1}), single(tags, {"REPLAYGAIN_TRACK_PEAK"_L1}));
    alternates(recording, tags, "TITLESORT"_L1, "TITLESORTEN"_L1);
    auto recordingCodes = codes(tags, {"MUSICBRAINZ_TRACKID"_L1, "MUSICBRAINZ_RECORDINGID"_L1}, "musicbrainz-recording");
    addCodes(recordingCodes, tags, {"ISRC"_L1}, "isrc");
    putIdentifiers(recording, recordingCodes);
    prepared.performerCredits = creditList(tags, "ARTISTS"_L1, {"ARTIST"_L1}, "MUSICBRAINZ_ARTISTID"_L1);
    contributors(recording, tags, {{"PERFORMER"_L1, "performer"}, {"CONDUCTOR"_L1, "conductor"},
        {"ARRANGER"_L1, "arranger"}, {"PRODUCER"_L1, "producer"}, {"ENGINEER"_L1, "engineer"},
        {"MIXER"_L1, "mixer"}, {"MASTERING"_L1, "mastering"}, {"REMIXER"_L1, "remixer"}});

    const auto album = single(tags, {"ALBUM"_L1});
    const auto releaseIds = codes(tags, {"MUSICBRAINZ_ALBUMID"_L1, "MUSICBRAINZ_RELEASEID"_L1}, "musicbrainz-release");
    prepared.albumArtistCredits = creditList(tags, "ALBUMARTISTS"_L1,
        {"ALBUMARTIST"_L1, "ALBUM ARTIST"_L1, "ALBUM_ARTIST"_L1}, "MUSICBRAINZ_ALBUMARTISTID"_L1);
    if (!album.isEmpty() || releaseIds.size() == 1) {
        auto &release = prepared.release.emplace(object());
        putText(release, "title", album);
        putDate(release, "released", single(tags, {"DATE"_L1}));
        auto original = single(tags, {"ORIGINALDATE"_L1});
        if (values(tags, "ORIGINALDATE"_L1).empty())
            original = single(tags, {"ORIGINALYEAR"_L1});
        putDate(release, "original_released", original);
        auto labels = values(tags, "LABEL"_L1);
        if (labels.empty())
            labels = values(tags, "PUBLISHER"_L1);
        putList(release, "labels", labels);
        putList(release, "genres", values(tags, "ALBUMGENRE"_L1));
        putList(release, "catalogue_numbers", values(tags, "CATALOGNUMBER"_L1), true);
        putList(release, "release_types", values(tags, "RELEASETYPE"_L1), true);
        putCode(release, "country", single(tags, {"RELEASECOUNTRY"_L1}), 2, CodeCase::Upper);
        putReplayGain(release, single(tags, {"REPLAYGAIN_ALBUM_GAIN"_L1}), single(tags, {"REPLAYGAIN_ALBUM_PEAK"_L1}));
        alternates(release, tags, "ALBUMSORT"_L1, "ALBUMSORTEN"_L1);
        auto releaseCodes = releaseIds;
        addCodes(releaseCodes, tags, {"BARCODE"_L1, "UPC"_L1, "EAN"_L1}, "barcode");
        putIdentifiers(release, releaseCodes);

        const auto disc = position(tags, {"DISCNUMBER"_L1, "DISC"_L1}, {"DISCTOTAL"_L1, "TOTALDISCS"_L1});
        const auto trackNumber = position(tags, {"TRACKNUMBER"_L1, "TRACK"_L1}, {"TRACKTOTAL"_L1, "TOTALTRACKS"_L1});
        if (releaseIds.size() <= 1 && disc && trackNumber) {
            prepared.mediaPosition = FileReleasePosition{disc, trackNumber};
            auto &trackFields = prepared.releaseTrack.emplace(object());
            putText(trackFields, "title", single(tags, {"TITLE"_L1}));
            putText(trackFields, "medium_format", single(tags, {"MEDIA"_L1}));
            putIdentifiers(trackFields, codes(tags, {"MUSICBRAINZ_RELEASETRACKID"_L1}, "musicbrainz-release-track"));
        }
    }

    const auto groupIds = codes(tags, {"MUSICBRAINZ_RELEASEGROUPID"_L1}, "musicbrainz-release-group");
    if (groupIds.size() == 1)
        putIdentifiers(prepared.releaseGroup.emplace(object()), groupIds);

    const auto workTitle = single(tags, {"WORK"_L1});
    const auto workIds = codes(tags, {"MUSICBRAINZ_WORKID"_L1}, "musicbrainz-work");
    const auto iswcs = codes(tags, {"ISWC"_L1}, "iswc");
    if (workIds.size() == 1 || (workIds.empty() && (!workTitle.isEmpty() || iswcs.size() == 1))) {
        auto &work = prepared.work.emplace(object());
        putText(work, "title", workTitle);
        auto workCodes = workIds;
        workCodes.insert_range(iswcs);
        putIdentifiers(work, workCodes);
        contributors(work, tags, {{"COMPOSER"_L1, "composer"}, {"LYRICIST"_L1, "lyricist"}, {"WRITER"_L1, "writer"}});
    }
    return prepared;
}

namespace {

using E = FileObservationError;

bool validHeldId(std::string_view id, std::string_view kind)
{
    if (id.size() != kind.size() + 27)
        return false;
    try {
        const auto parsed = TypeId::parse(id);
        return parsed.prefix == kind && (parsed.uuid[6] >> 4) == 7 && (parsed.uuid[8] >> 6) == 2;
    } catch (const CodecError &) {
        return false;
    }
}

struct BatchWriter {
    domain::AdmitCatalogue batch;
    const FileObservationIds &ids;
    std::set<std::string_view> evidenceIds, artistIds;

    explicit BatchWriter(const FileObservationIds &assigned) : ids(assigned) { batch.origin = ids.origin; }

    void checkId(std::string_view id, std::string_view kind, std::string_view coordinate)
    {
        if (id.empty())
            throw E{E::MissingAssignment, coordinate};
        if (!validHeldId(id, kind))
            throw E{E::InvalidAssignment, coordinate};
    }

    void checkEvidence(std::string_view id, std::string_view coordinate)
    {
        checkId(id, "evidence", coordinate);
        if (!evidenceIds.insert(id).second)
            throw E{E::ReusedEvidence, coordinate};
    }

    void add(RecordKind kind, const Value &body)
    {
        checkRecordShape(kind, body, batch.carrier, batch.profile);
        checkSemanticRecord(kind, body);
        auto encoded = encodeRecord(body);
        if (encoded.size() > domain::CatalogueBatch::maxRecordBytes)
            throw E{E::TooLarge, recordName(kind)};
        batch.records.push_back({kind, std::move(encoded)});
    }

    void checkSubject(std::string_view kind, const FileSubjectIds &subject)
    {
        checkId(subject.subject, kind, kind);
        checkEvidence(subject.evidence, kind);
    }

    void evidence(const FileSubjectIds &subject, Value fields, std::optional<Value> archive = {})
    {
        auto observation = object();
        setMember(observation, "source", reference("file", ids.file));
        setMember(observation, "fields", std::move(fields));
        if (archive) {
            auto extensions = object();
            setMember(extensions, extensionName, std::move(*archive));
            setMember(observation, "extensions", std::move(extensions));
        }
        auto body = reference("id", subject.evidence);
        setMember(body, "class", stringValue("private"));
        setMember(body, "subject", stringValue(subject.subject));
        setMember(body, "kind", stringValue("private-metadata/1"));
        setMember(body, "value", std::move(observation));
        setMember(body, "attribution", reference("scope", "private"));
        setMember(body, "method", stringValue("observed"));
        setMember(body, "at", integer(ids.at));
        setMember(body, "origin", stringValue(ids.origin));
        add(Evidence, body);
    }

    void artist(std::string_view id)
    {
        if (artistIds.insert(id).second)
            add(Artist, reference("id", id));
    }

    void credits(Value &fields, Value &disposition, Value &codes, std::string_view role, const CreditList &list,
                 const std::vector<std::optional<FileArtistIds>> &bindings, bool hasSubject)
    {
        if (!bindings.empty() && (bindings.size() != list.credits.size() || !hasSubject))
            throw E{E::UnexpectedAssignment, role};
        const bool complete = !bindings.empty() && std::ranges::all_of(bindings, [](const auto &id) { return id.has_value(); });
        for (const auto &binding : bindings) {
            if (!binding)
                continue;
            checkId(binding->artist, "artist", role);
            if (!list.statedIdentifier && !binding->evidence.empty())
                throw E{E::UnexpectedAssignment, role};
        }
        if (list.statedIdentifier)
            setMember(codes, role, stringValue(complete ? "observed" : "scoped-unbound"));
        else
            setMember(codes, role, stringValue(list.identifierTagsPresent ? "raw-only" : "absent"));
        if (!complete) {
            const auto status = list.unusableNames ? "unusable-names" : (list.credits.empty() ? "no-credit-slots" : "unbound");
            setMember(disposition, role, stringValue(status));
            return;
        }

        Value::Array values;
        for (std::size_t i = 0; i < bindings.size(); ++i) {
            const auto &binding = *bindings[i];
            artist(binding.artist);
            auto credit = reference("artist", binding.artist);
            const auto &observed = list.credits[i];
            putText(credit, "name", observed.name);
            if (observed.join)
                setMember(credit, "join", value(*observed.join));
            values.push_back(std::move(credit));
        }
        setMember(fields, "credits", Value{std::move(values)});
        if (list.statedIdentifier) {
            const auto &binding = *bindings.front();
            checkEvidence(binding.evidence, role);
            auto observed = object();
            putIdentifiers(observed, {*list.statedIdentifier});
            evidence({binding.artist, binding.evidence}, std::move(observed));
        }
        setMember(disposition, role, stringValue(list.statedIdentifier ? "bound-with-stated-code" : "bound-names-only"));
    }
};

} // namespace

std::expected<domain::AdmitCatalogue, FileObservationError>
PreparedFileObservation::materialize(const FileObservationIds &ids) const
{
    BatchWriter writer(ids);
    try {
        writer.checkId(ids.file, "file", "file");
        writer.checkId(ids.origin, "origin", "origin");
        writer.checkSubject("recording", ids.recording);
        const auto check = [&](std::string_view kind, const std::optional<Value> &prepared, const auto &assigned) {
            if (prepared && !assigned)
                throw E{E::MissingAssignment, kind};
            if (assigned && !prepared)
                throw E{E::UnexpectedAssignment, kind};
            if (assigned)
                writer.checkSubject(kind, *assigned);
        };
        check("release", release, ids.release);
        check("track", releaseTrack, ids.releaseTrack);
        check("release_group", releaseGroup, ids.releaseGroup);
        check("work", work, ids.work);

        auto fileBody = copy(file);
        setMember(fileBody, "id", stringValue(ids.file));
        writer.add(File, fileBody);
        writer.add(Recording, reference("id", ids.recording.subject));

        auto disposition = object();
        auto artistCodes = object();
        auto recordingFields = copy(recording);
        writer.credits(recordingFields, disposition, artistCodes, "performers", performerCredits, ids.performers, true);
        auto observedRelease = release ? copy(*release) : object();
        writer.credits(observedRelease, disposition, artistCodes, "album_artists", albumArtistCredits, ids.albumArtists, release.has_value());

        if (ids.release) {
            auto body = reference("id", ids.release->subject);
            if (ids.releaseTrack) {
                auto track = reference("id", ids.releaseTrack->subject);
                setMember(track, "position", integer(mediaPosition->track));
                Value::Array tracks;
                tracks.push_back(std::move(track));
                auto medium = object();
                setMember(medium, "position", integer(mediaPosition->medium));
                setMember(medium, "tracks", Value{std::move(tracks)});
                Value::Array media;
                media.push_back(std::move(medium));
                setMember(body, "media", Value{std::move(media)});
            }
            writer.add(Release, body);
            writer.evidence(*ids.release, std::move(observedRelease));
        }
        if (ids.releaseTrack)
            writer.evidence(*ids.releaseTrack, copy(*releaseTrack));
        if (ids.releaseGroup) {
            writer.add(ReleaseGroup, reference("id", ids.releaseGroup->subject));
            writer.evidence(*ids.releaseGroup, copy(*releaseGroup));
        }
        if (ids.work) {
            writer.add(Work, reference("id", ids.work->subject));
            writer.evidence(*ids.work, copy(*work));
        }
        auto raw = copy(archive);
        setMember(raw, "credit_binding", std::move(disposition));
        setMember(raw, "artist_identifiers", std::move(artistCodes));
        setMember(raw, "track_structure", stringValue(releaseTrack ? "observed-position" : "unresolved"));
        writer.evidence(ids.recording, std::move(recordingFields), std::move(raw));
    } catch (const E &error) {
        return std::unexpected(error);
    } catch (const CodecError &) {
        return std::unexpected(E{E::InvalidRecord});
    }
    return std::move(writer.batch);
}
}

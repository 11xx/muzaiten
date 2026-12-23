#include "scanner/FileTagObservation.h"

#include "core/MetadataBlob.h"
#include "musicdata/ReaderRules.h"
#include "musicdata/TransformRecords.h"
#include "musicdata/TypeId.h"
#include "native/Utf8.h"

#include <algorithm>
#include <charconv>
#include <chrono>
#include <initializer_list>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace muzaiten::scanner {
namespace {
using namespace musicdata;
using enum RecordKind;
using Tags = std::map<std::string, std::vector<std::string>>;
using TagKeys = std::initializer_list<std::string_view>;
using CreditList = PreparedFileObservation::CreditList;

// Coverage is recorded by the projections. The original map remains readable
// when a tag also supplies another field (for example, the track title).
struct TagProjection {
    const Tags &tags;
    Tags residual = tags;

    void cover(std::string_view key) { residual.erase(std::string(key)); }
    void cover(const std::vector<std::string> &keys)
    {
        for (const auto &key : keys)
            residual.erase(key);
    }
};

constexpr auto extensionName = "org.muzaiten.file-tags";
constexpr std::int64_t maxArchiveBytes = 256 * 1024;
constexpr std::size_t maxLocatorLength = 16 * 1024;
constexpr std::size_t maxCreditSlots = 128;

Value value(std::string_view text) { return {std::string(text)}; }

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

const std::vector<std::string> &values(const Tags &tags, std::string_view key)
{
    static const std::vector<std::string> empty;
    const auto found = tags.find(std::string(key));
    return found == tags.end() ? empty : found->second;
}

std::string single(const Tags &tags, TagKeys keys)
{
    std::string result;
    for (const auto key : keys) {
        const auto &list = values(tags, key);
        if (list.empty())
            continue;
        if (list.size() != 1 || native::trim(list.front()).empty() || (!result.empty() && result != list.front()))
            return {};
        result = list.front();
    }
    return result;
}

void putText(Value &fields, std::string_view name, std::string_view text)
{
    if (!text.empty())
        setMember(fields, name, value(text));
}

void putScalar(Value &fields, std::string_view name, TagProjection &source, std::string_view key)
{
    const auto text = single(source.tags, {key});
    if (text.empty())
        return;
    putText(fields, name, text);
    source.cover(key);
}

Value textList(const std::vector<std::string> &strings)
{
    Value::Array result;
    result.reserve(strings.size());
    for (const auto &text : strings)
        result.push_back(value(text));
    return {std::move(result)};
}

void putList(Value &fields, std::string_view name, TagProjection &source, std::string_view key, bool distinct = false)
{
    const auto &strings = values(source.tags, key);
    std::set<std::string> seen;
    Value::Array result;
    for (const auto &text : strings) {
        if (!native::trim(text).empty() && (!distinct || seen.insert(text).second))
            result.push_back(value(text));
    }
    if (result.empty())
        return;
    if (result.size() == strings.size())
        source.cover(key);
    setMember(fields, name, Value{std::move(result)});
}

bool isAsciiDigit(char c) noexcept
{
    return c >= '0' && c <= '9';
}

bool isLowerHex(char c) noexcept
{
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
}

bool isDateShape(std::string_view text) noexcept
{
    const std::size_t n = text.size();
    if (n != 4 && n != 7 && n != 10) {
        return false;
    }
    for (std::size_t i = 0; i < n; ++i) {
        if (i == 4 || i == 7) {
            if (text[i] != '-') {
                return false;
            }
        } else if (!isAsciiDigit(text[i])) {
            return false;
        }
    }
    return true;
}

bool isDecimalString(std::string_view text) noexcept
{
    const std::size_t n = text.size();
    std::size_t i = 0;
    if (i < n && text[i] == '-') {
        ++i;
    }
    if (i >= n) {
        return false;
    }
    if (text[i] == '0') {
        ++i;
    } else if (text[i] >= '1' && text[i] <= '9') {
        ++i;
        while (i < n && isAsciiDigit(text[i])) {
            ++i;
        }
    } else {
        return false;
    }
    if (i < n && text[i] == '.') {
        ++i;
        const std::size_t fracStart = i;
        while (i < n && isAsciiDigit(text[i])) {
            ++i;
        }
        if (i == fracStart) {
            return false;
        }
    }
    if (i < n && (text[i] == 'e' || text[i] == 'E')) {
        ++i;
        if (i < n && (text[i] == '+' || text[i] == '-')) {
            ++i;
        }
        const std::size_t expStart = i;
        while (i < n && isAsciiDigit(text[i])) {
            ++i;
        }
        if (i == expStart) {
            return false;
        }
    }
    return i == n;
}

bool isLowerUuid(std::string_view text) noexcept
{
    if (text.size() != 36) {
        return false;
    }
    for (std::size_t i = 0; i < 36; ++i) {
        if (i == 8 || i == 13 || i == 18 || i == 23) {
            if (text[i] != '-') {
                return false;
            }
        } else if (!isLowerHex(text[i])) {
            return false;
        }
    }
    return true;
}

int parseDigits(std::string_view sv) noexcept
{
    int v = 0;
    std::from_chars(sv.data(), sv.data() + sv.size(), v);
    return v;
}

void putDate(Value &fields, std::string_view name, TagProjection &source, std::string_view key)
{
    const std::string raw = single(source.tags, {key});
    const std::string_view text = native::trim(raw);
    if (!isDateShape(text))
        return;
    const int year = parseDigits(text.substr(0, 4));
    const unsigned month = text.size() >= 7 ? static_cast<unsigned>(parseDigits(text.substr(5, 2))) : 1u;
    const unsigned day = text.size() == 10 ? static_cast<unsigned>(parseDigits(text.substr(8, 2))) : 1u;
    const std::chrono::year_month_day ymd{
        std::chrono::year{year}, std::chrono::month{month}, std::chrono::day{day}};
    if (year > 0 && ymd.ok()) {
        putText(fields, name, text);
        source.cover(key);
    }
}

enum class CodeCase { Upper, Lower };

std::string toUpperAscii(std::string_view text)
{
    std::string out(text);
    for (char &ch : out) {
        if (ch >= 'a' && ch <= 'z') ch = static_cast<char>(ch - 'a' + 'A');
    }
    return out;
}

void putCode(Value &fields, std::string_view name, TagProjection &source, std::string_view key,
             std::size_t length, CodeCase casing)
{
    const std::string raw = single(source.tags, {key});
    const std::string_view text = native::trim(raw);
    if (text.size() != length || !std::ranges::all_of(text, [](char c) {
            return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
        }))
        return;
    putText(fields, name, casing == CodeCase::Upper ? toUpperAscii(text) : native::toLowerAscii(text));
    source.cover(key);
}

void putReplayGain(Value &fields, TagProjection &source, std::string_view gainKey, std::string_view peakKey)
{
    const std::string rawGain = single(source.tags, {gainKey});
    std::string_view gain = native::trim(rawGain);
    if (gain.size() >= 2 && native::toLowerAscii(gain.substr(gain.size() - 2)) == "db")
        gain.remove_suffix(2);
    gain = native::trim(gain);
    if (!gain.empty() && gain.front() == '+')
        gain.remove_prefix(1);
    const std::string rawPeak = single(source.tags, {peakKey});
    const std::string_view peak = native::trim(rawPeak);
    if (!isDecimalString(gain) || !isDecimalString(peak) || (!peak.empty() && peak.front() == '-'))
        return;
    auto pair = object();
    putText(pair, "gain_db", gain);
    putText(pair, "peak", peak);
    setMember(fields, "replaygain", std::move(pair));
    source.cover(gainKey);
    source.cover(peakKey);
}

void alternates(Value &fields, TagProjection &source, std::string_view sort, std::string_view transliteration)
{
    Value::Array result;
    for (const auto &[key, kind] : {std::pair{sort, "sort"}, {transliteration, "transliteration"}}) {
        const auto &strings = values(source.tags, key);
        const auto before = result.size();
        for (const auto &text : strings) {
            if (native::trim(text).empty())
                continue;
            auto entry = reference("kind", kind);
            putText(entry, "text", text);
            result.push_back(std::move(entry));
        }
        if (!strings.empty() && result.size() - before == strings.size())
            source.cover(key);
    }
    if (!result.empty())
        setMember(fields, "alternates", Value{std::move(result)});
}

using Codes = std::set<std::string>;

struct ObservedCodes {
    Codes values;
    std::vector<std::string> frames;

    void merge(ObservedCodes other)
    {
        values.merge(other.values);
        frames.insert(frames.end(), other.frames.begin(), other.frames.end());
    }
};

ObservedCodes codes(const Tags &tags, TagKeys keys, std::string_view scheme)
{
    ObservedCodes result;
    std::vector<std::string> first;
    bool competingFrames = false;
    for (const auto key : keys) {
        const auto &frame = values(tags, key);
        if (frame.empty())
            continue;
        std::vector<std::string> ordered;
        ordered.reserve(frame.size());
        for (const auto &tag : frame) {
            std::string text = std::string(scheme) + ':' + std::string(native::trim(tag));
            auto canonical = normalizeIdentifier(text, false);
            if (canonical)
                result.values.insert(*canonical);
            ordered.push_back(canonical.value_or(""));
        }
        if (first.empty())
            first = ordered;
        else if (first != ordered)
            competingFrames = true;

        // Identifiers are a canonical set. Keep the frame if normalization
        // discarded a value or if the set lost its order or multiplicity.
        if (std::ranges::none_of(ordered, &std::string::empty)
            && std::ranges::adjacent_find(ordered, std::ranges::greater_equal{}) == ordered.end())
            result.frames.emplace_back(key);
    }
    if (competingFrames)
        result.frames.clear();
    return result;
}

ObservedCodes acoustIdCodes(const Tags &tags)
{
    ObservedCodes result;
    const auto &frame = values(tags, "ACOUSTID_ID");
    if (frame.empty())
        return result;
    std::vector<std::string> ordered;
    ordered.reserve(frame.size());
    for (const auto &tag : frame) {
        const std::string lower = native::toLowerAscii(native::trim(tag));
        if (isLowerUuid(lower) && lower != "00000000-0000-0000-0000-000000000000") {
            auto canonical = "acoustid/track:" + lower;
            result.values.insert(canonical);
            ordered.push_back(std::move(canonical));
        } else {
            ordered.emplace_back();
        }
    }
    if (std::ranges::none_of(ordered, &std::string::empty)
        && std::ranges::adjacent_find(ordered, std::ranges::greater_equal{}) == ordered.end())
        result.frames.emplace_back("ACOUSTID_ID");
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

void putIdentifiers(Value &fields, TagProjection &source, const ObservedCodes &observed)
{
    putIdentifiers(fields, observed.values);
    source.cover(observed.frames);
}

std::optional<unsigned> positive(std::string_view text)
{
    if (text.empty() || !std::ranges::all_of(text, isAsciiDigit))
        return {};
    unsigned number = 0;
    const auto [ptr, ec] = std::from_chars(text.data(), text.data() + text.size(), number);
    return ec == std::errc{} && ptr == text.data() + text.size() && number > 0
        ? std::optional{number} : std::nullopt;
}

struct ObservedPosition {
    unsigned number = 0;
    std::vector<std::string> frames;
};

ObservedPosition position(const Tags &tags, TagKeys numbers, TagKeys totals)
{
    std::optional<unsigned> number, total;
    const auto merge = [](std::optional<unsigned> &target, std::optional<unsigned> observed) {
        if (!observed || (target && target != observed))
            return false;
        target = observed;
        return true;
    };
    std::vector<std::string> frames;
    for (const auto key : numbers) {
        const auto &frame = values(tags, key);
        for (const auto &raw : frame) {
            const auto parts = native::split(native::trim(raw), '/', true);
            if (parts.size() > 2 || !merge(number, positive(native::trim(parts.front()))))
                return {};
            if (parts.size() == 2 && !merge(total, positive(native::trim(parts.back()))))
                return {};
        }
        if (frame.size() == 1 && frame.front().find('/') == std::string::npos)
            frames.emplace_back(key);
    }
    for (const auto key : totals)
        for (const auto &raw : values(tags, key))
            if (!merge(total, positive(native::trim(raw))))
                return {};
    if (!number || (total && *number > *total))
        return {};
    return {*number, std::move(frames)};
}

void transcribeJoins(std::vector<FileCredit> &credits, std::string_view display)
{
    if (credits.size() < 2 || !display.starts_with(credits.front().name))
        return;
    std::size_t end = 0;
    std::vector<std::size_t> starts;
    for (const auto &credit : credits) {
        const std::size_t start = display.find(credit.name, end);
        if (start == std::string_view::npos)
            return;
        starts.push_back(start);
        end = start + credit.name.size();
    }
    if (end != display.size())
        return;
    // A join is known only if matching from the other end gives the same spans.
    for (std::size_t i = credits.size(); i-- > 0;) {
        const auto &name = credits[i].name;
        if (end < name.size() || display.rfind(name, end - name.size()) != starts[i])
            return;
        end = starts[i];
    }
    for (std::size_t i = 1; i < credits.size(); ++i) {
        auto &previous = credits[i - 1];
        const std::size_t start = starts[i - 1] + previous.name.size();
        previous.join = std::string(display.substr(start, starts[i] - start));
    }
}

CreditList creditList(const Tags &tags, std::string_view plural, TagKeys displayKeys, std::string_view codeKey,
                      std::vector<std::string> &frames)
{
    CreditList result;
    const auto display = single(tags, displayKeys);
    const auto &rawCodes = values(tags, codeKey);
    result.identifierTagsPresent = tags.contains(std::string(codeKey));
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
    if (names.size() > maxCreditSlots
        || std::ranges::any_of(names, [](const std::string &name) { return native::trim(name).empty(); })) {
        result.unusableNames = true;
        return result;
    }
    for (const auto &name : names)
        result.credits.push_back({name, std::nullopt});
    transcribeJoins(result.credits, display);
    std::string joined;
    for (const auto &credit : result.credits) {
        joined += credit.name;
        if (credit.join)
            joined += *credit.join;
    }
    const bool hasJoins = result.credits.size() > 1 && result.credits.front().join.has_value();
    if (!values(tags, plural).empty())
        frames.emplace_back(plural);
    for (const auto key : displayKeys) {
        const auto &observed = values(tags, key);
        if (!observed.empty() && (observed == names
            || (hasJoins && observed.size() == 1 && observed.front() == joined)))
            frames.emplace_back(key);
    }
    if (names.size() == 1 && rawCodes.size() == 1 && std::ranges::all_of(displayKeys, [&](auto key) {
            const auto &observed = values(tags, key);
            return observed.empty() || (observed.size() == 1 && observed.front() == names.front());
        })) {
        const auto normalized = codes(tags, {codeKey}, "musicbrainz-artist");
        if (!normalized.values.empty()) {
            result.statedIdentifier = *normalized.values.begin();
            frames.emplace_back(codeKey);
        }
    }
    return result;
}

struct RoleTag {
    std::string_view tag;
    std::string_view role;
};

void contributors(Value &fields, TagProjection &source, std::initializer_list<RoleTag> keys)
{
    Value::Array list;
    for (const auto &[key, role] : keys) {
        const auto &frame = values(source.tags, key);
        const auto before = list.size();
        for (const auto &raw : frame) {
            std::string_view name = raw;
            std::string_view detail;
            if (key == "PERFORMER" && raw.ends_with(')')) {
                const std::size_t split = raw.rfind(" (");
                if (split != std::string::npos && split > 0 && split + 3 < raw.size()) {
                    name = std::string_view(raw).substr(0, split);
                    detail = std::string_view(raw).substr(split + 2, raw.size() - split - 3);
                }
            }
            if (native::trim(name).empty())
                continue;
            auto entry = reference("name", name);
            auto roleValue = reference("role", role);
            putText(roleValue, "text", detail);
            Value::Array roles;
            roles.push_back(std::move(roleValue));
            setMember(entry, "roles", Value{std::move(roles)});
            list.push_back(std::move(entry));
        }
        if (!frame.empty() && list.size() - before == frame.size())
            source.cover(key);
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
        map.reserve(tags.size());
        for (const auto &[k, v] : tags)
            map.emplace_back(value(k), textList(v));
        setMember(archive, "tags", Value{std::move(map)});
    }
    return archive;
}

Value fileRecord(const domain::FileTagCapture &tags)
{
    auto body = object();
    putText(body, "locator", tags.path);
    setMember(body, "size", integer(tags.size));
    setMember(body, "mtime", integer(tags.modified));
    auto audio = object();
    for (const auto &[key, number] : {std::pair{"sample_rate_hz", tags.sampleRate},
             {"channels", tags.channels}, {"bit_depth", tags.bitDepth}, {"bitrate_kbps", tags.bitrate}}) {
        if (number > 0)
            setMember(audio, key, integer(number));
    }
    putText(audio, "codec_hint", tags.codec);
    auto format = object();
    setMember(format, "org.muzaiten.scanner-audio", std::move(audio));
    setMember(body, "format", std::move(format));
    return body;
}

} // namespace

std::expected<PreparedFileObservation, FileObservationError> prepareFileObservation(
    const domain::FileTagCapture &capture)
{
    using E = FileObservationError;
    if (capture.hasError || capture.path.empty() || capture.path.starts_with("muzaiten-ext:")
        || capture.path.front() != '/' || capture.size < 0 || (capture.sampleRate <= 0 && capture.channels <= 0))
        return std::unexpected(E{E::NotCompleted});
    if (capture.path.size() > maxLocatorLength || capture.codec.size() > maxLocatorLength)
        return std::unexpected(E{E::TooLarge, "file"});

    const bool captured = !capture.archive.empty();
    if (!captured && capture.archiveSize != 0)
        return std::unexpected(E{E::InvalidArchive, "archive"});
    Tags tags;
    if (captured) {
        auto archive = MetadataBlob::decodeChecked(capture.archive, capture.archiveSize, maxArchiveBytes);
        if (!archive)
            return std::unexpected(E{archive.error() == MetadataBlob::DecodeError::TooLarge
                ? E::TooLarge : E::InvalidArchive, "archive"});
        tags = std::move(archive->tags);
    }

    PreparedFileObservation prepared;
    prepared.file = fileRecord(capture);
    prepared.captured = captured;
    TagProjection source{tags};

    auto &recording = prepared.recording;
    putScalar(recording, "title", source, "TITLE");
    if (capture.duration > 0)
        setMember(recording, "duration_ms", integer(capture.duration));
    putList(recording, "genres", source, "GENRE");
    putScalar(recording, "version", source, "VERSION");
    putScalar(recording, "copyright", source, "COPYRIGHT");
    const std::string explicitRaw = single(tags, {"EXPLICIT"});
    const std::string explicitText = native::toLowerAscii(native::trim(explicitRaw));
    if (explicitText == "1" || explicitText == "true" || explicitText == "0" || explicitText == "false") {
        setMember(recording, "explicit", Value{explicitText == "1" || explicitText == "true"});
        source.cover("EXPLICIT");
    }
    putCode(recording, "language", source, "LANGUAGE", 3, CodeCase::Lower);
    putReplayGain(recording, source, "REPLAYGAIN_TRACK_GAIN", "REPLAYGAIN_TRACK_PEAK");
    alternates(recording, source, "TITLESORT", "TITLESORTEN");
    auto recordingCodes = codes(tags, {"MUSICBRAINZ_TRACKID", "MUSICBRAINZ_RECORDINGID"}, "musicbrainz-recording");
    recordingCodes.merge(codes(tags, {"ISRC"}, "isrc"));
    recordingCodes.merge(acoustIdCodes(tags));
    putIdentifiers(recording, source, recordingCodes);
    prepared.performerCredits = creditList(tags, "ARTISTS", {"ARTIST"}, "MUSICBRAINZ_ARTISTID",
        prepared.performerFrames);
    contributors(recording, source, {{"PERFORMER", "performer"}, {"CONDUCTOR", "conductor"},
        {"ARRANGER", "arranger"}, {"PRODUCER", "producer"}, {"ENGINEER", "engineer"},
        {"MIXER", "mixer"}, {"MASTERING", "mastering"}, {"REMIXER", "remixer"}});

    const auto album = single(tags, {"ALBUM"});
    auto releaseIds = codes(tags, {"MUSICBRAINZ_ALBUMID", "MUSICBRAINZ_RELEASEID"}, "musicbrainz-release");
    const auto releaseIdCount = releaseIds.values.size();
    prepared.albumArtistCredits = creditList(tags, "ALBUMARTISTS",
        {"ALBUMARTIST", "ALBUM ARTIST", "ALBUM_ARTIST"}, "MUSICBRAINZ_ALBUMARTISTID",
        prepared.albumArtistFrames);
    if (!album.empty() || releaseIdCount == 1) {
        auto &release = prepared.release.emplace(object());
        putScalar(release, "title", source, "ALBUM");
        putDate(release, "released", source, "DATE");
        const std::string_view originalKey = values(tags, "ORIGINALDATE").empty() ? "ORIGINALYEAR" : "ORIGINALDATE";
        putDate(release, "original_released", source, originalKey);
        const std::string_view labelKey = values(tags, "LABEL").empty() ? "PUBLISHER" : "LABEL";
        putList(release, "labels", source, labelKey);
        putList(release, "genres", source, "ALBUMGENRE");
        putList(release, "catalogue_numbers", source, "CATALOGNUMBER", true);
        putList(release, "release_types", source, "RELEASETYPE", true);
        putCode(release, "country", source, "RELEASECOUNTRY", 2, CodeCase::Upper);
        putReplayGain(release, source, "REPLAYGAIN_ALBUM_GAIN", "REPLAYGAIN_ALBUM_PEAK");
        alternates(release, source, "ALBUMSORT", "ALBUMSORTEN");
        if (releaseIdCount > 1)
            releaseIds.frames.clear();
        releaseIds.merge(codes(tags, {"BARCODE", "UPC", "EAN"}, "barcode"));
        putIdentifiers(release, source, releaseIds);

        const auto disc = position(tags, {"DISCNUMBER", "DISC"}, {"DISCTOTAL", "TOTALDISCS"});
        const auto trackNumber = position(tags, {"TRACKNUMBER", "TRACK"}, {"TRACKTOTAL", "TOTALTRACKS"});
        if (releaseIdCount <= 1 && disc.number && trackNumber.number) {
            prepared.mediaPosition = FileReleasePosition{disc.number, trackNumber.number};
            source.cover(disc.frames);
            source.cover(trackNumber.frames);
            auto &trackFields = prepared.releaseTrack.emplace(object());
            putScalar(trackFields, "title", source, "TITLE");
            putScalar(trackFields, "medium_format", source, "MEDIA");
            putIdentifiers(trackFields, source, codes(tags, {"MUSICBRAINZ_RELEASETRACKID"}, "musicbrainz-release-track"));
        }
    }

    const auto groupIds = codes(tags, {"MUSICBRAINZ_RELEASEGROUPID"}, "musicbrainz-release-group");
    if (groupIds.values.size() == 1)
        putIdentifiers(prepared.releaseGroup.emplace(object()), source, groupIds);

    const auto workTitle = single(tags, {"WORK"});
    auto workIds = codes(tags, {"MUSICBRAINZ_WORKID"}, "musicbrainz-work");
    auto iswcs = codes(tags, {"ISWC"}, "iswc");
    if (workIds.values.size() == 1 || (workIds.values.empty() && (!workTitle.empty() || iswcs.values.size() == 1))) {
        auto &work = prepared.work.emplace(object());
        putScalar(work, "title", source, "WORK");
        workIds.merge(std::move(iswcs));
        putIdentifiers(work, source, workIds);
        contributors(work, source, {{"COMPOSER", "composer"}, {"LYRICIST", "lyricist"}, {"WRITER", "writer"}});
    }
    // A successful batch must emit every prepared subject checked below.
    // Artist coverage waits for the actual materialization's bindings.
    prepared.residualTags = std::move(source.residual);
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

    bool credits(Value &fields, Value &disposition, Value &codes, std::string_view role, const CreditList &list,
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
            return false;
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
        return true;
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
        TagProjection source{residualTags};
        auto recordingFields = copy(recording);
        if (writer.credits(recordingFields, disposition, artistCodes, "performers", performerCredits, ids.performers, true))
            source.cover(performerFrames);
        auto observedRelease = release ? copy(*release) : object();
        if (writer.credits(observedRelease, disposition, artistCodes, "album_artists", albumArtistCredits, ids.albumArtists, release.has_value()))
            source.cover(albumArtistFrames);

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
        auto raw = rawArchive(source.residual, captured);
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

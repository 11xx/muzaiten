#include "runtime/LocalCatalogue.h"

#include "core/FileRatingObservation.h"
#include "core/MediaRef.h"
#include "db/AsyncStoreWorker.h"
#include "db/Database.h"
#include "domain/DomainCommands.h"
#include "musicdata/CodecError.h"
#include "musicdata/ReaderRules.h"
#include "musicdata/TransformRecords.h"
#include "musicdata/TypeId.h"
#include "native/BinaryStream.h"
#include "native/Crypto.h"
#include "native/LruCache.h"
#include "native/SqliteDb.h"
#include "native/Utf8.h"
#include "runtime/CoreErrorClassify.h"
#include "scanner/TagRating.h"
#include "scanner/TagReader.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <string>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace LocalCatalogue {
using namespace muzaiten::domain;

namespace {
template<class T>
T requireRead(CoreResult<T> result, const std::string &operation = "local_catalogue")
{
    if (!result) throw AsyncStoreRejection(Async::errorFromCore(result.error(), operation));
    if constexpr (!std::is_void_v<T>) return std::move(*result);
}

bool validConnectionTypeId(const std::string &value)
{
    if (value.empty()) return false;
    try {
        const auto parsed = muzaiten::musicdata::TypeId::parse(value);
        return parsed.prefix == "connection" && parsed.format() == value;
    } catch (const muzaiten::musicdata::CodecError &) {
        return false;
    }
}

std::string joinStrings(const std::vector<std::string> &items, std::string_view sep)
{
    std::string out;
    for (std::size_t i = 0; i < items.size(); ++i) {
        if (i > 0) out.append(sep);
        out.append(items[i]);
    }
    return out;
}

} // namespace

PlaylistOccurrenceInput playlistInput(const PlaylistItem &item, bool replaceMatch, bool queryChanged)
{
    using namespace muzaiten::musicdata;
    const bool isNew = item.coreBody.empty();
    auto value = isNew ? object() : decodeRecord(ByteView{item.coreBody.data(), item.coreBody.size()});
    eraseMember(value, "id");
    const auto setText = [](Value &body, std::string_view name, const std::string &text) {
        setMember(body, name, stringValue(text));
    };
    bool filledTitle = false;
    bool filledArtist = false;
    bool filledAlbum = false;
    bool filledDuration = false;
    if (isNew || replaceMatch) {
        auto display = object();
        setText(display, "title", item.titleSnapshot);
        setText(display, "artist", item.artistSnapshot);
        setText(display, "album", item.albumSnapshot);
        setMember(display, "duration_ms", Value{static_cast<std::uint64_t>(std::max<std::int64_t>(0, item.durationMs))});
        setMember(value, "display", std::move(display));
        const bool resolved = !item.recordingId.empty();
        setMember(value, "recording", resolved ? stringValue(item.recordingId) : Value{});
        setMember(value, "status", stringValue(resolved ? "resolved" :
            item.status == PlaylistItemStatus::Missing ? "missing" : "unresolved"));
        if (item.boundSourceId.empty()) eraseMember(value, "bound_to");
        else setText(value, "bound_to", item.boundSourceId);
        if (replaceMatch) {
            eraseMember(value, "connection");
            eraseMember(value, "source");
        }
        const bool publicListing = item.extensionListing && !item.extensionListing->accountScoped;
        if (!item.localFile && !item.boundSourceId.starts_with("file_")
            && !publicListing && validConnectionTypeId(item.connectionId)) {
            setText(value, "connection", item.connectionId);
        }
    } else {
        auto *existingDisplay = editMember(value, "display");
        if (!existingDisplay || !get<Value::Map>(existingDisplay)) {
            auto display = object();
            setText(display, "title", item.titleSnapshot);
            setText(display, "artist", item.artistSnapshot);
            setText(display, "album", item.albumSnapshot);
            setMember(display, "duration_ms", Value{static_cast<std::uint64_t>(std::max<std::int64_t>(0, item.durationMs))});
            setMember(value, "display", std::move(display));
            filledTitle = !item.titleSnapshot.empty();
            filledArtist = !item.artistSnapshot.empty();
            filledAlbum = !item.albumSnapshot.empty();
            filledDuration = item.durationMs > 0;
        } else {
            if (!member(*existingDisplay, "title")) setText(*existingDisplay, "title", {});
            if (!member(*existingDisplay, "artist")) setText(*existingDisplay, "artist", {});
            if (!member(*existingDisplay, "album")) setText(*existingDisplay, "album", {});
            if (!member(*existingDisplay, "duration_ms")) setMember(*existingDisplay, "duration_ms", Value{std::uint64_t{0}});
            const auto canFillText = [](std::string_view stored, const std::string &incoming,
                                        const std::optional<std::string> &prevSupplied) {
                if (incoming.empty()) return false;
                if (stored == incoming) return false;
                return stored.empty() || (prevSupplied && stored == *prevSupplied);
            };
            const auto canFillDuration = [](std::uint64_t stored, std::int64_t incoming,
                                            const std::optional<std::int64_t> &prevSupplied) {
                if (incoming <= 0) return false;
                const auto want = static_cast<std::uint64_t>(incoming);
                if (stored == want) return false;
                return stored == 0
                    || (prevSupplied && *prevSupplied > 0
                        && stored == static_cast<std::uint64_t>(*prevSupplied));
            };
            const auto existingTitle = textMember(*existingDisplay, "title");
            const auto existingArtist = textMember(*existingDisplay, "artist");
            const auto existingAlbum = textMember(*existingDisplay, "album");
            const auto *existingDurPtr = get<std::uint64_t>(member(*existingDisplay, "duration_ms"));
            const std::uint64_t existingDur = existingDurPtr ? *existingDurPtr : 0;
            filledTitle = canFillText(existingTitle, item.titleSnapshot, item.extensionSuppliedDisplay.title);
            filledArtist = canFillText(existingArtist, item.artistSnapshot, item.extensionSuppliedDisplay.artist);
            filledAlbum = canFillText(existingAlbum, item.albumSnapshot, item.extensionSuppliedDisplay.album);
            filledDuration = canFillDuration(existingDur, item.durationMs, item.extensionSuppliedDisplay.durationMs);
            if (filledTitle) setText(*existingDisplay, "title", item.titleSnapshot);
            if (filledArtist) setText(*existingDisplay, "artist", item.artistSnapshot);
            if (filledAlbum) setText(*existingDisplay, "album", item.albumSnapshot);
            if (filledDuration)
                setMember(*existingDisplay, "duration_ms", Value{static_cast<std::uint64_t>(item.durationMs)});
        }
    }
    if (isNew && !item.sourceText.empty()) setText(value, "text", item.sourceText);

    // Keep private and personal data out of unclassified occurrence.extensions.
    // On match replacement, also strip stale match-bound extension residue.
    if (auto *extensions = editMember(value, "extensions"); extensions && get<Value::Map>(extensions)) {
        if (replaceMatch) {
            eraseMember(value, "extensions");
        } else {
            if (auto *details = editMember(*extensions, "org.muzaiten"); details && get<Value::Map>(details)) {
                for (const auto key : {"comment", "query", "external_id", "added_at", "modified_at", "queue"})
                    eraseMember(*details, key);
                if (get<Value::Map>(details)->empty()) eraseMember(*extensions, "org.muzaiten");
            }
            if (auto *legacy = editMember(*extensions, "org.muzaiten.legacy-source.v1");
                legacy && get<Value::Map>(legacy)) {
                eraseMember(*legacy, "path");
                eraseMember(*legacy, "comment");
                if (get<Value::Map>(legacy)->empty()) eraseMember(*extensions, "org.muzaiten.legacy-source.v1");
            }
            eraseMember(*extensions, "org.muzaiten.legacy-occurrence");
            eraseMember(*extensions, "org.muzaiten.queue");
            if (get<Value::Map>(extensions)->empty()) eraseMember(value, "extensions");
        }
    }

    PlaylistOccurrencePrivateMetadata meta;
    if (isNew || (replaceMatch && queryChanged)) meta.query = item.query;
    if (isNew) {
        if (!item.externalId.empty()) meta.externalId = item.externalId;
        meta.addedAt = std::max<std::int64_t>(0, item.addedAt);
    }
    meta.modifiedAt = std::chrono::duration_cast<std::chrono::seconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    meta.clearCandidates = replaceMatch;
    if (replaceMatch) meta.clearExtensionOrigin = true;
    if (!item.localFile && !item.boundSourceId.starts_with("file_")) {
        if (const auto ref = MediaRef::fromUri(item.trackPath)) {
            meta.extensionId = ref->extensionId;
            meta.mediaUri = item.trackPath;
        } else if (isExtensionMedia(item.trackPath) || item.trackPath.starts_with("ext:")) {
            meta.mediaUri = item.trackPath;
        }
        if (item.extensionListing) {
            if (!item.extensionListing->service.empty())
                meta.service = item.extensionListing->service;
            if (!item.extensionListing->key.empty())
                meta.serviceKey = item.extensionListing->key;
            if ((!meta.extensionId || meta.extensionId->empty()) && !item.extensionListing->ownerExtension.empty())
                meta.extensionId = item.extensionListing->ownerExtension;
        }
        const bool isExtItem = meta.extensionId.has_value() || meta.service.has_value()
            || meta.serviceKey.has_value() || meta.mediaUri.has_value()
            || item.boundSourceId.starts_with("listing_");
        if (isExtItem) {
            if (filledTitle) meta.suppliedTitle = item.titleSnapshot;
            if (filledArtist) meta.suppliedArtist = item.artistSnapshot;
            if (filledAlbum) meta.suppliedAlbum = item.albumSnapshot;
            if (filledDuration) meta.suppliedDurationMs = item.durationMs;
        }
    }

    return {
        encodeRecord(value),
        item.comment,
        std::move(meta),
    };
}

std::string representablePath(std::string_view native)
{
    if (native.empty()) return {};
    if (native.find('\0') != std::string_view::npos) return {};
    if (!muzaiten::native::isValidUtf8(native)) return {};
    return std::string(native);
}

std::optional<std::vector<std::string>> configuredLocalRoots(const Database &library, const std::string &directory)
{
    muzaiten::native::SqliteErrorCapture failures;
    const auto configured = library.localExplorerScope(directory);
    if (!failures.error().empty())
        throw AsyncStoreRejection(Async::classifyStorageMessage(failures.error(), "local_roots"));
    if (!configured) return std::nullopt;

    std::vector<std::string> enabled = *configured;
    // A containing enabled root covers any nested enabled source.
    std::ranges::sort(enabled, {}, &std::string::size);
    std::vector<std::string> visible;
    for (auto &root : enabled) {
        if (std::ranges::none_of(visible, [&root](const auto &parent) {
            return root == parent || root.starts_with(parent == "/" ? parent : parent + '/');
        })) visible.push_back(std::move(root));
    }
    return visible;
}

std::pair<Track, MetadataBlob::FullMetadata> projectLocalFile(const LocalDirectoryFile &file, const std::string &path)
{
    const std::size_t lastSlash = path.rfind('/');
    const std::string filename = lastSlash != std::string::npos ? path.substr(lastSlash + 1) : path;
    const std::string parentDir = lastSlash != std::string::npos && lastSlash > 0
        ? path.substr(0, lastSlash)
        : (lastSlash == 0 ? std::string("/") : std::string{});
    const std::size_t lastDot = filename.rfind('.');
    const std::string suffix = lastDot != std::string::npos && lastDot > 0
        ? muzaiten::native::toLowerAscii(std::string_view(filename).substr(lastDot + 1))
        : std::string{};
    Track track;
    track.path = path;
    track.filename = filename;
    track.parentDir = parentDir;
    track.fileSize = file.signature.size;
    track.fileMtime = file.signature.mtimeSeconds;
    track.codec = suffix;
    track.durationMs = file.durationMs;
    track.localFile = LocalFileIdentity{std::string(file.id), file.placementVersion, file.observed, file.adHoc};
    MetadataBlob::FullMetadata tags;
    if (!file.archive.empty()) {
        constexpr std::int64_t maxCaptureBytes = 256 * 1024;
        auto captured = MetadataBlob::decodeChecked(
            std::span<const std::uint8_t>(file.archive.data(), file.archive.size()),
            file.archiveSize, maxCaptureBytes);
        if (!captured) {
            Async::Error err;
            err.kind = Async::ErrorKind::MalformedData;
            err.code = Async::errorKindCode(err.kind);
            err.operation = "project_local_file";
            err.resourceKind = "metadata_capture";
            err.message = "Invalid local file capture";
            throw AsyncStoreRejection(std::move(err));
        }
        tags = std::move(*captured);
        TagReader::applyCapturedTags(track, tags);
        if (const auto exact = muzaiten::observeFileRating(tags).value) {
            track.rating0To100 = *exact;
            track.effectiveRating0To100 = *exact;
        }
    }
    return std::make_pair(std::move(track), std::move(tags));
}

Track projectLocalSummary(const CoreStore::LocalFileSummaryRow &file, const std::string &path)
{
    if (!file.hasSummary) {
        LocalDirectoryFile dirFile{file.path, file.fileId, file.placementVersion, file.signature, false,
            file.observed, file.archive, file.archiveSize, file.durationMs, file.recording, false};
        return projectLocalFile(dirFile, path).first;
    }
    const std::size_t lastSlash = path.rfind('/');
    const std::string filename = lastSlash != std::string::npos ? path.substr(lastSlash + 1) : path;
    const std::string parentDir = lastSlash != std::string::npos && lastSlash > 0
        ? path.substr(0, lastSlash)
        : (lastSlash == 0 ? std::string("/") : std::string{});
    const std::size_t lastDot = filename.rfind('.');
    const std::string suffix = lastDot != std::string::npos && lastDot > 0
        ? muzaiten::native::toLowerAscii(std::string_view(filename).substr(lastDot + 1))
        : std::string{};
    Track track;
    track.path = path;
    track.filename = filename;
    track.parentDir = parentDir;
    track.fileSize = file.signature.size;
    track.fileMtime = file.signature.mtimeSeconds;
    track.durationMs = file.durationMs;
    track.localFile = LocalFileIdentity{std::string(file.fileId), file.placementVersion, file.observed, false};
    track.title = file.title;
    track.artistName = file.artistName;
    track.albumArtistName = file.albumArtistName;
    track.albumTitle = file.albumTitle;
    track.titleSort = file.titleSort;
    track.artistSort = file.artistSort;
    track.albumArtistSort = file.albumArtistSort;
    track.albumSort = file.albumSort;
    track.date = file.date;
    track.originalDate = file.originalDate;
    track.trackNumber = file.trackNumber;
    track.discNumber = file.discNumber;
    track.sampleRateHz = file.sampleRateHz;
    track.bitrateKbps = file.bitrateKbps;
    track.channels = file.channels;
    track.bitDepth = file.bitDepth;
    track.codec = file.codec.empty() ? suffix : file.codec;
    track.rating0To100 = file.fileRating;
    track.effectiveRating0To100 = file.fileRating;
    if (file.hasRadioSummary) {
        track.musicBrainz.recordingId = file.mbRecordingId;
        track.musicBrainz.releaseGroupId = file.mbReleaseGroupId;
    }
    return track;
}

int capturedFileRating(muzaiten::musicdata::ByteView rawArchive, std::int64_t archiveSize)
{
    if (rawArchive.empty() || archiveSize <= 0) return Rating::unset;
    constexpr std::int64_t maxCaptureBytes = 256 * 1024;
    auto captured = MetadataBlob::decodeChecked(
        std::span<const std::uint8_t>(rawArchive.data(), rawArchive.size()),
        archiveSize, maxCaptureBytes);
    if (!captured) {
        Async::Error err;
        err.kind = Async::ErrorKind::MalformedData;
        err.code = Async::errorKindCode(err.kind);
        err.operation = "project_local_file";
        err.resourceKind = "metadata_capture";
        err.message = "Invalid local file capture";
        throw AsyncStoreRejection(std::move(err));
    }
    return MetadataBlob::summarizeCaptured(*captured, {}).rating0To100;
}

namespace {

namespace musicdata = muzaiten::musicdata;
using musicdata::Value;
using musicdata::member;
using musicdata::textMember;

const Value *editionField(const LocalEdition &edition, std::string_view name)
{
    // A concrete held edition supplies its own layout and credits. Where the
    // body has no value, use the installation-trusted metadata projection.
    if (const auto *held = member(edition.layout, name); held && !std::holds_alternative<std::monostate>(held->data))
        return held;
    const auto found = std::ranges::find(edition.metadata.fields, name, &MetadataField::name);
    return found == edition.metadata.fields.end() || !found->conflicts.empty() ? nullptr : &found->value;
}

int slotPosition(const Value &body)
{
    const auto *position = musicdata::get<std::uint64_t>(member(body, "position"));
    return position && std::in_range<int>(*position) ? static_cast<int>(*position) : 0;
}

struct BrowseCreditEntry {
    std::string id;
    std::string canonical;
    std::string name;
};

struct BrowseCredits {
    std::string label;
    std::vector<std::string> ids;
    std::vector<std::string> canonical;
    std::vector<BrowseCreditEntry> entries;
};

constexpr std::ptrdiff_t allocationOverhead = static_cast<std::ptrdiff_t>(2 * sizeof(void *));
constexpr std::ptrdiff_t mapNodeOverhead = static_cast<std::ptrdiff_t>(4 * sizeof(void *) + sizeof(std::string));

std::ptrdiff_t textBytes(const std::string &value)
{
    return value.capacity() > 15
        ? allocationOverhead + static_cast<std::ptrdiff_t>(value.capacity() + 1)
        : 0;
}

std::ptrdiff_t blobBytes(const std::vector<std::uint8_t> &value)
{
    return value.capacity()
        ? allocationOverhead + static_cast<std::ptrdiff_t>(value.capacity())
        : 0;
}

std::ptrdiff_t textBytes(const std::vector<std::string> &values)
{
    std::ptrdiff_t bytes = values.capacity()
        ? allocationOverhead + static_cast<std::ptrdiff_t>(values.capacity() * sizeof(std::string))
        : 0;
    for (const auto &value : values) bytes += textBytes(value);
    return bytes;
}

struct ArtistAliasLookup {
    LocalArtistAliases preloaded;
    muzaiten::native::LruCache<std::string, std::string> fallback;

    ArtistAliasLookup(CoreStore &core, std::ptrdiff_t budget, const std::function<bool()> &cancelled)
        : preloaded(requireRead(core.localArtistAliases(static_cast<std::size_t>(budget), cancelled))),
          fallback(preloaded.complete ? 0u : static_cast<std::size_t>(std::max<std::ptrdiff_t>(0, budget))) {}

    std::string canonical(std::string_view nativeId, const std::string &id, CoreStore &core)
    {
        if (preloaded.complete && nativeId.starts_with("artist_")) {
            const auto found = preloaded.canonical.find(nativeId);
            return found == preloaded.canonical.end() ? id : found->second;
        }
        if (const auto *cached = fallback.object(id)) return *cached;
        auto resolved = requireRead(core.localArtistCanonical(nativeId));
        if (resolved == id) resolved = id;
        const auto cost = static_cast<std::size_t>(
            mapNodeOverhead + static_cast<std::ptrdiff_t>(sizeof(std::string)) + textBytes(id) + textBytes(resolved));
        fallback.insert(id, resolved, cost);
        return resolved;
    }
};

BrowseCredits browseCredits(const Value *value, CoreStore &core, ArtistAliasLookup &aliases)
{
    BrowseCredits result;
    std::string join;
    for (const auto &credit : musicdata::items(value)) {
        const auto nativeId = textMember(credit, "artist");
        const std::string id(nativeId);
        std::string name(textMember(credit, "name"));
        if (id.empty()) continue;
        if (name.empty()) {
            const auto held = requireRead(core.find(nativeId));
            if (held) name = std::string(textMember(musicdata::decodeRecord(held->body), "name"));
        }
        auto canonical = aliases.canonical(nativeId, id, core);
        const std::string storedId = canonical == id ? canonical : id;
        result.ids.push_back(storedId);
        result.canonical.push_back(canonical);
        result.entries.push_back({storedId, std::move(canonical), name});
        result.label += join + name;
        const auto *separator = musicdata::get<std::string>(member(credit, "join"));
        join = separator ? *separator : std::string("; ");
    }
    return result;
}

struct EditionSummary {
    struct Slot {
        std::string id;
        int medium = 0, position = 0;
        std::string title;
    };

    std::string title, released, originalReleased;
    BrowseCredits credits;
    std::vector<Slot> layout;
};

std::string browseText(const Value *field)
{
    const auto *text = musicdata::get<std::string>(field);
    return text ? *text : std::string{};
}

struct BrowseBudget {
    std::ptrdiff_t totalLimit = 128 * 1024 * 1024;
    std::ptrdiff_t cacheOverhead = 0;
    std::ptrdiff_t indexLimit = 0;
    std::ptrdiff_t spent = 0;

    void spend(std::ptrdiff_t bytes)
    {
        spent += bytes;
        if (spent > indexLimit) {
            Async::Error err;
            err.kind = Async::ErrorKind::BudgetRefused;
            err.code = Async::errorKindCode(err.kind);
            err.operation = "browse_catalogue";
            err.resourceKind = "memory";
            err.unit = "bytes";
            err.budget = static_cast<std::int64_t>(totalLimit);
            err.observed = static_cast<std::int64_t>(spent + cacheOverhead);
            err.message = "The local catalogue exceeds the browse memory limit";
            throw AsyncStoreRejection(std::move(err));
        }
    }
};

EditionSummary summarizeLayoutSlot(const Value &layout, std::string_view targetSlot, CoreStore &core,
    ArtistAliasLookup &aliases, EditionSummary::Slot &slotOut, const std::function<bool()> &cancelled)
{
    const auto field = [&](std::string_view name) -> const Value * {
        const auto *held = member(layout, name);
        return held && !std::holds_alternative<std::monostate>(held->data) ? held : nullptr;
    };
    EditionSummary summary;
    summary.title = browseText(field("title"));
    summary.released = browseText(field("released"));
    summary.originalReleased = browseText(field("original_released"));
    summary.credits = browseCredits(field("credits"), core, aliases);
    for (const auto &medium : musicdata::items(member(layout, "media"))) {
        const int medPos = slotPosition(medium);
        for (const auto &track : musicdata::items(member(medium, "tracks"))) {
            if (cancelled()) return {};
            const auto trackId = textMember(track, "id");
            if (trackId == targetSlot) {
                slotOut = {std::string(trackId), medPos, slotPosition(track), std::string(textMember(track, "title"))};
                return summary;
            }
        }
    }
    return summary;
}

EditionSummary summarizeEdition(CoreStore &core, std::string_view release, ArtistAliasLookup &aliases,
    const std::function<bool()> &cancelled)
{
    const auto edition = requireRead(core.localEdition(release, {{}, cancelled}));
    EditionSummary summary;
    summary.title = browseText(editionField(edition, "title"));
    summary.released = browseText(editionField(edition, "released"));
    summary.originalReleased = browseText(editionField(edition, "original_released"));
    summary.credits = browseCredits(editionField(edition, "credits"), core, aliases);
    for (const auto &medium : musicdata::items(member(edition.layout, "media"))) {
        for (const auto &track : musicdata::items(member(medium, "tracks"))) {
            if (cancelled()) return {};
            summary.layout.push_back({std::string(textMember(track, "id")), slotPosition(medium), slotPosition(track),
                std::string(textMember(track, "title"))});
        }
    }
    std::ranges::sort(summary.layout, {}, &EditionSummary::Slot::id);
    return summary;
}

std::ptrdiff_t editionBytes(const std::string &id, const EditionSummary &edition)
{
    std::ptrdiff_t bytes = mapNodeOverhead + static_cast<std::ptrdiff_t>(sizeof(EditionSummary))
        + textBytes(id) + textBytes(edition.title)
        + textBytes(edition.released) + textBytes(edition.originalReleased) + textBytes(edition.credits.label)
        + textBytes(edition.credits.ids) + textBytes(edition.credits.canonical)
        + static_cast<std::ptrdiff_t>(edition.credits.entries.capacity() * sizeof(BrowseCreditEntry))
        + static_cast<std::ptrdiff_t>(edition.layout.capacity() * sizeof(EditionSummary::Slot));
    for (const auto &entry : edition.credits.entries)
        bytes += textBytes(entry.id) + textBytes(entry.canonical) + textBytes(entry.name);
    for (const auto &slot : edition.layout)
        bytes += textBytes(slot.id) + textBytes(slot.title);
    return bytes;
}

std::string foldBrowseLabel(std::string_view text)
{
    return muzaiten::native::caseFold(muzaiten::native::simplified(text));
}

std::string extractYear(std::string_view date)
{
    const std::string trimmed = muzaiten::native::trimUnicode(date);
    if (trimmed.size() < 4) return {};
    for (int i = 0; i < 4; ++i) {
        const char c = trimmed[static_cast<std::size_t>(i)];
        if (c < '0' || c > '9') return {};
    }
    const std::string year = trimmed.substr(0, 4);
    return year == "0000" ? std::string{} : year;
}

// The folder that holds a whole album. "Album/CD2" and "Album (Disc 2)" are the
// second disc of Album, but only when the tags give the song the same disc
// number. Without that number the songs of both discs would mix.
std::string albumFolder(const std::string &dir, int disc)
{
    if (disc <= 0) return dir;
    const std::size_t slash = dir.rfind('/');
    const std::size_t name = slash == std::string::npos ? 0 : slash + 1;
    const std::string lower = muzaiten::native::toLowerAscii(std::string_view(dir).substr(name));
    const auto isLetter = [](char c) { return (c >= 'a' && c <= 'z') || static_cast<unsigned char>(c) >= 0x80u; };
    const auto isDigit = [](char c) { return c >= '0' && c <= '9'; };
    for (const std::string_view word : {"disc", "disk", "cd"}) {
        for (std::size_t at = lower.find(word); at != std::string::npos; at = lower.find(word, at + 1)) {
            if (at > 0 && (isLetter(lower[at - 1]) || isDigit(lower[at - 1]))) continue;
            std::size_t digit = at + word.size();
            while (digit < lower.size() && std::string_view(" _-.").contains(lower[digit])) ++digit;
            int number = 0;
            const std::size_t digits = digit;
            for (; digit < lower.size() && isDigit(lower[digit]) && digit - digits < 3; ++digit) number = number * 10 + (lower[digit] - '0');
            if (digit == digits || number != disc) continue;
            std::size_t end = name + at;
            while (end > name && std::string_view(" _-.,([").contains(dir[end - 1])) --end;
            // A folder that is only the disc belongs to the folder around it.
            if (end == name && slash != std::string::npos && slash > 0) return dir.substr(0, slash);
            return end == name ? dir : dir.substr(0, end);
        }
    }
    return dir;
}

// Whether one credit is the other with guests added, such as "A feat. B".
bool addsGuests(std::string_view longer, std::string_view lead)
{
    if (!longer.starts_with(lead)) return false;
    const std::string_view rest = longer.substr(lead.size());
    static constexpr std::string_view additions[] = {" feat", " ft.", " ft ", " (feat", " [feat", " (ft", " with ",
                                                     " (with ", " & ", " and ", " x ", " vs", ", ", "; ", " / "};
    return rest.empty() || std::ranges::any_of(additions, [&](std::string_view word) { return rest.starts_with(word); });
}

struct SidebarGroup {
    std::string key;
    std::string name;
    std::string detail;
};

template<class Fold>
std::vector<SidebarGroup> splitCreditGroups(const BrowseCredits &credits, bool foldUnaliased, const std::string &dir, Fold &&fold)
{
    std::vector<SidebarGroup> groups;
    if (credits.entries.empty()) {
        groups.push_back({"core-unknown-artist", "Unknown artist", {}});
        return groups;
    }
    std::unordered_set<std::string> seen;
    groups.reserve(credits.entries.size());
    for (const auto &entry : credits.entries) {
        const std::string folded = foldUnaliased && entry.id == entry.canonical ? fold(entry.name) : std::string{};
        const std::string key = !folded.empty()
            ? "core-obs-artist/" + folded
            : "core-artist/" + entry.canonical;
        if (credits.entries.size() > 1) {
            if (!seen.insert(key).second) continue;
        }
        std::string detail = dir;
        if (!entry.id.empty()) {
            detail.push_back('\n');
            detail.append(entry.id);
        }
        groups.push_back({key, entry.name.empty() ? std::string("Unknown artist") : entry.name, std::move(detail)});
    }
    return groups;
}

template<class Fold>
std::vector<SidebarGroup> combinedCreditGroups(const BrowseCredits &credits, bool foldUnaliased, const std::string &dir, Fold &&fold)
{
    if (credits.canonical.empty())
        return {{"core-unknown-artist", "Unknown artist", {}}};
    const std::string folded = foldUnaliased && credits.ids == credits.canonical ? fold(credits.label) : std::string{};
    const std::string key = !folded.empty()
        ? "core-obs-artist/" + folded
        : "core-artist/" + joinStrings(credits.canonical, "/");
    std::string detail = dir;
    if (!credits.ids.empty()) {
        detail.push_back('\n');
        detail.append(joinStrings(credits.ids, ", "));
    }
    return {{key, credits.label.empty() ? std::string("Unknown artist") : credits.label, std::move(detail)}};
}

bool sameCborValue(const Value &a, const Value &b)
{
    if (a.data.index() != b.data.index()) return false;
    return std::visit([&](const auto &lhs) -> bool {
        using T = std::decay_t<decltype(lhs)>;
        const auto &rhs = std::get<T>(b.data);
        if constexpr (std::is_same_v<T, std::monostate>) {
            return true;
        } else if constexpr (std::is_same_v<T, musicdata::Negative>) {
            return lhs.argument == rhs.argument;
        } else if constexpr (std::is_same_v<T, Value::Array>) {
            if (lhs.size() != rhs.size()) return false;
            for (std::size_t i = 0; i < lhs.size(); ++i)
                if (!sameCborValue(lhs[i], rhs[i])) return false;
            return true;
        } else if constexpr (std::is_same_v<T, Value::Map>) {
            if (lhs.size() != rhs.size()) return false;
            for (std::size_t i = 0; i < lhs.size(); ++i)
                if (!sameCborValue(lhs[i].first, rhs[i].first) || !sameCborValue(lhs[i].second, rhs[i].second))
                    return false;
            return true;
        } else if constexpr (std::is_same_v<T, musicdata::Tag>) {
            return lhs.number == rhs.number && static_cast<bool>(lhs.item) == static_cast<bool>(rhs.item)
                && (!lhs.item || sameCborValue(*lhs.item, *rhs.item));
        } else {
            return lhs == rhs;
        }
    }, a.data);
}

bool sameOptionalCborValue(const Value *a, const Value *b)
{
    if (a == b) return true;
    if (!a || !b) return false;
    return sameCborValue(*a, *b);
}

// Artist and album coordinates are shared. Reconstruct the identity
// for sources selected by a track or search read.
enum EvidenceField : std::uint8_t {
    AlbumRelease = 1,
    CommonAlbumArtists = 2,
    ObservedRecording = 4,
    OriginalRecording = 8
};

void writeUtf8Id(muzaiten::native::BinaryWriter &out, std::string_view id)
{
    out.writeBe32(static_cast<std::uint32_t>(id.size()));
    out.writeBytes(id.data(), id.size());
}

void writeUtf8Ids(muzaiten::native::BinaryWriter &out, const std::vector<std::string> &ids)
{
    out.writeBe32(static_cast<std::uint32_t>(ids.size()));
    for (const auto &id : ids) writeUtf8Id(out, id);
}

std::vector<std::uint8_t> packBrowseEvidence(const LocalCatalogueIdentity &identity, const BrowseAlbum &album, const SourceBinding *binding)
{
    std::uint8_t shared = 0;
    if (identity.release == album.display.browseId) shared |= AlbumRelease;
    if (identity.albumArtists == album.commonAlbumArtists) shared |= CommonAlbumArtists;
    if (identity.recording == identity.observedRecording) shared |= ObservedRecording;
    if (identity.canonicalRecording == identity.recording) shared |= OriginalRecording;
    muzaiten::native::BinaryWriter out;
    out.writeU8(shared);
    writeUtf8Id(out, identity.observedRecording);
    if (!(shared & AlbumRelease)) writeUtf8Id(out, identity.release);
    if (!(shared & CommonAlbumArtists)) writeUtf8Ids(out, identity.albumArtists);
    if (!(shared & ObservedRecording)) writeUtf8Id(out, identity.recording);
    if (!(shared & OriginalRecording)) writeUtf8Id(out, identity.canonicalRecording);
    if (binding) {
        writeUtf8Ids(out, binding->links);
        writeUtf8Ids(out, binding->playsRecording);
    } else {
        out.writeBe32(0);
        out.writeBe32(0);
    }
    return out.bytes();
}

std::string_view readUtf8View(muzaiten::native::BinaryReader &stream)
{
    std::uint32_t len = 0;
    std::span<const std::uint8_t> bytes;
    if (!stream.readBe32(len) || !stream.readBytes(len, bytes)) return {};
    return std::string_view(reinterpret_cast<const char *>(bytes.data()), bytes.size());
}

std::string readId(muzaiten::native::BinaryReader &stream)
{
    return std::string(readUtf8View(stream));
}

std::vector<std::string> readIds(muzaiten::native::BinaryReader &stream)
{
    std::uint32_t count = 0;
    if (!stream.readBe32(count)) return {};
    std::vector<std::string> result;
    result.reserve(count);
    for (std::uint32_t i = 0; i < count; ++i) result.push_back(readId(stream));
    return result;
}

void skipId(muzaiten::native::BinaryReader &stream)
{
    std::uint32_t len = 0;
    if (stream.readBe32(len)) (void)stream.skip(len);
}

void skipIds(muzaiten::native::BinaryReader &stream)
{
    std::uint32_t count = 0;
    if (!stream.readBe32(count)) return;
    for (std::uint32_t i = 0; i < count; ++i) skipId(stream);
}

} // namespace

LocalCatalogueIdentity BrowseAlbum::identity(const BrowseFile &source) const
{
    muzaiten::native::BinaryReader in(source.evidence.data(), source.evidence.size());
    std::uint8_t shared = 0;
    (void)in.readU8(shared);
    LocalCatalogueIdentity result;
    result.artistKey = artistKey;
    result.albumKey = display.browseId;
    result.slot = source.slot;
    result.observedRecording = readId(in);
    result.release = shared & AlbumRelease ? display.browseId : readId(in);
    result.albumArtists = shared & CommonAlbumArtists ? commonAlbumArtists : readIds(in);
    result.recording = shared & ObservedRecording ? result.observedRecording : readId(in);
    result.canonicalRecording = shared & OriginalRecording ? result.recording : readId(in);
    result.sourceLinks = readIds(in);
    result.playLinks = readIds(in);
    return result;
}

std::string BrowseAlbum::recordingId(const BrowseFile &source) const
{
    muzaiten::native::BinaryReader in(source.evidence.data(), source.evidence.size());
    std::uint8_t shared = 0;
    (void)in.readU8(shared);
    const auto observed = readUtf8View(in);
    if (shared & ObservedRecording) return std::string(observed);
    if (!(shared & AlbumRelease)) skipId(in);
    if (!(shared & CommonAlbumArtists)) skipIds(in);
    return std::string(readUtf8View(in));
}

BrowseIndex makeBrowseIndex(CoreStore &core, LocalCatalogueRevision revision,
    std::optional<std::vector<std::string>> roots, bool showPlaceholders, const std::function<bool()> &cancelled,
    std::ptrdiff_t browseBudgetBytes, BrowseGroupMode groupMode)
{
    BrowseIndex result{std::move(revision), std::move(roots), showPlaceholders, groupMode, {}, {}};
    constexpr std::ptrdiff_t defaultCreditCacheBytes = 2 * 1024 * 1024;
    constexpr std::ptrdiff_t defaultEditionCacheBytes = 8 * 1024 * 1024;
    const std::ptrdiff_t totalBudget = std::max<std::ptrdiff_t>(0, browseBudgetBytes);
    std::ptrdiff_t creditCacheBytes = defaultCreditCacheBytes;
    std::ptrdiff_t editionCacheBytes = defaultEditionCacheBytes;
    std::ptrdiff_t indexLimit = totalBudget - creditCacheBytes - editionCacheBytes;
    if (indexLimit < 0) {
        creditCacheBytes = std::min<std::ptrdiff_t>(defaultCreditCacheBytes, totalBudget / 8);
        editionCacheBytes = std::min<std::ptrdiff_t>(defaultEditionCacheBytes, totalBudget / 4);
        indexLimit = std::max<std::ptrdiff_t>(0, totalBudget - creditCacheBytes - editionCacheBytes);
    }
    ArtistAliasLookup aliases(core, std::max<std::ptrdiff_t>(1, creditCacheBytes), cancelled);
    if (cancelled()) return {};
    muzaiten::native::LruCache<std::string, EditionSummary> editions(static_cast<std::size_t>(std::max<std::ptrdiff_t>(1, editionCacheBytes)));
    BrowseBudget budget{totalBudget, creditCacheBytes + editionCacheBytes, indexLimit, 0};
    const bool trackFiltered = groupMode == BrowseGroupMode::TrackArtist
        || groupMode == BrowseGroupMode::Genre
        || groupMode == BrowseGroupMode::Year
        || groupMode == BrowseGroupMode::Composer;
    LocalCatalogueReadOptions readOptions;
    readOptions.includeRecordingFields = groupMode == BrowseGroupMode::TrackArtist
        || groupMode == BrowseGroupMode::Genre
        || groupMode == BrowseGroupMode::Composer;
    readOptions.includeWorkFields = groupMode == BrowseGroupMode::Composer;
    std::unordered_map<std::string, std::unordered_map<std::string, std::vector<std::size_t>>> pendingFilteredSources;
    std::unordered_map<std::string, std::string> foldedLabelCache;
    const auto cachedFold = [&](const std::string &label) -> std::string {
        if (label.empty()) return {};
        const auto it = foldedLabelCache.find(label);
        if (it != foldedLabelCache.end()) return it->second;
        const std::string folded = foldBrowseLabel(label);
        foldedLabelCache.emplace(label, folded);
        return folded;
    };
    std::string prevObsDir, prevObsTitle, prevObsArtist, prevObsAlbumKey;
    Value prevObsReleaseFields;
    bool hasPrevObs = false;
    struct OpenCredit {
        std::string folded, label;
        std::vector<SidebarGroup> groups;
    };
    std::unordered_map<std::string, std::vector<OpenCredit>> openAlbums;
    const auto listUnder = [&](const SidebarGroup &group, const std::string &albumKey) {
        auto &artist = result.artists[group.key];
        if (artist.display.browseId.empty()) {
            artist.display.browseId = group.key;
            artist.display.name = group.name;
            artist.display.browseDetail = group.detail;
            budget.spend(mapNodeOverhead + static_cast<std::ptrdiff_t>(sizeof(BrowseArtist))
                + textBytes(artist.display.browseId) + textBytes(artist.display.name) + textBytes(artist.display.browseDetail));
        }
        if (!artist.albums.contains(albumKey)) {
            artist.albums.emplace(albumKey, std::vector<std::size_t>{});
            budget.spend(mapNodeOverhead + textBytes(albumKey));
        }
    };
    muzaiten::native::BinaryWriter obsCoordsBuf(512);
    requireRead(core.visitLocalCatalogue(result.roots, [&](LocalCatalogueFile file) {
        if (!showPlaceholders && file.observedRecording.empty()) return;
        const auto path = representablePath(file.path);
        if (path.empty()) return;
        const std::string &fileId = file.file;
        const std::string &observedRecording = file.observedRecording;
        const std::string &observedRelease = file.observedRelease;
        const std::size_t lastSlash = path.rfind('/');
        const std::string dir = lastSlash != std::string::npos && lastSlash > 0
            ? path.substr(0, lastSlash)
            : (lastSlash == 0 ? std::string("/") : std::string{});
        budget.spend(textBytes(path) + textBytes(fileId));
        bool hasEdition = false;
        std::string nextObsDir, nextObsTitle, nextObsArtist, nextObsAlbumKey;
        bool updatePrevObs = false;
        const auto add = [&](const LocalCatalogueFile::Membership *membership) {
            LocalCatalogueIdentity identity;
            identity.observedRecording = observedRecording;
            identity.recording = observedRecording;
            const EditionSummary *edition = nullptr;
            std::optional<EditionSummary> openedEdition;
            EditionSummary::Slot slot;
            if (membership) {
                const auto &source = membership->source;
                if (membership->recording != file.observedRecording)
                    identity.recording = membership->recording;
                if (membership->canonicalRecording == membership->recording)
                    identity.canonicalRecording = identity.recording;
                else if (membership->canonicalRecording == file.observedRecording)
                    identity.canonicalRecording = observedRecording;
                else
                    identity.canonicalRecording = membership->canonicalRecording;
                if (source.release) {
                    const bool isObserved = *source.release == file.observedRelease;
                    identity.release = isObserved ? observedRelease : *source.release;
                    identity.slot = source.target;
                    // A self-witnessed single-file layout is consumed here.
                    // The cache serves editions shared by multiple placements.
                    const bool reusable = !file.scannerEdition || !isObserved;
                    if (reusable) edition = editions.object(identity.release);
                    if (!edition) {
                        if (!reusable && !std::holds_alternative<std::monostate>(file.observedReleaseLayout.data)) {
                            openedEdition.emplace(summarizeLayoutSlot(file.observedReleaseLayout, source.target,
                                core, aliases, slot, cancelled));
                            if (cancelled()) return;
                            edition = &*openedEdition;
                        } else {
                            openedEdition.emplace(summarizeEdition(core, *source.release, aliases, cancelled));
                            if (cancelled()) return;
                            edition = &*openedEdition;
                            if (reusable) {
                                const auto cost = static_cast<std::size_t>(editionBytes(identity.release, *edition));
                                if (cost <= editions.maxCost()) {
                                    if (editions.insert(identity.release, std::move(*openedEdition), cost)) {
                                        edition = editions.object(identity.release);
                                    }
                                }
                            }
                            const auto heldSlot = std::ranges::lower_bound(edition->layout, identity.slot, {}, &EditionSummary::Slot::id);
                            if (heldSlot != edition->layout.cend() && heldSlot->id == identity.slot) slot = *heldSlot;
                        }
                    } else {
                        const auto heldSlot = std::ranges::lower_bound(edition->layout, identity.slot, {}, &EditionSummary::Slot::id);
                        if (heldSlot != edition->layout.cend() && heldSlot->id == identity.slot) slot = *heldSlot;
                    }
                }
            }
            if (!edition) identity.release = observedRelease;
            const bool sameObservation = identity.release == observedRelease;
            const auto releaseField = [&](std::string_view name) -> const Value * {
                return sameObservation ? member(file.releaseFields, name) : nullptr;
            };
            auto credits = edition ? edition->credits : BrowseCredits{};
            if (credits.ids.empty()) credits = browseCredits(releaseField("credits"), core, aliases);
            identity.albumArtists = credits.ids;
            const bool taggedAlbumArtist = !credits.ids.empty();
            if (!taggedAlbumArtist && sameObservation)
                credits = browseCredits(member(file.performerFields, "credits"), core, aliases);
            const auto artistLabel = cachedFold(credits.label);
            const bool scannerObservation = sameObservation && (!edition || file.scannerEdition);
            const auto albumArtistGroups = splitCreditGroups(credits, scannerObservation, dir, cachedFold);
            identity.artistKey = albumArtistGroups.front().key;
            identity.albumKey = edition ? identity.release : "core-file-album/" + fileId;
            const auto observedTitle = browseText(releaseField("title"));
            // Songs without an album artist share the album all the same. Whose
            // album it is shows only after all of them have been read.
            const bool openArtist = scannerObservation && !taggedAlbumArtist && !observedTitle.empty();
            if (scannerObservation) {
                // Dates, labels and the like often differ between the songs of
                // one album. An identifier of the release is what tells two
                // editions in one folder apart.
                const std::string folder = albumFolder(dir, slot.medium);
                const std::string keyArtist = openArtist ? std::string("\x1F") : artistLabel;
                const auto *identifiers = releaseField("identifiers");
                const bool sameAsPrev = hasPrevObs && folder == prevObsDir && observedTitle == prevObsTitle
                    && keyArtist == prevObsArtist
                    && sameOptionalCborValue(identifiers, member(prevObsReleaseFields, "identifiers"));
                if (sameAsPrev) {
                    identity.albumKey = prevObsAlbumKey;
                } else {
                    obsCoordsBuf.clear();
                    writeUtf8Id(obsCoordsBuf, folder);
                    writeUtf8Id(obsCoordsBuf, observedTitle);
                    writeUtf8Id(obsCoordsBuf, keyArtist);
                    if (identifiers) {
                        const auto encoded = musicdata::encodeRecord(*identifiers);
                        obsCoordsBuf.writeBe32(static_cast<std::uint32_t>(encoded.size()));
                        obsCoordsBuf.writeBytes(encoded);
                    } else {
                        obsCoordsBuf.writeBe32(0xFFFFFFFFu);
                    }
                    identity.albumKey = "core-obs-album/" + muzaiten::native::sha256Hex(obsCoordsBuf.bytes());
                    nextObsDir = folder;
                    nextObsTitle = observedTitle;
                    nextObsArtist = keyArtist;
                    nextObsAlbumKey = identity.albumKey;
                    updatePrevObs = true;
                }
            }

            std::vector<SidebarGroup> groups;
            switch (groupMode) {
            case BrowseGroupMode::AlbumArtist:
                groups = albumArtistGroups;
                break;
            case BrowseGroupMode::AlbumArtistCombined:
                groups = combinedCreditGroups(credits, scannerObservation, dir, cachedFold);
                break;
            case BrowseGroupMode::TrackArtist: {
                auto performers = browseCredits(member(file.performerFields, "credits"), core, aliases);
                if (performers.entries.empty()) performers = credits;
                groups = splitCreditGroups(performers, true, dir, cachedFold);
                break;
            }
            case BrowseGroupMode::Genre: {
                std::unordered_set<std::string> seen;
                const auto collectGenres = [&](const Value *list) {
                    for (const auto &item : musicdata::items(list)) {
                        const std::string name = muzaiten::native::trimUnicode(musicdata::asText(item));
                        const std::string folded = cachedFold(name);
                        if (folded.empty() || !seen.insert(folded).second) continue;
                        groups.push_back({"core-genre/" + folded, name, {}});
                    }
                };
                collectGenres(member(file.performerFields, "genres"));
                collectGenres(releaseField("genres"));
                if (groups.empty())
                    groups.push_back({"core-unknown-genre", "Unknown genre", {}});
                break;
            }
            case BrowseGroupMode::Year: {
                const std::string originalReleased = edition && !edition->originalReleased.empty()
                    ? edition->originalReleased : browseText(releaseField("original_released"));
                const std::string released = edition && !edition->released.empty()
                    ? edition->released : browseText(releaseField("released"));
                std::string year = extractYear(originalReleased);
                if (year.empty()) year = extractYear(released);
                if (year.empty())
                    groups.push_back({"core-unknown-year", "Unknown year", {}});
                else
                    groups.push_back({"core-year/" + year, year, {}});
                break;
            }
            case BrowseGroupMode::Composer: {
                std::unordered_set<std::string> seen;
                const auto collectComposers = [&](const Value *contributors) {
                    for (const auto &entry : musicdata::items(contributors)) {
                        const std::string name = muzaiten::native::trimUnicode(textMember(entry, "name"));
                        if (name.empty()) continue;
                        bool isComposer = false;
                        for (const auto &role : musicdata::items(member(entry, "roles"))) {
                            if (textMember(role, "role") == "composer") {
                                isComposer = true;
                                break;
                            }
                        }
                        if (!isComposer) continue;
                        const std::string folded = cachedFold(name);
                        if (folded.empty() || !seen.insert(folded).second) continue;
                        groups.push_back({"core-composer/" + folded, name, {}});
                    }
                };
                collectComposers(member(file.workFields, "contributors"));
                collectComposers(member(file.performerFields, "contributors"));
                for (const auto &raw : file.tagComposers) {
                    const std::string name = muzaiten::native::trimUnicode(raw);
                    const std::string folded = cachedFold(name);
                    if (folded.empty() || !seen.insert(folded).second) continue;
                    groups.push_back({"core-composer/" + folded, name, {}});
                }
                if (groups.empty())
                    groups.push_back({"core-unknown-composer", "Unknown composer", {}});
                break;
            }
            }

            auto &album = result.albums[identity.albumKey];
            if (album.display.browseId.empty()) {
                album.display.browseId = identity.albumKey;
                album.artistKey = identity.artistKey;
                album.display.albumArtistName = credits.label.empty() ? std::string("Unknown artist") : credits.label;
                album.display.title = edition && !edition->title.empty() ? edition->title : browseText(releaseField("title"));
                if (album.display.title.empty()) album.display.title = "Unknown release";
                album.display.date = edition && !edition->released.empty() ? edition->released : browseText(releaseField("released"));
                album.display.originalDate = edition && !edition->originalReleased.empty()
                    ? edition->originalReleased : browseText(releaseField("original_released"));
                album.display.representativeDir = dir;
                album.display.browseDetail = edition ? dir + '\n' + identity.release
                                                     : (scannerObservation ? dir : "File observation: " + path);
                album.commonAlbumArtists = identity.albumArtists;
                budget.spend(mapNodeOverhead + static_cast<std::ptrdiff_t>(sizeof(BrowseAlbum))
                    + textBytes(album.display.browseId)
                    + textBytes(album.artistKey) + textBytes(album.display.albumArtistName)
                    + textBytes(album.display.title) + textBytes(album.display.date) + textBytes(album.display.originalDate)
                    + textBytes(album.display.representativeDir) + textBytes(album.display.browseDetail)
                    + textBytes(album.commonAlbumArtists));
            } else if (scannerObservation) {
                // Songs may carry dates of their own. The album came out no earlier than its last song.
                album.display.date = std::max(album.display.date, browseText(releaseField("released")));
                album.display.originalDate = std::max(album.display.originalDate, browseText(releaseField("original_released")));
            }
            if (openArtist) {
                auto &open = openAlbums[identity.albumKey];
                const bool known = std::ranges::any_of(open, [&](const OpenCredit &credit) { return credit.folded == artistLabel; });
                if (!known) {
                    open.push_back({artistLabel, credits.label, groupMode == BrowseGroupMode::AlbumArtist
                        || groupMode == BrowseGroupMode::AlbumArtistCombined ? groups : std::vector<SidebarGroup>{}});
                    budget.spend(static_cast<std::ptrdiff_t>(sizeof(OpenCredit)) + textBytes(artistLabel) + textBytes(credits.label));
                }
                if (groupMode == BrowseGroupMode::AlbumArtist || groupMode == BrowseGroupMode::AlbumArtistCombined) groups.clear();
            }
            std::string slotId = identity.slot;
            auto evidence = packBrowseEvidence(identity, album, membership ? &membership->source : nullptr);
            budget.spend(textBytes(slotId) + textBytes(slot.title) + blobBytes(evidence));
            album.display.addedMtime = std::max(album.display.addedMtime, static_cast<std::int64_t>(file.modified));
            const auto capacity = album.sources.capacity();
            const std::size_t sourceOrdinal = album.sources.size();
            album.sources.push_back({path, fileId, std::move(slotId), file.placementVersion, slot.medium, slot.position,
                std::move(slot.title), std::move(evidence)});
            budget.spend(static_cast<std::ptrdiff_t>((album.sources.capacity() - capacity) * sizeof(BrowseFile))
                + (capacity == 0 ? allocationOverhead : 0));

            for (const auto &group : groups) {
                listUnder(group, identity.albumKey);
                if (trackFiltered) {
                    pendingFilteredSources[identity.albumKey][group.key].push_back(sourceOrdinal);
                }
            }
        };
        std::vector<const LocalCatalogueFile::Membership *> slotsById;
        slotsById.reserve(file.memberships.size());
        for (const auto &membership : file.memberships) {
            if (membership.source.release) slotsById.push_back(&membership);
        }
        const auto target = [](const auto *membership) -> const std::string & { return membership->source.target; };
        std::ranges::sort(slotsById, {}, target);
        for (auto slot = slotsById.begin(); slot != slotsById.end();) {
            const auto end = std::find_if(std::next(slot), slotsById.end(), [&](const auto *membership) {
                return target(membership) != target(*slot);
            });
            if (end == std::next(slot)) {
                hasEdition = true;
                add(*slot);
            }
            slot = end;
        }
        if (!hasEdition) {
            // Recording-only evidence stays scoped to this file. Competing
            // accepted recordings cannot pick a shared release or recording.
            add(file.memberships.size() == 1 && !file.memberships.front().source.release
                ? &file.memberships.front() : nullptr);
        }
        if (updatePrevObs) {
            prevObsDir = std::move(nextObsDir);
            prevObsTitle = std::move(nextObsTitle);
            prevObsArtist = std::move(nextObsArtist);
            prevObsAlbumKey = std::move(nextObsAlbumKey);
            prevObsReleaseFields = std::move(file.releaseFields);
            hasPrevObs = true;
        }
    }, cancelled, readOptions));
    if (cancelled()) return {};
    for (const auto &[albumKey, credits] : openAlbums) {
        auto &album = result.albums.at(albumKey);
        // The album of A when every song is by A, some of them with guests.
        const auto lead = std::ranges::min_element(credits, {}, [](const OpenCredit &credit) { return credit.folded.size(); });
        if (std::ranges::all_of(credits, [&](const OpenCredit &credit) { return addsGuests(credit.folded, lead->folded); })) {
            album.display.albumArtistName = lead->label.empty() ? std::string("Unknown artist") : lead->label;
            if (!lead->groups.empty()) album.artistKey = lead->groups.front().key;
            for (const auto &group : lead->groups) listUnder(group, albumKey);
            continue;
        }
        const SidebarGroup various{"core-various-artists", "Various Artists", {}};
        album.display.albumArtistName = various.name;
        album.artistKey = various.key;
        if (groupMode == BrowseGroupMode::AlbumArtist || groupMode == BrowseGroupMode::AlbumArtistCombined)
            listUnder(various, albumKey);
    }
    for (auto &[albumKey, album] : result.albums) {
        if (cancelled()) return {};
        const auto count = album.sources.size();
        if (count == 1) {
            album.display.trackCount = 1;
            continue;
        }
        std::vector<std::size_t> order(count);
        for (std::size_t i = 0; i < count; ++i) order[i] = i;
        std::ranges::sort(order, [&](std::size_t ia, std::size_t ib) {
            const auto &a = album.sources[ia];
            const auto &b = album.sources[ib];
            const auto placementA = std::tie(a.medium, a.position, a.path, a.file, a.slot);
            const auto placementB = std::tie(b.medium, b.position, b.path, b.file, b.slot);
            if (placementA != placementB) return placementA < placementB;
            return album.identity(a).recording < album.identity(b).recording;
        });
        std::vector<BrowseFile> sorted;
        sorted.reserve(count);
        std::vector<std::size_t> newPosition(count);
        for (std::size_t pos = 0; pos < count; ++pos) {
            newPosition[order[pos]] = pos;
            sorted.push_back(std::move(album.sources[order[pos]]));
        }
        album.sources = std::move(sorted);
        std::unordered_set<std::string> slotsSeen;
        for (const auto &source : album.sources)
            slotsSeen.insert(source.slot.empty() ? source.file : source.slot);
        album.display.trackCount = static_cast<int>(slotsSeen.size());

        if (trackFiltered) {
            const auto filteredIt = pendingFilteredSources.find(albumKey);
            if (filteredIt != pendingFilteredSources.end()) {
                for (const auto &[groupKey, ordinals] : filteredIt->second) {
                    std::vector<std::size_t> remapped;
                    remapped.reserve(ordinals.size());
                    for (const std::size_t oldOrdinal : ordinals) remapped.push_back(newPosition[oldOrdinal]);
                    std::ranges::sort(remapped);
                    remapped.erase(std::ranges::unique(remapped).begin(), remapped.end());
                    if (remapped.size() < count) {
                        auto &artist = result.artists[groupKey];
                        artist.albums[albumKey] = std::move(remapped);
                    }
                }
            }
        }
    }
    for (auto &[artistKey, artist] : result.artists) {
        if (cancelled()) return {};
        artist.display.albumCount = static_cast<int>(artist.albums.size());
    }
    return result;
}

Track projectBrowseFile(const LocalDirectoryFile &file, const BrowseFile &source, const BrowseAlbum &album)
{
    auto projected = projectLocalFile(file, source.path);
    auto &track = projected.first;
    track.localCatalogue = album.identity(source);
    track.albumArtistName = album.display.albumArtistName;
    track.albumTitle = album.display.title;
    if (!album.display.date.empty()) track.date = album.display.date;
    if (!album.display.originalDate.empty()) track.originalDate = album.display.originalDate;
    if (source.position > 0) track.trackNumber = source.position;
    if (source.medium > 0) track.discNumber = source.medium;
    if (!source.title.empty()) track.title = source.title;
    if (track.title.empty()) track.title = track.filename;
    return std::move(projected.first);
}

void applyActiveRating(Track &track, const ActiveRating &rating)
{
    if (rating.state == PersonalState::Unobserved) return;
    track.hasUserRating = rating.state == PersonalState::Set || rating.state == PersonalState::Cleared;
    track.effectiveRating0To100 = rating.score ? static_cast<int>(*rating.score) : Rating::unset;
}

void applyActivePreference(Track &track, const ActivePreference &preference)
{
    if (preference.state == PersonalState::Unobserved) {
        track.hasCorePreference = false;
        track.corePreference.clear();
        return;
    }
    track.hasCorePreference = true;
    if (preference.state == PersonalState::Set && preference.value) {
        track.corePreference = *preference.value == Preference::Like ? "like" : "dislike";
    } else {
        track.corePreference.clear();
    }
}

void applyLocalRating(const CoreStore &core, Track &track, const std::string &recording, const std::function<bool()> &cancelled)
{
    if (recording.empty()) return;
    const auto installation = requireRead(core.installation());
    const std::array subjects{recording};
    const auto ratings = requireRead(core.activeRatings(installation.listener, subjects, {}, {{}, cancelled}));
    applyActiveRating(track, ratings.front());
}

} // namespace LocalCatalogue

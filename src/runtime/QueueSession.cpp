#include "native/Log.h"
#include <cassert>
#include <charconv>
#include <cstdlib>
#include <format>
#include <map>
#include <set>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include "runtime/QueueSession.h"
#include "extensions/PublicListingRoute.h"
#include "app/LegacyConversion.h"
#include "domain/DomainCoordinator.h"
#include "extensions/CatalogueObservation.h"
#include "extensions/ServiceRouting.h"
#include "musicdata/CodecError.h"
#include "musicdata/TransformRecords.h"
#include "musicdata/ReaderRules.h"
#include "musicdata/TypeId.h"
#include "runtime/LocalCatalogue.h"
#include "runtime/PlaybackSources.h"

#include "core/Rating.h"
#include "core/ScanReadWitness.h"
#include "core/StartupTiming.h"
#include "core/MediaRef.h"
#include "db/Database.h"
#include "db/PlaylistDatabase.h"
#include "db/SettingsStore.h"
#include "player/PlayerCore.h"

#include "native/Json.h"
#include "native/Utf8.h"
#include "native/Crypto.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <tuple>
#include <type_traits>
#include <utility>

namespace {
using namespace muzaiten::domain;
using namespace muzaiten::musicdata;
using namespace muzaiten::runtime;
using muzaiten::native::Json;
namespace nj = muzaiten::native;

constexpr int kAutomaticSavedQueueLimit = 15;

int parseIntOr(std::string_view text, int fallback = 0) noexcept
{
    const auto trimmed = muzaiten::native::trim(text);
    if (trimmed.empty()) return fallback;
    int value = fallback;
    const auto [ptr, ec] = std::from_chars(trimmed.data(), trimmed.data() + trimmed.size(), value);
    return (ec == std::errc{} && ptr == trimmed.data() + trimmed.size()) ? value : fallback;
}

std::int64_t parseInt64Or(std::string_view text, std::int64_t fallback = 0) noexcept
{
    const auto trimmed = muzaiten::native::trim(text);
    if (trimmed.empty()) return fallback;
    std::int64_t value = fallback;
    const auto [ptr, ec] = std::from_chars(trimmed.data(), trimmed.data() + trimmed.size(), value);
    return (ec == std::errc{} && ptr == trimmed.data() + trimmed.size()) ? value : fallback;
}

std::uint64_t parseUint64Or(std::string_view text, std::uint64_t fallback = 0) noexcept
{
    const auto trimmed = muzaiten::native::trim(text);
    if (trimmed.empty()) return fallback;
    std::uint64_t value = fallback;
    const auto [ptr, ec] = std::from_chars(trimmed.data(), trimmed.data() + trimmed.size(), value);
    return (ec == std::errc{} && ptr == trimmed.data() + trimmed.size()) ? value : fallback;
}

template <typename Map, typename Key>
auto mapValue(const Map &m, const Key &key) -> typename Map::mapped_type
{
    const auto it = m.find(key);
    return it != m.end() ? it->second : typename Map::mapped_type{};
}

template <typename Set>
void intersectSet(Set &target, const Set &keep)
{
    for (auto it = target.begin(); it != target.end();) {
        if (!keep.contains(*it)) it = target.erase(it);
        else ++it;
    }
}

std::string newQueueIdentity()
{
    return std::format("queue:{}", muzaiten::native::randomUuidV4());
}

std::int64_t nowEpochSecs()
{
    return std::chrono::duration_cast<std::chrono::seconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
}

std::string formatLocalHms()
{
    const std::time_t now = std::time(nullptr);
    std::tm tm{};
    localtime_r(&now, &tm);
    char buf[16];
    std::snprintf(buf, sizeof(buf), "%02d:%02d:%02d", tm.tm_hour, tm.tm_min, tm.tm_sec);
    return std::string(buf);
}

std::string fileNameFromPath(std::string_view path)
{
    const auto slash = path.rfind('/');
    return std::string(slash != std::string_view::npos ? path.substr(slash + 1) : path);
}

std::string fileSuffixFromPath(std::string_view path)
{
    const std::string name = fileNameFromPath(path);
    if (name.empty() || name == "." || name == "..") return {};
    const auto dot = name.rfind('.');
    return dot != std::string::npos ? name.substr(dot + 1) : std::string{};
}

std::string cleanFsPathStd(std::string_view path)
{
    if (path.empty()) return {};
    std::string norm = std::filesystem::path(path).lexically_normal().string();
    while (norm.size() > 1 && norm.back() == '/') norm.pop_back();
    return norm;
}

std::string normalizedQueueSourceKind(const std::string &kind)
{
    if (kind == "album" || kind == "playlist") {
        return kind;
    }
    return "queue";
}

bool queueSnapshotIsRadio(const Json &snapshot)
{
    return muzaiten::native::trimUnicode(nj::getString(snapshot, "source")) == "radio";
}

std::int64_t queueSnapshotSavedAt(const Json &snapshot)
{
    const Json *v = nj::findField(snapshot, "savedAt");
    if (!v) return 0;
    std::int64_t savedAt = v->is_string() ? parseInt64Or(nj::getStringOr(*v), 0) : nj::getInt64Or(*v, 0);
    if (savedAt <= 0) {
        savedAt = static_cast<std::int64_t>(nj::getDoubleOr(*v, 0.0));
    }
    return savedAt;
}

std::string queueSnapshotKey(const Json &snapshot)
{
    return std::format("{}|{}|{}", nj::getString(snapshot, "id"), std::to_string(queueSnapshotSavedAt(snapshot)), nj::getString(snapshot, "name"));
}

Json queueBacklogFromRoot(const Json &root)
{
    Json backlog = Json::array();
    std::unordered_set<std::string> seenIds;
    const auto appendSnapshot = [&backlog, &seenIds](const Json &snapshot) {
        if (!snapshot.is_object() || snapshot.empty() || queueSnapshotIsRadio(snapshot)) {
            return;
        }
        const std::string id = nj::getString(snapshot, "id");
        if (!id.empty() && seenIds.contains(id)) {
            return;
        }
        backlog.push_back(snapshot);
        if (!id.empty()) {
            seenIds.insert(id);
        }
    };

    appendSnapshot(nj::getObjectOrEmpty(root, "previous"));
    for (const Json &value : nj::getArrayOrEmpty(root, "backlog")) {
        if (value.is_object()) appendSnapshot(value);
    }
    return backlog;
}

Json radioQueueBacklogFromRoot(const Json &root)
{
    Json backlog = Json::array();
    std::unordered_set<std::string> seenIds;
    const auto appendSnapshot = [&backlog, &seenIds](Json snapshot, bool forceRadio) {
        if (!snapshot.is_object() || snapshot.empty()) {
            return;
        }
        if (forceRadio) {
            snapshot["source"] = "radio";
        } else if (!queueSnapshotIsRadio(snapshot)) {
            return;
        }
        const std::string id = nj::getString(snapshot, "id");
        if (!id.empty() && seenIds.contains(id)) {
            return;
        }
        backlog.push_back(std::move(snapshot));
        if (!id.empty()) {
            seenIds.insert(id);
        }
    };

    for (const Json &value : nj::getArrayOrEmpty(root, "radioBacklog")) {
        if (value.is_object()) appendSnapshot(value, true);
    }
    appendSnapshot(nj::getObjectOrEmpty(root, "previous"), false);
    for (const Json &value : nj::getArrayOrEmpty(root, "backlog")) {
        if (value.is_object()) appendSnapshot(value, false);
    }
    return backlog;
}

bool removeQueueSnapshotFromArray(Json *array, const std::string &keyOrId)
{
    if (array == nullptr || !array->is_array() || keyOrId.empty()) {
        return false;
    }
    for (std::size_t i = 0; i < array->size(); ++i) {
        const Json &val = (*array)[i];
        const Json snapshot = val.is_object() ? val : Json::object();
        if (queueSnapshotKey(snapshot) == keyOrId || nj::getString(snapshot, "id") == keyOrId
            || nj::getString(snapshot, "key") == keyOrId) {
            array->erase(array->begin() + static_cast<std::ptrdiff_t>(i));
            return true;
        }
    }
    return false;
}

bool removeQueueSnapshotFromRoot(Json *root, const std::string &keyOrId)
{
    if (root == nullptr || !root->is_object() || keyOrId.empty()) {
        return false;
    }
    Json backlog = queueBacklogFromRoot(*root);
    Json radioBacklog = radioQueueBacklogFromRoot(*root);
    const bool removedFromBacklog = removeQueueSnapshotFromArray(&backlog, keyOrId);
    const bool removedFromRadioBacklog = removeQueueSnapshotFromArray(&radioBacklog, keyOrId);
    const bool removedAutomatic = removedFromBacklog || removedFromRadioBacklog;
    if (removedAutomatic) {
        root->erase("previous");
        (*root)["backlog"] = std::move(backlog);
        (*root)["radioBacklog"] = std::move(radioBacklog);
        return true;
    }
    Json saved = nj::getArrayOrEmpty(*root, "saved");
    if (removeQueueSnapshotFromArray(&saved, keyOrId)) {
        (*root)["saved"] = std::move(saved);
        return true;
    }
    const Json previous = nj::getObjectOrEmpty(*root, "previous");
    if (queueSnapshotKey(previous) == keyOrId || nj::getString(previous, "id") == keyOrId) {
        root->erase("previous");
        return true;
    }
    return false;
}

void trimQueueBacklog(Json *backlog, int limit)
{
    if (backlog == nullptr || !backlog->is_array() || limit <= 0) {
        return;
    }
    while (static_cast<int>(backlog->size()) > limit) {
        backlog->erase(backlog->end() - 1);
    }
}

std::vector<Json> automaticQueueSnapshotsFromRoot(const Json &root)
{
    std::vector<Json> snapshots;
    for (const Json &value : queueBacklogFromRoot(root)) {
        if (value.is_object() && !value.empty()) {
            snapshots.push_back(value);
        }
    }
    for (const Json &value : radioQueueBacklogFromRoot(root)) {
        if (value.is_object() && !value.empty()) {
            snapshots.push_back(value);
        }
    }
    std::stable_sort(snapshots.begin(), snapshots.end(), [](const Json &left, const Json &right) {
        return queueSnapshotSavedAt(left) > queueSnapshotSavedAt(right);
    });
    return snapshots;
}

Json entityReferenceJson(const EntityReference &ref)
{
    return Json{
        {"service", ref.service},
        {"item", ref.item},
        {"key", ref.key},
    };
}

Json trackEntitiesJson(const TrackEntityReferences &entities)
{
    Json artists = Json::array();
    for (std::size_t i = 0; i < entities.artists.size(); ++i) {
        Json obj = entityReferenceJson(entities.artists[i]);
        if (i < entities.artistNames.size() && !entities.artistNames[i].empty())
            obj["name"] = entities.artistNames[i];
        artists.push_back(std::move(obj));
    }
    Json out = {
        {"extension", entities.extension},
        {"artists", std::move(artists)},
    };
    if (entities.release) out["release"] = entityReferenceJson(*entities.release);
    return out;
}

std::optional<TrackEntityReferences> trackEntitiesFromJson(const Json &json)
{
    const auto read = [](const Json &value) -> std::optional<EntityReference> {
        if (!value.is_object()) return {};
        EntityReference out{nj::getString(value, "service"),
                            nj::getString(value, "item"),
                            nj::getString(value, "key")};
        if (out.service.empty() || out.item.empty() || out.key.empty()) return {};
        return out;
    };
    TrackEntityReferences entities{nj::getString(json, "extension"), {},
                                   read(nj::getValue(json, "release")), {}};
    if (entities.extension.empty()) return {};
    const Json artists = nj::getArrayOrEmpty(json, "artists");
    if (artists.size() > 64) return {};
    std::vector<std::string> names;
    bool hasAnyName = false;
    for (const auto &artist : artists) {
        if (const auto ref = read(artist)) {
            entities.artists.push_back(*ref);
            const std::string name = nj::getString(artist, "name");
            if (!name.empty()) hasAnyName = true;
            names.push_back(name);
        }
    }
    if (hasAnyName) entities.artistNames = std::move(names);
    if (entities.artists.empty() && !entities.release) return {};
    return entities;
}

Json trackToJson(const Track &track)
{
    const auto display = track.persistedDisplayFields(Track::Destination::Private);
    Json root = Json::object();
    root["path"] = track.path;
    root["parentDir"] = track.parentDir;
    root["filename"] = track.filename;
    root["title"] = display.title;
    root["artistName"] = display.artistName;
    root["albumArtistName"] = display.albumArtistName;
    root["albumTitle"] = display.albumTitle;
    root["date"] = track.date;
    root["originalDate"] = track.originalDate;
    root["trackNumber"] = track.trackNumber;
    root["discNumber"] = track.discNumber;
    root["durationMs"] = std::to_string(display.durationMs);
    root["rating0To100"] = track.rating0To100;
    root["effectiveRating0To100"] = track.effectiveRating0To100;
    root["hasUserRating"] = track.hasUserRating;
    root["fileSize"] = std::to_string(track.fileSize);
    root["missing"] = track.missing;
    // Technical fields the playback path needs: codec especially, since the DSD
    // output strategy (native vs PCM) keys off it. Without these a restored queue
    // would lose its codec and silently fall back to PCM for DSD.
    root["codec"] = track.codec;
    root["sampleRateHz"] = track.sampleRateHz;
    root["bitrateKbps"] = track.bitrateKbps;
    root["channels"] = track.channels;
    root["bitDepth"] = track.bitDepth;
    if (!track.extensionListingId.empty()) root["extensionListingId"] = track.extensionListingId;
    const auto &savedPin = track.extensionConnectionId;
    bool savedOccurrencePin = false;
    if (!track.queueOccurrenceBody.empty()) {
        try {
            const auto occBody = decodeRecord(ByteView{
                track.queueOccurrenceBody.data(), track.queueOccurrenceBody.size()});
            savedOccurrencePin = !textMember(occBody, "connection").empty();
        } catch (const CodecError &) {
        }
    }
    if (!savedPin.empty()
        && (!track.extensionListing || track.extensionListing->accountScoped || savedOccurrencePin))
        root["extensionConnectionId"] = savedPin;
    if (!track.extensionArtworkRefDead && !track.extensionArtworkPublicFallback) {
        if (!track.extensionArtworkRef.empty()) root["extensionArtworkRef"] = track.extensionArtworkRef;
        if (!track.extensionArtworkSha256.empty()) root["extensionArtworkSha256"] = track.extensionArtworkSha256;
        if (track.extensionArtworkWidth > 0) root["extensionArtworkWidth"] = track.extensionArtworkWidth;
        if (track.extensionArtworkHeight > 0) root["extensionArtworkHeight"] = track.extensionArtworkHeight;
        if (track.extensionArtworkProvisional) root["extensionArtworkProvisional"] = true;
    }
    if (!track.extensionAlbumKey.empty()) root["extensionAlbumKey"] = track.extensionAlbumKey;
    if (!track.extensionArtistKey.empty()) root["extensionArtistKey"] = track.extensionArtistKey;
    if (track.extensionEntities)
        root["extensionEntityRefs"] = trackEntitiesJson(*track.extensionEntities);
    if (!track.sourceAttribution.empty()) root["sourceAttribution"] = track.sourceAttribution;
    if (track.isPublicExtensionListing() && track.hasAccountDisplayMetadata()) {
        root["accountDisplayMask"] = static_cast<std::int64_t>(track.extensionAccountDisplayMask);
        if (!track.extensionAccountDisplayExtension.empty())
            root["accountDisplayExtension"] = track.extensionAccountDisplayExtension;
        if (!track.extensionAccountDisplayAccount.empty())
            root["accountDisplayAccount"] = track.extensionAccountDisplayAccount;
    }
    return root;
}

Track trackFromJson(const Json &root)
{
    Track track;
    track.path = nj::getString(root, "path");
    track.parentDir = nj::getString(root, "parentDir");
    const auto fn = nj::getString(root, "filename");
    track.filename = fn.empty() ? fileNameFromPath(track.path) : fn;
    track.title = nj::getString(root, "title");
    track.artistName = nj::getString(root, "artistName");
    track.albumArtistName = nj::getString(root, "albumArtistName");
    track.albumTitle = nj::getString(root, "albumTitle");
    track.date = nj::getString(root, "date");
    track.originalDate = nj::getString(root, "originalDate");
    track.trackNumber = nj::getInt(root, "trackNumber");
    track.discNumber = nj::getInt(root, "discNumber");
    track.durationMs = parseInt64Or(nj::getString(root, "durationMs"), 0);
    track.rating0To100 = nj::getInt(root, "rating0To100", Rating::unset);
    track.effectiveRating0To100 = nj::getInt(root, "effectiveRating0To100", track.rating0To100);
    track.hasUserRating = nj::getBool(root, "hasUserRating");
    track.fileSize = parseInt64Or(nj::getString(root, "fileSize"), 0);
    track.missing = nj::getBool(root, "missing", false);
    track.codec = nj::getString(root, "codec");
    track.sampleRateHz = nj::getInt(root, "sampleRateHz");
    track.bitrateKbps = nj::getInt(root, "bitrateKbps");
    track.channels = nj::getInt(root, "channels");
    track.bitDepth = nj::getInt(root, "bitDepth");
    track.extensionListingId = nj::getString(root, "extensionListingId");
    track.extensionConnectionId = nj::getString(root, "extensionConnectionId");
    track.extensionArtworkRef = nj::getString(root, "extensionArtworkRef");
    track.extensionArtworkProvisional = nj::getBool(root, "extensionArtworkProvisional");
    track.extensionArtworkSha256 = nj::getString(root, "extensionArtworkSha256");
    track.extensionArtworkWidth = nj::getInt(root, "extensionArtworkWidth");
    track.extensionArtworkHeight = nj::getInt(root, "extensionArtworkHeight");
    track.extensionAlbumKey = nj::getString(root, "extensionAlbumKey");
    track.extensionArtistKey = nj::getString(root, "extensionArtistKey");
    track.extensionEntities = trackEntitiesFromJson(nj::getObjectOrEmpty(root, "extensionEntityRefs"));
    track.sourceAttribution = nj::getString(root, "sourceAttribution");
    const std::uint32_t accountMask = static_cast<std::uint32_t>(nj::getInt64(root, "accountDisplayMask", 0));
    if (accountMask != Track::AccountDisplayNone) {
        track.extensionAccountDisplayMask = accountMask;
        track.extensionAccountDisplayExtension = nj::getString(root, "accountDisplayExtension");
        track.extensionAccountDisplayAccount = nj::getString(root, "accountDisplayAccount");
    }
    // Snapshots without persisted codec fall back to the lower-cased file extension
    // for local paths so DSD detection recovers immediately.
    if (track.codec.empty() && !track.hasServiceSource()) {
        track.codec = muzaiten::native::toLowerAscii(fileSuffixFromPath(track.path));
    }
    return track;
}
const Value *queueFields(const Value &body)
{
    return member(member(member(body, "extensions"), "org.muzaiten"), "queue");
}

bool validConnectionTypeId(std::string_view value)
{
    if (value.empty()) return false;
    try {
        const auto parsed = TypeId::parse(value);
        return parsed.prefix == "connection" && parsed.format() == value;
    } catch (const muzaiten::musicdata::CodecError &) {
        return false;
    }
}

void scrubPrivateQueueFields(Value &body, Value *extractedHints = nullptr)
{
    constexpr std::array<std::string_view, 14> privateKeys{
        "parentDir", "filename", "fileSize", "local_hint", "media_uri", "extension",
        "extension_connection", "extension_listing", "source_attribution",
        "artwork_ref", "artwork_sha256", "artwork_width", "artwork_height",
        "account_display_mask"
    };
    constexpr std::array<std::string_view, 2> localOnlySupplierKeys{
        "account_display_extension", "account_display_account"
    };
    auto *extensions = editMember(body, "extensions");
    auto *muzaitenExt = extensions ? editMember(*extensions, "org.muzaiten") : nullptr;
    auto *fields = muzaitenExt ? editMember(*muzaitenExt, "queue") : nullptr;
    if (fields && get<Value::Map>(fields)) {
        for (const auto key : privateKeys) {
            if (extractedHints) {
                if (const auto *existing = member(*fields, key); existing && !member(*extractedHints, key))
                    setMember(*extractedHints, key, decodeRecord(encodeRecord(*existing)));
            }
            eraseMember(*fields, key);
        }
        for (const auto key : localOnlySupplierKeys) {
            eraseMember(*fields, key);
        }
        if (get<Value::Map>(fields)->empty()) eraseMember(*muzaitenExt, "queue");
    }
    if (muzaitenExt && get<Value::Map>(muzaitenExt) && get<Value::Map>(muzaitenExt)->empty())
        eraseMember(*extensions, "org.muzaiten");
    if (extensions && get<Value::Map>(extensions) && get<Value::Map>(extensions)->empty())
        eraseMember(body, "extensions");
}

std::pair<Value, Value> queueOccurrenceParts(const Track &track)
{
    const bool publicListing = track.isPublicExtensionListing();
    const auto displayFields = track.persistedDisplayFields(Track::Destination::Private);
    auto body = track.queueOccurrenceBody.empty() ? object() : decodeRecord(ByteView{
        track.queueOccurrenceBody.data(), track.queueOccurrenceBody.size()});
    eraseMember(body, "id");
    auto privateHints = object();
    scrubPrivateQueueFields(body, &privateHints);
    const auto mediaRef = MediaRef::fromUri(track.path);
    const bool isExtTrack = mediaRef || track.hasServiceSource() || !track.extensionListingId.empty();
    ExtensionSuppliedDisplay nextSupplied = track.extensionSuppliedDisplay;
    if (auto *existingDisplay = editMember(body, "display");
        !existingDisplay || !get<Value::Map>(existingDisplay)) {
        auto display = object();
        setMember(display, "title", stringValue(displayFields.title));
        setMember(display, "artist", stringValue(displayFields.artistName));
        setMember(display, "album", stringValue(displayFields.albumTitle));
        setMember(display, "duration_ms", Value{static_cast<std::uint64_t>(std::max<std::int64_t>(0, displayFields.durationMs))});
        setMember(body, "display", std::move(display));
        if (isExtTrack) {
            if ((track.extensionAccountDisplayMask & Track::AccountDisplayTitle) != 0 && !displayFields.title.empty())
                nextSupplied.title = displayFields.title;
            if ((track.extensionAccountDisplayMask & Track::AccountDisplayDuration) != 0 && displayFields.durationMs > 0)
                nextSupplied.durationMs = displayFields.durationMs;
        }
        const std::string recording = track.localCatalogue ? track.localCatalogue->recording : std::string{};
        setMember(body, "recording", recording.empty() ? Value{} : stringValue(recording));
        setMember(body, "status", stringValue(!recording.empty() ? "resolved" : track.missing ? "missing" : "unresolved"));
        if (track.localFile) setMember(body, "bound_to", stringValue(track.localFile->id));
        else if (!track.extensionListingId.empty()) setMember(body, "bound_to", stringValue(track.extensionListingId));
    } else {
        if (!member(*existingDisplay, "title")) setMember(*existingDisplay, "title", stringValue({}));
        if (!member(*existingDisplay, "artist")) setMember(*existingDisplay, "artist", stringValue({}));
        if (!member(*existingDisplay, "album")) setMember(*existingDisplay, "album", stringValue({}));
        if (!member(*existingDisplay, "duration_ms")) setMember(*existingDisplay, "duration_ms", Value{std::uint64_t{0}});
        const auto canFillText = [](std::string_view stored, const std::string &incoming,
                                    const std::optional<std::string> &prevSupplied) {
            if (incoming.empty() || stored == incoming) return false;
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
        if (canFillText(existingTitle, displayFields.title, track.extensionSuppliedDisplay.title)) {
            setMember(*existingDisplay, "title", stringValue(displayFields.title));
            if (isExtTrack) nextSupplied.title = displayFields.title;
        }
        if (canFillText(existingArtist, displayFields.artistName, track.extensionSuppliedDisplay.artist)) {
            setMember(*existingDisplay, "artist", stringValue(displayFields.artistName));
            if (isExtTrack) nextSupplied.artist = displayFields.artistName;
        }
        if (canFillText(existingAlbum, displayFields.albumTitle, track.extensionSuppliedDisplay.album)) {
            setMember(*existingDisplay, "album", stringValue(displayFields.albumTitle));
            if (isExtTrack) nextSupplied.album = displayFields.albumTitle;
        }
        if (canFillDuration(existingDur, displayFields.durationMs, track.extensionSuppliedDisplay.durationMs)) {
            setMember(*existingDisplay, "duration_ms", Value{static_cast<std::uint64_t>(displayFields.durationMs)});
            if (isExtTrack) nextSupplied.durationMs = displayFields.durationMs;
        }
        if (textMember(body, "recording").empty() && track.localCatalogue && !track.localCatalogue->recording.empty()) {
            setMember(body, "recording", stringValue(track.localCatalogue->recording));
            setMember(body, "status", stringValue("resolved"));
        }
        if (textMember(body, "bound_to").empty()) {
            if (track.localFile) setMember(body, "bound_to", stringValue(track.localFile->id));
            else if (!track.extensionListingId.empty()) setMember(body, "bound_to", stringValue(track.extensionListingId));
        }
    }
    const bool hasSavedCorePin = !textMember(body, "connection").empty();
    if (publicListing && !hasSavedCorePin) {
        eraseMember(body, "connection");
        eraseMember(privateHints, "extension_connection");
    }
    const std::string savedPin = (publicListing && !hasSavedCorePin) ? std::string{} : track.extensionConnectionId;
    if (!member(body, "connection") && validConnectionTypeId(savedPin))
        setMember(body, "connection", stringValue(savedPin));

    const auto json = trackToJson(track);
    if (!queueFields(body)) {
        auto fields = object();
        for (const auto *key : {"albumArtistName", "date", "originalDate", "codec"}) {
            const auto val = nj::getString(json, key);
            if (!val.empty()) setMember(fields, key, stringValue(val));
        }
        for (const auto *key : {"trackNumber", "discNumber", "sampleRateHz", "bitrateKbps", "channels", "bitDepth"}) {
            const int val = nj::getInt(json, key);
            if (val > 0) setMember(fields, key, Value{static_cast<std::uint64_t>(val)});
        }
        if (!get<Value::Map>(&fields)->empty()) {
            if (!get<Value::Map>(member(body, "extensions"))) setMember(body, "extensions", object());
            auto &extensions = *editMember(body, "extensions");
            if (!get<Value::Map>(member(extensions, "org.muzaiten"))) setMember(extensions, "org.muzaiten", object());
            setMember(*editMember(extensions, "org.muzaiten"), "queue", std::move(fields));
        }
    }

    for (const auto *key : {"parentDir", "filename", "fileSize"}) {
        const auto val = nj::getString(json, key);
        if (!val.empty() && !(std::string_view(key) == "fileSize" && val == "0"))
            setMember(privateHints, key, stringValue(val));
    }
    if (isExtTrack) {
        if (mediaRef) {
            setMember(privateHints, "extension", stringValue(mediaRef->extensionId));
            setMember(privateHints, "media_uri", stringValue(track.path));
        } else {
            if (isExtensionMedia(track.path) || track.path.starts_with("ext:"))
                setMember(privateHints, "media_uri", stringValue(track.path));
            if (track.extensionListing && !track.extensionListing->ownerExtension.empty())
                setMember(privateHints, "extension", stringValue(track.extensionListing->ownerExtension));
        }
        if (track.extensionListing) {
            if (!track.extensionListing->service.empty())
                setMember(privateHints, "service", stringValue(track.extensionListing->service));
            if (!track.extensionListing->key.empty())
                setMember(privateHints, "service_key", stringValue(track.extensionListing->key));
        }
        if (!savedPin.empty())
            setMember(privateHints, "extension_connection", stringValue(savedPin));
        if (!track.extensionListingId.empty())
            setMember(privateHints, "extension_listing", stringValue(track.extensionListingId));
        if (!track.extensionArtworkRefDead && !track.extensionArtworkPublicFallback) {
            if (!track.extensionArtworkRef.empty())
                setMember(privateHints, "artwork_ref", stringValue(track.extensionArtworkRef));
            if (!track.extensionArtworkSha256.empty())
                setMember(privateHints, "artwork_sha256", stringValue(track.extensionArtworkSha256));
            if (track.extensionArtworkWidth > 0)
                setMember(privateHints, "artwork_width", Value{static_cast<std::uint64_t>(track.extensionArtworkWidth)});
            if (track.extensionArtworkHeight > 0)
                setMember(privateHints, "artwork_height", Value{static_cast<std::uint64_t>(track.extensionArtworkHeight)});
            if (track.extensionArtworkProvisional)
                setMember(privateHints, "artwork_provisional", Value{std::uint64_t{1}});
        }
        if (!track.extensionAlbumKey.empty())
            setMember(privateHints, "album_key", stringValue(track.extensionAlbumKey));
        if (!track.extensionArtistKey.empty())
            setMember(privateHints, "artist_key", stringValue(track.extensionArtistKey));
        if (track.extensionEntities) {
            const auto refs = muzaiten::native::dumpJsonSafe(trackEntitiesJson(*track.extensionEntities));
            setMember(privateHints, "extension_entity_refs", stringValue(refs));
        }
        if (!track.sourceAttribution.empty())
            setMember(privateHints, "source_attribution", stringValue(track.sourceAttribution));
        if (nextSupplied.title && !nextSupplied.title->empty())
            setMember(privateHints, "supplied_title", stringValue(*nextSupplied.title));
        if (nextSupplied.artist && !nextSupplied.artist->empty())
            setMember(privateHints, "supplied_artist", stringValue(*nextSupplied.artist));
        if (nextSupplied.album && !nextSupplied.album->empty())
            setMember(privateHints, "supplied_album", stringValue(*nextSupplied.album));
        if (nextSupplied.durationMs && *nextSupplied.durationMs > 0)
            setMember(privateHints, "supplied_duration_ms", Value{static_cast<std::uint64_t>(*nextSupplied.durationMs)});
        if (publicListing && track.hasAccountDisplayMetadata()) {
            setMember(privateHints, "account_display_mask",
                      Value{static_cast<std::uint64_t>(track.extensionAccountDisplayMask)});
            if (!track.extensionAccountDisplayExtension.empty())
                setMember(privateHints, "account_display_extension",
                          stringValue(track.extensionAccountDisplayExtension));
            if (!track.extensionAccountDisplayAccount.empty())
                setMember(privateHints, "account_display_account",
                          stringValue(track.extensionAccountDisplayAccount));
        }
    } else if (track.path.starts_with('/')
               || (track.path.size() >= 4
                   && muzaiten::native::equalsIgnoreCaseAscii(std::string_view(track.path).substr(0, 4), "http"))) {
        // Absolute paths are display hints. Source selection uses Core bindings.
        setMember(privateHints, "local_hint", stringValue(track.path));
    }
    return {std::move(body), std::move(privateHints)};
}

Value queueOccurrenceBody(const Track &track)
{
    return queueOccurrenceParts(track).first;
}

std::vector<std::uint8_t> occurrenceBytes(const Value &body)
{
    return encodeRecord(body);
}

std::string coreText(const Value *body, std::string_view field)
{
    return std::string(text(member(body, field)));
}

std::string validLegacyLocalDisplayPath(std::string_view value)
{
    if (value.empty() || value.front() != '/' || value.starts_with("//")
        || value.find('\0') != std::string_view::npos)
        return {};
    if (!muzaiten::native::isValidUtf8(value)) return {};
    const std::string cleaned = cleanFsPathStd(value);
    if (cleaned.empty() || cleaned.front() != '/' || cleaned.starts_with("//")
        || isExtensionMedia(cleaned) || fileNameFromPath(cleaned).empty())
        return {};
    if (LocalCatalogue::representablePath(cleaned) != cleaned) return {};
    return cleaned;
}

bool trackUsesServiceRouting(const Track &track)
{
    return track.hasServiceSource()
        || !track.extensionListingId.empty()
        || !track.extensionConnectionId.empty()
        || !track.extensionListingError.empty();
}

bool effectiveSnapshotRoutingEqual(const ServiceRoutingTable &a, const ServiceRoutingTable &b)
{
    if (&a == &b || a == b) return true;
    return a.isEmpty() && b.isEmpty()
        && a.observationOwnersReady() == b.observationOwnersReady()
        && a.preferredRoutes() == b.preferredRoutes();
}

Track queueOccurrenceTrack(const Value &body, const Value &privateHints = {})
{
    Json json = Json::object();
    const auto copyFields = [&](const Value *source) {
        if (const auto *values = get<Value::Map>(source)) {
            for (const auto &[key, value] : *values) {
                const auto name = asText(key);
                const std::string field(name.data(), name.size());
                if (const auto *text = get<std::string>(&value)) json[field] = *text;
                else if (const auto *number = get<std::uint64_t>(&value)) json[field] = static_cast<std::int64_t>(*number);
            }
        }
    };
    const auto *fields = queueFields(body);
    const auto *hints = get<Value::Map>(&privateHints) ? &privateHints : nullptr;
    copyFields(fields);
    copyFields(hints);
    const auto hintText = [&](std::string_view key) {
        if (const auto v = coreText(hints, key); !v.empty()) return v;
        return coreText(fields, key);
    };
    const auto hintUint = [&](std::string_view key) -> int {
        if (const auto *n = get<std::uint64_t>(member(hints, key))) return static_cast<int>(*n);
        if (const auto *n = get<std::uint64_t>(member(fields, key))) return static_cast<int>(*n);
        return 0;
    };
    const auto *display = member(body, "display");
    json["title"] = coreText(display, "title");
    json["artistName"] = coreText(display, "artist");
    json["albumTitle"] = coreText(display, "album");
    if (const auto *duration = get<std::uint64_t>(member(display, "duration_ms")))
        json["durationMs"] = std::to_string(*duration);
    const auto id = coreText(&body, "id");
    const auto mediaUri = hintText("media_uri");
    const auto hint = hintText("local_hint");
    std::string displayPath = !mediaUri.empty() ? mediaUri : hint;
    bool recoveredLegacyPath = false;
    if (displayPath.empty() && textMember(body, "recording").empty()) {
        const auto *legacySource = member(member(body, "extensions"), "org.muzaiten.legacy-source.v1");
        const std::string legacyPath = validLegacyLocalDisplayPath(text(member(legacySource, "path")));
        if (!legacyPath.empty()) {
            displayPath = legacyPath;
            recoveredLegacyPath = true;
        }
    }
    json["path"] = displayPath.empty() ? std::string("queue-occurrence:") + id : displayPath;
    auto track = trackFromJson(json);
    if (recoveredLegacyPath) {
        if (track.filename.empty()) track.filename = fileNameFromPath(displayPath);
        if (track.parentDir.empty()) {
            track.parentDir = std::filesystem::path(displayPath).parent_path().string();
        }
    }
    track.queueOccurrenceId = id;
    track.queueOccurrenceBody = occurrenceBytes(body);
    track.missing = textMember(body, "status") == "missing";
    const auto bound = coreText(&body, "bound_to");
    if (bound.starts_with("listing_")) track.extensionListingId = bound;
    else if (track.extensionListingId.empty()) track.extensionListingId = hintText("extension_listing");
    if (track.extensionConnectionId.empty()) {
        const auto conn = coreText(&body, "connection");
        track.extensionConnectionId = !conn.empty() ? conn : hintText("extension_connection");
    }
    if (track.extensionArtworkRef.empty()) {
        track.extensionArtworkRef = hintText("artwork_ref");
        track.extensionArtworkProvisional = hintUint("artwork_provisional") == 1;
    }
    if (track.extensionArtworkSha256.empty())
        track.extensionArtworkSha256 = hintText("artwork_sha256");
    if (track.extensionArtworkWidth <= 0)
        track.extensionArtworkWidth = hintUint("artwork_width");
    if (track.extensionArtworkHeight <= 0)
        track.extensionArtworkHeight = hintUint("artwork_height");
    if (track.extensionAlbumKey.empty())
        track.extensionAlbumKey = hintText("album_key");
    if (track.extensionArtistKey.empty())
        track.extensionArtistKey = hintText("artist_key");
    const std::string entRefsRaw = coreText(hints, "extension_entity_refs");
    track.extensionEntities = trackEntitiesFromJson(
        nj::parseJsonObject(std::string(entRefsRaw.data(), static_cast<std::ptrdiff_t>(entRefsRaw.size()))).value_or(Json::object()));
    if (track.sourceAttribution.empty())
        track.sourceAttribution = hintText("source_attribution");
    if (const auto accountMask = static_cast<std::uint32_t>(hintUint("account_display_mask"));
        accountMask != Track::AccountDisplayNone) {
        track.extensionAccountDisplayMask = accountMask;
        track.extensionAccountDisplayExtension = hintText("account_display_extension");
        track.extensionAccountDisplayAccount = hintText("account_display_account");
    }
    if (const auto sTitle = hintText("supplied_title"); !sTitle.empty())
        track.extensionSuppliedDisplay.title = sTitle;
    if (const auto sArtist = hintText("supplied_artist"); !sArtist.empty())
        track.extensionSuppliedDisplay.artist = sArtist;
    if (const auto sAlbum = hintText("supplied_album"); !sAlbum.empty())
        track.extensionSuppliedDisplay.album = sAlbum;
    if (const auto *sDur = get<std::uint64_t>(member(hints, "supplied_duration_ms"));
        sDur && *sDur > 0 && std::in_range<std::int64_t>(*sDur)) {
        track.extensionSuppliedDisplay.durationMs = static_cast<std::int64_t>(*sDur);
    }
    return track;
}

std::optional<SourceOccurrence> sourceOccurrenceFromBody(const Value &body, const std::string &occurrenceId,
    const std::string &extensionConnectionId = {})
{
    const auto recording = textMember(body, "recording");
    if (recording.empty()) return std::nullopt;
    SourceOccurrence result{occurrenceId, std::string(recording), {}, {}};
    if (const auto original = textMember(body, "bound_to"); !original.empty()) {
        std::string connection(textMember(body, "connection"));
        if (connection.empty() && validConnectionTypeId(extensionConnectionId))
            connection = extensionConnectionId;
        result.original = OccurrenceSource{std::string(original),
            connection.empty() ? std::nullopt : std::optional(std::move(connection)), {}};
    }
    if (const auto pin = text(member(queueFields(body), "pinned_release")); !pin.empty())
        result.pinnedRelease = std::string(pin);
    return result;
}

std::optional<SourceOccurrence> sourceOccurrence(const Track &track)
{
    return sourceOccurrenceFromBody(queueOccurrenceBody(track), track.queueOccurrenceId);
}

void applyHydratedTrack(Track *hydrated, const std::string &selected, const Track &source)
{
    if (!hydrated || selected.empty()) return;
    hydrated->path = selected;
    hydrated->missing = false;
    hydrated->localFile = source.localFile;
    hydrated->codec = source.codec;
    hydrated->sampleRateHz = source.sampleRateHz;
    hydrated->bitDepth = source.bitDepth;
    hydrated->bitrateKbps = source.bitrateKbps;
    hydrated->channels = source.channels;
    hydrated->rating0To100 = source.rating0To100;
    hydrated->effectiveRating0To100 = source.effectiveRating0To100;
}

std::string snapshotOccurrencesFingerprint(const std::vector<CorePlaylistOccurrence> &occurrences)
{
    muzaiten::native::Sha256Hasher hash;
    const auto addInt = [&hash](std::int64_t value) {
        hash.update(std::string_view(reinterpret_cast<const char *>(&value), sizeof(value)));
    };
    addInt(static_cast<std::int64_t>(occurrences.size()));
    for (const auto &row : occurrences) {
        addInt(row.row);
        addInt(row.place);
        const auto bodyBytes = encodeRecord(row.body);
        addInt(static_cast<std::int64_t>(bodyBytes.size()));
        hash.update(std::string_view(reinterpret_cast<const char *>(bodyBytes.data()), bodyBytes.size()));
        const auto hintBytes = encodeRecord(row.privateHints);
        addInt(static_cast<std::int64_t>(hintBytes.size()));
        hash.update(std::string_view(reinterpret_cast<const char *>(hintBytes.data()), hintBytes.size()));
    }
    const auto digest = hash.finalizeBytes();
    return std::string(reinterpret_cast<const char *>(digest.data()), static_cast<std::ptrdiff_t>(digest.size()));
}

std::string selectCoreFile(const CoreStore &core, LegacySource::PlaybackWitnesses &bridge,
    const std::shared_ptr<const SourceIndex> &index,
    const std::optional<std::vector<std::string>> &roots, const SourceOccurrence &occurrence,
    const SourcePreferences &preferences, Track *hydrated = nullptr,
    SourceAvailability availability = {}, FileCheck check = FileCheck::Live)
{
    std::string selected;
    const auto project = [&](const LocalDirectoryFile &file) {
        selected = LocalCatalogue::representablePath(file.path);
        if (hydrated && !selected.empty()) {
            applyHydratedTrack(hydrated, selected, LocalCatalogue::projectLocalFile(file, selected).first);
        }
    };
    if (availability.unavailableLocalFiles.empty() && occurrence.original
        && !occurrence.original->connection && !occurrence.pinnedRelease && bridge.hasWitnesses()
        && bridge.visitOriginal(core, occurrence.recording, occurrence.original->id, roots, project, check)
        && !selected.empty())
        return selected;

    const SourceWindow window{occurrence, {}, {}};
    while (const auto decision = decideSources(index, window, availability, preferences).front()) {
        if (!decision->actual) break;
        const auto &id = decision->actual->accepted.id;
        const auto *local = std::get_if<LocalSourceAddress>(&decision->actual->address);
        if (!local) break;
        selected.clear();
        const std::array query{CoreStore::PlaylistRecordingQuery{occurrence.recording, id}};
        const auto resolved = core.resolvePlaylistRecordings(query, roots,
            [&](std::size_t, std::string_view, const CoreStore::LocalFileSummaryRow *summary,
                const LocalDirectoryFile *adHoc) {
                if (summary) {
                    if (summary->fileId != id || summary->path != local->locator
                        || (!summary->hasSummary && !summary->archiveSize)) return;
                    selected = LocalCatalogue::representablePath(summary->path);
                    if (hydrated && !selected.empty()) {
                        applyHydratedTrack(hydrated, selected, LocalCatalogue::projectLocalSummary(*summary, selected));
                    }
                } else if (adHoc) {
                    if (adHoc->id != id || adHoc->path != local->locator) return;
                    project(*adHoc);
                }
            }, {}, nullptr, check);
        if (resolved && !selected.empty()) return selected;
        availability.unavailableLocalFiles.insert(id);
    }
    return {};
}

void readQueueListingIdentity(const CoreStore &core, const ServiceRoutingTable &routing, Track &track)
{
    if (track.localFile || track.extensionListingId.empty()) return;
    const auto held = core.find(track.extensionListingId);
    if (!held || !*held) {
        track.extensionListingError = held ? "The saved listing is unavailable."
                                           : "Could not read the saved listing.";
        return;
    }
    try {
        const auto stored = decodeRecord((*held)->body);
        TrackListingIdentity identity{
            .service = coreText(&stored, "service"),
            .key = coreText(&stored, "key"),
            .ownerExtension = {},
            .ownerAccount = {},
            .instance = coreText(&stored, "instance"),
        };
        const auto scope = textMember(stored, "scope");
        if (scope == "account") {
            identity.accountScoped = true;
            const auto owner = core.listingObservationOwner(track.extensionListingId);
            if (!owner) {
                track.extensionListingError = "Could not verify account listing ownership.";
                return;
            }
            if (*owner) {
                identity.ownerExtension = (*owner)->extension;
                identity.ownerAccount = (*owner)->account;
            }
            if (track.extensionConnectionId.empty()
                && (identity.ownerAccount == "media"
                    || identity.ownerAccount == std::string_view(ExtensionCatalogue::extensionOwnerAccountToken)
                    || identity.instance == identity.service + "/media/recording/recording")) {
                const auto routed = routing.routeAccountListing(
                    identity.service, identity.key, identity.ownerExtension, identity.ownerAccount, identity.instance);
                if (routed.status == ServiceRouteResult::Status::Routed && !routed.connectionId.empty())
                    track.extensionConnectionId = routed.connectionId;
            }
            const auto prevRef = MediaRef::fromUri(track.path);
            const std::string extension = !identity.ownerExtension.empty() ? identity.ownerExtension
                : (prevRef ? prevRef->extensionId : identity.service);
            const std::string uri = !identity.ownerExtension.empty() || !prevRef
                ? MediaRef{extension, identity.key}.toUri()
                : track.path;
            if (!uri.empty() && track.path != uri) {
                const bool extensionChanged = prevRef && prevRef->extensionId != extension;
                track.path = uri;
                if (extensionChanged) {
                    track.extensionAlbumKey.clear();
                    track.extensionArtistKey.clear();
                    track.extensionEntities.reset();
                    track.extensionArtworkRef.clear();
                    track.extensionArtworkSha256.clear();
                    track.extensionArtworkWidth = 0;
                    track.extensionArtworkHeight = 0;
                }
            }
        } else if (scope == "public") {
            std::string savedCorePin;
            if (!track.queueOccurrenceBody.empty()) {
                try {
                    const auto occBody = decodeRecord(ByteView{
                        track.queueOccurrenceBody.data(), track.queueOccurrenceBody.size()});
                    const auto occConn = coreText(&occBody, "connection");
                    if (validConnectionTypeId(occConn)) savedCorePin = occConn;
                } catch (const CodecError &) {
                    track.extensionListingError = "Could not verify the saved account.";
                    return;
                }
            } else if (!track.isPublicExtensionListing() && validConnectionTypeId(track.extensionConnectionId)) {
                const auto connRow = core.find(track.extensionConnectionId);
                if (connRow && *connRow && (*connRow)->kind == "connection") {
                    savedCorePin = track.extensionConnectionId;
                }
            }
            if (!savedCorePin.empty()) {
                track.extensionConnectionId = savedCorePin;
            } else {
                track.extensionConnectionId.clear();
            }
            track.extensionListing = identity;
            auto route = !savedCorePin.empty()
                ? routing.routeTrack(track, ServiceRoutingTable::TrackUse::ExtensionAction)
                : routing.routePublicListing(identity.service, identity.key);
            if (savedCorePin.empty() && (route.status != ServiceRouteResult::Status::Routed || route.uri.empty())) {
                // Preserve the original bound listing ID while routing an eligible
                // public same-as alias member; never widen to account listings.
                struct PublicAliasChoice {
                    std::string listingId;
                    TrackListingIdentity identity;
                    ServiceRouteResult route;
                    bool isPrimary = false;
                };
                std::vector<PublicAliasChoice> choices;
                if (const auto aliasGroup = core.canonical(
                        AliasRelation::SameAs, track.extensionListingId);
                    aliasGroup && aliasGroup->members.size() > 1) {
                    for (const auto &memberId : aliasGroup->members) {
                        if (memberId == track.extensionListingId) continue;
                        const auto memberHeld = core.find(memberId);
                        if (!memberHeld || !*memberHeld || (*memberHeld)->kind != "listing") continue;
                        try {
                            const auto memberBody = decodeRecord((*memberHeld)->body);
                            if (textMember(memberBody, "scope") != "public") continue;
                            TrackListingIdentity memberIdentity{
                                .service = coreText(&memberBody, "service"),
                                .key = coreText(&memberBody, "key"),
                                .ownerExtension = {},
                                .ownerAccount = {},
                                .instance = coreText(&memberBody, "instance"),
                            };
                            auto memberRoute = routing.routePublicListing(memberIdentity.service, memberIdentity.key);
                            if (memberRoute.status == ServiceRouteResult::Status::Routed && !memberRoute.uri.empty()) {
                                const bool isPrimary = routing.primaryService(memberRoute.extensionId) == memberRoute.service;
                                choices.push_back({memberId, std::move(memberIdentity), std::move(memberRoute), isPrimary});
                            }
                        } catch (const CodecError &) {
                        }
                    }
                }
                if (!choices.empty()) {
                    std::ranges::sort(choices, [](const auto &a, const auto &b) {
                        if (a.isPrimary != b.isPrimary) return a.isPrimary > b.isPrimary;
                        if (a.route.service != b.route.service) return a.route.service < b.route.service;
                        return a.listingId < b.listingId;
                    });
                    identity = std::move(choices.front().identity);
                    route = std::move(choices.front().route);
                }
            }
            applyPublicListingRoute(track, route);
        } else {
            track.extensionListingError = "Could not read the saved listing.";
            return;
        }
        track.extensionListing = std::move(identity);
        track.missing = false;
    } catch (const CodecError &) {
        track.extensionListingError = "Could not read the saved listing.";
    }
}

// Lists rows as Core recorded them. Playback compares the one file it opens.
std::vector<Track> hydrateQueueTracks(const CoreStore &core, LegacySource::PlaybackWitnesses &bridge,
    const std::shared_ptr<const SourceIndex> &index,
    const std::optional<std::vector<std::string>> &roots,
    const std::vector<CorePlaylistOccurrence> &occurrences,
    const SourcePreferences &preferences, bool clearOccurrenceId, const ServiceRoutingTable &routing, bool timing = false)
{
    struct PendingLocalResolve {
        std::ptrdiff_t trackIndex = 0;
        SourceOccurrence occurrence;
        std::string fileId;
        std::string locator;
    };

    std::vector<Track> tracks;
    tracks.reserve(static_cast<std::ptrdiff_t>(occurrences.size()));
    std::vector<PendingLocalResolve> pending;
    pending.reserve(occurrences.size());
    std::vector<std::string> subjects;
    std::unordered_map<std::string, std::vector<std::ptrdiff_t>> subjectTracks;
    const bool hasBridgeWitnesses = bridge.hasWitnesses();

    for (const auto &row : occurrences)
        tracks.push_back(queueOccurrenceTrack(row.body, row.privateHints));
    if (timing) StartupTiming::mark("queue_rows_decoded");

    for (std::ptrdiff_t i = 0; i < static_cast<std::ptrdiff_t>(tracks.size()); ++i) {
        const auto &row = occurrences[static_cast<std::size_t>(i)];
        auto &track = tracks[i];
        const bool extensionMedia = track.hasServiceSource();
        if (!extensionMedia) track.missing = true;
        if (const auto occurrence = sourceOccurrenceFromBody(row.body, track.queueOccurrenceId, track.extensionConnectionId)) {
            bool resolvedOriginal = false;
            if (hasBridgeWitnesses && occurrence->original && !occurrence->original->connection
                && !occurrence->pinnedRelease) {
                std::string selected;
                const auto project = [&](const LocalDirectoryFile &file) {
                    selected = LocalCatalogue::representablePath(file.path);
                    if (!selected.empty()) {
                        applyHydratedTrack(&track, selected, LocalCatalogue::projectLocalFile(file, selected).first);
                    }
                };
                if (bridge.visitOriginal(core, occurrence->recording, occurrence->original->id, roots, project,
                        FileCheck::Recorded)
                    && !selected.empty()) {
                    resolvedOriginal = true;
                }
            }
            if (!resolvedOriginal) {
                const SourceWindow window{*occurrence, {}, {}};
                if (const auto decision = decideSources(index, window, {}, preferences).front();
                    decision && decision->actual) {
                    if (const auto *local = std::get_if<LocalSourceAddress>(&decision->actual->address)) {
                        pending.push_back({i, *occurrence, decision->actual->accepted.id, local->locator});
                    }
                }
            }
            auto &identity = track.localCatalogue.emplace();
            identity.recording = occurrence->recording;
            if (const auto group = index ? index->find(occurrence->recording) : nullptr) {
                identity.canonicalRecording = group->canonical;
            } else if (const auto canonicalGroup = core.canonical(AliasRelation::SameAs, occurrence->recording);
                       canonicalGroup && !canonicalGroup->canonical.empty()) {
                identity.canonicalRecording = canonicalGroup->canonical;
            }
            const std::string &subject = identity.canonicalRecording.empty()
                ? occurrence->recording
                : identity.canonicalRecording;
            auto &indices = subjectTracks[subject];
            if (indices.empty()) subjects.push_back(subject);
            indices.push_back(i);
        } else if (extensionMedia) {
            const auto match = resolveExtensionObservation(core, routing, track);
            if (match.found()) {
                auto &identity = track.localCatalogue.emplace();
                identity.recording = match.recordingId;
                identity.observedRecording = identity.recording;
                if (const auto canonicalGroup = core.canonical(AliasRelation::SameAs, match.recordingId);
                    canonicalGroup && !canonicalGroup->canonical.empty()) {
                    identity.canonicalRecording = canonicalGroup->canonical;
                } else {
                    identity.canonicalRecording = identity.recording;
                }
                if (!match.listingId.empty() && track.extensionListingId.empty())
                    track.extensionListingId = match.listingId;
                const std::string &subject = identity.canonicalRecording;
                auto &indices = subjectTracks[subject];
                if (indices.empty()) subjects.push_back(subject);
                indices.push_back(i);
            }
        }
        if (clearOccurrenceId) track.queueOccurrenceId.clear();
    }

    if (!pending.empty()) {
        std::vector<CoreStore::PlaylistRecordingQuery> queries;
        queries.reserve(pending.size());
        for (const auto &item : pending) {
            queries.push_back({item.occurrence.recording, item.fileId});
        }
        std::vector<bool> matched(pending.size(), false);
        (void)core.resolvePlaylistRecordings(queries, roots,
            [&](std::size_t idx, std::string_view, const CoreStore::LocalFileSummaryRow *summary,
                const LocalDirectoryFile *adHoc) {
                if (idx >= pending.size()) return;
                const auto &item = pending[idx];
                if (summary) {
                    if (summary->fileId != item.fileId || summary->path != item.locator
                        || (!summary->hasSummary && !summary->archiveSize)) return;
                    const std::string selected = LocalCatalogue::representablePath(summary->path);
                    if (selected.empty()) return;
                    applyHydratedTrack(&tracks[item.trackIndex], selected,
                        LocalCatalogue::projectLocalSummary(*summary, selected));
                    matched[idx] = true;
                } else if (adHoc) {
                    if (adHoc->id != item.fileId || adHoc->path != item.locator) return;
                    const std::string selected = LocalCatalogue::representablePath(adHoc->path);
                    if (selected.empty()) return;
                    applyHydratedTrack(&tracks[item.trackIndex], selected,
                        LocalCatalogue::projectLocalFile(*adHoc, selected).first);
                    matched[idx] = true;
                }
            }, {}, nullptr, FileCheck::Recorded);
        for (std::size_t i = 0; i < pending.size(); ++i) {
            if (matched[i]) continue;
            SourceAvailability fallbackAvailability;
            fallbackAvailability.unavailableLocalFiles.insert(pending[i].fileId);
            selectCoreFile(core, bridge, index, roots, pending[i].occurrence, preferences,
                &tracks[pending[i].trackIndex], std::move(fallbackAvailability), FileCheck::Recorded);
        }
    }

    if (timing) StartupTiming::mark("queue_identities_resolved");
    if (!subjects.empty()) {
        if (const auto installation = core.installation()) {
            const auto applyRating = [&](const std::string &subject, const ActiveRating &rating) {
                const auto it = subjectTracks.find(subject);
                if (it == subjectTracks.end()) return;
                if (rating.state == PersonalState::Unobserved) {
                    for (const std::ptrdiff_t idx : it->second) {
                        tracks[idx].hasUserRating = false;
                    }
                    return;
                }
                for (const std::ptrdiff_t idx : it->second) {
                    LocalCatalogue::applyActiveRating(tracks[idx], rating);
                }
            };
            const auto ratings = core.activeRatings(installation->listener, subjects);
            if (ratings && ratings->size() == subjects.size()) {
                for (std::size_t i = 0; i < subjects.size(); ++i) applyRating(subjects[i], (*ratings)[i]);
            } else {
                for (const auto &subject : subjects) {
                    const std::array single{subject};
                    const auto rating = core.activeRatings(installation->listener, single);
                    if (rating && !rating->empty()) applyRating(subject, rating->front());
                }
            }
            const auto applyPreference = [&](const std::string &subject, const ActivePreference &pref) {
                const auto it = subjectTracks.find(subject);
                if (it == subjectTracks.end()) return;
                for (const std::ptrdiff_t idx : it->second) {
                    LocalCatalogue::applyActivePreference(tracks[idx], pref);
                }
            };
            const auto prefs = core.activePreferences(installation->listener, subjects);
            if (prefs && prefs->size() == subjects.size()) {
                for (std::size_t i = 0; i < subjects.size(); ++i) applyPreference(subjects[i], (*prefs)[i]);
            } else {
                for (const auto &subject : subjects) {
                    const std::array single{subject};
                    const auto pref = core.activePreferences(installation->listener, single);
                    if (pref && !pref->empty()) applyPreference(subject, pref->front());
                }
            }
        }
    }
    if (timing) StartupTiming::mark("queue_ratings_read");
    const auto resolveUnboundPublicQueueListing = [&](Track &track) {
        if (track.localFile || !track.extensionListingId.empty() || !track.extensionConnectionId.empty()
            || !track.localCatalogue)
            return;
        const std::string &targetRec = !track.localCatalogue->canonicalRecording.empty()
            ? track.localCatalogue->canonicalRecording
            : track.localCatalogue->recording;
        if (targetRec.empty()) return;
        const auto sources = core.recordingSources(targetRec);
        if (!sources) return;
        struct PublicChoice {
            std::string listingId;
            TrackListingIdentity identity;
            ServiceRouteResult route;
            bool isPrimary = false;
        };
        std::vector<PublicChoice> choices;
        const auto tryPublicListing = [&](const std::string &candidateId) -> bool {
            const auto held = core.find(candidateId);
            if (!held || !*held || (*held)->kind != "listing") return false;
            try {
                const auto body = decodeRecord((*held)->body);
                if (textMember(body, "scope") != "public") return false;
                TrackListingIdentity identity{
                    .service = coreText(&body, "service"),
                    .key = coreText(&body, "key"),
                    .ownerExtension = {},
                    .ownerAccount = {},
                    .instance = coreText(&body, "instance"),
                };
                auto route = routing.routePublicListing(identity.service, identity.key);
                if (route.status == ServiceRouteResult::Status::Routed && !route.uri.empty()) {
                    const bool isPrimary = routing.primaryService(route.extensionId) == route.service;
                    choices.push_back({candidateId, std::move(identity),
                                       std::move(route), isPrimary});
                    return true;
                }
            } catch (const CodecError &) {
            }
            return false;
        };
        for (const auto &source : *sources) {
            if (source.kind != RecordingSourceKind::Listing || source.privateSource) continue;
            if (tryPublicListing(source.id)) continue;
            if (const auto aliasGroup = core.canonical(AliasRelation::SameAs, source.id);
                aliasGroup && aliasGroup->members.size() > 1) {
                for (const auto &memberId : aliasGroup->members) {
                    if (memberId == source.id) continue;
                    (void)tryPublicListing(memberId);
                }
            }
        }
        if (choices.empty()) return;
        std::ranges::sort(choices, [](const auto &a, const auto &b) {
            if (a.isPrimary != b.isPrimary) return a.isPrimary > b.isPrimary;
            if (a.route.service != b.route.service) return a.route.service < b.route.service;
            return a.listingId < b.listingId;
        });
        auto &chosen = choices.front();
        track.extensionListingId = chosen.listingId;
        track.extensionListing = std::move(chosen.identity);
        track.extensionConnectionId.clear();
        applyPublicListingRoute(track, chosen.route);
        track.missing = false;
    };
    for (std::ptrdiff_t i = 0; i < static_cast<std::ptrdiff_t>(tracks.size()); ++i) {
        auto &track = tracks[i];
        if (!track.extensionListingId.empty()) {
            readQueueListingIdentity(core, routing, track);
        } else if (textMember(occurrences[static_cast<std::size_t>(i)].body, "bound_to").empty()) {
            resolveUnboundPublicQueueListing(track);
        }
    }
    if (timing) StartupTiming::mark("queue_listings_resolved");
    return tracks;
}

std::string resolveLocalTrackRecording(CoreStore &core, const Track &track)
{
    if (!track.localFile) return {};
    const auto &nativePath = track.path;
    if (nativePath.empty()) return {};
    if (!track.localFile->adHoc) {
        if (const auto selected = core.ratingSelection(nativePath); selected && *selected) {
            const auto &held = **selected;
            if (held.file == track.localFile->id && !held.recording.empty()) {
                const bool witnessMatches = [&] {
                    if (held.version == track.localFile->placementVersion)
                        return !held.selectedSource || scanWitnessMatchesPersisted(*held.selectedSource, track.localFile->observed);
                    if (held.version < track.localFile->placementVersion || !held.selectedSource)
                        return false;
                    const auto published = core.isRatingPublicationSuccessor(
                        held.file, track.localFile->observed, *held.selectedSource);
                    return published && *published;
                }();
                if (witnessMatches) return held.recording;
            }
        }
    }
    std::string recording;
    (void)core.visitLocalFile(nativePath,
        {track.localFile->id, track.localFile->placementVersion},
        [&](const LocalDirectoryFile &file) {
            if (scanWitnessMatchesPersisted(track.localFile->observed, file.observed) && !file.recording.empty())
                recording = std::string(file.recording);
        });
    return recording;
}

// Appends every field of a value, so that a field added to Track counts too.
template <typename T>
void appendFields(std::string &out, const T &value)
{
    if constexpr (std::is_arithmetic_v<T> || std::is_enum_v<T>) {
        out.append(reinterpret_cast<const char *>(&value), sizeof(value));
    } else if constexpr (std::is_same_v<T, std::string> || std::is_same_v<T, Bytes>) {
        appendFields(out, value.size());
        out.append(reinterpret_cast<const char *>(value.data()), value.size());
    } else if constexpr (requires { value.has_value(); }) {
        appendFields(out, value.has_value());
        if (value) appendFields(out, *value);
    } else if constexpr (requires { value.begin(); }) {
        appendFields(out, value.size());
        for (const auto &item : value) appendFields(out, item);
    } else {
        // GCC 16 cannot write a structured binding pack to an LTO stream.
        template for (const auto &field : value) appendFields(out, field);
    }
}

std::vector<QueueOccurrenceInput> queueInputs(std::span<const Track> tracks, const CorePath &path,
                                              const QueueSession::PlaylistLinks &links = {},
                                              const std::function<std::optional<EntryProvenanceInput>(const Track &)> &provenanceFor = {},
                                              QueueSession::SavedCoreRows *saved = nullptr)
{
    std::vector<QueueOccurrenceInput> inputs;
    inputs.reserve(tracks.size());
    std::optional<CoreStore> reader;
    const auto ensureReader = [&]() -> CoreStore * {
        if (!reader) {
            auto core = CoreStore::open(path);
            if (core) reader.emplace(std::move(*core));
        }
        return reader ? &*reader : nullptr;
    };
    const auto isHeld = [&](std::string_view id, std::string_view kind) {
        if (id.empty()) return false;
        auto *core = ensureReader();
        if (!core) return false;
        if (saved) ++saved->lookups;
        const auto row = core->find(id);
        return row && *row && (*row)->kind == kind;
    };
    decltype(QueueSession::SavedCoreRows::rows) kept;
    std::string fields;
    for (const auto &track : tracks) {
        if (track.path.empty()) continue;
        const auto link = mapValue(links, track.queueOccurrenceId);
        const bool reusable = saved && !track.queueOccurrenceId.empty();
        std::size_t source = 0;
        if (reusable) {
            fields.clear();
            appendFields(fields, track);
            appendFields(fields, link);
            source = std::hash<std::string>{}(fields);
            auto held = saved->rows.extract(track.queueOccurrenceId);
            if (!held.empty() && held.mapped().source == source) {
                PlaylistOccurrenceInput occInput{held.mapped().body};
                if (provenanceFor) occInput.entryProvenance = provenanceFor(track);
                inputs.push_back({track.queueOccurrenceId, std::move(occInput), held.mapped().privateHints});
                kept.insert(std::move(held));
                continue;
            }
        }
        // Core keeps every record it holds, so an ID that was found stays valid.
        // A scan or an extension can still supply what is missing now.
        bool settled = true;
        auto [body, privateHints] = queueOccurrenceParts(track);
        if (saved) ++saved->built;
        if (!link.empty()) setMember(privateHints, "playlist_occurrence", stringValue(link));
        if (track.localFile && textMember(body, "recording").empty() && track.queueOccurrenceBody.empty()) {
            settled = false;
            if (auto *core = ensureReader()) {
                if (saved) ++saved->lookups;
                if (const auto recording = resolveLocalTrackRecording(*core, track); !recording.empty()) {
                    setMember(body, "recording", stringValue(recording));
                    setMember(body, "status", stringValue("resolved"));
                }
            }
        }
        if (const auto bound = textMember(body, "bound_to"); !bound.empty() && !isHeld(bound, prefix(bound))) {
            eraseMember(body, "bound_to");
            settled = false;
        }
        if (const auto conn = textMember(body, "connection"); !conn.empty() && !isHeld(conn, "connection")) {
            eraseMember(body, "connection");
            settled = false;
        }
        const auto *hintMap = get<Value::Map>(&privateHints);
        PlaylistOccurrenceInput occInput{encodeRecord(body)};
        if (provenanceFor) occInput.entryProvenance = provenanceFor(track);
        inputs.push_back({track.queueOccurrenceId, std::move(occInput),
            hintMap && !hintMap->empty() ? encodeRecord(privateHints) : Bytes{}});
        if (reusable && settled)
            kept.insert_or_assign(track.queueOccurrenceId,
                QueueSession::SavedCoreRows::Row{source, inputs.back().value.body, inputs.back().privateHints});
    }
    if (saved) saved->rows = std::move(kept);
    return inputs;
}

std::optional<PlaylistOccurrencePrivateMetadata> extensionOriginMetadata(const Track &track,
                                                                         bool includeMaskedSupplied = false)
{
    if (track.localFile || (!track.hasServiceSource() && track.extensionListingId.empty()))
        return std::nullopt;
    PlaylistOccurrencePrivateMetadata meta;
    if (const auto ref = MediaRef::fromUri(track.path)) {
        meta.extensionId = ref->extensionId;
        meta.mediaUri = track.path;
    } else if (isExtensionMedia(track.path) || track.path.starts_with("ext:")) {
        meta.mediaUri = track.path;
    }
    if (track.extensionListing) {
        if (!track.extensionListing->service.empty())
            meta.service = track.extensionListing->service;
        if (!track.extensionListing->key.empty())
            meta.serviceKey = track.extensionListing->key;
        if ((!meta.extensionId || meta.extensionId->empty()) && !track.extensionListing->ownerExtension.empty())
            meta.extensionId = track.extensionListing->ownerExtension;
    }
    if (includeMaskedSupplied) {
        const auto displayFields = track.persistedDisplayFields(Track::Destination::Private);
        if ((track.extensionAccountDisplayMask & Track::AccountDisplayTitle) != 0 && !displayFields.title.empty())
            meta.suppliedTitle = displayFields.title;
        if ((track.extensionAccountDisplayMask & Track::AccountDisplayDuration) != 0 && displayFields.durationMs > 0)
            meta.suppliedDurationMs = displayFields.durationMs;
    }
    if (!meta.extensionId && !meta.service && !meta.serviceKey && !meta.mediaUri
        && !meta.suppliedTitle && !meta.suppliedDurationMs)
        return std::nullopt;
    return meta;
}

std::vector<PlaylistOccurrenceInput> playlistMirrorInputs(const std::vector<Track> &tracks, const CorePath &path,
                                                          const ServiceRoutingTable *routing = nullptr,
                                                          const std::function<std::optional<EntryProvenanceInput>(const Track &)> &provenanceFor = {})
{
    std::vector<PlaylistOccurrenceInput> inputs;
    inputs.reserve(static_cast<std::size_t>(tracks.size()));
    std::optional<CoreStore> reader;
    const auto ensureReader = [&]() -> CoreStore * {
        if (!reader) {
            auto core = CoreStore::open(path);
            if (core) reader.emplace(std::move(*core));
        }
        return reader ? &*reader : nullptr;
    };
    const auto isHeld = [&](std::string_view id, std::string_view kind) {
        if (id.empty()) return false;
        auto *core = ensureReader();
        if (!core) return false;
        const auto row = core->find(id);
        return row && *row && (*row)->kind == kind;
    };
    for (const auto &track : tracks) {
        if (track.path.empty()) continue;
        const bool trackExplicitPublic = track.isPublicExtensionListing();
        const auto displayFields = track.persistedDisplayFields(Track::Destination::Private);
        auto body = object();
        auto display = object();
        setMember(display, "title", stringValue(displayFields.title));
        setMember(display, "artist", stringValue(displayFields.artistName));
        setMember(display, "album", stringValue(displayFields.albumTitle));
        setMember(display, "duration_ms", Value{static_cast<std::uint64_t>(std::max<std::int64_t>(0, displayFields.durationMs))});
        setMember(body, "display", std::move(display));
        std::string recording = track.localCatalogue ? track.localCatalogue->recording : std::string{};
        std::string extensionListing = track.extensionListingId;
        if (recording.empty() && track.localFile) {
            if (auto *core = ensureReader()) {
                recording = resolveLocalTrackRecording(*core, track);
            }
        } else if (track.hasServiceSource() && (recording.empty() || extensionListing.empty())) {
            if (auto *core = ensureReader()) {
                const auto &effectiveRouting = routing ? *routing : *ServiceRoutingTable::empty();
                const auto match = resolveExtensionObservation(*core, effectiveRouting, track);
                if (recording.empty() && !match.recordingId.empty())
                    recording = match.recordingId;
                if (extensionListing.empty() && !match.listingId.empty())
                    extensionListing = match.listingId;
            }
        }
        setMember(body, "recording", recording.empty() ? Value{} : stringValue(recording));
        setMember(body, "status", stringValue(!recording.empty() ? "resolved" : track.missing ? "missing" : "unresolved"));
        if (track.localFile) {
            const auto &id = track.localFile->id;
            if (isHeld(id, "file")) setMember(body, "bound_to", stringValue(id));
        } else if (!extensionListing.empty()) {
            if (auto *core = ensureReader()) {
                if (const auto rec = core->find(extensionListing); rec && *rec && (*rec)->kind == "listing") {
                    try {
                        const auto listingBody = decodeRecord((*rec)->body);
                        const auto storedScope = textMember(listingBody, "scope");
                        const bool scopeCompatible = (storedScope == "public")
                            || (storedScope == "account" && !trackExplicitPublic);
                        if (scopeCompatible) {
                            setMember(body, "bound_to", stringValue(extensionListing));
                        }
                    } catch (const CodecError &) {
                    }
                }
            }
        }
        bool savedOccurrencePin = false;
        if (!track.queueOccurrenceBody.empty()) {
            try {
                const auto occBody = decodeRecord(ByteView{
                    track.queueOccurrenceBody.data(), track.queueOccurrenceBody.size()});
                savedOccurrencePin = !textMember(occBody, "connection").empty();
            } catch (const CodecError &) {
            }
        }
        if ((!trackExplicitPublic || savedOccurrencePin) && validConnectionTypeId(track.extensionConnectionId)) {
            const auto &id = track.extensionConnectionId;
            if (isHeld(id, "connection")) setMember(body, "connection", stringValue(id));
        }
        inputs.push_back({encodeRecord(body), std::nullopt,
                          extensionOriginMetadata(track, /*includeMaskedSupplied=*/true),
                          provenanceFor ? provenanceFor(track) : std::nullopt});
    }
    return inputs;
}

QueueMetadata queueMetadata(const Json &snapshot)
{
    const int index = nj::getInt(snapshot, "index", -1);
    const int next = index < 0 ? -1 : nj::getInt(snapshot, "playNextInsertIndex", -1);
    return {{}, nj::getString(snapshot, "name"), index, next,
        normalizedQueueSourceKind(nj::getString(snapshot, "sourceKind")),
        nj::getString(snapshot, "sourcePlaylistCoreId"),
        nj::getString(snapshot, "sourceName"), queueSnapshotSavedAt(snapshot),
        queueSnapshotIsRadio(snapshot) ? nj::getString(snapshot, "id") : std::string{}};
}

std::vector<Track> snapshotTracks(const Json &snapshot)
{
    std::vector<Track> tracks;
    for (const auto &entry : nj::getArrayOrEmpty(snapshot, "tracks")) {
        auto track = QueueSession::snapshotTrackFromJson(entry.is_object() ? entry : Json::object());
        if (!track.path.empty()) tracks.push_back(std::move(track));
    }
    return tracks;
}

SourcePreferences sourcePreferences(const SettingsStore &state)
{
    SourcePreferences preferences;
    preferences.preferLocal = state.setting("playback.preferLocal") == "true";
    return preferences;
}


}

void QueueSession::hydrateListingIdentity(const CoreStore &core, const ServiceRoutingTable &routing, Track &track)
{
    if (!track.extensionListing && track.extensionListingError.empty())
        readQueueListingIdentity(core, routing, track);
}

QueueSession::QueueSession(PlayerCore &player, Database &database, PlaylistDatabase &playlists,
                           SettingsStore &state, bool legacyPlaylists)
    : m_loop(&muzaiten::native::EventLoop::requireCurrent()), m_player(player), m_database(database), m_playlists(playlists),
      m_legacyPlaylists(legacyPlaylists), m_state(state),
      m_saveTimer(*m_loop)
{
    const auto alive = m_alive.token();
    m_saveTimer.setSingleShot(true);
    m_saveTimer.setInterval(500);
    m_saveTimer.onTimeout([this, alive] { if (alive.alive()) saveQueueState(); });
    m_nativeConns.push_back(m_player.queueChanged.connectScoped(alive, [this] { syncQueueIdentity(); }));
    m_nativeConns.push_back(m_player.queueReset.connectScoped(alive, [this] { syncQueueIdentity(); }));
    m_playlistSyncMode = muzaiten::native::trimUnicode(m_state.setting("queue.playlistSyncMode")) == "live-mirror"
        ? PlaylistSyncMode::LiveMirror
        : PlaylistSyncMode::Staged;
    m_nativeConns.push_back(m_player.currentIndexChanged.connectScoped(alive, [this](int, bool) { scheduleQueueStateSave(); }));
    m_nativeConns.push_back(m_player.playNextRangeChanged.connectScoped(alive, [this]() { scheduleQueueStateSave(); }));
    m_nativeConns.push_back(m_player.queueTracksChanged.connectScoped(alive, [this](const std::vector<int> &) { scheduleQueueStateSave(); }));
    m_nativeConns.push_back(m_player.queueChanged.connectScoped(alive, [this]() {
        if (!m_pendingEphemeralPaths.empty()) {
            const auto &q = m_player.queue();
            for (const std::string &path : m_pendingEphemeralPaths) {
                const std::string pathStd = path;
                for (int i = static_cast<int>(q.size()) - 1; i >= 0; --i) {
                    const auto &tr = q.at(static_cast<std::size_t>(i));
                    if (tr.path == pathStd && !tr.queueOccurrenceId.empty()) {
                        const std::string qOcc = tr.queueOccurrenceId;
                        if (!m_ephemeralOccurrenceIds.contains(qOcc)) {
                            m_ephemeralOccurrenceIds.insert(qOcc);
                            break;
                        }
                    }
                }
            }
            m_pendingEphemeralPaths.clear();
        }
        if (!m_ephemeralOccurrenceIds.empty() || !m_explicitEphemeralIds.empty()) {
            std::unordered_set<std::string> liveIds;
            for (const Track &t : m_player.queue()) {
                if (t.queueOccurrenceId.empty()) continue;
                const std::string qOcc = t.queueOccurrenceId;
                liveIds.insert(qOcc);
                if (m_explicitEphemeralIds.contains(qOcc)) {
                    m_ephemeralOccurrenceIds.insert(qOcc);
                }
            }
            intersectSet(m_ephemeralOccurrenceIds, liveIds);
        }
    }));
    m_nativeConns.push_back(m_player.aboutToAddTracks.connectScoped(
        alive, [this](const std::vector<Track> &tracks) {
            prepareQueueForTrackAddition(std::vector<Track>(tracks.begin(), tracks.end()));
        }));
    m_nativeConns.push_back(m_player.aboutToInjectLibraryTrack.connectScoped(
        alive, [this](const Track &track) { prepareQueueForLibraryInjection(track); }));
    m_nativeConns.push_back(m_player.radioActiveChanged.connectScoped(alive, [this](bool active) {
        if (active) markQueueAsSpontaneous();
    }));
}

Json QueueSession::snapshotTrackToJson(const Track &track, bool core, bool includeListingIdentity)
{
    auto json = trackToJson(track);
    if (core) {
        if (includeListingIdentity && track.extensionListing) {
            const auto &listing = *track.extensionListing;
            json["listingIdentity"] = Json{
                {"service", listing.service},
                {"key", listing.key},
                {"ownerExtension", listing.ownerExtension},
                {"ownerAccount", listing.ownerAccount},
                {"instance", listing.instance},
                {"accountScoped", listing.accountScoped},
            };
        }
        if (includeListingIdentity && !track.extensionListingError.empty())
            json["listingError"] = track.extensionListingError;
        json["occurrenceId"] = track.queueOccurrenceId;
        const auto occBytes = occurrenceBytes(queueOccurrenceBody(track));
        json["coreOccurrence"] = muzaiten::native::toBase64(
            std::span<const std::uint8_t>(occBytes.data(), occBytes.size()));
        if (track.localCatalogue) {
            Json catalogue = Json::object();
            if (!track.localCatalogue->recording.empty())
                catalogue["recording"] = track.localCatalogue->recording;
            if (!track.localCatalogue->canonicalRecording.empty())
                catalogue["canonicalRecording"] = track.localCatalogue->canonicalRecording;
            if (!track.localCatalogue->observedRecording.empty())
                catalogue["observedRecording"] = track.localCatalogue->observedRecording;
            if (!catalogue.empty()) json["localCatalogue"] = std::move(catalogue);
        }
        if (track.localFile && !track.localFile->id.empty()) {
            Json file = {
                {"id", track.localFile->id},
                {"placementVersion", std::to_string(track.localFile->placementVersion)},
                {"size", std::to_string(track.localFile->observed.signature.size)},
                {"mtimeSeconds", std::to_string(track.localFile->observed.signature.mtimeSeconds)},
                {"device", std::to_string(track.localFile->observed.device)},
                {"inode", std::to_string(track.localFile->observed.inode)},
                {"ctimeSeconds", std::to_string(track.localFile->observed.ctimeSeconds)},
                {"ctimeNanoseconds", track.localFile->observed.ctimeNanoseconds},
            };
            if (track.localFile->observed.signature.mtimeNanoseconds)
                file["mtimeNanoseconds"] = *track.localFile->observed.signature.mtimeNanoseconds;
            if (track.localFile->adHoc)
                file["adHoc"] = true;
            json["localFile"] = std::move(file);
        }
        if (track.mpdCatalogue)
            json["mpdCatalogue"] = true;
    }
    return json;
}

Track QueueSession::snapshotTrackFromJson(const Json &object)
{
    auto track = trackFromJson(object);
    if (const Json *saved = nj::findField(object, "savedExtensionConnectionId"); saved && saved->is_string())
        track.extensionConnectionId = nj::getStringOr(*saved);
    const Json listing = nj::getObjectOrEmpty(object, "listingIdentity");
    if (!listing.empty()) {
        track.extensionListing = TrackListingIdentity{
            .service = nj::getString(listing, "service"),
            .key = nj::getString(listing, "key"),
            .ownerExtension = nj::getString(listing, "ownerExtension"),
            .ownerAccount = nj::getString(listing, "ownerAccount"),
            .instance = nj::getString(listing, "instance"),
            .accountScoped = nj::getBool(listing, "accountScoped"),
        };
    }
    track.extensionListingError = nj::getString(object, "listingError");
    track.queueOccurrenceId = nj::getString(object, "occurrenceId");
    if (const auto decodedOcc = muzaiten::native::fromBase64(nj::getString(object, "coreOccurrence"))) {
        track.queueOccurrenceBody = *decodedOcc;
    } else {
        track.queueOccurrenceBody.clear();
    }
    if (const Json *catalogueVal = nj::findField(object, "localCatalogue"); catalogueVal && catalogueVal->is_object()) {
        LocalCatalogueIdentity identity;
        identity.recording = nj::getString(*catalogueVal, "recording");
        identity.canonicalRecording = nj::getString(*catalogueVal, "canonicalRecording");
        identity.observedRecording = nj::getString(*catalogueVal, "observedRecording");
        if (!identity.recording.empty() || !identity.canonicalRecording.empty()
            || !identity.observedRecording.empty())
            track.localCatalogue = std::move(identity);
    }
    if (const Json *fileVal = nj::findField(object, "localFile"); fileVal && fileVal->is_object()) {
        const std::string id = nj::getString(*fileVal, "id");
        if (!id.empty()) {
            LocalFileIdentity identity;
            identity.id = id;
            identity.placementVersion = parseInt64Or(nj::getString(*fileVal, "placementVersion"), 0);
            identity.observed.signature.size = parseInt64Or(nj::getString(*fileVal, "size"), 0);
            identity.observed.signature.mtimeSeconds = parseInt64Or(nj::getString(*fileVal, "mtimeSeconds"), 0);
            if (nj::hasField(*fileVal, "mtimeNanoseconds"))
                identity.observed.signature.mtimeNanoseconds = nj::getInt(*fileVal, "mtimeNanoseconds");
            identity.observed.device = parseUint64Or(nj::getString(*fileVal, "device"), 0);
            identity.observed.inode = parseUint64Or(nj::getString(*fileVal, "inode"), 0);
            identity.observed.ctimeSeconds = parseInt64Or(nj::getString(*fileVal, "ctimeSeconds"), 0);
            identity.observed.ctimeNanoseconds = nj::getInt(*fileVal, "ctimeNanoseconds");
            identity.adHoc = nj::getBool(*fileVal, "adHoc", false);
            track.localFile = std::move(identity);
        }
    }
    track.mpdCatalogue = nj::getBool(object, "mpdCatalogue", false);
    return track;
}

void QueueSession::bindCore(DomainCoordinator &owner)
{
    m_core = &owner;
    m_hydratedSnapshotRouting = m_serviceRouting ? m_serviceRouting() : ServiceRoutingTable::empty();
    owner.observeQueueChanges(m_alive.token(), [this](bool snapshots) {
        if (!snapshots || m_refreshStopped) return;
        snapshotsChanged();
        if (m_coreSnapshotsRequested) refreshCoreSnapshots();
    });
    owner.observeSavedQueueInvalidation(m_alive.token(), [this](bool immediate) {
        m_hydratedSnapshots.clear();
        m_hydratedSnapshotRevision.reset();
        if (!m_restored || m_refreshStopped) return;
        snapshotsChanged();
        if (!m_coreSnapshotsRequested || (m_coreSnapshotsEmpty && !m_coreSnapshotReading)) return;
        if (immediate) refreshCoreSnapshots();
        else scheduleCoreSnapshotRefresh();
    });
}

void QueueSession::serviceRoutingChanged()
{
    if (!m_core || !m_restored || m_refreshStopped) return;
    const auto routing = m_serviceRouting ? m_serviceRouting() : ServiceRoutingTable::empty();
    if (m_hydratedSnapshotRouting && routing
        && effectiveSnapshotRoutingEqual(*m_hydratedSnapshotRouting, *routing)) return;
    m_hydratedSnapshotRouting = routing;
    snapshotsChanged();
    if (!m_coreSnapshotReading && !m_hydratedSnapshotHasExtensionTracks) return;
    m_hydratedSnapshots.clear();
    m_hydratedSnapshotRevision.reset();
    scheduleCoreSnapshotRefresh();
}

QueueSession::~QueueSession()
{
    m_alive.invalidate();
    m_saveTimer.stop();
}

void QueueSession::stopRefreshing()
{
    m_refreshStopped = true;
    m_coreSnapshotRefreshPending = false;
    m_saveTimer.stop();
}

bool QueueSession::scheduleCoreSnapshotRefresh()
{
    if (m_refreshStopped || !m_core || !m_restored) return false;
    if (!m_coreSnapshotRefreshPending) {
        m_coreSnapshotRefreshPending = true;
        muzaiten::native::postGuarded(*m_loop, m_alive.token(), [this] {
            if (m_coreSnapshotRefreshPending) refreshCoreSnapshots();
        });
    }
    return m_coreSnapshotRefreshPending;
}

struct QueueSession::SnapshotRead {
    CorePath path;
    std::shared_ptr<const SourceIndex> index;
    SourcePreferences preferences;
    std::shared_ptr<const ServiceRoutingTable> routing;
    std::optional<std::vector<std::string>> roots;
    std::unordered_map<std::string, HydratedSnapshotCache> cache;
    std::optional<std::int64_t> revision;
    bool hasExtensionTracks = false;
    Json root;

    CoreResult<void> load(const CoreStore &core, const std::function<bool()> &cancelled);
};

bool QueueSession::requestCoreSnapshots()
{
    if (!m_core) return false;
    m_coreSnapshotsRequested = true;
    if (!m_coreSnapshotReading) refreshCoreSnapshots();
    return true;
}

void QueueSession::refreshCoreSnapshots()
{
    m_coreSnapshotRefreshPending = m_coreSnapshotReading;
    if (m_refreshStopped || !m_core || !m_coreSnapshotsRequested || m_coreSnapshotReading) return;
    const auto preferences = sourcePreferences(m_state);
    const auto routing = m_serviceRouting ? m_serviceRouting() : ServiceRoutingTable::empty();
    if (m_hydratedSnapshotPreferLocal != preferences.preferLocal
        || (m_hydratedSnapshotHasExtensionTracks && (!m_hydratedSnapshotRouting || !routing
            || !effectiveSnapshotRoutingEqual(*m_hydratedSnapshotRouting, *routing)))) {
        m_hydratedSnapshots.clear();
    }
    auto read = std::make_shared<SnapshotRead>(SnapshotRead{
        m_core->ratingCorePath(), m_core->sourceIndex(), preferences, routing, m_coreSourceRoots,
        std::move(m_hydratedSnapshots), m_hydratedSnapshotRevision, false, {}});
    m_coreSnapshotReading = true;
    const auto done = [this, read](CoreResult<PairedCut> result) {
        m_coreSnapshotReading = false;
        if (m_refreshStopped) return;
        if (m_coreSnapshotRefreshPending) return refreshCoreSnapshots();
        if (!result) return failed(result.error().detail);
        m_hydratedSnapshots = std::move(read->cache);
        m_hydratedSnapshotRevision = read->revision;
        m_hydratedSnapshotPreferLocal = read->preferences.preferLocal;
        m_hydratedSnapshotRouting = read->routing;
        m_hydratedSnapshotHasExtensionTracks = read->hasExtensionTracks;
        m_coreSnapshotsEmpty = m_hydratedSnapshots.empty();
        m_coreSnapshotsLoaded = true;
        ++m_coreSnapshotRefreshCount;
        coreSnapshotsReady(std::make_shared<const Json>(std::move(read->root)));
    };
    const auto sent = m_core->readPair(m_alive.token(), [read](const PairedRead &pair, const auto &cancelled) {
        return read->load(pair.core, cancelled);
    }, done);
    if (!sent) done(std::unexpected(sent.error()));
}

CoreResult<void> QueueSession::SnapshotRead::load(const CoreStore &core, const std::function<bool()> &cancelled)
{
    const auto docs = core.savedQueues();
    if (!docs) return std::unexpected(docs.error());
    const auto current = core.localCatalogueRevision();
    if (!current || revision != current->revision) cache.clear();
    revision = current ? std::optional(current->revision) : std::nullopt;
    std::optional<LegacySource::PlaybackWitnesses> bridge;
    std::unordered_map<std::string, HydratedSnapshotCache> nextCache;
    nextCache.reserve(static_cast<std::ptrdiff_t>(docs->size()));
    Json saved = Json::array();
    Json autoRing = Json::array();
    Json radio = Json::array();
    for (const auto &doc : *docs) {
        if (cancelled()) return std::unexpected(CoreError{CoreErrorCode::Cancelled, "Queue read cancelled"});
        const auto &metadata = doc.metadata;
        const std::string docId = doc.id;
        const std::string fingerprint = snapshotOccurrencesFingerprint(doc.occurrences);
        Json tracks = Json::array();
        bool docHasExtensionTracks = false;
        const auto cached = cache.find(docId);
        if (cached != cache.cend() && cached->second.fingerprint == fingerprint) {
            tracks = cached->second.tracks;
            docHasExtensionTracks = cached->second.hasExtensionTracks;
        } else {
            if (!bridge) bridge.emplace(path);
            for (const auto &track : hydrateQueueTracks(core, *bridge, index, roots,
                    doc.occurrences, preferences, /*clearOccurrenceId=*/false, *routing)) {
                if (trackUsesServiceRouting(track)) docHasExtensionTracks = true;
                tracks.push_back(snapshotTrackToJson(track, true, /*includeListingIdentity=*/true));
            }
        }
        hasExtensionTracks |= docHasExtensionTracks;
        nextCache.insert_or_assign(docId, HydratedSnapshotCache{fingerprint, tracks, docHasExtensionTracks});
        Json snapshot = {
            {"id", doc.id},
            {"key", metadata.key},
            {"name", metadata.name},
            {"savedAt", static_cast<std::int64_t>(metadata.savedAt)},
            {"index", static_cast<std::int64_t>(metadata.currentIndex)},
            {"playNextInsertIndex", static_cast<std::int64_t>(metadata.playNextIndex)},
            {"sourceKind", metadata.sourceKind},
            {"sourcePlaylistCoreId", metadata.sourcePlaylist},
            {"sourceName", metadata.sourceName},
            {"tracks", std::move(tracks)},
        };
        if (doc.role == "radio") {
            snapshot["source"] = "radio";
            radio.push_back(std::move(snapshot));
        } else if (doc.role == "auto") {
            autoRing.push_back(std::move(snapshot));
        } else {
            saved.push_back(std::move(snapshot));
        }
    }
    cache = std::move(nextCache);
    root = Json{
        {"saved", std::move(saved)},
        {"backlog", std::move(autoRing)},
        {"radioBacklog", std::move(radio)},
    };
    return {};
}

bool QueueSession::submitCore(muzaiten::domain::CoreCommand command, bool current)
{
    const auto *queue = std::get_if<QueueCommand>(&command.body);
    const bool replacesCurrent = current && queue && std::holds_alternative<ReplaceCurrentQueue>(queue->body);
    const std::uint64_t seq = current ? ++m_coreSaveSeq : 0;
    const auto report = [this, current, seq](const CoreError &error) {
        if (current) {
            muzaiten::native::logWarnf("QueueSession: Core queue save failed (code=%d): %s",
                                       static_cast<int>(error.code), error.detail.c_str());
            if (seq == m_coreSaveSeq) {
                m_savedStructureFingerprint.clear();
                m_coreCursor.reset();
                m_coreSaveFailed = true;
            }
        }
        failed(error.detail);
        if (current && error.code == CoreErrorCode::Busy && seq == m_coreSaveSeq) scheduleQueueStateSave();
    };
    const auto admitted = m_core->submit(m_alive.token(), std::move(command), [this, report, current, replacesCurrent, seq](auto result) {
        if (!result) report(result.error());
        else if (current) {
            if (seq == m_coreSaveSeq) {
                m_coreSaveFailed = false;
            }
            if (replacesCurrent) {
                m_knownCoreOccurrences.clear();
                for (const auto &id : result->occurrenceIds) m_knownCoreOccurrences.insert(id);
            }
        }
    });
    if (!admitted) report(admitted.error());
    return admitted.has_value();
}

std::function<void(const CoreCommandOutcome *)> QueueSession::beginExtensionEnqueue(bool playNext)
{
    ++m_pendingExtensionEnqueues;
    return [this, playNext, key = m_queueId, revision = m_player.queueRevision()](const CoreCommandOutcome *outcome) {
        finishExtensionEnqueue(outcome, playNext, key, revision);
    };
}

void QueueSession::finishExtensionEnqueue(const CoreCommandOutcome *outcome, bool playNext,
    const std::string &admittedKey, std::uint64_t admittedRevision)
{
    assert(m_pendingExtensionEnqueues > 0);
    const bool initialize = outcome && outcome->createdCurrentQueue && m_queueId == admittedKey
        && m_player.queueRevision() == admittedRevision;
    if (outcome && !outcome->committedQueueAppend.empty()
        && (outcome->committedQueueKey == m_queueId || initialize)) {
        std::unordered_set<std::string> present;
        for (const auto &track : m_player.queue()) present.insert(track.queueOccurrenceId);
        std::vector<Track> tracks;
        std::vector<std::pair<std::ptrdiff_t, Track>> placements;
        for (const auto &row : outcome->committedQueueAppend) {
            auto track = queueOccurrenceTrack(decodeRecord(row.body),
                row.privateHints.empty() ? Value{} : decodeRecord(row.privateHints));
            if (track.path.empty()) continue;
            const std::string qOcc = track.queueOccurrenceId;
            if (present.contains(qOcc)) {
                m_knownCoreOccurrences.insert(qOcc);
                continue;
            }
            // A previously projected row missing from the live queue is a native removal.
            if (outcome->replayed && m_knownCoreOccurrences.contains(qOcc)) continue;
            m_knownCoreOccurrences.insert(qOcc);
            if (outcome->replayed) placements.push_back({static_cast<std::ptrdiff_t>(row.place), std::move(track)});
            else tracks.push_back(std::move(track));
        }
        if (!tracks.empty() || !placements.empty()) {
            const auto routing = m_serviceRouting ? m_serviceRouting() : ServiceRoutingTable::empty();
            if (m_core) {
                if (const auto core = CoreStore::open(m_core->ratingCorePath())) {
                    for (Track &track : tracks) hydrateListingIdentity(*core, *routing, track);
                    for (auto &[place, track] : placements) hydrateListingIdentity(*core, *routing, track);
                }
            }
            if (m_extensionTrackHydrator) {
                if (!tracks.empty()) m_extensionTrackHydrator(tracks);
                if (!placements.empty()) {
                    std::vector<Track> placedTracks;
                    placedTracks.reserve(static_cast<std::ptrdiff_t>(placements.size()));
                    for (const auto &[place, track] : placements) placedTracks.push_back(track);
                    m_extensionTrackHydrator(placedTracks);
                    for (std::size_t i = 0; i < placements.size() && i < placedTracks.size(); ++i)
                        placements[i].second = std::move(placedTracks[i]);
                }
            }
            const bool matchesCommittedBase = !m_deferredQueueSave && !m_coreSaveFailed
                && outcome->committedQueueKey == m_queueId
                && m_queueSourceKind == "queue"
                && m_savedStructureFingerprint == currentQueueStructureFingerprint()
                && m_coreCursor == std::pair{m_player.queueIndex(), m_player.playNextInsertIndex()};
            if (!hasObservedLink())
                markQueueAsSpontaneous(m_queueId.empty() ? outcome->committedQueueKey : m_queueId);
            const bool wasSuppressed = std::exchange(m_suppressPlaylistMirror, true);
            if (!placements.empty()) m_player.restoreEnqueuedTracks(placements);
            else if (playNext && m_player.queueIndex() >= 0) m_player.playTracksNext(std::vector<Track>(tracks.begin(), tracks.end()));
            else {
                const auto &queue = m_player.queue();
                int row = static_cast<int>(queue.size());
                while (row > m_player.queueIndex() + 1
                       && m_generatedIds.contains(queue.at(static_cast<std::size_t>(row - 1)).queueOccurrenceId)) {
                    --row;
                }
                if (row == static_cast<int>(queue.size())) m_player.appendTracks(std::vector<Track>(tracks.begin(), tracks.end()));
                else {
                    // The writer appended at the physical tail. Persist the
                    // manual insertion ahead of recommendations as an edit.
                    m_deferredQueueSave = true;
                    m_player.insertTracksAt(row, std::vector<Track>(tracks.begin(), tracks.end()));
                }
            }
            if (playNext && hasObservedLink()) {
                std::vector<std::string> detours;
                for (const auto &row : m_player.queue()) {
                    const std::string qOcc = row.queueOccurrenceId;
                    if (!present.contains(qOcc)) detours.push_back(qOcc);
                }
                markDetours(detours);
            }
            m_suppressPlaylistMirror = wasSuppressed;
            if (matchesCommittedBase && !m_deferredQueueSave) {
                m_savedStructureFingerprint = currentQueueStructureFingerprint();
                m_coreCursor = std::pair{m_player.queueIndex(), m_player.playNextInsertIndex()};
            }
        }
    }
    if (--m_pendingExtensionEnqueues == 0 && std::exchange(m_deferredQueueSave, false))
        scheduleQueueStateSave();
}

void QueueSession::restoreEphemeralIds(const Json &ids, const Json &generated,
                                       const std::string &autoplayRun, const std::string &autoplayVia,
                                       const Json *generatedProvenance)
{
    const std::string previousRun = m_autoplayRun;
    std::unordered_set<std::string> live;
    for (const auto &track : m_player.queue()) {
        if (!track.queueOccurrenceId.empty()) live.insert(track.queueOccurrenceId);
    }
    if (ids.is_array()) {
        for (const auto &id : ids) {
            if (!id.is_string()) continue;
            const auto occurrence = nj::getStringOr(id);
            if (!occurrence.empty() && live.contains(occurrence)) {
                m_explicitEphemeralIds.insert(occurrence);
                m_ephemeralOccurrenceIds.insert(occurrence);
            }
        }
    }
    if (generated.is_array()) {
        for (const auto &id : generated) {
            if (!id.is_string()) continue;
            const auto occurrence = nj::getStringOr(id);
            if (live.contains(occurrence) && m_explicitEphemeralIds.contains(occurrence)) {
                m_generatedIds.insert(occurrence);
            }
        }
    }

    // Recompute provenance strictly for live generated rows.
    m_generatedProvenance.clear();
    const std::string validatedTopRun = isValidEntryRunId(autoplayRun) ? autoplayRun : std::string{};
    const std::string validatedTopVia = isValidEntryVia(autoplayVia) ? autoplayVia : std::string{};

    std::string restoredRun;
    std::string restoredVia;
    if (generatedProvenance != nullptr) {
        if (generatedProvenance->is_object()) {
            const Json &provObj = *generatedProvenance;
            std::string lastRun, lastVia, matchedTopVia;
            bool topRunMatched = false;
            for (const auto &track : m_player.queue()) {
                const std::string occ = track.queueOccurrenceId;
                if (occ.empty() || !m_generatedIds.contains(occ)) continue;
                const Json *entryVal = nj::findField(provObj, track.queueOccurrenceId);
                if (!entryVal || !entryVal->is_object()) continue;
                const Json *viaVal = nj::findField(*entryVal, "via");
                const Json *runVal = nj::findField(*entryVal, "run");
                const std::string via = (viaVal && viaVal->is_string() && isValidEntryVia(nj::getStringOr(*viaVal)))
                    ? nj::getStringOr(*viaVal) : std::string{};
                const std::string run = (runVal && runVal->is_string() && isValidEntryRunId(nj::getStringOr(*runVal)))
                    ? nj::getStringOr(*runVal) : std::string{};
                if (via.empty() && run.empty()) continue;
                m_generatedProvenance.insert_or_assign(occ, std::pair<std::string, std::string>{via, run});
                if (!run.empty()) {
                    lastRun = run;
                    lastVia = via;
                    if (!validatedTopRun.empty() && run == validatedTopRun) {
                        topRunMatched = true;
                        if (!via.empty()) matchedTopVia = via;
                    }
                }
            }
            if (topRunMatched) {
                restoredRun = validatedTopRun;
                restoredVia = !validatedTopVia.empty() ? validatedTopVia : matchedTopVia;
            } else if (!lastRun.empty()) {
                restoredRun = lastRun;
                restoredVia = lastVia;
            }
        }
    } else {
        // Legacy settings payload without per-occurrence generated_provenance.
        const bool hasLiveGenerated = std::ranges::any_of(m_player.queue(), [this](const Track &track) {
            return !track.queueOccurrenceId.empty() && m_generatedIds.contains(track.queueOccurrenceId);
        });
        if (hasLiveGenerated) {
            const std::string legacyVia = !validatedTopVia.empty()
                ? validatedTopVia
                : (autoplayVia.empty() ? "autoplay" : std::string{});
            if (!validatedTopRun.empty() || !legacyVia.empty()) {
                for (const auto &track : m_player.queue()) {
                    const std::string occ = track.queueOccurrenceId;
                    if (occ.empty() || !m_generatedIds.contains(occ)) continue;
                    m_generatedProvenance.insert_or_assign(occ, std::pair<std::string, std::string>{legacyVia, validatedTopRun});
                }
            }
            if (!validatedTopRun.empty()) {
                restoredRun = validatedTopRun;
                restoredVia = validatedTopVia;
            }
        }
    }

    m_autoplayRun = restoredRun;
    m_autoplayVia = restoredVia;
    if (m_autoplayRun != previousRun) autoplayRunChanged();
}

void QueueSession::writeGeneratedProvenance(Json &target, const Json &generated) const
{
    if (!generated.is_array() || generated.empty()) return;
    Json provenance = Json::object();
    std::string fallbackRun, fallbackVia, activeRunVia;
    bool activeRunLive = false;
    for (const Json &idVal : generated) {
        const std::string occ = nj::getStringOr(idVal);
        if (occ.empty()) continue;
        if (const auto it = m_generatedProvenance.find(occ); it != m_generatedProvenance.cend()) {
            const std::string via = isValidEntryVia(it->second.first) ? it->second.first : std::string{};
            const std::string run = isValidEntryRunId(it->second.second) ? it->second.second : std::string{};
            Json entry = Json::object();
            if (!via.empty()) entry["via"] = via;
            if (!run.empty()) entry["run"] = run;
            if (!entry.empty()) provenance[occ] = std::move(entry);
            if (!run.empty()) {
                fallbackRun = run;
                fallbackVia = via;
                if (run == m_autoplayRun) {
                    activeRunLive = true;
                    if (!via.empty()) activeRunVia = via;
                }
            }
        }
    }
    if (!provenance.empty()) {
        target["generated_provenance"] = std::move(provenance);
    }
    const std::string topRun = (activeRunLive && isValidEntryRunId(m_autoplayRun))
        ? m_autoplayRun
        : fallbackRun;
    const std::string topVia = activeRunLive
        ? (isValidEntryVia(m_autoplayVia) ? m_autoplayVia : activeRunVia)
        : fallbackVia;
    if (!topRun.empty()) {
        target["autoplay_run"] = topRun;
        if (!topVia.empty()) target["autoplay_via"] = topVia;
    }
}

static Json leftOutJson(const std::set<std::string> &entries)
{
    Json out = Json::array();
    for (const auto &entry : entries) out.push_back(entry);
    return out;
}

static std::set<std::string> leftOutFromJson(const Json &entries)
{
    std::set<std::string> out;
    for (const auto &entry : entries)
        if (entry.is_string()) out.insert(nj::getStringOr(entry));
    return out;
}

void QueueSession::saveCoreEphemeralIds()
{
    if (m_explicitEphemeralIds.empty() && m_generatedIds.empty() && m_playlistLeftOut.empty()
        && m_savedEphemeralJson.empty()) return;
    Json ids = Json::array();
    Json generated = Json::array();
    for (const auto &track : m_player.queue()) {
        if (track.queueOccurrenceId.empty()) continue;
        const std::string occ = track.queueOccurrenceId;
        if (m_explicitEphemeralIds.contains(occ)) ids.push_back(track.queueOccurrenceId);
        if (m_generatedIds.contains(occ)) generated.push_back(track.queueOccurrenceId);
    }
    const std::string key = "queue.ephemeral";
    Json payload = {
        {"key", m_queueId},
        {"ids", ids},
        {"generated", generated},
    };
    writeGeneratedProvenance(payload, generated);
    if (!m_playlistLeftOut.empty()) payload["left_out"] = leftOutJson(m_playlistLeftOut);
    const auto encoded = ids.empty() && m_playlistLeftOut.empty() ? std::string{} : nj::dumpJson(payload);
    if (encoded == m_savedEphemeralJson) return;
    if (encoded.empty() ? m_state.removeSetting(key) : m_state.setSetting(key, encoded)) {
        m_savedEphemeralJson = encoded;
    }
}

void QueueSession::saveCoreQueueState()
{
    const auto fingerprint = currentQueueStructureFingerprint();
    QueueCommand command;
    const int index = m_player.queueIndex();
    const int next = index < 0 ? -1 : m_player.playNextInsertIndex();
    const auto cursor = std::pair{index, next};
    if (!m_coreSaveFailed && fingerprint == m_savedStructureFingerprint) {
        if (m_coreCursor == cursor) return;
        command.body = UpdateQueueCursor{m_queueId, index, next};
    } else {
        QueueMetadata metadata{m_queueId, {}, index, next,
            m_queueSourceKind, m_queueSourcePlaylistCoreId, m_queueSourceName,
            nowEpochSecs(), {}};
        command.body = ReplaceCurrentQueue{std::move(metadata), queueInputs(m_player.queue(), m_core->ratingCorePath(), m_playlistLinks,
            [this](const Track &track) { return queueEntryProvenanceForTrack(track); }, &m_savedCoreRows)};
    }
    if (submitCore({newQueueIdentity(), std::move(command), {}}, true)) {
        m_savedStructureFingerprint = fingerprint;
        m_coreCursor = cursor;
    }
}

void QueueSession::flushCoreQueue(std::function<void(bool)> done)
{
    if (!m_core || !m_restored) {
        done(true);
        return;
    }
    m_saveTimer.stop();
    m_core->flush(m_alive.token(), [this, done = std::move(done)](bool drained) mutable {
        if (!drained) {
            done(false);
            return;
        }
        saveQueueState();
        m_core->flush(m_alive.token(), [this, done = std::move(done)](bool saved) {
            if (m_coreSnapshotRefreshPending) refreshCoreSnapshots();
            done(saved && !m_coreSaveFailed);
        });
    });
}

void QueueSession::setCoreSourceDirectories(const std::vector<ScanRoot> &roots)
{
    std::optional<std::vector<std::string>> scope;
    if (!roots.empty()) {
        auto &enabled = scope.emplace();
        for (const auto &root : roots)
            if (root.libraryEnabled) enabled.push_back(cleanFsPathStd(root.path));
    }
    if (m_coreSourceRoots == scope) return;
    m_coreSourceRoots = std::move(scope);
    m_hydratedSnapshots.clear();
    m_hydratedSnapshotRevision.reset();
    if (!m_player.queue().empty()) m_player.prepareNext();
    if (m_core && m_restored && !m_refreshStopped) {
        snapshotsChanged();
        if (m_coreSnapshotsRequested) refreshCoreSnapshots();
    }
}

void QueueSession::locateQueueFiles()
{
    if (!m_core || !m_restored || std::ranges::none_of(m_player.queue(), [](const Track &track) {
            return !track.localFile && !track.hasServiceSource();
        }))
        return;
    m_hydratedSnapshots.clear();
    m_hydratedSnapshotRevision.reset();
    const auto core = CoreStore::open(m_core->ratingCorePath());
    if (!core) return;
    const auto current = core->currentQueue();
    if (!current || !*current) return;
    LegacySource::PlaybackWitnesses bridge(m_core->ratingCorePath());
    const auto routing = m_serviceRouting ? m_serviceRouting() : ServiceRoutingTable::empty();
    m_player.locateTracks(hydrateQueueTracks(*core, bridge, m_core->sourceIndex(), m_coreSourceRoots,
        (*current)->occurrences, sourcePreferences(m_state), false, *routing));
}

std::string QueueSession::corePlaybackPath(const Track &track) const
{
    if (!m_core) return {};
    const auto occurrence = sourceOccurrence(track);
    if (!occurrence) {
        // A fresh file-explorer row can have a capture before it has a
        // catalogue association. Its exact placement still has a live witness.
        if (!track.queueOccurrenceBody.empty() || !track.localFile) return {};
        const auto &path = track.path;
        if (!track.localFile->adHoc && m_coreSourceRoots && std::ranges::none_of(*m_coreSourceRoots, [&](const auto &root) {
                return path.starts_with(root == "/" ? root : root + '/');
            })) return {};
        auto core = CoreStore::open(m_core->ratingCorePath());
        if (!core) return {};
        std::string selected;
        const auto checked = core->visitLocalFile(path,
            {track.localFile->id, track.localFile->placementVersion},
            [&](const LocalDirectoryFile &file) {
                const bool matching = [&] {
                    if (file.placementVersion == track.localFile->placementVersion)
                        return scanWitnessMatchesPersisted(track.localFile->observed, file.observed);
                    if (file.pending || file.adHoc) return false;
                    const auto published = core->isRatingPublicationSuccessor(
                        file.id, track.localFile->observed, file.observed);
                    return published && *published;
                }();
                if (matching && (file.adHoc || file.archiveSize)) selected = track.path;
            }, /*allowNewerVersion=*/true);
        return checked ? selected : std::string{};
    }
    auto core = CoreStore::open(m_core->ratingCorePath());
    LegacySource::PlaybackWitnesses bridge(m_core->ratingCorePath());
    return core ? selectCoreFile(*core, bridge, m_core->sourceIndex(), m_coreSourceRoots, *occurrence,
        sourcePreferences(m_state)) : std::string{};
}

// The persisted queue lives in two settings. `queue.state` holds the tracks and
// the queue identity and is rewritten only when this fingerprint changes;
// `queue.cursor` holds the index and play-next boundary, tagged with the queue
// id, and is written on every save. The fingerprint covers what the structure
// document carries and the load side cannot recover from the library database:
// the identity fields, the track order, and the per-track fields that change in
// place (ratings, the missing flag).
std::string QueueSession::currentQueueStructureFingerprint() const
{
    muzaiten::native::Sha256Hasher hash;
    const auto addString = [&hash](std::string_view value) {
        hash.update(value);
        hash.update(std::string_view("\0", 1));
    };
    const auto addStdString = [&hash](std::string_view value) {
        hash.update(value);
        hash.update(std::string_view("\0", 1));
    };
    const auto addInt = [&hash](std::int64_t value) {
        hash.update(std::string_view(reinterpret_cast<const char *>(&value), sizeof(value)));
    };
    addString(m_queueId);
    addString(m_queueSourceKind);
    addInt(m_queueSourcePlaylistId);
    addString(m_queueSourceName);
    if (m_core) addString(m_queueSourcePlaylistCoreId);
    const std::vector<Track> &queue = m_player.queue();
    addInt(static_cast<std::int64_t>(queue.size()));
    if (!m_core) {
        addInt(static_cast<std::int64_t>(m_playlistLeftOut.size()));
        for (const auto &entry : m_playlistLeftOut) addString(entry);
    }
    for (const Track &track : queue) {
        const auto display = track.persistedDisplayFields(Track::Destination::Private);
        if (track.extensionEntities) {
            const std::string entJson = muzaiten::native::dumpJsonSafe(trackEntitiesJson(*track.extensionEntities));
            hash.update(std::string_view(entJson));
        }
        addInt(track.extensionEntities.has_value());
        addStdString(track.queueOccurrenceId);
        const std::string qOcc = track.queueOccurrenceId;
        const bool isGenerated = !qOcc.empty() && m_generatedIds.contains(qOcc);
        addInt(isGenerated ? 1 : 0);
        if (isGenerated) {
            if (const auto it = m_generatedProvenance.find(qOcc);
                it != m_generatedProvenance.cend()) {
                addString(isValidEntryVia(it->second.first) ? std::string_view(it->second.first) : std::string_view{});
                addString(isValidEntryRunId(it->second.second) ? std::string_view(it->second.second) : std::string_view{});
            } else {
                addString({});
                addString({});
            }
        }
        if (m_core) {
            addString(mapValue(m_playlistLinks, qOcc));
            addStdString(display.title);
            addStdString(display.artistName);
            addStdString(display.albumTitle);
            addInt(display.durationMs);
            addInt(static_cast<std::int64_t>(track.extensionAccountDisplayMask));
            addStdString(track.extensionAccountDisplayExtension);
            addStdString(track.extensionAccountDisplayAccount);
            addStdString(track.extensionListingId);
            addStdString(track.extensionConnectionId);
            addStdString(track.localCatalogue ? std::string_view(track.localCatalogue->recording) : std::string_view{});
            addStdString(track.localFile ? std::string_view(track.localFile->id) : std::string_view{});
            addStdString(track.path);
            continue;
        }
        addStdString(track.path);
        addStdString(display.title);
        addStdString(display.artistName);
        addStdString(display.albumTitle);
        addInt(display.durationMs);
        addInt(static_cast<std::int64_t>(track.extensionAccountDisplayMask));
        addStdString(track.extensionAccountDisplayExtension);
        addStdString(track.extensionAccountDisplayAccount);
        addInt(track.rating0To100);
        addInt(track.effectiveRating0To100);
        addInt((track.hasUserRating ? 2 : 0) | (track.missing ? 1 : 0));
    }
    const auto digest = hash.finalizeBytes();
    return std::string(reinterpret_cast<const char *>(digest.data()), static_cast<std::ptrdiff_t>(digest.size()));
}

void QueueSession::setExtensionTrackHydrator(std::function<void(std::vector<Track> &)> hydrate,
                                             std::function<void()> onRestored)
{
    m_extensionTrackHydrator = std::move(hydrate);
    m_extensionQueueRestored = std::move(onRestored);
}

bool QueueSession::loadQueueState()
{
    if (m_restored) return true;
    if (!m_legacyPlaylists && !m_core) return false;
    if (m_core) {
        auto core = CoreStore::open(m_core->ratingCorePath());
        if (!core) {
            failed(core.error().detail);
            return false;
        }
        const auto current = core->currentQueue();
        StartupTiming::mark("queue_snapshot_read", bool(current));
        if (!current) {
            failed(current.error().detail);
            return false;
        }
        if (*current) {
            const auto &meta = (*current)->metadata;
            m_queueId = meta.key;
            m_queueSourceKind = meta.sourceKind;
            m_queueSourceName = meta.sourceName;
            m_queueSourcePlaylistCoreId = meta.sourcePlaylist;
            if (!meta.sourcePlaylist.empty()) {
                const auto source = core->playlist(meta.sourcePlaylist);
                if (source && *source) m_queueSourcePlaylistId = (*source)->row;
                for (const auto &row : (*current)->occurrences) {
                    const auto playlistId = textMember(row.privateHints, "playlist_occurrence");
                    if (!playlistId.empty())
                        m_playlistLinks.insert_or_assign(std::string(textMember(row.body, "id")),
                                                         std::string(playlistId));
                }
            }
            const auto index = m_core->sourceIndex();
            const auto preferences = sourcePreferences(m_state);
            LegacySource::PlaybackWitnesses bridge(m_core->ratingCorePath());
            const auto routing = m_serviceRouting ? m_serviceRouting() : ServiceRoutingTable::empty();
            std::vector<Track> tracks = hydrateQueueTracks(*core, bridge, index, m_coreSourceRoots,
                (*current)->occurrences, preferences, false, *routing, StartupTiming::recording() || StartupTiming::enabled);
            if (m_extensionTrackHydrator) m_extensionTrackHydrator(tracks);
            StartupTiming::mark("queue_extension_metadata_read");
            m_player.resetQueue(std::vector<Track>(tracks.begin(), tracks.end()), static_cast<int>(meta.currentIndex), static_cast<int>(meta.playNextIndex));
            restoreObservedQueue();
            m_savedEphemeralJson = m_state.setting("queue.ephemeral");
            const Json detours = nj::parseJsonObject(m_savedEphemeralJson).value_or(Json::object());
            if (nj::getString(detours, "key") == m_queueId) {
                restoreEphemeralIds(nj::getArrayOrEmpty(detours, "ids"),
                                    nj::getArrayOrEmpty(detours, "generated"),
                                    nj::getString(detours, "autoplay_run"),
                                    nj::getString(detours, "autoplay_via"),
                                    nj::findField(detours, "generated_provenance"));
                m_playlistLeftOut = leftOutFromJson(nj::getArrayOrEmpty(detours, "left_out"));
            }
            StartupTiming::mark("queue_model_inserted");
            if (m_extensionQueueRestored) m_extensionQueueRestored();
            for (const auto &track : m_player.queue()) m_knownCoreOccurrences.insert(track.queueOccurrenceId);
            m_saveTimer.stop();
            m_savedStructureFingerprint = currentQueueStructureFingerprint();
            m_coreCursor = std::pair{m_player.queueIndex(), m_player.playNextInsertIndex()};
        }
        m_restored = true;
        return true;
    }
    m_savedStructureFingerprint.clear();
    const Json root = nj::parseJsonObject(m_state.setting("queue.state")).value_or(Json::object());
    const Json trackValues = nj::getArrayOrEmpty(root, "tracks");
    StartupTiming::mark("queue_snapshot_read");
    std::vector<Track> tracks;
    tracks.reserve(static_cast<std::ptrdiff_t>(trackValues.size()));
    std::vector<std::string> localPaths;
    std::vector<std::ptrdiff_t> localRows;
    for (const Json &value : trackValues) {
        const Json obj = value.is_object() ? value : Json::object();
        Track track = trackFromJson(obj);
        track.queueOccurrenceId = nj::getString(obj, "occurrenceId");
        if (track.path.empty()) continue;
        if (!track.hasServiceSource()) {
            localRows.push_back(tracks.size());
            localPaths.push_back(track.path);
        }
        tracks.push_back(std::move(track));
    }
    StartupTiming::mark("queue_rows_decoded");
    const auto refreshed = m_database.tracksForPaths(localPaths);
    for (std::size_t i = 0; i < refreshed.size(); ++i) {
        if (!refreshed[i].path.empty()) {
            const auto occurrence = tracks[localRows[static_cast<std::ptrdiff_t>(i)]].queueOccurrenceId;
            tracks[localRows[static_cast<std::ptrdiff_t>(i)]] = refreshed[i];
            tracks[localRows[static_cast<std::ptrdiff_t>(i)]].queueOccurrenceId = occurrence;
        }
    }
    StartupTiming::mark("queue_local_metadata_read");
    if (m_extensionTrackHydrator) m_extensionTrackHydrator(tracks);

    StartupTiming::mark("queue_extension_metadata_read");

    // The cursor comes from `queue.cursor` when it belongs to this queue, else
    // from the cursor fields a structure document may carry. resetQueue() clamps
    // both fields to the loaded track count.
    const std::string queueId = nj::getString(root, "queueId");
    const Json cursor = nj::parseJsonObject(m_state.setting("queue.cursor")).value_or(Json::object());
    const bool cursorMatches = !queueId.empty() && nj::getString(cursor, "queueId") == queueId;
    const Json &cursorSource = cursorMatches ? cursor : root;
    const int savedIndex = nj::getInt(cursorSource, "index", -1);
    m_queueId = queueId;
    m_queueSourceKind = normalizedQueueSourceKind(nj::getString(root, "queueSourceKind", "queue"));
    m_queueSourcePlaylistId = parseInt64Or(nj::getString(root, "queueSourcePlaylistId"), 0);
    if (m_queueSourcePlaylistId <= 0) {
        m_queueSourcePlaylistId = static_cast<std::int64_t>(nj::getDouble(root, "queueSourcePlaylistId", 0.0));
    }
    m_queueSourceName = nj::getString(root, "queueSourceName");
    m_player.resetQueue(std::vector<Track>(tracks.begin(), tracks.end()), savedIndex,
                         nj::getInt(cursorSource, "playNextInsertIndex", savedIndex + 1));
    restoreEphemeralIds(nj::getArrayOrEmpty(root, "ephemeral"),
                        nj::getArrayOrEmpty(root, "generated"),
                        nj::getString(root, "autoplay_run"),
                        nj::getString(root, "autoplay_via"),
                        nj::findField(root, "generated_provenance"));
    m_playlistLeftOut = leftOutFromJson(nj::getArrayOrEmpty(root, "playlistLeftOut"));
    restoreObservedQueue();
    StartupTiming::mark("queue_model_inserted");
    if (m_extensionQueueRestored) m_extensionQueueRestored();
    m_restored = true;
    return true;
}

void QueueSession::saveQueueState()
{
    m_saveTimer.stop();
    if (!m_restored) return;
    saveObservedQueue();
    if (m_core) {
        if (m_pendingExtensionEnqueues) {
            m_deferredQueueSave = true;
            return;
        }
        if (!m_coreCursor && !m_coreSaveFailed && m_player.queue().empty()) return;
        ensureCurrentQueueIdentity();
        saveCoreQueueState();
        saveCoreEphemeralIds();
        return;
    }
    if (!m_player.queue().empty()) {
        ensureCurrentQueueIdentity();
    }
    // The structure is written before the cursor: a crash between the two
    // leaves a cursor at most one save stale, and the load side clamps it.
    const std::string fingerprint = currentQueueStructureFingerprint();
    if (fingerprint != m_savedStructureFingerprint) {
        Json tracks = Json::array();
        Json ephemeral = Json::array();
        Json generated = Json::array();
        for (const Track &track : m_player.queue()) {
            auto stored = trackToJson(track);
            stored["occurrenceId"] = track.queueOccurrenceId;
            const std::string qOcc = track.queueOccurrenceId;
            if (!qOcc.empty() && m_generatedIds.contains(qOcc)) {
                generated.push_back(track.queueOccurrenceId);
            }
            if (!qOcc.empty() && m_explicitEphemeralIds.contains(qOcc)) {
                ephemeral.push_back(track.queueOccurrenceId);
            }
            tracks.push_back(std::move(stored));
        }
        Json root = Json::object();
        if (!ephemeral.empty()) root["ephemeral"] = std::move(ephemeral);
        if (!generated.empty()) {
            writeGeneratedProvenance(root, generated);
            root["generated"] = std::move(generated);
        }
        root["tracks"] = std::move(tracks);
        root["queueId"] = m_queueId;
        root["queueSourceKind"] = m_queueSourceKind;
        root["queueSourcePlaylistId"] = std::to_string(m_queueSourcePlaylistId);
        root["queueSourceName"] = m_queueSourceName;
        if (!m_playlistLeftOut.empty()) root["playlistLeftOut"] = leftOutJson(m_playlistLeftOut);
        if (m_state.setSetting("queue.state", muzaiten::native::dumpJsonSafe(root))) {
            m_savedStructureFingerprint = fingerprint;
        }
    }

    Json cursor = {
        {"queueId", m_queueId},
        {"index", m_player.queueIndex()},
        {"playNextInsertIndex", m_player.playNextInsertIndex()},
    };
    m_state.setSetting("queue.cursor", muzaiten::native::dumpJsonSafe(cursor));
}

void QueueSession::scheduleQueueStateSave(bool immediate, int delayMs)
{
    if (immediate) {
        saveQueueState();
        return;
    }
    if (m_refreshStopped) return;
    const int targetMs = std::max(0, delayMs);
    if (!m_saveTimer.isActive() || m_saveTimer.remainingTime() > targetMs) {
        m_saveTimer.start(targetMs);
    }
}

Json QueueSession::queueSnapshotObject(const std::string &name, const std::string &source) const
{
    Json tracks = Json::array();
    for (const Track &track : m_player.queue()) {
        tracks.push_back(snapshotTrackToJson(track, m_core != nullptr));
    }
    Json snapshot = {
        {"id", m_queueId},
        {"name", name},
        {"savedAt", static_cast<std::int64_t>(nowEpochSecs())},
        {"index", m_player.queueIndex()},
        {"playNextInsertIndex", m_player.playNextInsertIndex()},
        {"sourceKind", m_queueSourceKind},
        {"sourcePlaylistId", std::to_string(m_queueSourcePlaylistId)},
        {"sourceName", m_queueSourceName},
    };
    if (m_core) snapshot["sourcePlaylistCoreId"] = m_queueSourcePlaylistCoreId;
    const std::string trimmedSource = muzaiten::native::trimUnicode(source);
    if (!trimmedSource.empty()) {
        snapshot["source"] = trimmedSource;
    }
    snapshot["tracks"] = std::move(tracks);
    return snapshot;
}

CoreResult<Json> QueueSession::snapshotSummaries(const CoreStore &core)
{
    const auto summaries = core.savedQueueSummaries();
    if (!summaries) return std::unexpected(summaries.error());

    Json root = Json::object();
    for (const auto &row : *summaries) {
        const bool radio = row.role == "radio";
        const char *bucket = radio ? "radioBacklog" : row.role == "auto" ? "backlog" : "saved";
        root[bucket].push_back(Json{
            {"id", row.id}, {"key", row.key}, {"name", row.name},
            {"source", radio ? "radio" : ""}, {"sourceKind", row.sourceKind}, {"sourceName", row.sourceName},
            {"savedAt", row.savedAt}, {"index", row.currentIndex}, {"trackCount", row.trackCount},
        });
    }
    return root;
}

bool QueueSession::loadSnapshotTracks(Json &snapshot) const
{
    if (!m_core) return false;
    auto core = CoreStore::open(m_core->ratingCorePath());
    if (!core) return false;
    const auto doc = core->queueDocument(nj::getString(snapshot, "id"));
    if (!doc || !*doc || (*doc)->role == "current") return false;
    LegacySource::PlaybackWitnesses bridge(m_core->ratingCorePath());
    const auto routing = m_serviceRouting ? m_serviceRouting() : ServiceRoutingTable::empty();
    Json tracks = Json::array();
    for (const auto &track : hydrateQueueTracks(*core, bridge, m_core->sourceIndex(), m_coreSourceRoots,
            (*doc)->occurrences, sourcePreferences(m_state), false, *routing))
        tracks.push_back(snapshotTrackToJson(track, true, true));
    snapshot["tracks"] = std::move(tracks);
    snapshot["playNextInsertIndex"] = (*doc)->metadata.playNextIndex;
    return true;
}

Json QueueSession::loadQueueSnapshotsRoot() const
{
    if (!m_legacyPlaylists) {
        if (!m_core || !m_restored) return Json::object();
        const auto core = CoreStore::open(m_core->ratingCorePath());
        if (!core) return Json::object();
        return snapshotSummaries(*core).value_or(Json::object());
    }
    return nj::parseJsonObject(m_state.setting("queue.snapshots")).value_or(Json::object());
}

void QueueSession::saveQueueSnapshotsRoot(const Json &root)
{
    if (!m_legacyPlaylists) return;
    m_state.setSetting("queue.snapshots", muzaiten::native::dumpJsonSafe(root));
    snapshotsChanged();
}

// A saved queue keeps a copy of each track. The library row wins, so ratings
// and tags that changed since then are shown. A file outside the library keeps
// its copy.
static void refreshLocalTracks(const Database &database, std::vector<Track> &tracks)
{
    std::vector<std::string> paths;
    std::vector<std::size_t> rows;
    for (std::size_t i = 0; i < tracks.size(); ++i) {
        if (tracks[i].hasServiceSource()) continue;
        rows.push_back(i);
        paths.push_back(tracks[i].path);
    }
    auto refreshed = database.tracksForPaths(paths);
    for (std::size_t i = 0; i < refreshed.size() && i < rows.size(); ++i) {
        if (!refreshed[i].path.empty()) tracks[rows[i]] = std::move(refreshed[i]);
    }
}

static Json findQueueSnapshot(const Json &root, const std::string &keyOrId)
{
    if (keyOrId.empty()) {
        return Json::object();
    }
    for (const Json &snapshot : automaticQueueSnapshotsFromRoot(root)) {
        if (queueSnapshotKey(snapshot) == keyOrId || nj::getString(snapshot, "id") == keyOrId
            || nj::getString(snapshot, "key") == keyOrId) {
            return snapshot;
        }
    }
    for (const Json &value : nj::getArrayOrEmpty(root, "saved")) {
        const Json snapshot = value.is_object() ? value : Json::object();
        if (queueSnapshotKey(snapshot) == keyOrId || nj::getString(snapshot, "id") == keyOrId
            || nj::getString(snapshot, "key") == keyOrId) {
            return snapshot;
        }
    }
    return Json::object();
}

Json QueueSession::queueSnapshotByKey(const std::string &keyOrId) const
{
    return findQueueSnapshot(loadQueueSnapshotsRoot(), keyOrId);
}

int QueueSession::savedQueueLimitSetting() const
{
    return savedQueueUnlimitedSetting() ? 0 : std::clamp(
        parseIntOr(m_state.setting("queue.savedQueueLimit", std::to_string(kAutomaticSavedQueueLimit)), kAutomaticSavedQueueLimit), 1, 10000);
}

int QueueSession::radioSavedQueueLimitSetting() const
{
    return radioSavedQueueUnlimitedSetting() ? 0 : std::clamp(
        parseIntOr(m_state.setting("queue.radioSavedQueueLimit", std::to_string(kAutomaticSavedQueueLimit)), kAutomaticSavedQueueLimit), 1, 10000);
}

bool QueueSession::savedQueueUnlimitedSetting() const
{
    const std::string value = muzaiten::native::trimUnicode(m_state.setting("queue.savedQueueUnlimited"));
    return value == "1" || value == "true";
}

bool QueueSession::radioSavedQueueUnlimitedSetting() const
{
    const std::string value = muzaiten::native::trimUnicode(m_state.setting("queue.radioSavedQueueUnlimited"));
    return value == "1" || value == "true";
}

void QueueSession::ensureCurrentQueueIdentity()
{
    if (m_queueId.empty()) {
        m_queueId = newQueueIdentity();
    }
    m_queueSourceKind = normalizedQueueSourceKind(m_queueSourceKind);
    if (m_queueSourceKind != "playlist") {
        m_queueSourcePlaylistId = 0;
        m_queueSourcePlaylistCoreId.clear();
    }
}

bool QueueSession::currentQueueBacklogEligible() const
{
    if (m_player.queue().empty()) return false;
    if (m_queueSourceKind == "queue") return m_player.queue().size() > 1;
    if (m_queueSourceKind != "playlist" || m_playlistSyncMode != PlaylistSyncMode::Staged) return false;
    // A plain copy of a playlist can be opened again from the playlist. Changes
    // that were not written to it exist only here. After a restart or a restore
    // the rows to compare with are unknown, and a spare entry is the safe side.
    return m_basePlaylistTracks.empty() || currentPlaylistDiff().hasSubstantiveChanges();
}

Json QueueSession::captureCurrentQueueSnapshot(const std::string &source)
{
    if (!currentQueueBacklogEligible()) {
        return Json::object();
    }
    Json snapshot = queueSnapshotObject(std::string(), source);
    if (nj::getString(snapshot, "id").empty()) {
        snapshot["id"] = newQueueIdentity();
    }
    return snapshot;
}

void QueueSession::pushQueueSnapshotToBacklog(const Json &snapshot)
{
    if (!snapshot.is_object() || snapshot.empty()) return;
    // One song is worth an entry only as what is left of a changed playlist.
    const std::size_t fewest = nj::getString(snapshot, "sourceKind") == "playlist" ? 1 : 2;
    if (nj::getArrayOrEmpty(snapshot, "tracks").size() < fewest) return;

    if (m_core) {
        const bool radio = queueSnapshotIsRadio(snapshot);
        const int limit = radio ? radioSavedQueueLimitSetting() : savedQueueLimitSetting();
        submitCore({newQueueIdentity(),
            QueueCommand{PushQueueBacklog{queueMetadata(snapshot), queueInputs(snapshotTracks(snapshot), m_core->ratingCorePath()), radio, limit ? limit : -1}}, {}});
        return;
    }

    Json root = loadQueueSnapshotsRoot();
    const std::string snapshotId = nj::getString(snapshot, "id");
    Json backlog = queueBacklogFromRoot(root);
    Json radioBacklog = radioQueueBacklogFromRoot(root);
    const bool radioSnapshot = queueSnapshotIsRadio(snapshot);
    const int limit = radioSnapshot ? radioSavedQueueLimitSetting() : savedQueueLimitSetting();
    Json &targetBacklog = radioSnapshot ? radioBacklog : backlog;
    Json updatedBacklog = Json::array();
    updatedBacklog.push_back(snapshot);
    for (const Json &value : targetBacklog) {
        if (limit > 0 && static_cast<int>(updatedBacklog.size()) >= limit) {
            break;
        }
        if (!value.is_object() || value.empty()
            || (!snapshotId.empty() && nj::getString(value, "id") == snapshotId)) {
            continue;
        }
        updatedBacklog.push_back(value);
    }
    targetBacklog = std::move(updatedBacklog);
    root.erase("previous");
    root["backlog"] = std::move(backlog);
    root["radioBacklog"] = std::move(radioBacklog);
    saveQueueSnapshotsRoot(root);
}

void QueueSession::pushCurrentQueueToBacklog(const std::string &name, const std::string &source)
{
    if (!currentQueueBacklogEligible()) {
        return;
    }
    ensureCurrentQueueIdentity();
    pushQueueSnapshotToBacklog(queueSnapshotObject(name, source));
}

void QueueSession::snapshotCurrentQueueAsPrevious(const std::string &source)
{
    pushCurrentQueueToBacklog(std::string(), source);
}

void QueueSession::markQueueAsSpontaneous(const std::string &id, bool preserveGenerated)
{
    std::string nextId = id;
    if (nextId.empty()) {
        if (preserveGenerated && m_queueSourceKind == "queue" && !m_queueId.empty()) {
            nextId = m_queueId;
        } else {
            nextId = newQueueIdentity();
        }
    }
    setQueueIdentity(nextId, "queue", 0, {}, {}, preserveGenerated);
}

int QueueSession::mergeSnapshot(const Json &snapshot, const std::string &actorId)
{
    std::vector<Track> tracks;
    if (m_core) {
        auto core = CoreStore::open(m_core->ratingCorePath());
        if (!core) return 0;
        const auto document = core->queueDocument(nj::getString(snapshot, "id"));
        if (!document || !*document || (*document)->role == "current") return 0;
        LegacySource::PlaybackWitnesses bridge(m_core->ratingCorePath());
        const auto routing = m_serviceRouting ? m_serviceRouting() : ServiceRoutingTable::empty();
        tracks = hydrateQueueTracks(*core, bridge, m_core->sourceIndex(), m_coreSourceRoots,
            (*document)->occurrences, sourcePreferences(m_state), /*clearOccurrenceId=*/true, *routing);
    } else {
        for (const Json &value : nj::getArrayOrEmpty(snapshot, "tracks")) {
            Track track = trackFromJson(value.is_object() ? value : Json::object());
            if (!track.path.empty()) tracks.push_back(std::move(track));
        }
        refreshLocalTracks(m_database, tracks);
    }
    if (m_extensionTrackHydrator) m_extensionTrackHydrator(tracks);
    const auto before = m_player.queue().size();
    m_player.playTracksNext(std::vector<Track>(tracks.begin(), tracks.end()), actorId);
    if (m_extensionQueueRestored) m_extensionQueueRestored();
    return static_cast<int>(m_player.queue().size() - before);
}

std::vector<std::string> QueueSession::enqueueEphemeral(std::vector<Track> tracks, bool playNext, const std::string &actorId)
{
    std::vector<std::string> ids;
    ids.reserve(tracks.size());
    for (Track &track : tracks) {
        track.queueOccurrenceId = muzaiten::musicdata::TypeId::mint("occurrence").format();
        const std::string qOcc = track.queueOccurrenceId;
        m_explicitEphemeralIds.insert(qOcc);
        m_ephemeralOccurrenceIds.insert(qOcc);
        ids.push_back(qOcc);
    }
    const bool wasSuppressed = std::exchange(m_suppressPlaylistMirror, true);
    const std::string actorStd = actorId;
    std::vector<Track> trackVec(tracks.begin(), tracks.end());
    if (playNext) {
        m_player.playTracksNext(trackVec, actorStd);
    } else {
        const auto &queue = m_player.queue();
        int row = static_cast<int>(queue.size());
        while (row > m_player.queueIndex() + 1
               && m_generatedIds.contains(queue.at(static_cast<std::size_t>(row - 1)).queueOccurrenceId)) {
            --row;
        }
        if (row == static_cast<int>(queue.size())) m_player.appendTracks(trackVec, actorStd);
        else m_player.insertTracksAt(row, trackVec, actorStd);
    }
    m_suppressPlaylistMirror = wasSuppressed;
    std::erase_if(ids, [this](const std::string &id) {
        if (m_player.indexOfOccurrence(id) >= 0) return false;
        m_ephemeralOccurrenceIds.erase(id);
        m_explicitEphemeralIds.erase(id);
        return true;
    });
    return ids;
}

bool QueueSession::restoreSnapshot(const Json &snapshot, const std::string &snapshotKey, int playIndex)
{
    if (m_core) {
        auto core = CoreStore::open(m_core->ratingCorePath());
        if (!core) return false;
        const auto key = nj::getString(snapshot, "id");
        const auto document = core->queueDocument(key);
        if (!document || !*document || (*document)->role == "current") return false;
        const auto &metadata = (*document)->metadata;
        const auto sources = m_core->sourceIndex();
        const auto preferences = sourcePreferences(m_state);
        LegacySource::PlaybackWitnesses bridge(m_core->ratingCorePath());
        const auto routing = m_serviceRouting ? m_serviceRouting() : ServiceRoutingTable::empty();
        std::vector<Track> restored = hydrateQueueTracks(*core, bridge, sources, m_coreSourceRoots,
            (*document)->occurrences, preferences, /*clearOccurrenceId=*/true, *routing);
        if (restored.empty()) return false;
        if (m_extensionTrackHydrator) m_extensionTrackHydrator(restored);
        pushCurrentQueueToBacklog({});
        if ((*document)->role != "saved") removeSnapshots({snapshotKey});
        std::int64_t sourceRow = 0;
        if (!metadata.sourcePlaylist.empty()) {
            const auto source = core->playlist(metadata.sourcePlaylist);
            if (source && *source) sourceRow = (*source)->row;
        }
        setQueueIdentity(newQueueIdentity(), metadata.sourceKind, sourceRow,
            metadata.sourceName, metadata.sourcePlaylist);
        const int index = std::clamp(playIndex, 0, static_cast<int>(restored.size()) - 1);
        const int boundary = index == metadata.currentIndex ? static_cast<int>(metadata.playNextIndex) : index + 1;
        m_player.resetQueue(std::vector<Track>(restored.begin(), restored.end()), index, boundary);
        if (m_extensionQueueRestored) m_extensionQueueRestored();
        // The rows have new ids, so links of the queue that was replaced fit none of them.
        setPlaylistLinks({});
        setBasePlaylistTracks({});
        m_player.playAt(index, true, false, false);
        return true;
    }

    std::vector<Track> tracks;
    for (const Json &value : nj::getArrayOrEmpty(snapshot, "tracks")) {
        Track track = trackFromJson(value.is_object() ? value : Json::object());
        if (!track.path.empty()) {
            tracks.push_back(std::move(track));
        }
    }
    if (tracks.empty()) {
        return false;
    }
    refreshLocalTracks(m_database, tracks);
    if (m_extensionTrackHydrator) m_extensionTrackHydrator(tracks);
    pushCurrentQueueToBacklog(std::string());
    Json root = loadQueueSnapshotsRoot();
    Json saved = nj::getArrayOrEmpty(root, "saved");
    // A queue saved by name stays in the list. The restored copy gets its own
    // identity, so saving that copy later cannot be mistaken for the original.
    const bool named = removeQueueSnapshotFromArray(&saved, nj::getString(snapshot, "id"));
    if (!named) {
        removeQueueSnapshotFromRoot(&root, snapshotKey);
        saveQueueSnapshotsRoot(root);
    }
    std::int64_t sourcePlaylistId = 0;
    if (const Json *v = nj::findField(snapshot, "sourcePlaylistId")) {
        sourcePlaylistId = v->is_string() ? parseInt64Or(nj::getStringOr(*v), 0) : nj::getInt64Or(*v, 0);
    }
    setQueueIdentity(named ? newQueueIdentity() : nj::getString(snapshot, "id"),
                     nj::getString(snapshot, "sourceKind"),
                     sourcePlaylistId,
                     nj::getString(snapshot, "sourceName"));
    const int index = std::clamp(playIndex, 0, static_cast<int>(tracks.size()) - 1);
    const int boundary = index == nj::getInt(snapshot, "index", -1)
        ? nj::getInt(snapshot, "playNextInsertIndex", index + 1) : index + 1;
    m_player.resetQueue(std::vector<Track>(tracks.begin(), tracks.end()), index, boundary);
    if (m_extensionQueueRestored) m_extensionQueueRestored();
    setPlaylistLinks({});
    setBasePlaylistTracks({});
    m_player.playAt(index);
    return true;
}

int QueueSession::removeSnapshots(const std::vector<std::string> &keys)
{
    if (keys.empty()) {
        return 0;
    }
    if (m_core) {
        RemoveQueueSnapshots command;
        const auto root = loadQueueSnapshotsRoot();
        std::unordered_set<std::string> seen;
        for (const auto &key : keys) {
            const auto snapshot = findQueueSnapshot(root, key);
            const auto id = nj::getString(snapshot, "id");
            if (id.empty() || seen.contains(id)) continue;
            seen.insert(id);
            command.keys.push_back(id);
        }
        const int count = static_cast<int>(command.keys.size());
        return count && submitCore({newQueueIdentity(), QueueCommand{std::move(command)}, {}}) ? count : 0;
    }
    Json root = loadQueueSnapshotsRoot();
    int removed = 0;
    for (const std::string &key : keys) {
        if (!key.empty() && removeQueueSnapshotFromRoot(&root, key)) {
            ++removed;
        }
    }
    if (removed > 0) {
        saveQueueSnapshotsRoot(root);
    }
    return removed;
}

void QueueSession::applySavedQueueLimits(bool regularUnlimited, bool radioUnlimited, int regularLimit, int radioLimit)
{
    m_state.setSetting("queue.savedQueueLimit", std::to_string(regularLimit));
    m_state.setSetting("queue.radioSavedQueueLimit", std::to_string(radioLimit));
    m_state.setSetting("queue.savedQueueUnlimited", regularUnlimited ? "1" : "0");
    m_state.setSetting("queue.radioSavedQueueUnlimited", radioUnlimited ? "1" : "0");
    if (m_core) {
        submitCore({newQueueIdentity(), QueueCommand{TrimQueueBacklogs{
            regularUnlimited ? -1 : regularLimit, radioUnlimited ? -1 : radioLimit}}, {}});
        return;
    }
    Json root = loadQueueSnapshotsRoot();
    Json backlog = queueBacklogFromRoot(root);
    Json radioBacklog = radioQueueBacklogFromRoot(root);
    trimQueueBacklog(&backlog, savedQueueLimitSetting());
    trimQueueBacklog(&radioBacklog, radioSavedQueueLimitSetting());
    root.erase("previous");
    root["backlog"] = std::move(backlog);
    root["radioBacklog"] = std::move(radioBacklog);
    saveQueueSnapshotsRoot(root);
}

void QueueSession::saveCurrentQueueAs(const std::string &name)
{
    if (name.empty() || m_player.queue().empty()) {
        return;
    }
    ensureCurrentQueueIdentity();
    Json snapshot = queueSnapshotObject(name);
    if (m_core) {
        submitCore({newQueueIdentity(),
            QueueCommand{SaveNamedQueue{queueMetadata(snapshot), queueInputs(m_player.queue(), m_core->ratingCorePath(), {},
                [this](const Track &track) { return queueEntryProvenanceForTrack(track); })}}, {}});
        return;
    }
    snapshot["id"] = newQueueIdentity();
    Json root = loadQueueSnapshotsRoot();
    Json saved = nj::getArrayOrEmpty(root, "saved");
    bool replaced = false;
    for (std::size_t i = 0; i < saved.size(); ++i) {
        if (nj::getString(saved[i], "name") == name) {
            saved[i] = snapshot;
            replaced = true;
            break;
        }
    }
    if (!replaced) {
        saved.push_back(std::move(snapshot));
    }
    root["saved"] = std::move(saved);
    saveQueueSnapshotsRoot(root);
}

void QueueSession::setQueueIdentity(const std::string &id, const std::string &kind,
                                          std::int64_t playlistId, const std::string &name, const std::string &coreId,
                                          bool preserveGenerated)
{
    const std::string normalizedKind = normalizedQueueSourceKind(kind);
    if (id != m_queueId || normalizedKind != m_queueSourceKind) {
        if (hasObservedLink()) unlinkObservedQueue();
        if (preserveGenerated) {
            std::unordered_set<std::string> liveIds;
            for (const Track &t : m_player.queue()) {
                if (!t.queueOccurrenceId.empty()) liveIds.insert(t.queueOccurrenceId);
            }
            intersectSet(m_generatedIds, liveIds);
            for (auto it = m_generatedProvenance.begin(); it != m_generatedProvenance.end();) {
                if (!m_generatedIds.contains(it->first)) it = m_generatedProvenance.erase(it);
                else ++it;
            }
            if (m_generatedIds.empty()) resetAutoplayRun();
        } else {
            m_generatedIds.clear();
            m_generatedProvenance.clear();
            resetAutoplayRun();
        }
    }
    const std::int64_t nextPlaylistId = normalizedKind == "playlist" ? playlistId : 0;
    const std::string nextCoreId = normalizedKind == "playlist" ? coreId : std::string{};
    const bool playlistTargetChanged = normalizedKind != m_queueSourceKind
        || nextPlaylistId != m_queueSourcePlaylistId
        || nextCoreId != m_queueSourcePlaylistCoreId;
    m_queueId = id;
    m_queueSourceKind = normalizedKind;
    m_queueSourcePlaylistId = nextPlaylistId;
    m_queueSourceName = name;
    m_queueSourcePlaylistCoreId = nextCoreId;
    if (playlistTargetChanged) {
        m_ephemeralOccurrenceIds.clear();
        m_explicitEphemeralIds.clear();
        if (preserveGenerated) {
            for (const std::string &genId : std::as_const(m_generatedIds)) {
                m_explicitEphemeralIds.insert(genId);
                m_ephemeralOccurrenceIds.insert(genId);
            }
        }
        m_pendingEphemeralPaths.clear();
        m_playlistRevisions.clear();
        m_playlistLinks.clear();
        m_playlistLeftOut.clear();
        m_basePlaylistTracks = m_queueSourceKind == "playlist"
            ? std::vector<Track>(m_player.queue().begin(), m_player.queue().end())
            : std::vector<Track>{};
        ++m_playlistRevision;
    }
    sourceChanged();
    scheduleQueueStateSave();
}

void QueueSession::setPlaylistLinks(PlaylistLinks links)
{
    if (links == m_playlistLinks) return;
    m_playlistLinks = std::move(links);
    scheduleQueueStateSave();
}

void QueueSession::setPlaylistLeftOut(std::set<std::string> entries)
{
    if (entries == m_playlistLeftOut) return;
    m_playlistLeftOut = std::move(entries);
    scheduleQueueStateSave();
}

void QueueSession::setBasePlaylistTracks(const std::vector<Track> &tracks)
{
    m_basePlaylistTracks = tracks;
    ++m_playlistRevision;
    sourceChanged();
}

void QueueSession::bumpPlaylistRevision()
{
    ++m_playlistRevision;
    playlistItemsChanged();
}

void QueueSession::setPlaylistSyncMode(PlaylistSyncMode mode)
{
    if (m_playlistSyncMode == mode) {
        return;
    }
    m_playlistSyncMode = mode;
    m_state.setSetting("queue.playlistSyncMode",
                       mode == PlaylistSyncMode::LiveMirror ? "live-mirror" : "staged");
    sourceChanged();
}

QueuePlaylistDiffResult QueueSession::currentPlaylistDiff(bool includeEphemeral) const
{
    if (m_queueSourceKind != "playlist") {
        return {};
    }
    const int playNextBegin = m_player.queueIndex() >= 0 ? m_player.queueIndex() + 1 : -1;
    const int playNextEnd = m_player.playNextInsertIndex();
    std::unordered_set<std::string> ephSet;
    ephSet.reserve(static_cast<std::size_t>(m_ephemeralOccurrenceIds.size()));
    for (const std::string &id : m_ephemeralOccurrenceIds) ephSet.insert(id);
    return computeQueuePlaylistDiff(std::vector<Track>(m_basePlaylistTracks.begin(), m_basePlaylistTracks.end()),
                                    m_player.queue(),
                                    ephSet,
                                    playNextBegin,
                                    playNextEnd,
                                    includeEphemeral);
}

bool QueueSession::applyTracksToBackingPlaylist(const std::vector<Track> &targetTracksRef, const std::string &revisionLabel,
                                                PlaylistSaveDone done, std::optional<std::string> storedRevision)
{
    if (m_queueSourceKind != "playlist") {
        return false;
    }
    // Snapshot before pushRevision() can reallocate m_playlistRevisions when
    // callers restore an entry from playlistRevisions().
    const std::vector<Track> targetTracks = targetTracksRef;
    const std::string label = revisionLabel.empty()
        ? formatLocalHms()
        : revisionLabel;
    auto pushRevision = [this, label]() {
        constexpr int kMaxRevisions = 32;
        m_playlistRevisions.push_back({label, m_basePlaylistTracks});
        if (m_playlistRevisions.size() > kMaxRevisions) {
            m_playlistRevisions.erase(m_playlistRevisions.begin());
        }
    };

    if (m_core) {
        // A second save would read the playlist halfway through the first one.
        if (m_queueSourcePlaylistCoreId.empty() || m_playlistSaving) {
            return false;
        }
        const std::string playlistCore = m_queueSourcePlaylistCoreId;
        auto store = CoreStore::open(m_core->ratingCorePath());
        if (!store) {
            return false;
        }
        // Read before the rows: a change in between refuses the save.
        if (!storedRevision) {
            const auto stored = store->playlist(playlistCore);
            if (!stored || !*stored) return false;
            storedRevision = std::string(textMember((**stored).header, "revision"));
        }
        const auto existingRows = store->playlistOccurrences(playlistCore);
        if (!existingRows) {
            return false;
        }

        std::unordered_map<std::string, Value> existingEditorMetaByOccId;
        (void)store->visitPlaylistEditorRows(playlistCore, [&](const PlaylistEditorRow &editorRow) {
            if (editorRow.editorMetadata.empty()) return;
            try {
                const auto body = decodeRecord(editorRow.body);
                const auto occId = textMember(body, "id");
                if (occId.empty()) return;
                const auto ev = decodeRecord(editorRow.editorMetadata);
                const auto *val = member(ev, "value");
                if (textMember(ev, "class") == "private" && val && get<Value::Map>(val))
                    existingEditorMetaByOccId.insert_or_assign(std::string(occId), decodeRecord(encodeRecord(*val)));
            } catch (const CodecError &) {
            }
        }, {});

        // Map existing occurrences by occurrenceId, canonical key, and bound source for matching.
        std::unordered_map<std::string, std::string> existingByOccId;
        std::unordered_map<std::string, std::size_t> existingIndexByOccId;
        std::unordered_map<std::string, std::vector<std::string>> existingByKey;
        std::unordered_map<std::string, std::vector<std::string>> existingByBound;
        std::vector<std::string> allExistingIds;
        allExistingIds.reserve(existingRows->size());
        for (std::size_t idx = 0; idx < existingRows->size(); ++idx) {
            const auto &row = existingRows->at(idx);
            const std::string occId = std::string(textMember(row.body, "id"));
            const std::string qOccId = occId;
            allExistingIds.push_back(occId);
            existingByOccId.insert_or_assign(qOccId, occId);
            existingIndexByOccId.insert_or_assign(qOccId, idx);
            const std::string recId = std::string(textMember(row.body, "recording"));
            const std::string boundId = std::string(textMember(row.body, "bound_to"));
            const auto *display = member(row.body, "display");
            std::string key;
            if (!recId.empty()) {
                key = "rec:" + recId;
            } else if (display) {
                key = "meta:" + std::string(textMember(*display, "title"))
                    + '|' + std::string(textMember(*display, "artist"));
            }
            if (!key.empty()) {
                existingByKey[key].push_back(occId);
            }
            if (!boundId.empty()) {
                existingByBound[boundId].push_back(occId);
            }
        }

        const auto isHeld = [&](std::string_view id, std::string_view kind) {
            if (id.empty()) return false;
            const auto row = store->find(id);
            return row && *row && (*row)->kind == kind;
        };

        struct PendingPlaylistUpdate {
            std::string occId;
            PlaylistOccurrenceInput input;
        };
        std::vector<PendingPlaylistUpdate> toUpdate;
        std::unordered_set<std::string> usedIds;
        std::vector<std::string> resolvedOrder;
        resolvedOrder.reserve(targetTracks.size());
        std::vector<int> newTrackIndices;
        std::vector<Track> newTracks;

        for (int i = 0; i < static_cast<int>(targetTracks.size()); ++i) {
            const Track &track = targetTracks.at(i);
            std::string matched;
            const std::string qTrackOcc = track.queueOccurrenceId;
            const auto linkedId = m_playlistLinks.empty() ? qTrackOcc
                                                          : mapValue(m_playlistLinks, qTrackOcc);
            if (!linkedId.empty() && existingByOccId.contains(linkedId) && !usedIds.contains(linkedId)) {
                matched = mapValue(existingByOccId, linkedId);
            } else if (m_playlistLinks.empty()) {
                const auto display = track.persistedDisplayFields(Track::Destination::Private);
                const std::string key = track.localCatalogue && !track.localCatalogue->recording.empty()
                    ? "rec:" + track.localCatalogue->recording
                    : "meta:" + display.title + '|' + display.artistName;
                auto it = existingByKey.find(key);
                if (it != existingByKey.end()) {
                    for (const std::string &candidate : it->second) {
                        const std::string qCand = candidate;
                        if (!usedIds.contains(qCand)) {
                            matched = candidate;
                            break;
                        }
                    }
                }
                if (matched.empty()) {
                    const std::string boundKey = track.localFile
                        ? track.localFile->id
                        : track.extensionListingId;
                    if (!boundKey.empty()) {
                        auto bit = existingByBound.find(boundKey);
                        if (bit != existingByBound.end()) {
                            for (const std::string &candidate : bit->second) {
                                const std::string qCand = candidate;
                                if (!usedIds.contains(qCand)) {
                                    matched = candidate;
                                    break;
                                }
                            }
                        }
                    }
                }
            }
            if (!matched.empty()) {
                const std::string qMatched = matched;
                usedIds.insert(qMatched);
                if (const auto idxIt = existingIndexByOccId.find(qMatched);
                    idxIt != existingIndexByOccId.cend()) {
                    const auto &existingBody = existingRows->at(idxIt->second).body;
                    const auto displayFields = track.persistedDisplayFields(Track::Destination::Private);
                    const auto *existingDisplay = member(existingBody, "display");
                    const auto existingTitle = existingDisplay ? textMember(*existingDisplay, "title") : std::string_view{};
                    const auto existingArtist = existingDisplay ? textMember(*existingDisplay, "artist") : std::string_view{};
                    const auto existingAlbum = existingDisplay ? textMember(*existingDisplay, "album") : std::string_view{};
                    const auto *existingDurPtr = existingDisplay
                        ? get<std::uint64_t>(member(*existingDisplay, "duration_ms"))
                        : nullptr;
                    const std::uint64_t existingDur = existingDurPtr ? *existingDurPtr : 0;
                    const std::string &wantTitle = displayFields.title;
                    const std::string &wantArtist = displayFields.artistName;
                    const std::string &wantAlbum = displayFields.albumTitle;
                    const std::uint64_t wantDur = static_cast<std::uint64_t>(std::max<std::int64_t>(0, displayFields.durationMs));
                    const auto metaIt = existingEditorMetaByOccId.find(matched);
                    const Value *existingMeta = metaIt != existingEditorMetaByOccId.end() ? &metaIt->second : nullptr;
                    const auto prevSuppliedText = [&](std::string_view key) -> std::optional<std::string_view> {
                        if (!existingMeta) return std::nullopt;
                        const auto val = textMember(*existingMeta, key);
                        return val.empty() ? std::nullopt : std::optional<std::string_view>(val);
                    };
                    const auto prevSuppliedDur = [&]() -> std::optional<std::uint64_t> {
                        if (!existingMeta) return std::nullopt;
                        const auto *n = get<std::uint64_t>(member(*existingMeta, "supplied_duration_ms"));
                        return (n && *n > 0) ? std::optional<std::uint64_t>(*n) : std::nullopt;
                    }();
                    const auto canFillText = [](std::string_view stored, std::string_view incoming,
                                                std::optional<std::string_view> prevSupplied) {
                        if (incoming.empty() || stored == incoming) return false;
                        return stored.empty() || (prevSupplied && stored == *prevSupplied);
                    };
                    const auto canFillDuration = [](std::uint64_t stored, std::uint64_t incoming,
                                                    std::optional<std::uint64_t> prevSupplied) {
                        if (incoming == 0 || stored == incoming) return false;
                        return stored == 0 || (prevSupplied && stored == *prevSupplied);
                    };
                    const bool missingDisplay = !existingDisplay || !get<Value::Map>(existingDisplay);
                    const bool titleChanged = !missingDisplay && canFillText(existingTitle, wantTitle, prevSuppliedText("supplied_title"));
                    const bool artistChanged = !missingDisplay && canFillText(existingArtist, wantArtist, prevSuppliedText("supplied_artist"));
                    const bool albumChanged = !missingDisplay && canFillText(existingAlbum, wantAlbum, prevSuppliedText("supplied_album"));
                    const bool durChanged = !missingDisplay && canFillDuration(existingDur, wantDur, prevSuppliedDur);
                    const std::string wantRec = track.localCatalogue ? track.localCatalogue->recording : std::string{};
                    const bool recChanged = textMember(existingBody, "recording").empty()
                        && !wantRec.empty() && isHeld(wantRec, "recording");
                    const std::string wantBound = track.localFile
                        ? track.localFile->id
                        : track.extensionListingId;
                    const bool boundChanged = textMember(existingBody, "bound_to").empty()
                        && !wantBound.empty() && isHeld(wantBound, prefix(wantBound));
                    auto extMeta = extensionOriginMetadata(track, /*includeMaskedSupplied=*/false);
                    bool extOriginMissing = false;
                    if (extMeta && textMember(existingBody, "bound_to").empty()) {
                        const bool alreadyMarked = existingMeta
                            && (!textMember(*existingMeta, "extension").empty()
                                || !textMember(*existingMeta, "service").empty()
                                || !textMember(*existingMeta, "service_key").empty()
                                || !textMember(*existingMeta, "media_uri").empty());
                        extOriginMissing = !alreadyMarked;
                    }
                    if (missingDisplay || titleChanged || artistChanged || albumChanged || durChanged
                        || recChanged || boundChanged || extOriginMissing) {
                        auto updated = decodeRecord(encodeRecord(existingBody));
                        eraseMember(updated, "id");
                        auto *display = editMember(updated, "display");
                        if (!display || !get<Value::Map>(display)) {
                            auto fresh = object();
                            setMember(fresh, "title", stringValue(wantTitle));
                            setMember(fresh, "artist", stringValue(wantArtist));
                            setMember(fresh, "album", stringValue(wantAlbum));
                            setMember(fresh, "duration_ms", Value{wantDur});
                            setMember(updated, "display", std::move(fresh));
                        } else {
                            if (!member(*display, "title")) setMember(*display, "title", stringValue({}));
                            if (!member(*display, "artist")) setMember(*display, "artist", stringValue({}));
                            if (!member(*display, "album")) setMember(*display, "album", stringValue({}));
                            if (!member(*display, "duration_ms")) setMember(*display, "duration_ms", Value{std::uint64_t{0}});
                            if (titleChanged) setMember(*display, "title", stringValue(wantTitle));
                            if (artistChanged) setMember(*display, "artist", stringValue(wantArtist));
                            if (albumChanged) setMember(*display, "album", stringValue(wantAlbum));
                            if (durChanged) setMember(*display, "duration_ms", Value{wantDur});
                        }
                        if (recChanged) {
                            setMember(updated, "recording", stringValue(wantRec));
                            setMember(updated, "status", stringValue("resolved"));
                        }
                        if (boundChanged) {
                            setMember(updated, "bound_to", stringValue(wantBound));
                        }
                        const bool isExtTrack = !track.localFile
                            && (track.hasServiceSource() || !track.extensionListingId.empty());
                        if (isExtTrack) {
                            const bool recordTitle = (titleChanged || (missingDisplay && !wantTitle.empty()));
                            const bool recordArtist = (artistChanged || (missingDisplay && !wantArtist.empty()));
                            const bool recordAlbum = (albumChanged || (missingDisplay && !wantAlbum.empty()));
                            const bool recordDur = (durChanged || (missingDisplay && wantDur > 0));
                            if (recordTitle || recordArtist || recordAlbum || recordDur) {
                                if (!extMeta) extMeta.emplace();
                                if (recordTitle) extMeta->suppliedTitle = wantTitle;
                                if (recordArtist) extMeta->suppliedArtist = wantArtist;
                                if (recordAlbum) extMeta->suppliedAlbum = wantAlbum;
                                if (recordDur) extMeta->suppliedDurationMs = static_cast<std::int64_t>(wantDur);
                            }
                        }
                        toUpdate.push_back({matched, PlaylistOccurrenceInput{encodeRecord(updated), std::nullopt, std::move(extMeta)}});
                    }
                }
                resolvedOrder.push_back(std::move(matched));
            } else if (!track.path.empty()) {
                newTrackIndices.push_back(static_cast<int>(resolvedOrder.size()));
                resolvedOrder.push_back({});
                newTracks.push_back(track);
            }
        }

        const auto saved = [this, playlistCore, queue = m_queueId, tracks = targetTracks, pushRevision]
            (const std::vector<std::string> &order) {
            m_playlistSaving = false;
            if (queue == m_queueId && playlistCore == m_queueSourcePlaylistCoreId && order.size() == tracks.size()) {
                PlaylistLinks links;
                for (std::size_t i = 0; i < tracks.size(); ++i) {
                    const auto &id = tracks[i].queueOccurrenceId;
                    if (!id.empty()) links.insert_or_assign(id, order[i]);
                }
                setPlaylistLinks(std::move(links));
                pushRevision();
                m_basePlaylistTracks = tracks;
                ++m_playlistRevision;
                sourceChanged();
            }
            playlistItemsChanged();
        };
        auto fullOrder = keepEntriesLeftOut(resolvedOrder, allExistingIds,
            [this](const std::string &entry) { return m_playlistLeftOut.contains(entry); });
        if (newTracks.empty() && toUpdate.empty() && fullOrder == allExistingIds) {
            saved(resolvedOrder);
            if (done) done({}, false, fullOrder);
            return true;
        }

        SavePlaylistOccurrences edit{playlistCore, std::move(*storedRevision), fullOrder};
        // Missing titles are filled in a few thousand at a time. The next save goes on.
        constexpr std::size_t maxUpdates = 4096;
        if (toUpdate.size() > maxUpdates) toUpdate.resize(maxUpdates);
        for (auto &update : toUpdate)
            edit.updates.push_back({playlistCore, std::move(update.occId), std::move(update.input)});
        if (!newTracks.empty()) {
            const auto routing = m_serviceRouting ? m_serviceRouting() : nullptr;
            edit.occurrences = playlistMirrorInputs(newTracks, m_core->ratingCorePath(), routing.get(),
                [this](const Track &track) { return entryProvenanceForTrack(track); });
        }
        const auto refused = [this, done](const CoreError &error) {
            m_playlistSaving = false;
            if (done) done(error.detail.empty() ? "The playlist could not be saved" : error.detail,
                           error.code == CoreErrorCode::StaleRevision, {});
            else failed(error.detail);
        };
        m_playlistSaving = true;
        const auto sent = m_core->submit(m_alive.token(), {newQueueIdentity(), PlaylistCommand{std::move(edit)}, {}},
            [saved, refused, done, order = std::move(resolvedOrder), slots = std::move(newTrackIndices),
             entries = std::move(fullOrder)]
            (const CoreResult<CoreCommandOutcome> &result) mutable {
                if (!result) return refused(result.error());
                for (std::size_t i = 0; i < slots.size() && i < result->occurrenceIds.size(); ++i)
                    order[static_cast<std::size_t>(slots[i])] = result->occurrenceIds[i];
                saved(order);
                auto added = result->occurrenceIds.begin();
                for (auto &entry : entries)
                    if (entry.empty() && added != result->occurrenceIds.end()) entry = *added++;
                if (done) done({}, false, entries);
            });
        if (!sent) refused(sent.error());
        return true;
    }

    if (!m_legacyPlaylists || m_queueSourcePlaylistId <= 0) {
        return false;
    }
    // One transaction, so a failed write leaves the playlist as it was.
    if (!m_playlists.beginBatch()) return false;
    auto suppliedDisplay = m_legacyExtensionSuppliedDisplay;
    const auto unchanged = [this] {
        m_playlists.rollbackBatch();
        return false;
    };
    const auto currentItems = m_playlists.readItems(m_queueSourcePlaylistId);
    if (!currentItems) return unchanged();
    std::unordered_map<std::string, std::vector<std::int64_t>> idsByPath;
    std::unordered_map<std::int64_t, PlaylistItem> itemById;
    std::unordered_set<std::int64_t> allCurrentIds;
    std::vector<std::int64_t> storedIds;
    for (const PlaylistItem &item : *currentItems) {
        allCurrentIds.insert(item.id);
        storedIds.push_back(item.id);
        idsByPath[item.trackPath].push_back(item.id);
        itemById.insert_or_assign(item.id, item);
    }
    std::unordered_map<std::string, std::size_t> cursorByPath;
    std::unordered_set<std::int64_t> keptIds;
    PlaylistLinks links;
    std::vector<std::int64_t> desiredIds;
    desiredIds.reserve(static_cast<std::size_t>(targetTracks.size()));
    for (const Track &track : targetTracks) {
        const std::string qTrackOcc = track.queueOccurrenceId;
        std::int64_t itemId = parseInt64Or(mapValue(m_playlistLinks, qTrackOcc), 0);
        if (track.path.empty() && itemId <= 0) itemId = parseInt64Or(qTrackOcc, 0);
        if (!allCurrentIds.contains(itemId) || keptIds.contains(itemId)) itemId = 0;
        if (track.path.empty()) {
            // A song that still waits for its file. It never plays, but it stays in the playlist.
            if (itemId <= 0) return unchanged();
            if (!m_playlistLinks.empty() && !qTrackOcc.empty()) links.insert_or_assign(qTrackOcc, std::to_string(itemId));
            keptIds.insert(itemId);
            desiredIds.push_back(itemId);
            continue;
        }
        const auto it = idsByPath.find(track.path);
        if (m_playlistLinks.empty() && it != idsByPath.end()) {
            std::size_t &cursor = cursorByPath[track.path];
            if (cursor < it->second.size()) {
                itemId = it->second.at(cursor++);
            }
        }
        const auto display = track.persistedDisplayFields(Track::Destination::Private);
        const bool isExtTrack = !track.localFile && (track.hasServiceSource() || !track.extensionListingId.empty());
        if (itemId <= 0) {
            PlaylistItem item;
            item.trackPath = track.path;
            item.titleSnapshot = display.title.empty() ? track.filename : display.title;
            item.artistSnapshot = display.artistName.empty() ? display.albumArtistName : display.artistName;
            item.albumSnapshot = display.albumTitle;
            item.durationMs = display.durationMs;
            item.status = track.missing ? PlaylistItemStatus::Missing : PlaylistItemStatus::Matched;
            item.effectiveRating0To100 = track.effectiveRating0To100;
            itemId = m_playlists.addItem(m_queueSourcePlaylistId, item);
            if (itemId <= 0) return unchanged();
            if (isExtTrack) {
                ExtensionSuppliedDisplay supplied;
                if ((track.extensionAccountDisplayMask & Track::AccountDisplayTitle) != 0 && !display.title.empty())
                    supplied.title = display.title;
                if ((track.extensionAccountDisplayMask & Track::AccountDisplayDuration) != 0 && display.durationMs > 0)
                    supplied.durationMs = display.durationMs;
                if (supplied.title || supplied.durationMs)
                    suppliedDisplay.insert_or_assign(itemId, supplied);
            }
        } else if (const auto existingIt = itemById.find(itemId); existingIt != itemById.cend()) {
            const auto prevIt = suppliedDisplay.find(itemId);
            const ExtensionSuppliedDisplay *prev = prevIt != suppliedDisplay.cend() ? &prevIt->second : nullptr;
            const auto canFillText = [](const std::string &stored, const std::string &incoming,
                                        const std::optional<std::string> &prevSupplied) {
                if (incoming.empty() || stored == incoming) return false;
                return stored.empty() || (prevSupplied && stored == *prevSupplied);
            };
            const auto canFillDuration = [](std::int64_t stored, std::int64_t incoming,
                                            const std::optional<std::int64_t> &prevSupplied) {
                if (incoming <= 0 || stored == incoming) return false;
                return stored <= 0 || (prevSupplied && *prevSupplied > 0 && stored == *prevSupplied);
            };
            PlaylistItem updated = existingIt->second;
            const std::string &desiredArtist = display.artistName.empty() ? display.albumArtistName : display.artistName;
            ExtensionSuppliedDisplay filled = prev ? *prev : ExtensionSuppliedDisplay{};
            bool changed = false;
            if (canFillText(updated.titleSnapshot, display.title, prev ? prev->title : std::nullopt)) {
                updated.titleSnapshot = display.title;
                if (isExtTrack) filled.title = display.title;
                changed = true;
            }
            if (canFillText(updated.artistSnapshot, desiredArtist, prev ? prev->artist : std::nullopt)) {
                updated.artistSnapshot = desiredArtist;
                if (isExtTrack) filled.artist = desiredArtist;
                changed = true;
            }
            if (canFillText(updated.albumSnapshot, display.albumTitle, prev ? prev->album : std::nullopt)) {
                updated.albumSnapshot = display.albumTitle;
                if (isExtTrack) filled.album = display.albumTitle;
                changed = true;
            }
            if (canFillDuration(updated.durationMs, display.durationMs, prev ? prev->durationMs : std::nullopt)) {
                updated.durationMs = display.durationMs;
                if (isExtTrack) filled.durationMs = display.durationMs;
                changed = true;
            }
            if (changed) {
                if (!m_playlists.updateItem(updated)) {
                    return unchanged();
                }
                if (isExtTrack) {
                    suppliedDisplay.insert_or_assign(itemId, filled);
                }
            }
        }
        if (!qTrackOcc.empty()) links.insert_or_assign(qTrackOcc, std::to_string(itemId));
        keptIds.insert(itemId);
        desiredIds.push_back(itemId);
    }
    for (std::int64_t id : keptIds) m_playlistLeftOut.erase(std::to_string(id));
    desiredIds = keepEntriesLeftOut(desiredIds, storedIds,
        [this](std::int64_t id) { return m_playlistLeftOut.contains(std::to_string(id)); });
    keptIds.insert(desiredIds.begin(), desiredIds.end());
    for (std::int64_t id : allCurrentIds) {
        if (!keptIds.contains(id)) {
            if (!m_playlists.removeItem(id)) return unchanged();
            suppliedDisplay.erase(id);
        }
    }
    if (!desiredIds.empty() && !m_playlists.reorderItems(m_queueSourcePlaylistId, desiredIds)) {
        return unchanged();
    }
    if (!m_playlists.commitBatch()) return unchanged();
    m_legacyExtensionSuppliedDisplay = std::move(suppliedDisplay);
    pushRevision();
    if (!m_playlistLinks.empty()) setPlaylistLinks(std::move(links));
    m_basePlaylistTracks = targetTracks;
    ++m_playlistRevision;
    sourceChanged();
    playlistItemsChanged();
    return true;
}

QueueSession::PreconditionStatus QueueSession::applyTracksToBackingPlaylistFenced(
    const std::vector<Track> &targetTracks,
    const PlaylistDiffPrecondition &precondition,
    const std::string &revisionLabel,
    PlaylistSaveDone done)
{
    if (m_queueSourceKind != "playlist") {
        return PreconditionStatus::NotPlaylistSourced;
    }
    if (precondition.expectedQueueRevision.has_value()
        && *precondition.expectedQueueRevision != m_player.queueRevision()) {
        return PreconditionStatus::StaleQueue;
    }
    if (precondition.expectedPlaylistRevision.has_value()
        && *precondition.expectedPlaylistRevision != m_playlistRevision) {
        return PreconditionStatus::StalePlaylist;
    }
    return applyTracksToBackingPlaylist(targetTracks, revisionLabel, std::move(done), precondition.storedRevision)
        ? PreconditionStatus::Ok
        : PreconditionStatus::Failed;
}

bool QueueSession::forkQueueAsNewPlaylist(const std::string &name, const std::vector<Track> &tracks)
{
    const std::string trimmed = muzaiten::native::trimUnicode(name);
    if (trimmed.empty() || tracks.empty()) {
        return false;
    }
    if (m_core) {
        const auto routing = m_serviceRouting ? m_serviceRouting() : nullptr;
        auto inputs = playlistMirrorInputs(tracks, m_core->ratingCorePath(), routing.get(),
            [this](const Track &track) { return entryProvenanceForTrack(track); });
        if (inputs.empty()) return false;
        return submitCore({newQueueIdentity(),
                           PlaylistCommand{CreatePlaylist{trimmed, {}, "manual", "private",
                                                          false, false, std::move(inputs)}}, {}});
    }
    if (!m_legacyPlaylists) {
        return false;
    }
    const std::int64_t playlistId = m_playlists.createPlaylist(trimmed);
    if (playlistId <= 0) {
        return false;
    }
    for (const Track &track : tracks) {
        if (track.path.empty()) continue;
        const auto display = track.persistedDisplayFields(Track::Destination::Private);
        PlaylistItem item;
        item.trackPath = track.path;
        item.titleSnapshot = display.title.empty() ? track.filename : display.title;
        item.artistSnapshot = display.artistName.empty() ? display.albumArtistName : display.artistName;
        item.albumSnapshot = display.albumTitle;
        item.durationMs = display.durationMs;
        item.status = track.missing ? PlaylistItemStatus::Missing : PlaylistItemStatus::Matched;
        item.effectiveRating0To100 = track.effectiveRating0To100;
        m_playlists.addItem(playlistId, item);
    }
    playlistItemsChanged();
    return true;
}

void QueueSession::resetQueueToBasePlaylist()
{
    if (m_queueSourceKind != "playlist") {
        return;
    }
    const std::string currentOccId = m_player.currentOccurrenceId();
    int restoredIndex = -1;
    if (!currentOccId.empty()) {
        for (int i = 0; i < static_cast<int>(m_basePlaylistTracks.size()); ++i) {
            if (m_basePlaylistTracks.at(i).queueOccurrenceId == currentOccId) {
                restoredIndex = i;
                break;
            }
        }
    }
    m_ephemeralOccurrenceIds.clear();
    m_generatedIds.clear();
    m_generatedProvenance.clear();
    resetAutoplayRun();
    m_pendingEphemeralPaths.clear();
    m_player.resetQueue(std::vector<Track>(m_basePlaylistTracks.begin(), m_basePlaylistTracks.end()), restoredIndex, -1,
                        PlayerCore::QueueResetIntent::DerivedEdit, {}, /*recordUndo=*/true);
    m_player.prepareNext();
    sourceChanged();
    scheduleQueueStateSave();
}

QueueSession::PreconditionStatus QueueSession::resetQueueToBasePlaylistFenced(
    const PlaylistDiffPrecondition &precondition, const std::string &actorId)
{
    if (m_queueSourceKind != "playlist") {
        return PreconditionStatus::NotPlaylistSourced;
    }
    if (precondition.expectedQueueRevision.has_value()
        && *precondition.expectedQueueRevision != m_player.queueRevision()) {
        return PreconditionStatus::StaleQueue;
    }
    if (precondition.expectedPlaylistRevision.has_value()
        && *precondition.expectedPlaylistRevision != m_playlistRevision) {
        return PreconditionStatus::StalePlaylist;
    }
    const std::string currentOccId = m_player.currentOccurrenceId();
    int restoredIndex = -1;
    if (!currentOccId.empty()) {
        for (int i = 0; i < static_cast<int>(m_basePlaylistTracks.size()); ++i) {
            if (m_basePlaylistTracks.at(i).queueOccurrenceId == currentOccId) {
                restoredIndex = i;
                break;
            }
        }
    }
    m_ephemeralOccurrenceIds.clear();
    m_generatedIds.clear();
    m_generatedProvenance.clear();
    resetAutoplayRun();
    m_pendingEphemeralPaths.clear();
    m_player.resetQueue(std::vector<Track>(m_basePlaylistTracks.begin(), m_basePlaylistTracks.end()), restoredIndex, -1,
                        PlayerCore::QueueResetIntent::DerivedEdit, actorId, /*recordUndo=*/true);
    m_player.prepareNext();
    sourceChanged();
    scheduleQueueStateSave();
    return PreconditionStatus::Ok;
}

bool QueueSession::restoreClearedQueue()
{
    if (!m_clearedQueue) return false;
    RadioRollbackStash cleared = std::move(*m_clearedQueue);
    m_clearedQueue.reset();
    if (!m_queueId.empty()) return false;
    // Occurrence ids are unique, so one row of the emptied queue is enough to
    // tell an undo from a new queue.
    std::unordered_set<std::string> rows = cleared.generatedIds;
    for (const auto &[id, link] : cleared.playlistLinks) rows.insert(id);
    for (const Track &track : cleared.basePlaylistTracks) rows.insert(track.queueOccurrenceId);
    const bool undone = std::ranges::any_of(m_player.queue(), [&](const Track &track) {
        return !track.queueOccurrenceId.empty() && rows.contains(track.queueOccurrenceId);
    });
    if (!undone) return false;
    cleared.queueId = newQueueIdentity();
    cleared.playlistSyncMode = m_playlistSyncMode;
    restoreRadioRollbackStash(cleared);
    ++m_playlistRevision;
    return true;
}

void QueueSession::syncQueueIdentity()
{
    if (m_player.queue().empty() && !hasObservedLink()) {
        if (!m_queueId.empty() && (m_queueSourceKind == "playlist" || !m_generatedIds.empty())) {
            m_clearedQueue = captureRadioRollbackStash();
            m_pendingEphemeralPaths.clear();
            m_playlistRevisions.clear();
        }
        setQueueIdentity({});
    } else if (!restoreClearedQueue()) {
        ensureCurrentQueueIdentity();
    }
    scheduleQueueStateSave();
}

void QueueSession::prepareQueueForTrackAddition(const std::vector<Track> &tracks)
{
    if (tracks.empty()) return;
    if (m_queueSourceKind == "playlist") {
        if (m_playlistSyncMode != PlaylistSyncMode::LiveMirror) {
            return;
        }
        if (m_core) {
            if (m_suppressPlaylistMirror || m_queueSourcePlaylistCoreId.empty()) return;
            AppendPlaylistOccurrences append{m_queueSourcePlaylistCoreId,
                playlistMirrorInputs(tracks, m_core->ratingCorePath(),
                    m_serviceRouting ? m_serviceRouting().get() : nullptr)};
            if (!append.occurrences.empty()) {
                m_playlistRevisions.push_back({std::format("Live mirror {}", formatLocalHms()), m_basePlaylistTracks});
                if (m_playlistRevisions.size() > 32) m_playlistRevisions.erase(m_playlistRevisions.begin());
                // The player assigns occurrence IDs between aboutToAddTracks and queueChanged.
                std::unordered_set<std::string> before;
                for (const auto &row : m_player.queue()) before.insert(row.queueOccurrenceId);
                auto added = std::make_shared<std::vector<std::string>>();
                auto singleShot = std::make_shared<muzaiten::native::ScopedConnection>();
                *singleShot = m_player.queueChanged.connectScoped(m_alive.token(), [this, singleShot, before, added] {
                    singleShot->disconnect();
                    for (const auto &row : m_player.queue()) {
                        const std::string qOcc = row.queueOccurrenceId;
                        if (!before.contains(qOcc)) added->push_back(qOcc);
                    }
                });
                const auto admitted = m_core->submit(m_alive.token(),
                    {newQueueIdentity(), PlaylistCommand{std::move(append)}, {}},
                    [this, added, queue = m_queueId](CoreResult<CoreCommandOutcome> result) {
                        if (!result) { failed(result.error().detail); return; }
                        if (queue != m_queueId || result->occurrenceIds.size() != static_cast<std::size_t>(added->size())) return;
                        for (std::ptrdiff_t i = 0; i < static_cast<std::ptrdiff_t>(added->size()); ++i)
                            m_playlistLinks.insert_or_assign(added->at(i), result->occurrenceIds[static_cast<std::size_t>(i)]);
                        bumpPlaylistRevision();
                        scheduleQueueStateSave();
                    });
                if (!admitted) failed(admitted.error().detail);
                m_basePlaylistTracks.insert(m_basePlaylistTracks.end(), tracks.begin(), tracks.end());
                sourceChanged();
            }
            return;
        }
        if (!m_legacyPlaylists || m_suppressPlaylistMirror || m_queueSourcePlaylistId <= 0
            || std::ranges::any_of(tracks, [](const Track &track) { return track.localFile || track.localCatalogue; })) return;
        std::unordered_set<std::string> existingPaths;
        for (const PlaylistItem &item : m_playlists.items(m_queueSourcePlaylistId)) {
            if (!item.trackPath.empty()) existingPaths.insert(item.trackPath);
        }
        std::vector<Track> mirrored;
        bool changed = false;
        for (const Track &track : tracks) {
            if (track.path.empty() || existingPaths.contains(track.path)) continue;
            const auto display = track.persistedDisplayFields(Track::Destination::Private);
            PlaylistItem item;
            item.trackPath = track.path;
            item.titleSnapshot = display.title.empty() ? track.filename : display.title;
            item.artistSnapshot = display.artistName.empty() ? display.albumArtistName : display.artistName;
            item.albumSnapshot = display.albumTitle;
            item.durationMs = display.durationMs;
            item.status = PlaylistItemStatus::Matched;
            item.effectiveRating0To100 = track.effectiveRating0To100;
            if (m_playlists.addItem(m_queueSourcePlaylistId, item) > 0) {
                changed = true;
                mirrored.push_back(track);
            }
            existingPaths.insert(track.path);
        }
        if (changed) {
            m_playlistRevisions.push_back({std::format("Live mirror {}", formatLocalHms()), m_basePlaylistTracks});
            if (m_playlistRevisions.size() > 32) m_playlistRevisions.erase(m_playlistRevisions.begin());
            m_basePlaylistTracks.insert(m_basePlaylistTracks.end(), mirrored.begin(), mirrored.end());
            sourceChanged();
            playlistItemsChanged();
        }
    } else if (m_queueSourceKind == "album") {
        markQueueAsSpontaneous();
    } else {
        ensureCurrentQueueIdentity();
    }
}

void QueueSession::prepareQueueForLibraryInjection(const Track &track)
{
    // Player-selected library/radio tracks stay queue-only in a playlist session
    // and are tagged as ephemeral detours so they stay out of playlist diffs by default.
    if (track.path.empty()) return;
    if (m_queueSourceKind == "playlist" || hasObservedLink()) {
        if (!track.queueOccurrenceId.empty()) {
            m_ephemeralOccurrenceIds.insert(track.queueOccurrenceId);
        } else {
            m_pendingEphemeralPaths.push_back(track.path);
        }
        return;
    }
    if (m_queueSourceKind == "album") {
        markQueueAsSpontaneous();
    } else {
        ensureCurrentQueueIdentity();
    }
}

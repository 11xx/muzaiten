#include "native/Log.h"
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

#include "runtime/JsonQt.h"
#include "native/Crypto.h"

#include <QSet>
#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <tuple>
#include <utility>

namespace {
using namespace muzaiten::domain;
using namespace muzaiten::musicdata;
using namespace muzaiten::runtime;
using muzaiten::native::Json;
namespace jsonqt = muzaiten::jsonqt;

constexpr int kAutomaticSavedQueueLimit = 15;

QString newQueueIdentity()
{
    return QStringLiteral("queue:%1").arg(QString::fromStdString(muzaiten::native::randomUuidV4()));
}

qint64 nowEpochSecs()
{
    return std::chrono::duration_cast<std::chrono::seconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
}

QString formatLocalHms()
{
    const std::time_t now = std::time(nullptr);
    std::tm tm{};
    localtime_r(&now, &tm);
    char buf[16];
    std::snprintf(buf, sizeof(buf), "%02d:%02d:%02d", tm.tm_hour, tm.tm_min, tm.tm_sec);
    return QString::fromLatin1(buf);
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

QString normalizedQueueSourceKind(const QString &kind)
{
    if (kind == QStringLiteral("album") || kind == QStringLiteral("playlist")) {
        return kind;
    }
    return QStringLiteral("queue");
}

bool queueSnapshotIsRadio(const Json &snapshot)
{
    return jsonqt::qstr(snapshot, "source").trimmed() == QStringLiteral("radio");
}

qint64 queueSnapshotSavedAt(const Json &snapshot)
{
    const Json *v = jsonqt::findField(snapshot, "savedAt");
    if (!v) return 0;
    qint64 savedAt = v->is_string() ? jsonqt::qstrVal(*v).toLongLong() : jsonqt::int64Val(*v, 0);
    if (savedAt <= 0) {
        savedAt = static_cast<qint64>(jsonqt::doubleVal(*v, 0.0));
    }
    return savedAt;
}

QString queueSnapshotKey(const Json &snapshot)
{
    return QStringLiteral("%1|%2|%3")
        .arg(jsonqt::qstr(snapshot, "id"),
             QString::number(queueSnapshotSavedAt(snapshot)),
             jsonqt::qstr(snapshot, "name"));
}

Json queueBacklogFromRoot(const Json &root)
{
    Json backlog = Json::array();
    QSet<QString> seenIds;
    const auto appendSnapshot = [&backlog, &seenIds](const Json &snapshot) {
        if (!snapshot.is_object() || snapshot.empty() || queueSnapshotIsRadio(snapshot)) {
            return;
        }
        const QString id = jsonqt::qstr(snapshot, "id");
        if (!id.isEmpty() && seenIds.contains(id)) {
            return;
        }
        backlog.push_back(snapshot);
        if (!id.isEmpty()) {
            seenIds.insert(id);
        }
    };

    appendSnapshot(jsonqt::fieldObject(root, "previous"));
    for (const Json &value : jsonqt::fieldArray(root, "backlog")) {
        if (value.is_object()) appendSnapshot(value);
    }
    return backlog;
}

Json radioQueueBacklogFromRoot(const Json &root)
{
    Json backlog = Json::array();
    QSet<QString> seenIds;
    const auto appendSnapshot = [&backlog, &seenIds](Json snapshot, bool forceRadio) {
        if (!snapshot.is_object() || snapshot.empty()) {
            return;
        }
        if (forceRadio) {
            snapshot["source"] = "radio";
        } else if (!queueSnapshotIsRadio(snapshot)) {
            return;
        }
        const QString id = jsonqt::qstr(snapshot, "id");
        if (!id.isEmpty() && seenIds.contains(id)) {
            return;
        }
        backlog.push_back(std::move(snapshot));
        if (!id.isEmpty()) {
            seenIds.insert(id);
        }
    };

    for (const Json &value : jsonqt::fieldArray(root, "radioBacklog")) {
        if (value.is_object()) appendSnapshot(value, true);
    }
    appendSnapshot(jsonqt::fieldObject(root, "previous"), false);
    for (const Json &value : jsonqt::fieldArray(root, "backlog")) {
        if (value.is_object()) appendSnapshot(value, false);
    }
    return backlog;
}

bool removeQueueSnapshotFromArray(Json *array, const QString &keyOrId)
{
    if (array == nullptr || !array->is_array() || keyOrId.isEmpty()) {
        return false;
    }
    for (std::size_t i = 0; i < array->size(); ++i) {
        const Json &val = (*array)[i];
        const Json snapshot = val.is_object() ? val : Json::object();
        if (queueSnapshotKey(snapshot) == keyOrId || jsonqt::qstr(snapshot, "id") == keyOrId
            || jsonqt::qstr(snapshot, "key") == keyOrId) {
            array->erase(array->begin() + static_cast<std::ptrdiff_t>(i));
            return true;
        }
    }
    return false;
}

bool removeQueueSnapshotFromRoot(Json *root, const QString &keyOrId)
{
    if (root == nullptr || !root->is_object() || keyOrId.isEmpty()) {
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
    Json saved = jsonqt::fieldArray(*root, "saved");
    if (removeQueueSnapshotFromArray(&saved, keyOrId)) {
        (*root)["saved"] = std::move(saved);
        return true;
    }
    const Json previous = jsonqt::fieldObject(*root, "previous");
    if (queueSnapshotKey(previous) == keyOrId || jsonqt::qstr(previous, "id") == keyOrId) {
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

QVector<Json> automaticQueueSnapshotsFromRoot(const Json &root)
{
    QVector<Json> snapshots;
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
        EntityReference out{jsonqt::qstr(value, "service").toStdString(),
                            jsonqt::qstr(value, "item").toStdString(),
                            jsonqt::qstr(value, "key").toStdString()};
        if (out.service.empty() || out.item.empty() || out.key.empty()) return {};
        return out;
    };
    TrackEntityReferences entities{jsonqt::qstr(json, "extension").toStdString(), {},
                                   read(jsonqt::fieldValue(json, "release")), {}};
    if (entities.extension.empty()) return {};
    const Json artists = jsonqt::fieldArray(json, "artists");
    if (artists.size() > 64) return {};
    std::vector<std::string> names;
    bool hasAnyName = false;
    for (const auto &artist : artists) {
        if (const auto ref = read(artist)) {
            entities.artists.push_back(*ref);
            const std::string name = jsonqt::qstr(artist, "name").toStdString();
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
    track.path = jsonqt::qstr(root, "path").toStdString();
    track.parentDir = jsonqt::qstr(root, "parentDir").toStdString();
    const auto fn = jsonqt::qstr(root, "filename").toStdString();
    track.filename = fn.empty() ? fileNameFromPath(track.path) : fn;
    track.title = jsonqt::qstr(root, "title").toStdString();
    track.artistName = jsonqt::qstr(root, "artistName").toStdString();
    track.albumArtistName = jsonqt::qstr(root, "albumArtistName").toStdString();
    track.albumTitle = jsonqt::qstr(root, "albumTitle").toStdString();
    track.date = jsonqt::qstr(root, "date").toStdString();
    track.originalDate = jsonqt::qstr(root, "originalDate").toStdString();
    track.trackNumber = jsonqt::intField(root, "trackNumber");
    track.discNumber = jsonqt::intField(root, "discNumber");
    track.durationMs = jsonqt::qstr(root, "durationMs").toLongLong();
    track.rating0To100 = jsonqt::intField(root, "rating0To100", Rating::unset);
    track.effectiveRating0To100 = jsonqt::intField(root, "effectiveRating0To100", track.rating0To100);
    track.hasUserRating = jsonqt::boolField(root, "hasUserRating");
    track.fileSize = jsonqt::qstr(root, "fileSize").toLongLong();
    track.missing = jsonqt::boolField(root, "missing", false);
    track.codec = jsonqt::qstr(root, "codec").toStdString();
    track.sampleRateHz = jsonqt::intField(root, "sampleRateHz");
    track.bitrateKbps = jsonqt::intField(root, "bitrateKbps");
    track.channels = jsonqt::intField(root, "channels");
    track.bitDepth = jsonqt::intField(root, "bitDepth");
    track.extensionListingId = jsonqt::qstr(root, "extensionListingId").toStdString();
    track.extensionConnectionId = jsonqt::qstr(root, "extensionConnectionId").toStdString();
    track.extensionArtworkRef = jsonqt::qstr(root, "extensionArtworkRef").toStdString();
    track.extensionArtworkProvisional = jsonqt::boolField(root, "extensionArtworkProvisional");
    track.extensionArtworkSha256 = jsonqt::qstr(root, "extensionArtworkSha256").toStdString();
    track.extensionArtworkWidth = jsonqt::intField(root, "extensionArtworkWidth");
    track.extensionArtworkHeight = jsonqt::intField(root, "extensionArtworkHeight");
    track.extensionAlbumKey = jsonqt::qstr(root, "extensionAlbumKey").toStdString();
    track.extensionArtistKey = jsonqt::qstr(root, "extensionArtistKey").toStdString();
    track.extensionEntities = trackEntitiesFromJson(jsonqt::fieldObject(root, "extensionEntityRefs"));
    track.sourceAttribution = jsonqt::qstr(root, "sourceAttribution").toStdString();
    const quint32 accountMask = static_cast<quint32>(jsonqt::int64Field(root, "accountDisplayMask", 0));
    if (accountMask != Track::AccountDisplayNone) {
        track.extensionAccountDisplayMask = accountMask;
        track.extensionAccountDisplayExtension = jsonqt::qstr(root, "accountDisplayExtension").toStdString();
        track.extensionAccountDisplayAccount = jsonqt::qstr(root, "accountDisplayAccount").toStdString();
    }
    // Snapshots without persisted codec fall back to the lower-cased file extension
    // for local paths so DSD detection recovers immediately.
    if (track.codec.empty() && !track.hasServiceSource()) {
        track.codec = QString::fromStdString(fileSuffixFromPath(track.path)).toLower().toStdString();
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
        setMember(display, "duration_ms", Value{static_cast<std::uint64_t>(std::max<qint64>(0, displayFields.durationMs))});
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
        const auto canFillDuration = [](std::uint64_t stored, qint64 incoming,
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
            const auto val = jsonqt::qstr(json, key).toStdString();
            if (!val.empty()) setMember(fields, key, stringValue(val));
        }
        for (const auto *key : {"trackNumber", "discNumber", "sampleRateHz", "bitrateKbps", "channels", "bitDepth"}) {
            const int val = jsonqt::intField(json, key);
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
        const auto val = jsonqt::qstr(json, key).toStdString();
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
    } else if (track.path.starts_with('/') || QString::fromStdString(track.path).startsWith(QStringLiteral("http"), Qt::CaseInsensitive)) {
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
    const auto raw = QByteArray(value.data(), static_cast<qsizetype>(value.size()));
    const QString decoded = QString::fromUtf8(raw);
    if (decoded.toUtf8() != raw || decoded.contains(QChar(u'\0'))) return {};
    const std::string cleaned = cleanFsPathStd(value);
    if (cleaned.empty() || cleaned.front() != '/' || cleaned.starts_with("//")
        || isExtensionMedia(cleaned) || fileNameFromPath(cleaned).empty())
        return {};
    if (LocalCatalogue::representablePath(cleaned) != cleaned) return {};
    return cleaned;
}

bool hasCoreSavedQueues(const Json &root)
{
    return !jsonqt::fieldArray(root, "saved").empty()
        || !jsonqt::fieldArray(root, "backlog").empty()
        || !jsonqt::fieldArray(root, "radioBacklog").empty();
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
        jsonqt::parseJsonObject(QByteArray(entRefsRaw.data(), static_cast<qsizetype>(entRefsRaw.size()))).value_or(Json::object()));
    if (track.sourceAttribution.empty())
        track.sourceAttribution = hintText("source_attribution");
    if (const auto accountMask = static_cast<quint32>(hintUint("account_display_mask"));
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
        sDur && *sDur > 0 && std::in_range<qint64>(*sDur)) {
        track.extensionSuppliedDisplay.durationMs = static_cast<qint64>(*sDur);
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

QByteArray snapshotOccurrencesFingerprint(const std::vector<CorePlaylistOccurrence> &occurrences)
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
    return QByteArray(reinterpret_cast<const char *>(digest.data()), static_cast<qsizetype>(digest.size()));
}

std::string selectCoreFile(CoreStore &core, LegacySource::PlaybackWitnesses &bridge,
    const std::shared_ptr<const SourceIndex> &index,
    const std::optional<std::vector<std::string>> &roots, const SourceOccurrence &occurrence,
    const SourcePreferences &preferences, Track *hydrated = nullptr,
    SourceAvailability availability = {})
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
        && bridge.visitOriginal(core, occurrence.recording, occurrence.original->id, roots, project)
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
            }, {});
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

QVector<Track> hydrateQueueTracks(CoreStore &core, LegacySource::PlaybackWitnesses &bridge,
    const std::shared_ptr<const SourceIndex> &index,
    const std::optional<std::vector<std::string>> &roots,
    const std::vector<CorePlaylistOccurrence> &occurrences,
    const SourcePreferences &preferences, bool clearOccurrenceId, const ServiceRoutingTable &routing, bool timing = false)
{
    struct PendingLocalResolve {
        qsizetype trackIndex = 0;
        SourceOccurrence occurrence;
        std::string fileId;
        std::string locator;
    };

    QVector<Track> tracks;
    tracks.reserve(static_cast<qsizetype>(occurrences.size()));
    std::vector<PendingLocalResolve> pending;
    pending.reserve(occurrences.size());
    std::vector<std::string> subjects;
    std::unordered_map<std::string, std::vector<qsizetype>> subjectTracks;
    const bool hasBridgeWitnesses = bridge.hasWitnesses();

    for (const auto &row : occurrences)
        tracks.append(queueOccurrenceTrack(row.body, row.privateHints));
    if (timing) StartupTiming::mark("queue_rows_decoded");

    for (qsizetype i = 0; i < tracks.size(); ++i) {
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
                if (bridge.visitOriginal(core, occurrence->recording, occurrence->original->id, roots, project)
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
            }, {});
        for (std::size_t i = 0; i < pending.size(); ++i) {
            if (matched[i]) continue;
            SourceAvailability fallbackAvailability;
            fallbackAvailability.unavailableLocalFiles.insert(pending[i].fileId);
            selectCoreFile(core, bridge, index, roots, pending[i].occurrence, preferences,
                &tracks[pending[i].trackIndex], std::move(fallbackAvailability));
        }
    }

    if (timing) StartupTiming::mark("queue_identities_resolved");
    if (!subjects.empty()) {
        if (const auto installation = core.installation()) {
            const auto applyRating = [&](const std::string &subject, const ActiveRating &rating) {
                const auto it = subjectTracks.find(subject);
                if (it == subjectTracks.end()) return;
                if (rating.state == PersonalState::Unobserved) {
                    for (const qsizetype idx : it->second) {
                        tracks[idx].hasUserRating = false;
                    }
                    return;
                }
                for (const qsizetype idx : it->second) {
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
                for (const qsizetype idx : it->second) {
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
    for (qsizetype i = 0; i < tracks.size(); ++i) {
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

std::vector<QueueOccurrenceInput> queueInputs(std::span<const Track> tracks, const CorePath &path,
                                              const QueueSession::PlaylistLinks &links = {},
                                              const std::function<std::optional<EntryProvenanceInput>(const Track &)> &provenanceFor = {})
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
        const auto row = core->find(id);
        return row && *row && (*row)->kind == kind;
    };
    for (const auto &track : tracks) {
        if (track.path.empty()) continue;
        auto [body, privateHints] = queueOccurrenceParts(track);
        if (const auto id = links.value(QString::fromStdString(track.queueOccurrenceId)); !id.isEmpty())
            setMember(privateHints, "playlist_occurrence", stringValue(id.toStdString()));
        if (track.localFile && textMember(body, "recording").empty() && track.queueOccurrenceBody.empty()) {
            if (auto *core = ensureReader()) {
                if (const auto recording = resolveLocalTrackRecording(*core, track); !recording.empty()) {
                    setMember(body, "recording", stringValue(recording));
                    setMember(body, "status", stringValue("resolved"));
                }
            }
        }
        if (const auto bound = textMember(body, "bound_to"); !bound.empty() && !isHeld(bound, prefix(bound)))
            eraseMember(body, "bound_to");
        if (const auto conn = textMember(body, "connection"); !conn.empty() && !isHeld(conn, "connection"))
            eraseMember(body, "connection");
        const auto *hintMap = get<Value::Map>(&privateHints);
        PlaylistOccurrenceInput occInput{encodeRecord(body)};
        if (provenanceFor) occInput.entryProvenance = provenanceFor(track);
        inputs.push_back({track.queueOccurrenceId, std::move(occInput),
            hintMap && !hintMap->empty() ? encodeRecord(privateHints) : Bytes{}});
    }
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

std::vector<PlaylistOccurrenceInput> playlistMirrorInputs(const QVector<Track> &tracks, const CorePath &path,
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
        setMember(display, "duration_ms", Value{static_cast<std::uint64_t>(std::max<qint64>(0, displayFields.durationMs))});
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
    const int index = jsonqt::intField(snapshot, "index", -1);
    const int next = index < 0 ? -1 : jsonqt::intField(snapshot, "playNextInsertIndex", -1);
    return {{}, jsonqt::jstr(jsonqt::qstr(snapshot, "name")), index, next,
        normalizedQueueSourceKind(jsonqt::qstr(snapshot, "sourceKind")).toStdString(),
        jsonqt::jstr(jsonqt::qstr(snapshot, "sourcePlaylistCoreId")),
        jsonqt::jstr(jsonqt::qstr(snapshot, "sourceName")), queueSnapshotSavedAt(snapshot),
        queueSnapshotIsRadio(snapshot) ? jsonqt::jstr(jsonqt::qstr(snapshot, "id")) : std::string{}};
}

std::vector<Track> snapshotTracks(const Json &snapshot)
{
    std::vector<Track> tracks;
    for (const auto &entry : jsonqt::fieldArray(snapshot, "tracks")) {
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
    m_playlistSyncMode = QString::fromStdString(m_state.setting("queue.playlistSyncMode")).trimmed() == QStringLiteral("live-mirror")
        ? PlaylistSyncMode::LiveMirror
        : PlaylistSyncMode::Staged;
    m_nativeConns.push_back(m_player.currentIndexChanged.connectScoped(alive, [this](int, bool) { scheduleQueueStateSave(); }));
    m_nativeConns.push_back(m_player.playNextRangeChanged.connectScoped(alive, [this]() { scheduleQueueStateSave(); }));
    m_nativeConns.push_back(m_player.queueTracksChanged.connectScoped(alive, [this](const std::vector<int> &) { scheduleQueueStateSave(); }));
    m_nativeConns.push_back(m_player.queueChanged.connectScoped(alive, [this]() {
        if (!m_pendingEphemeralPaths.isEmpty()) {
            const auto &q = m_player.queue();
            for (const QString &path : m_pendingEphemeralPaths) {
                const std::string pathStd = path.toStdString();
                for (int i = static_cast<int>(q.size()) - 1; i >= 0; --i) {
                    const auto &tr = q.at(static_cast<std::size_t>(i));
                    if (tr.path == pathStd && !tr.queueOccurrenceId.empty()) {
                        const QString qOcc = QString::fromStdString(tr.queueOccurrenceId);
                        if (!m_ephemeralOccurrenceIds.contains(qOcc)) {
                            m_ephemeralOccurrenceIds.insert(qOcc);
                            break;
                        }
                    }
                }
            }
            m_pendingEphemeralPaths.clear();
        }
        if (!m_ephemeralOccurrenceIds.isEmpty() || !m_explicitEphemeralIds.isEmpty()) {
            QSet<QString> liveIds;
            for (const Track &t : m_player.queue()) {
                if (t.queueOccurrenceId.empty()) continue;
                const QString qOcc = QString::fromStdString(t.queueOccurrenceId);
                liveIds.insert(qOcc);
                if (m_explicitEphemeralIds.contains(qOcc)) {
                    m_ephemeralOccurrenceIds.insert(qOcc);
                }
            }
            m_ephemeralOccurrenceIds.intersect(liveIds);
        }
    }));
    m_nativeConns.push_back(m_player.aboutToAddTracks.connectScoped(
        alive, [this](const std::vector<Track> &tracks) {
            prepareQueueForTrackAddition(QVector<Track>(tracks.begin(), tracks.end()));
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
        json["coreOccurrence"] = QByteArray(reinterpret_cast<const char *>(occBytes.data()),
            static_cast<qsizetype>(occBytes.size())).toBase64().toStdString();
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
    if (const Json *saved = jsonqt::findField(object, "savedExtensionConnectionId"); saved && saved->is_string())
        track.extensionConnectionId = jsonqt::qstrVal(*saved).toStdString();
    const Json listing = jsonqt::fieldObject(object, "listingIdentity");
    if (!listing.empty()) {
        track.extensionListing = TrackListingIdentity{
            .service = jsonqt::qstr(listing, "service").toStdString(),
            .key = jsonqt::qstr(listing, "key").toStdString(),
            .ownerExtension = jsonqt::qstr(listing, "ownerExtension").toStdString(),
            .ownerAccount = jsonqt::qstr(listing, "ownerAccount").toStdString(),
            .instance = jsonqt::qstr(listing, "instance").toStdString(),
            .accountScoped = jsonqt::boolField(listing, "accountScoped"),
        };
    }
    track.extensionListingError = jsonqt::qstr(object, "listingError").toStdString();
    track.queueOccurrenceId = jsonqt::qstr(object, "occurrenceId").toStdString();
    const QByteArray decodedOcc = QByteArray::fromBase64(jsonqt::qstr(object, "coreOccurrence").toLatin1());
    track.queueOccurrenceBody.assign(
        reinterpret_cast<const std::uint8_t *>(decodedOcc.constData()),
        reinterpret_cast<const std::uint8_t *>(decodedOcc.constData()) + decodedOcc.size());
    if (const Json *catalogueVal = jsonqt::findField(object, "localCatalogue"); catalogueVal && catalogueVal->is_object()) {
        LocalCatalogueIdentity identity;
        identity.recording = jsonqt::qstr(*catalogueVal, "recording").toStdString();
        identity.canonicalRecording = jsonqt::qstr(*catalogueVal, "canonicalRecording").toStdString();
        identity.observedRecording = jsonqt::qstr(*catalogueVal, "observedRecording").toStdString();
        if (!identity.recording.empty() || !identity.canonicalRecording.empty()
            || !identity.observedRecording.empty())
            track.localCatalogue = std::move(identity);
    }
    if (const Json *fileVal = jsonqt::findField(object, "localFile"); fileVal && fileVal->is_object()) {
        const std::string id = jsonqt::qstr(*fileVal, "id").toStdString();
        if (!id.empty()) {
            LocalFileIdentity identity;
            identity.id = id;
            identity.placementVersion = jsonqt::qstr(*fileVal, "placementVersion").toLongLong();
            identity.observed.signature.size = jsonqt::qstr(*fileVal, "size").toLongLong();
            identity.observed.signature.mtimeSeconds = jsonqt::qstr(*fileVal, "mtimeSeconds").toLongLong();
            if (jsonqt::hasField(*fileVal, "mtimeNanoseconds"))
                identity.observed.signature.mtimeNanoseconds = jsonqt::intField(*fileVal, "mtimeNanoseconds");
            identity.observed.device = jsonqt::qstr(*fileVal, "device").toULongLong();
            identity.observed.inode = jsonqt::qstr(*fileVal, "inode").toULongLong();
            identity.observed.ctimeSeconds = jsonqt::qstr(*fileVal, "ctimeSeconds").toLongLong();
            identity.observed.ctimeNanoseconds = jsonqt::intField(*fileVal, "ctimeNanoseconds");
            identity.adHoc = jsonqt::boolField(*fileVal, "adHoc", false);
            track.localFile = std::move(identity);
        }
    }
    track.mpdCatalogue = jsonqt::boolField(object, "mpdCatalogue", false);
    return track;
}

void QueueSession::bindCore(DomainCoordinator &owner)
{
    m_core = &owner;
    owner.observeQueueChanges(m_alive.token(), [this](bool snapshots) { if (snapshots) refreshCoreSnapshots(); });
    owner.observeSavedQueueInvalidation(m_alive.token(), [this](bool immediate) {
        m_hydratedSnapshots.clear();
        m_hydratedSnapshotRevision.reset();
        m_hydratedSnapshotRouting.reset();
        if (!m_restored || !m_coreSnapshotsLoaded
            || (!m_coreSnapshots.empty() && !hasCoreSavedQueues(m_coreSnapshots))) return;
        if (immediate) refreshCoreSnapshots();
        else scheduleCoreSnapshotRefresh();
    });
}

void QueueSession::serviceRoutingChanged()
{
    if (!m_core || !m_restored || !m_coreSnapshotsLoaded) return;
    if (!m_coreSnapshots.empty() && !hasCoreSavedQueues(m_coreSnapshots)) return;
    const auto routing = m_serviceRouting ? m_serviceRouting() : ServiceRoutingTable::empty();
    if (!m_hydratedSnapshotHasExtensionTracks) {
        m_hydratedSnapshotRouting = routing;
        return;
    }
    if (m_hydratedSnapshotRouting && routing
        && effectiveSnapshotRoutingEqual(*m_hydratedSnapshotRouting, *routing)) {
        return;
    }
    m_hydratedSnapshots.clear();
    m_hydratedSnapshotRevision.reset();
    m_hydratedSnapshotRouting.reset();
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

void QueueSession::refreshCoreSnapshots()
{
    m_coreSnapshotRefreshPending = false;
    if (m_refreshStopped || !m_core) return;
    auto core = CoreStore::open(m_core->ratingCorePath());
    if (!core) {
        failed(QString::fromStdString(core.error().detail));
        return;
    }
    const auto docs = core->savedQueues();
    if (!docs) {
        failed(QString::fromStdString(docs.error().detail));
        return;
    }
    const auto index = m_core->sourceIndex();
    const auto preferences = sourcePreferences(m_state);
    const auto routing = m_serviceRouting ? m_serviceRouting() : ServiceRoutingTable::empty();
    const auto revision = core->localCatalogueRevision();
    const std::optional<std::int64_t> currentRevision = revision ? std::optional(revision->revision) : std::nullopt;
    const bool routingChanged = m_hydratedSnapshotHasExtensionTracks
        && (!m_hydratedSnapshotRouting || !routing
            || !effectiveSnapshotRoutingEqual(*m_hydratedSnapshotRouting, *routing));
    if (!currentRevision || m_hydratedSnapshotRevision != currentRevision
        || m_hydratedSnapshotPreferLocal != preferences.preferLocal
        || routingChanged) {
        m_hydratedSnapshots.clear();
        m_hydratedSnapshotRevision = currentRevision;
        m_hydratedSnapshotPreferLocal = preferences.preferLocal;
    }
    std::optional<LegacySource::PlaybackWitnesses> bridge;
    QHash<QString, HydratedSnapshotCache> nextCache;
    nextCache.reserve(static_cast<qsizetype>(docs->size()));
    bool anyExtensionTracks = false;
    Json saved = Json::array();
    Json autoRing = Json::array();
    Json radio = Json::array();
    for (const auto &doc : *docs) {
        const auto &metadata = doc.metadata;
        const QString docId = QString::fromStdString(doc.id);
        const QByteArray fingerprint = snapshotOccurrencesFingerprint(doc.occurrences);
        Json tracks = Json::array();
        bool docHasExtensionTracks = false;
        const auto cached = m_hydratedSnapshots.constFind(docId);
        if (cached != m_hydratedSnapshots.cend() && cached->fingerprint == fingerprint) {
            tracks = cached->tracks;
            docHasExtensionTracks = cached->hasExtensionTracks;
        } else {
            if (!bridge) bridge.emplace(m_core->ratingCorePath());
            for (const auto &track : hydrateQueueTracks(*core, *bridge, index, m_coreSourceRoots,
                    doc.occurrences, preferences, /*clearOccurrenceId=*/false, *routing)) {
                if (trackUsesServiceRouting(track)) docHasExtensionTracks = true;
                tracks.push_back(snapshotTrackToJson(track, true, /*includeListingIdentity=*/true));
            }
        }
        anyExtensionTracks |= docHasExtensionTracks;
        nextCache.insert(docId, {fingerprint, tracks, docHasExtensionTracks});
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
    m_hydratedSnapshots = std::move(nextCache);
    m_hydratedSnapshotRouting = routing;
    m_hydratedSnapshotHasExtensionTracks = anyExtensionTracks;
    m_coreSnapshotsLoaded = true;
    ++m_coreSnapshotRefreshCount;
    Json root = {
        {"saved", std::move(saved)},
        {"backlog", std::move(autoRing)},
        {"radioBacklog", std::move(radio)},
    };
    if (std::exchange(m_coreSnapshots, root) != root) snapshotsChanged();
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
        failed(QString::fromStdString(error.detail));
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
                for (const auto &id : result->occurrenceIds) m_knownCoreOccurrences.insert(QString::fromStdString(id));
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
    const QString &admittedKey, quint64 admittedRevision)
{
    Q_ASSERT(m_pendingExtensionEnqueues > 0);
    const bool initialize = outcome && outcome->createdCurrentQueue && m_queueId == admittedKey
        && m_player.queueRevision() == admittedRevision;
    if (outcome && !outcome->committedQueueAppend.empty()
        && (QString::fromStdString(outcome->committedQueueKey) == m_queueId || initialize)) {
        QSet<QString> present;
        for (const auto &track : m_player.queue()) present.insert(QString::fromStdString(track.queueOccurrenceId));
        QVector<Track> tracks;
        std::vector<std::pair<std::ptrdiff_t, Track>> placements;
        for (const auto &row : outcome->committedQueueAppend) {
            auto track = queueOccurrenceTrack(decodeRecord(row.body),
                row.privateHints.empty() ? Value{} : decodeRecord(row.privateHints));
            if (track.path.empty()) continue;
            const QString qOcc = QString::fromStdString(track.queueOccurrenceId);
            if (present.contains(qOcc)) {
                m_knownCoreOccurrences.insert(qOcc);
                continue;
            }
            // A previously projected row missing from the live queue is a native removal.
            if (outcome->replayed && m_knownCoreOccurrences.contains(qOcc)) continue;
            m_knownCoreOccurrences.insert(qOcc);
            if (outcome->replayed) placements.push_back({static_cast<std::ptrdiff_t>(row.place), std::move(track)});
            else tracks.append(std::move(track));
        }
        if (!tracks.isEmpty() || !placements.empty()) {
            const auto routing = m_serviceRouting ? m_serviceRouting() : ServiceRoutingTable::empty();
            if (m_core) {
                if (const auto core = CoreStore::open(m_core->ratingCorePath())) {
                    for (Track &track : tracks) hydrateListingIdentity(*core, *routing, track);
                    for (auto &[place, track] : placements) hydrateListingIdentity(*core, *routing, track);
                }
            }
            if (m_extensionTrackHydrator) {
                if (!tracks.isEmpty()) m_extensionTrackHydrator(tracks);
                if (!placements.empty()) {
                    QVector<Track> placedTracks;
                    placedTracks.reserve(static_cast<qsizetype>(placements.size()));
                    for (const auto &[place, track] : placements) placedTracks.append(track);
                    m_extensionTrackHydrator(placedTracks);
                    for (std::size_t i = 0; i < placements.size() && static_cast<qsizetype>(i) < placedTracks.size(); ++i)
                        placements[i].second = std::move(placedTracks[static_cast<qsizetype>(i)]);
                }
            }
            const bool matchesCommittedBase = !m_deferredQueueSave && !m_coreSaveFailed
                && QString::fromStdString(outcome->committedQueueKey) == m_queueId
                && m_queueSourceKind == QStringLiteral("queue")
                && m_savedStructureFingerprint == currentQueueStructureFingerprint()
                && m_coreCursor == std::pair{m_player.queueIndex(), m_player.playNextInsertIndex()};
            if (!hasObservedLink())
                markQueueAsSpontaneous(m_queueId.isEmpty() ? QString::fromStdString(outcome->committedQueueKey) : m_queueId);
            const bool wasSuppressed = std::exchange(m_suppressPlaylistMirror, true);
            if (!placements.empty()) m_player.restoreEnqueuedTracks(placements);
            else if (playNext && m_player.queueIndex() >= 0) m_player.playTracksNext(std::vector<Track>(tracks.begin(), tracks.end()));
            else {
                const auto &queue = m_player.queue();
                int row = static_cast<int>(queue.size());
                while (row > m_player.queueIndex() + 1
                       && m_generatedIds.contains(QString::fromStdString(queue.at(static_cast<std::size_t>(row - 1)).queueOccurrenceId))) {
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
                QStringList detours;
                for (const auto &row : m_player.queue()) {
                    const QString qOcc = QString::fromStdString(row.queueOccurrenceId);
                    if (!present.contains(qOcc)) detours.append(qOcc);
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
                                       const QString &autoplayRun, const QString &autoplayVia,
                                       const Json *generatedProvenance)
{
    const QString previousRun = m_autoplayRun;
    QSet<QString> live;
    for (const auto &track : m_player.queue()) {
        if (!track.queueOccurrenceId.empty()) live.insert(QString::fromStdString(track.queueOccurrenceId));
    }
    if (ids.is_array()) {
        for (const auto &id : ids) {
            if (!id.is_string()) continue;
            const auto occurrence = jsonqt::qstrVal(id);
            if (!occurrence.isEmpty() && live.contains(occurrence)) {
                m_explicitEphemeralIds.insert(occurrence);
                m_ephemeralOccurrenceIds.insert(occurrence);
            }
        }
    }
    if (generated.is_array()) {
        for (const auto &id : generated) {
            if (!id.is_string()) continue;
            const auto occurrence = jsonqt::qstrVal(id);
            if (live.contains(occurrence) && m_explicitEphemeralIds.contains(occurrence)) {
                m_generatedIds.insert(occurrence);
            }
        }
    }

    // Recompute provenance strictly for live generated rows.
    m_generatedProvenance.clear();
    const QString validatedTopRun = isValidEntryRunId(autoplayRun) ? autoplayRun : QString{};
    const QString validatedTopVia = isValidEntryVia(autoplayVia) ? autoplayVia : QString{};

    QString restoredRun;
    QString restoredVia;
    if (generatedProvenance != nullptr) {
        if (generatedProvenance->is_object()) {
            const Json &provObj = *generatedProvenance;
            QString lastRun, lastVia, matchedTopVia;
            bool topRunMatched = false;
            for (const auto &track : m_player.queue()) {
                const QString occ = QString::fromStdString(track.queueOccurrenceId);
                if (occ.isEmpty() || !m_generatedIds.contains(occ)) continue;
                const Json *entryVal = jsonqt::findField(provObj, track.queueOccurrenceId);
                if (!entryVal || !entryVal->is_object()) continue;
                const Json *viaVal = jsonqt::findField(*entryVal, "via");
                const Json *runVal = jsonqt::findField(*entryVal, "run");
                const QString via = (viaVal && viaVal->is_string() && isValidEntryVia(jsonqt::qstrVal(*viaVal)))
                    ? jsonqt::qstrVal(*viaVal) : QString{};
                const QString run = (runVal && runVal->is_string() && isValidEntryRunId(jsonqt::qstrVal(*runVal)))
                    ? jsonqt::qstrVal(*runVal) : QString{};
                if (via.isEmpty() && run.isEmpty()) continue;
                m_generatedProvenance.insert(occ, {via, run});
                if (!run.isEmpty()) {
                    lastRun = run;
                    lastVia = via;
                    if (!validatedTopRun.isEmpty() && run == validatedTopRun) {
                        topRunMatched = true;
                        if (!via.isEmpty()) matchedTopVia = via;
                    }
                }
            }
            if (topRunMatched) {
                restoredRun = validatedTopRun;
                restoredVia = !validatedTopVia.isEmpty() ? validatedTopVia : matchedTopVia;
            } else if (!lastRun.isEmpty()) {
                restoredRun = lastRun;
                restoredVia = lastVia;
            }
        }
    } else {
        // Legacy settings payload without per-occurrence generated_provenance.
        const bool hasLiveGenerated = std::ranges::any_of(m_player.queue(), [this](const Track &track) {
            return !track.queueOccurrenceId.empty() && m_generatedIds.contains(QString::fromStdString(track.queueOccurrenceId));
        });
        if (hasLiveGenerated) {
            const QString legacyVia = !validatedTopVia.isEmpty()
                ? validatedTopVia
                : (autoplayVia.isEmpty() ? QStringLiteral("autoplay") : QString{});
            if (!validatedTopRun.isEmpty() || !legacyVia.isEmpty()) {
                for (const auto &track : m_player.queue()) {
                    const QString occ = QString::fromStdString(track.queueOccurrenceId);
                    if (occ.isEmpty() || !m_generatedIds.contains(occ)) continue;
                    m_generatedProvenance.insert(occ, {legacyVia, validatedTopRun});
                }
            }
            if (!validatedTopRun.isEmpty()) {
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
    QString fallbackRun, fallbackVia, activeRunVia;
    bool activeRunLive = false;
    for (const Json &idVal : generated) {
        const QString occ = jsonqt::qstrVal(idVal);
        if (occ.isEmpty()) continue;
        if (const auto it = m_generatedProvenance.constFind(occ); it != m_generatedProvenance.cend()) {
            const QString via = isValidEntryVia(it->first) ? it->first : QString{};
            const QString run = isValidEntryRunId(it->second) ? it->second : QString{};
            Json entry = Json::object();
            if (!via.isEmpty()) entry["via"] = jsonqt::jstr(via);
            if (!run.isEmpty()) entry["run"] = jsonqt::jstr(run);
            if (!entry.empty()) provenance[jsonqt::jstr(occ)] = std::move(entry);
            if (!run.isEmpty()) {
                fallbackRun = run;
                fallbackVia = via;
                if (run == m_autoplayRun) {
                    activeRunLive = true;
                    if (!via.isEmpty()) activeRunVia = via;
                }
            }
        }
    }
    if (!provenance.empty()) {
        target["generated_provenance"] = std::move(provenance);
    }
    const QString topRun = (activeRunLive && isValidEntryRunId(m_autoplayRun))
        ? m_autoplayRun
        : fallbackRun;
    const QString topVia = activeRunLive
        ? (isValidEntryVia(m_autoplayVia) ? m_autoplayVia : activeRunVia)
        : fallbackVia;
    if (!topRun.isEmpty()) {
        target["autoplay_run"] = jsonqt::jstr(topRun);
        if (!topVia.isEmpty()) target["autoplay_via"] = jsonqt::jstr(topVia);
    }
}

void QueueSession::saveCoreEphemeralIds()
{
    if (m_explicitEphemeralIds.isEmpty() && m_generatedIds.isEmpty() && m_savedEphemeralJson.isEmpty()) return;
    Json ids = Json::array();
    Json generated = Json::array();
    for (const auto &track : m_player.queue()) {
        if (track.queueOccurrenceId.empty()) continue;
        const QString occ = QString::fromStdString(track.queueOccurrenceId);
        if (m_explicitEphemeralIds.contains(occ)) ids.push_back(track.queueOccurrenceId);
        if (m_generatedIds.contains(occ)) generated.push_back(track.queueOccurrenceId);
    }
    const std::string key = "queue.ephemeral";
    Json payload = {
        {"key", jsonqt::jstr(m_queueId)},
        {"ids", ids},
        {"generated", generated},
    };
    writeGeneratedProvenance(payload, generated);
    const auto encoded = ids.empty() ? QString{} : jsonqt::toJsonQString(payload);
    if (encoded == m_savedEphemeralJson) return;
    if (encoded.isEmpty() ? m_state.removeSetting(key) : m_state.setSetting(key, encoded.toStdString())) {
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
        command.body = UpdateQueueCursor{m_queueId.toStdString(), index, next};
    } else {
        QueueMetadata metadata{m_queueId.toStdString(), {}, index, next,
            m_queueSourceKind.toStdString(), m_queueSourcePlaylistCoreId.toStdString(), m_queueSourceName.toStdString(),
            nowEpochSecs(), {}};
        command.body = ReplaceCurrentQueue{std::move(metadata), queueInputs(m_player.queue(), m_core->ratingCorePath(), m_playlistLinks,
            [this](const Track &track) { return queueEntryProvenanceForTrack(track); })};
    }
    if (submitCore({newQueueIdentity().toStdString(), std::move(command), {}}, true)) {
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

void QueueSession::setCoreSourceDirectories(const QVector<ScanRoot> &roots)
{
    std::optional<std::vector<std::string>> scope;
    if (!roots.isEmpty()) {
        auto &enabled = scope.emplace();
        for (const auto &root : roots)
            if (root.libraryEnabled) enabled.push_back(cleanFsPathStd(root.path));
    }
    if (m_coreSourceRoots == scope) return;
    m_coreSourceRoots = std::move(scope);
    m_hydratedSnapshots.clear();
    m_hydratedSnapshotRevision.reset();
    m_hydratedSnapshotRouting.reset();
    if (!m_player.queue().empty()) m_player.prepareNext();
    if (m_core && m_restored && m_coreSnapshotsLoaded) refreshCoreSnapshots();
}

QString QueueSession::corePlaybackPath(const Track &track) const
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
        return checked ? QString::fromStdString(selected) : QString{};
    }
    auto core = CoreStore::open(m_core->ratingCorePath());
    LegacySource::PlaybackWitnesses bridge(m_core->ratingCorePath());
    return core ? QString::fromStdString(selectCoreFile(*core, bridge, m_core->sourceIndex(), m_coreSourceRoots, *occurrence,
        sourcePreferences(m_state))) : QString{};
}

// The persisted queue lives in two settings. `queue.state` holds the tracks and
// the queue identity and is rewritten only when this fingerprint changes;
// `queue.cursor` holds the index and play-next boundary, tagged with the queue
// id, and is written on every save. The fingerprint covers what the structure
// document carries and the load side cannot recover from the library database:
// the identity fields, the track order, and the per-track fields that change in
// place (ratings, the missing flag).
QByteArray QueueSession::currentQueueStructureFingerprint() const
{
    muzaiten::native::Sha256Hasher hash;
    const auto addString = [&hash](QStringView value) {
        hash.update(std::string_view(reinterpret_cast<const char *>(value.utf16()),
                                     static_cast<std::size_t>(value.size()) * sizeof(char16_t)));
        hash.update(std::string_view("\0", 1));
    };
    const auto addStdString = [&hash](std::string_view value) {
        hash.update(value);
        hash.update(std::string_view("\0", 1));
    };
    const auto addInt = [&hash](qint64 value) {
        hash.update(std::string_view(reinterpret_cast<const char *>(&value), sizeof(value)));
    };
    addString(m_queueId);
    addString(m_queueSourceKind);
    addInt(m_queueSourcePlaylistId);
    addString(m_queueSourceName);
    if (m_core) addString(m_queueSourcePlaylistCoreId);
    const std::vector<Track> &queue = m_player.queue();
    addInt(static_cast<qint64>(queue.size()));
    for (const Track &track : queue) {
        const auto display = track.persistedDisplayFields(Track::Destination::Private);
        if (track.extensionEntities) {
            const std::string entJson = muzaiten::native::dumpJsonSafe(trackEntitiesJson(*track.extensionEntities));
            hash.update(std::string_view(entJson));
        }
        addInt(track.extensionEntities.has_value());
        addStdString(track.queueOccurrenceId);
        const QString qOcc = QString::fromStdString(track.queueOccurrenceId);
        const bool isGenerated = !qOcc.isEmpty() && m_generatedIds.contains(qOcc);
        addInt(isGenerated ? 1 : 0);
        if (isGenerated) {
            if (const auto it = m_generatedProvenance.constFind(qOcc);
                it != m_generatedProvenance.cend()) {
                addString(isValidEntryVia(it->first) ? QStringView(it->first) : QStringView{});
                addString(isValidEntryRunId(it->second) ? QStringView(it->second) : QStringView{});
            } else {
                addString({});
                addString({});
            }
        }
        if (m_core) {
            addString(m_playlistLinks.value(qOcc));
            addStdString(display.title);
            addStdString(display.artistName);
            addStdString(display.albumTitle);
            addInt(display.durationMs);
            addInt(static_cast<qint64>(track.extensionAccountDisplayMask));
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
        addInt(static_cast<qint64>(track.extensionAccountDisplayMask));
        addStdString(track.extensionAccountDisplayExtension);
        addStdString(track.extensionAccountDisplayAccount);
        addInt(track.rating0To100);
        addInt(track.effectiveRating0To100);
        addInt((track.hasUserRating ? 2 : 0) | (track.missing ? 1 : 0));
    }
    const auto digest = hash.finalizeBytes();
    return QByteArray(reinterpret_cast<const char *>(digest.data()), static_cast<qsizetype>(digest.size()));
}

void QueueSession::setExtensionTrackHydrator(std::function<void(QVector<Track> &)> hydrate,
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
            failed(QString::fromStdString(core.error().detail));
            return false;
        }
        const auto current = core->currentQueue();
        StartupTiming::mark("queue_snapshot_read", bool(current));
        if (!current) {
            failed(QString::fromStdString(current.error().detail));
            return false;
        }
        if (*current) {
            const auto &meta = (*current)->metadata;
            m_queueId = QString::fromStdString(meta.key);
            m_queueSourceKind = QString::fromStdString(meta.sourceKind);
            m_queueSourceName = QString::fromStdString(meta.sourceName);
            m_queueSourcePlaylistCoreId = QString::fromStdString(meta.sourcePlaylist);
            if (!meta.sourcePlaylist.empty()) {
                const auto source = core->playlist(meta.sourcePlaylist);
                if (source && *source) m_queueSourcePlaylistId = (*source)->row;
                for (const auto &row : (*current)->occurrences) {
                    const auto playlistId = textMember(row.privateHints, "playlist_occurrence");
                    if (!playlistId.empty())
                        m_playlistLinks.insert(QString::fromStdString(std::string(textMember(row.body, "id"))),
                                               QString::fromStdString(std::string(playlistId)));
                }
            }
            const auto index = m_core->sourceIndex();
            const auto preferences = sourcePreferences(m_state);
            LegacySource::PlaybackWitnesses bridge(m_core->ratingCorePath());
            const auto routing = m_serviceRouting ? m_serviceRouting() : ServiceRoutingTable::empty();
            QVector<Track> tracks = hydrateQueueTracks(*core, bridge, index, m_coreSourceRoots,
                (*current)->occurrences, preferences, false, *routing, StartupTiming::recording() || StartupTiming::enabled);
            if (m_extensionTrackHydrator) m_extensionTrackHydrator(tracks);
            StartupTiming::mark("queue_extension_metadata_read");
            m_player.resetQueue(std::vector<Track>(tracks.begin(), tracks.end()), static_cast<int>(meta.currentIndex), static_cast<int>(meta.playNextIndex));
            restoreObservedQueue();
            m_savedEphemeralJson = QString::fromStdString(m_state.setting("queue.ephemeral"));
            const Json detours = jsonqt::parseJsonObject(m_savedEphemeralJson.toUtf8()).value_or(Json::object());
            if (jsonqt::qstr(detours, "key") == m_queueId) {
                restoreEphemeralIds(jsonqt::fieldArray(detours, "ids"),
                                    jsonqt::fieldArray(detours, "generated"),
                                    jsonqt::qstr(detours, "autoplay_run"),
                                    jsonqt::qstr(detours, "autoplay_via"),
                                    jsonqt::findField(detours, "generated_provenance"));
            }
            StartupTiming::mark("queue_model_inserted");
            if (m_extensionQueueRestored) m_extensionQueueRestored();
            for (const auto &track : m_player.queue()) m_knownCoreOccurrences.insert(QString::fromStdString(track.queueOccurrenceId));
            m_saveTimer.stop();
            m_savedStructureFingerprint = currentQueueStructureFingerprint();
            m_coreCursor = std::pair{m_player.queueIndex(), m_player.playNextInsertIndex()};
        }
        m_restored = true;
        return true;
    }
    m_savedStructureFingerprint.clear();
    const Json root = jsonqt::parseJsonObject(QByteArray::fromStdString(m_state.setting("queue.state"))).value_or(Json::object());
    const Json trackValues = jsonqt::fieldArray(root, "tracks");
    StartupTiming::mark("queue_snapshot_read");
    QVector<Track> tracks;
    tracks.reserve(static_cast<qsizetype>(trackValues.size()));
    std::vector<std::string> localPaths;
    QVector<qsizetype> localRows;
    for (const Json &value : trackValues) {
        const Json obj = value.is_object() ? value : Json::object();
        Track track = trackFromJson(obj);
        track.queueOccurrenceId = jsonqt::qstr(obj, "occurrenceId").toStdString();
        if (track.path.empty()) continue;
        if (!track.hasServiceSource()) {
            localRows.append(tracks.size());
            localPaths.push_back(track.path);
        }
        tracks.append(std::move(track));
    }
    StartupTiming::mark("queue_rows_decoded");
    const auto refreshed = m_database.tracksForPaths(localPaths);
    for (std::size_t i = 0; i < refreshed.size(); ++i) {
        if (!refreshed[i].path.empty()) {
            const auto occurrence = tracks[localRows[static_cast<qsizetype>(i)]].queueOccurrenceId;
            tracks[localRows[static_cast<qsizetype>(i)]] = refreshed[i];
            tracks[localRows[static_cast<qsizetype>(i)]].queueOccurrenceId = occurrence;
        }
    }
    StartupTiming::mark("queue_local_metadata_read");
    if (m_extensionTrackHydrator) m_extensionTrackHydrator(tracks);

    StartupTiming::mark("queue_extension_metadata_read");

    // The cursor comes from `queue.cursor` when it belongs to this queue, else
    // from the cursor fields a structure document may carry. resetQueue() clamps
    // both fields to the loaded track count.
    const QString queueId = jsonqt::qstr(root, "queueId");
    const Json cursor = jsonqt::parseJsonObject(QByteArray::fromStdString(m_state.setting("queue.cursor"))).value_or(Json::object());
    const bool cursorMatches = !queueId.isEmpty() && jsonqt::qstr(cursor, "queueId") == queueId;
    const Json &cursorSource = cursorMatches ? cursor : root;
    const int savedIndex = jsonqt::intField(cursorSource, "index", -1);
    m_queueId = queueId;
    m_queueSourceKind = normalizedQueueSourceKind(jsonqt::qstr(root, "queueSourceKind", QStringLiteral("queue")));
    m_queueSourcePlaylistId = jsonqt::qstr(root, "queueSourcePlaylistId").toLongLong();
    if (m_queueSourcePlaylistId <= 0) {
        m_queueSourcePlaylistId = static_cast<qint64>(jsonqt::doubleField(root, "queueSourcePlaylistId", 0.0));
    }
    m_queueSourceName = jsonqt::qstr(root, "queueSourceName");
    m_player.resetQueue(std::vector<Track>(tracks.begin(), tracks.end()), savedIndex,
                         jsonqt::intField(cursorSource, "playNextInsertIndex", savedIndex + 1));
    restoreEphemeralIds(jsonqt::fieldArray(root, "ephemeral"),
                        jsonqt::fieldArray(root, "generated"),
                        jsonqt::qstr(root, "autoplay_run"),
                        jsonqt::qstr(root, "autoplay_via"),
                        jsonqt::findField(root, "generated_provenance"));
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
    const QByteArray fingerprint = currentQueueStructureFingerprint();
    if (fingerprint != m_savedStructureFingerprint) {
        Json tracks = Json::array();
        Json ephemeral = Json::array();
        Json generated = Json::array();
        for (const Track &track : m_player.queue()) {
            auto stored = trackToJson(track);
            stored["occurrenceId"] = track.queueOccurrenceId;
            const QString qOcc = QString::fromStdString(track.queueOccurrenceId);
            if (!qOcc.isEmpty() && m_generatedIds.contains(qOcc)) {
                generated.push_back(track.queueOccurrenceId);
            }
            if (!qOcc.isEmpty() && m_explicitEphemeralIds.contains(qOcc)) {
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
        root["queueId"] = jsonqt::jstr(m_queueId);
        root["queueSourceKind"] = jsonqt::jstr(m_queueSourceKind);
        root["queueSourcePlaylistId"] = jsonqt::jstr(QString::number(m_queueSourcePlaylistId));
        root["queueSourceName"] = jsonqt::jstr(m_queueSourceName);
        if (m_state.setSetting("queue.state", muzaiten::native::dumpJsonSafe(root))) {
            m_savedStructureFingerprint = fingerprint;
        }
    }

    Json cursor = {
        {"queueId", jsonqt::jstr(m_queueId)},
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

Json QueueSession::queueSnapshotObject(const QString &name, const QString &source) const
{
    Json tracks = Json::array();
    for (const Track &track : m_player.queue()) {
        tracks.push_back(snapshotTrackToJson(track, m_core != nullptr));
    }
    Json snapshot = {
        {"id", jsonqt::jstr(m_queueId)},
        {"name", jsonqt::jstr(name)},
        {"savedAt", static_cast<std::int64_t>(nowEpochSecs())},
        {"index", m_player.queueIndex()},
        {"playNextInsertIndex", m_player.playNextInsertIndex()},
        {"sourceKind", jsonqt::jstr(m_queueSourceKind)},
        {"sourcePlaylistId", jsonqt::jstr(QString::number(m_queueSourcePlaylistId))},
        {"sourceName", jsonqt::jstr(m_queueSourceName)},
    };
    if (m_core) snapshot["sourcePlaylistCoreId"] = jsonqt::jstr(m_queueSourcePlaylistCoreId);
    const QString trimmedSource = source.trimmed();
    if (!trimmedSource.isEmpty()) {
        snapshot["source"] = jsonqt::jstr(trimmedSource);
    }
    snapshot["tracks"] = std::move(tracks);
    return snapshot;
}

Json QueueSession::loadQueueSnapshotsRoot() const
{
    if (!m_legacyPlaylists) {
        if (m_core && m_restored && (!m_coreSnapshotsLoaded || m_coreSnapshotRefreshPending)) {
            const_cast<QueueSession *>(this)->refreshCoreSnapshots();
        }
        return m_coreSnapshots;
    }
    return jsonqt::parseJsonObject(QByteArray::fromStdString(m_state.setting("queue.snapshots"))).value_or(Json::object());
}

void QueueSession::saveQueueSnapshotsRoot(const Json &root)
{
    if (!m_legacyPlaylists) return;
    m_state.setSetting("queue.snapshots", muzaiten::native::dumpJsonSafe(root));
    snapshotsChanged();
}

Json QueueSession::queueSnapshotByKey(const QString &keyOrId) const
{
    if (keyOrId.isEmpty()) {
        return Json::object();
    }
    const Json root = loadQueueSnapshotsRoot();
    for (const Json &snapshot : automaticQueueSnapshotsFromRoot(root)) {
        if (queueSnapshotKey(snapshot) == keyOrId || jsonqt::qstr(snapshot, "id") == keyOrId
            || jsonqt::qstr(snapshot, "key") == keyOrId) {
            return snapshot;
        }
    }
    for (const Json &value : jsonqt::fieldArray(root, "saved")) {
        const Json snapshot = value.is_object() ? value : Json::object();
        if (queueSnapshotKey(snapshot) == keyOrId || jsonqt::qstr(snapshot, "id") == keyOrId
            || jsonqt::qstr(snapshot, "key") == keyOrId) {
            return snapshot;
        }
    }
    return Json::object();
}

int QueueSession::savedQueueLimitSetting() const
{
    return savedQueueUnlimitedSetting() ? 0 : std::clamp(
        QString::fromStdString(m_state.setting("queue.savedQueueLimit", std::to_string(kAutomaticSavedQueueLimit))).toInt(), 1, 10000);
}

int QueueSession::radioSavedQueueLimitSetting() const
{
    return radioSavedQueueUnlimitedSetting() ? 0 : std::clamp(
        QString::fromStdString(m_state.setting("queue.radioSavedQueueLimit", std::to_string(kAutomaticSavedQueueLimit))).toInt(), 1, 10000);
}

bool QueueSession::savedQueueUnlimitedSetting() const
{
    const QString value = QString::fromStdString(m_state.setting("queue.savedQueueUnlimited")).trimmed();
    return value == QStringLiteral("1") || value == QStringLiteral("true");
}

bool QueueSession::radioSavedQueueUnlimitedSetting() const
{
    const QString value = QString::fromStdString(m_state.setting("queue.radioSavedQueueUnlimited")).trimmed();
    return value == QStringLiteral("1") || value == QStringLiteral("true");
}

void QueueSession::ensureCurrentQueueIdentity()
{
    if (m_queueId.isEmpty()) {
        m_queueId = newQueueIdentity();
    }
    m_queueSourceKind = normalizedQueueSourceKind(m_queueSourceKind);
    if (m_queueSourceKind != QStringLiteral("playlist")) {
        m_queueSourcePlaylistId = 0;
        m_queueSourcePlaylistCoreId.clear();
    }
}

bool QueueSession::currentQueueBacklogEligible() const
{
    return m_player.queue().size() >= 2 && m_queueSourceKind == QStringLiteral("queue");
}

Json QueueSession::captureCurrentQueueSnapshot(const QString &source)
{
    if (!currentQueueBacklogEligible()) {
        return Json::object();
    }
    Json snapshot = queueSnapshotObject(QString(), source);
    if (jsonqt::qstr(snapshot, "id").isEmpty()) {
        snapshot["id"] = jsonqt::jstr(newQueueIdentity());
    }
    return snapshot;
}

void QueueSession::pushQueueSnapshotToBacklog(const Json &snapshot)
{
    if (!snapshot.is_object() || snapshot.empty() || jsonqt::fieldArray(snapshot, "tracks").size() < 2) {
        return;
    }

    if (m_core) {
        const bool radio = queueSnapshotIsRadio(snapshot);
        const int limit = radio ? radioSavedQueueLimitSetting() : savedQueueLimitSetting();
        submitCore({newQueueIdentity().toStdString(),
            QueueCommand{PushQueueBacklog{queueMetadata(snapshot), queueInputs(snapshotTracks(snapshot), m_core->ratingCorePath()), radio, limit ? limit : -1}}, {}});
        return;
    }

    Json root = loadQueueSnapshotsRoot();
    const QString snapshotId = jsonqt::qstr(snapshot, "id");
    Json backlog = queueBacklogFromRoot(root);
    Json radioBacklog = radioQueueBacklogFromRoot(root);
    const bool radioSnapshot = queueSnapshotIsRadio(snapshot);
    const int limit = radioSnapshot ? radioSavedQueueLimitSetting() : savedQueueLimitSetting();
    Json &targetBacklog = radioSnapshot ? radioBacklog : backlog;
    Json updatedBacklog = Json::array();
    updatedBacklog.push_back(snapshot);
    for (const Json &value : targetBacklog) {
        if (!value.is_object() || value.empty()
            || (!snapshotId.isEmpty() && jsonqt::qstr(value, "id") == snapshotId)) {
            continue;
        }
        updatedBacklog.push_back(value);
        if (limit > 0 && static_cast<int>(updatedBacklog.size()) >= limit) {
            break;
        }
    }
    targetBacklog = std::move(updatedBacklog);
    root.erase("previous");
    root["backlog"] = std::move(backlog);
    root["radioBacklog"] = std::move(radioBacklog);
    saveQueueSnapshotsRoot(root);
}

void QueueSession::pushCurrentQueueToBacklog(const QString &name, const QString &source)
{
    if (!currentQueueBacklogEligible()) {
        return;
    }
    ensureCurrentQueueIdentity();
    pushQueueSnapshotToBacklog(queueSnapshotObject(name, source));
}

void QueueSession::snapshotCurrentQueueAsPrevious(const QString &source)
{
    pushCurrentQueueToBacklog(QString(), source);
}

void QueueSession::markQueueAsSpontaneous(const QString &id, bool preserveGenerated)
{
    QString nextId = id;
    if (nextId.isEmpty()) {
        if (preserveGenerated && m_queueSourceKind == QStringLiteral("queue") && !m_queueId.isEmpty()) {
            nextId = m_queueId;
        } else {
            nextId = newQueueIdentity();
        }
    }
    setQueueIdentity(nextId, QStringLiteral("queue"), 0, {}, {}, preserveGenerated);
}

int QueueSession::mergeSnapshot(const Json &snapshot, const QString &actorId)
{
    QVector<Track> tracks;
    if (m_core) {
        auto core = CoreStore::open(m_core->ratingCorePath());
        if (!core) return 0;
        const auto document = core->queueDocument(jsonqt::jstr(jsonqt::qstr(snapshot, "id")));
        if (!document || !*document || (*document)->role == "current") return 0;
        LegacySource::PlaybackWitnesses bridge(m_core->ratingCorePath());
        const auto routing = m_serviceRouting ? m_serviceRouting() : ServiceRoutingTable::empty();
        tracks = hydrateQueueTracks(*core, bridge, m_core->sourceIndex(), m_coreSourceRoots,
            (*document)->occurrences, sourcePreferences(m_state), /*clearOccurrenceId=*/true, *routing);
    } else {
        for (const Json &value : jsonqt::fieldArray(snapshot, "tracks")) {
            Track track = trackFromJson(value.is_object() ? value : Json::object());
            if (!track.path.empty()) tracks.push_back(std::move(track));
        }
    }
    if (m_extensionTrackHydrator) m_extensionTrackHydrator(tracks);
    const auto before = m_player.queue().size();
    m_player.playTracksNext(std::vector<Track>(tracks.begin(), tracks.end()), actorId.toStdString());
    if (m_extensionQueueRestored) m_extensionQueueRestored();
    return static_cast<int>(m_player.queue().size() - before);
}

QStringList QueueSession::enqueueEphemeral(QVector<Track> tracks, bool playNext, const QString &actorId)
{
    QStringList ids;
    ids.reserve(tracks.size());
    for (Track &track : tracks) {
        track.queueOccurrenceId = muzaiten::musicdata::TypeId::mint("occurrence").format();
        const QString qOcc = QString::fromStdString(track.queueOccurrenceId);
        m_explicitEphemeralIds.insert(qOcc);
        m_ephemeralOccurrenceIds.insert(qOcc);
        ids.push_back(qOcc);
    }
    const bool wasSuppressed = std::exchange(m_suppressPlaylistMirror, true);
    const std::string actorStd = actorId.toStdString();
    std::vector<Track> trackVec(tracks.begin(), tracks.end());
    if (playNext) {
        m_player.playTracksNext(trackVec, actorStd);
    } else {
        const auto &queue = m_player.queue();
        int row = static_cast<int>(queue.size());
        while (row > m_player.queueIndex() + 1
               && m_generatedIds.contains(QString::fromStdString(queue.at(static_cast<std::size_t>(row - 1)).queueOccurrenceId))) {
            --row;
        }
        if (row == static_cast<int>(queue.size())) m_player.appendTracks(trackVec, actorStd);
        else m_player.insertTracksAt(row, trackVec, actorStd);
    }
    m_suppressPlaylistMirror = wasSuppressed;
    ids.removeIf([this](const QString &id) {
        if (m_player.indexOfOccurrence(id.toStdString()) >= 0) return false;
        m_ephemeralOccurrenceIds.remove(id);
        m_explicitEphemeralIds.remove(id);
        return true;
    });
    return ids;
}

void QueueSession::restoreSnapshot(const Json &snapshot, const QString &snapshotKey, int playIndex)
{
    if (m_core) {
        auto core = CoreStore::open(m_core->ratingCorePath());
        if (!core) return;
        const auto key = jsonqt::jstr(jsonqt::qstr(snapshot, "id"));
        const auto document = core->queueDocument(key);
        if (!document || !*document || (*document)->role == "current") return;
        const auto &metadata = (*document)->metadata;
        const auto sources = m_core->sourceIndex();
        const auto preferences = sourcePreferences(m_state);
        LegacySource::PlaybackWitnesses bridge(m_core->ratingCorePath());
        const auto routing = m_serviceRouting ? m_serviceRouting() : ServiceRoutingTable::empty();
        QVector<Track> restored = hydrateQueueTracks(*core, bridge, sources, m_coreSourceRoots,
            (*document)->occurrences, preferences, /*clearOccurrenceId=*/true, *routing);
        if (restored.isEmpty()) return;
        if (m_extensionTrackHydrator) m_extensionTrackHydrator(restored);
        pushCurrentQueueToBacklog({});
        if ((*document)->role != "saved") removeSnapshots({snapshotKey});
        qint64 sourceRow = 0;
        if (!metadata.sourcePlaylist.empty()) {
            const auto source = core->playlist(metadata.sourcePlaylist);
            if (source && *source) sourceRow = (*source)->row;
        }
        setQueueIdentity(newQueueIdentity(), QString::fromStdString(metadata.sourceKind), sourceRow,
            QString::fromStdString(metadata.sourceName), QString::fromStdString(metadata.sourcePlaylist));
        const int index = std::clamp(playIndex, 0, static_cast<int>(restored.size()) - 1);
        const int boundary = index == metadata.currentIndex ? static_cast<int>(metadata.playNextIndex) : index + 1;
        m_player.resetQueue(std::vector<Track>(restored.begin(), restored.end()), index, boundary);
        if (m_extensionQueueRestored) m_extensionQueueRestored();
        m_player.playAt(index, true, false, false);
        return;
    }

    QVector<Track> tracks;
    for (const Json &value : jsonqt::fieldArray(snapshot, "tracks")) {
        Track track = trackFromJson(value.is_object() ? value : Json::object());
        if (!track.path.empty()) {
            tracks.push_back(std::move(track));
        }
    }
    if (tracks.isEmpty()) {
        return;
    }
    if (m_extensionTrackHydrator) m_extensionTrackHydrator(tracks);
    pushCurrentQueueToBacklog(QString());
    Json root = loadQueueSnapshotsRoot();
    removeQueueSnapshotFromRoot(&root, snapshotKey);
    saveQueueSnapshotsRoot(root);
    qint64 sourcePlaylistId = 0;
    if (const Json *v = jsonqt::findField(snapshot, "sourcePlaylistId")) {
        sourcePlaylistId = v->is_string() ? jsonqt::qstrVal(*v).toLongLong() : jsonqt::int64Val(*v, 0);
    }
    setQueueIdentity(jsonqt::qstr(snapshot, "id"),
                     jsonqt::qstr(snapshot, "sourceKind"),
                     sourcePlaylistId,
                     jsonqt::qstr(snapshot, "sourceName"));
    const int index = std::clamp(playIndex, 0, static_cast<int>(tracks.size()) - 1);
    m_player.resetQueue(std::vector<Track>(tracks.begin(), tracks.end()), index);
    if (m_extensionQueueRestored) m_extensionQueueRestored();
    m_player.playAt(index);
}

int QueueSession::removeSnapshots(const QStringList &keys)
{
    if (keys.isEmpty()) {
        return 0;
    }
    if (m_core) {
        RemoveQueueSnapshots command;
        QSet<QString> seen;
        for (const auto &key : keys) {
            const auto snapshot = queueSnapshotByKey(key);
            const auto id = jsonqt::qstr(snapshot, "id");
            if (id.isEmpty() || seen.contains(id)) continue;
            seen.insert(id);
            command.keys.push_back(id.toStdString());
        }
        const int count = static_cast<int>(command.keys.size());
        return count && submitCore({newQueueIdentity().toStdString(), QueueCommand{std::move(command)}, {}}) ? count : 0;
    }
    Json root = loadQueueSnapshotsRoot();
    int removed = 0;
    for (const QString &key : keys) {
        if (!key.isEmpty() && removeQueueSnapshotFromRoot(&root, key)) {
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
        submitCore({newQueueIdentity().toStdString(), QueueCommand{TrimQueueBacklogs{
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

void QueueSession::saveCurrentQueueAs(const QString &name)
{
    if (name.isEmpty() || m_player.queue().empty()) {
        return;
    }
    ensureCurrentQueueIdentity();
    Json snapshot = queueSnapshotObject(name);
    if (m_core) {
        submitCore({newQueueIdentity().toStdString(),
            QueueCommand{SaveNamedQueue{queueMetadata(snapshot), queueInputs(m_player.queue(), m_core->ratingCorePath(), {},
                [this](const Track &track) { return queueEntryProvenanceForTrack(track); })}}, {}});
        return;
    }
    snapshot["id"] = jsonqt::jstr(newQueueIdentity());
    Json root = loadQueueSnapshotsRoot();
    Json saved = jsonqt::fieldArray(root, "saved");
    bool replaced = false;
    for (std::size_t i = 0; i < saved.size(); ++i) {
        if (jsonqt::qstr(saved[i], "name") == name) {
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

void QueueSession::setQueueIdentity(const QString &id, const QString &kind,
                                          qint64 playlistId, const QString &name, const QString &coreId,
                                          bool preserveGenerated)
{
    const QString normalizedKind = normalizedQueueSourceKind(kind);
    if (id != m_queueId || normalizedKind != m_queueSourceKind) {
        if (hasObservedLink()) unlinkObservedQueue();
        if (preserveGenerated) {
            QSet<QString> liveIds;
            for (const Track &t : m_player.queue()) {
                if (!t.queueOccurrenceId.empty()) liveIds.insert(QString::fromStdString(t.queueOccurrenceId));
            }
            m_generatedIds.intersect(liveIds);
            for (auto it = m_generatedProvenance.begin(); it != m_generatedProvenance.end();) {
                if (!m_generatedIds.contains(it.key())) it = m_generatedProvenance.erase(it);
                else ++it;
            }
            if (m_generatedIds.isEmpty()) resetAutoplayRun();
        } else {
            m_generatedIds.clear();
            m_generatedProvenance.clear();
            resetAutoplayRun();
        }
    }
    const qint64 nextPlaylistId = normalizedKind == QStringLiteral("playlist") ? playlistId : 0;
    const QString nextCoreId = normalizedKind == QStringLiteral("playlist") ? coreId : QString{};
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
            for (const QString &genId : std::as_const(m_generatedIds)) {
                m_explicitEphemeralIds.insert(genId);
                m_ephemeralOccurrenceIds.insert(genId);
            }
        }
        m_pendingEphemeralPaths.clear();
        m_playlistRevisions.clear();
        m_playlistLinks.clear();
        m_basePlaylistTracks = m_queueSourceKind == QStringLiteral("playlist")
            ? QVector<Track>(m_player.queue().begin(), m_player.queue().end())
            : QVector<Track>{};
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

void QueueSession::setBasePlaylistTracks(const QVector<Track> &tracks)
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
    if (m_queueSourceKind != QStringLiteral("playlist")) {
        return {};
    }
    const int playNextBegin = m_player.queueIndex() >= 0 ? m_player.queueIndex() + 1 : -1;
    const int playNextEnd = m_player.playNextInsertIndex();
    std::unordered_set<std::string> ephSet;
    ephSet.reserve(static_cast<std::size_t>(m_ephemeralOccurrenceIds.size()));
    for (const QString &id : m_ephemeralOccurrenceIds) ephSet.insert(id.toStdString());
    return computeQueuePlaylistDiff(std::vector<Track>(m_basePlaylistTracks.begin(), m_basePlaylistTracks.end()),
                                    m_player.queue(),
                                    ephSet,
                                    playNextBegin,
                                    playNextEnd,
                                    includeEphemeral);
}

bool QueueSession::applyTracksToBackingPlaylist(const QVector<Track> &targetTracks, const QString &revisionLabel)
{
    if (m_queueSourceKind != QStringLiteral("playlist")) {
        return false;
    }
    const QString label = revisionLabel.isEmpty()
        ? formatLocalHms()
        : revisionLabel;
    auto pushRevision = [this, label]() {
        constexpr int kMaxRevisions = 32;
        m_playlistRevisions.push_back({label, m_basePlaylistTracks});
        if (m_playlistRevisions.size() > kMaxRevisions) {
            m_playlistRevisions.removeFirst();
        }
    };

    if (m_core) {
        if (m_queueSourcePlaylistCoreId.isEmpty()) {
            return false;
        }
        const std::string playlistCore = m_queueSourcePlaylistCoreId.toStdString();
        auto store = CoreStore::open(m_core->ratingCorePath());
        if (!store) {
            return false;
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
        QHash<QString, std::string> existingByOccId;
        QHash<QString, std::size_t> existingIndexByOccId;
        QHash<QString, QVector<std::string>> existingByKey;
        QHash<QString, QVector<std::string>> existingByBound;
        std::vector<std::string> allExistingIds;
        allExistingIds.reserve(existingRows->size());
        for (std::size_t idx = 0; idx < existingRows->size(); ++idx) {
            const auto &row = existingRows->at(idx);
            const std::string occId = std::string(textMember(row.body, "id"));
            const QString qOccId = QString::fromStdString(occId);
            allExistingIds.push_back(occId);
            existingByOccId.insert(qOccId, occId);
            existingIndexByOccId.insert(qOccId, idx);
            const std::string recId = std::string(textMember(row.body, "recording"));
            const std::string boundId = std::string(textMember(row.body, "bound_to"));
            const auto *display = member(row.body, "display");
            QString key;
            if (!recId.empty()) {
                key = QStringLiteral("rec:") + QString::fromStdString(recId);
            } else if (display) {
                key = QStringLiteral("meta:") + QString::fromStdString(std::string(textMember(*display, "title")))
                    + QLatin1Char('|') + QString::fromStdString(std::string(textMember(*display, "artist")));
            }
            if (!key.isEmpty()) {
                existingByKey[key].push_back(occId);
            }
            if (!boundId.empty()) {
                existingByBound[QString::fromStdString(boundId)].push_back(occId);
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
        QSet<QString> usedIds;
        QVector<std::string> resolvedOrder;
        resolvedOrder.reserve(targetTracks.size());
        QVector<int> newTrackIndices;
        QVector<Track> newTracks;

        for (int i = 0; i < targetTracks.size(); ++i) {
            const Track &track = targetTracks.at(i);
            std::string matched;
            const QString qTrackOcc = QString::fromStdString(track.queueOccurrenceId);
            const auto linkedId = m_playlistLinks.isEmpty() ? qTrackOcc
                                                             : m_playlistLinks.value(qTrackOcc);
            if (!linkedId.isEmpty() && existingByOccId.contains(linkedId) && !usedIds.contains(linkedId)) {
                matched = existingByOccId.value(linkedId);
            } else if (m_playlistLinks.isEmpty()) {
                const auto display = track.persistedDisplayFields(Track::Destination::Private);
                const QString key = track.localCatalogue && !track.localCatalogue->recording.empty()
                    ? QStringLiteral("rec:") + QString::fromStdString(track.localCatalogue->recording)
                    : QStringLiteral("meta:") + QString::fromStdString(display.title) + QLatin1Char('|') + QString::fromStdString(display.artistName);
                auto it = existingByKey.find(key);
                if (it != existingByKey.end()) {
                    for (const std::string &candidate : it.value()) {
                        const QString qCand = QString::fromStdString(candidate);
                        if (!usedIds.contains(qCand)) {
                            matched = candidate;
                            break;
                        }
                    }
                }
                if (matched.empty()) {
                    const QString boundKey = QString::fromStdString(track.localFile
                        ? track.localFile->id
                        : track.extensionListingId);
                    if (!boundKey.isEmpty()) {
                        auto bit = existingByBound.find(boundKey);
                        if (bit != existingByBound.end()) {
                            for (const std::string &candidate : bit.value()) {
                                const QString qCand = QString::fromStdString(candidate);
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
                const QString qMatched = QString::fromStdString(matched);
                usedIds.insert(qMatched);
                if (const auto idxIt = existingIndexByOccId.constFind(qMatched);
                    idxIt != existingIndexByOccId.cend()) {
                    const auto &existingBody = existingRows->at(idxIt.value()).body;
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
                    const std::uint64_t wantDur = static_cast<std::uint64_t>(std::max<qint64>(0, displayFields.durationMs));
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
            } else {
                newTrackIndices.push_back(static_cast<int>(resolvedOrder.size()));
                resolvedOrder.push_back({});
                newTracks.push_back(track);
            }
        }

        std::vector<std::string> toRemove;
        for (const std::string &existingId : allExistingIds) {
            if (!usedIds.contains(QString::fromStdString(existingId))) {
                toRemove.push_back(existingId);
            }
        }

        pushRevision();

        auto finalizeReorder = [this, playlistCore, targetTracks, queue = m_queueId](std::vector<std::string> finalOrder) {
            if (queue != m_queueId || playlistCore != m_queueSourcePlaylistCoreId.toStdString()) return;
            if (finalOrder.size() != static_cast<std::size_t>(targetTracks.size())) return;
            PlaylistLinks links;
            for (qsizetype i = 0; i < targetTracks.size(); ++i) {
                const auto &id = targetTracks.at(i).queueOccurrenceId;
                if (!id.empty()) links.insert(QString::fromStdString(id), QString::fromStdString(finalOrder[static_cast<std::size_t>(i)]));
            }
            setPlaylistLinks(std::move(links));
            if (!finalOrder.empty()) {
                submitCore({newQueueIdentity().toStdString(),
                            PlaylistCommand{ReorderPlaylistOccurrences{playlistCore, std::move(finalOrder)}}, {}});
            }
            m_basePlaylistTracks = targetTracks;
            ++m_playlistRevision;
            sourceChanged();
            playlistItemsChanged();
        };

        if (!toRemove.empty()) {
            submitCore({newQueueIdentity().toStdString(),
                        PlaylistCommand{RemovePlaylistOccurrences{playlistCore, std::move(toRemove)}}, {}});
        }

        for (auto &update : toUpdate) {
            submitCore({newQueueIdentity().toStdString(),
                        PlaylistCommand{UpdatePlaylistOccurrence{playlistCore, std::move(update.occId),
                                                                 std::move(update.input)}}, {}});
        }

        if (!newTracks.isEmpty()) {
            const auto routing = m_serviceRouting ? m_serviceRouting() : nullptr;
            auto inputs = playlistMirrorInputs(newTracks, m_core->ratingCorePath(), routing.get(),
                [this](const Track &track) { return entryProvenanceForTrack(track); });
            if (!inputs.empty()) {
                const auto admitted = m_core->submit(m_alive.token(),
                    {newQueueIdentity().toStdString(),
                     PlaylistCommand{AppendPlaylistOccurrences{playlistCore, std::move(inputs)}}, {}},
                    [finalizeReorder, resolvedOrder = std::move(resolvedOrder), newTrackIndices = std::move(newTrackIndices)]
                    (CoreResult<CoreCommandOutcome> outcome) mutable {
                        if (!outcome) return;
                        std::size_t appendCursor = 0;
                        for (int slot : newTrackIndices) {
                            if (appendCursor < outcome->occurrenceIds.size()) {
                                resolvedOrder[slot] = outcome->occurrenceIds[appendCursor++];
                            }
                        }
                        std::vector<std::string> compact;
                        compact.reserve(static_cast<std::size_t>(resolvedOrder.size()));
                        for (const std::string &id : resolvedOrder) {
                            if (!id.empty()) compact.push_back(id);
                        }
                        finalizeReorder(std::move(compact));
                    });
                return admitted.has_value();
            }
        }

        std::vector<std::string> compact;
        compact.reserve(static_cast<std::size_t>(resolvedOrder.size()));
        for (const std::string &id : resolvedOrder) {
            if (!id.empty()) compact.push_back(id);
        }
        finalizeReorder(std::move(compact));
        return true;
    }

    if (!m_legacyPlaylists || m_queueSourcePlaylistId <= 0) {
        return false;
    }
    pushRevision();
    const std::vector<PlaylistItem> currentItems = m_playlists.items(m_queueSourcePlaylistId);
    std::unordered_map<std::string, std::vector<qint64>> idsByPath;
    QHash<qint64, PlaylistItem> itemById;
    QSet<qint64> allCurrentIds;
    for (const PlaylistItem &item : currentItems) {
        allCurrentIds.insert(item.id);
        idsByPath[item.trackPath].push_back(item.id);
        itemById.insert(item.id, item);
    }
    std::unordered_map<std::string, std::size_t> cursorByPath;
    QSet<qint64> keptIds;
    PlaylistLinks links;
    std::vector<std::int64_t> desiredIds;
    desiredIds.reserve(static_cast<std::size_t>(targetTracks.size()));
    for (const Track &track : targetTracks) {
        if (track.path.empty()) continue;
        const QString qTrackOcc = QString::fromStdString(track.queueOccurrenceId);
        qint64 itemId = m_playlistLinks.value(qTrackOcc).toLongLong();
        if (!allCurrentIds.contains(itemId) || keptIds.contains(itemId)) itemId = 0;
        const auto it = idsByPath.find(track.path);
        if (m_playlistLinks.isEmpty() && it != idsByPath.end()) {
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
            if (itemId <= 0) return false;
            if (isExtTrack) {
                ExtensionSuppliedDisplay supplied;
                if ((track.extensionAccountDisplayMask & Track::AccountDisplayTitle) != 0 && !display.title.empty())
                    supplied.title = display.title;
                if ((track.extensionAccountDisplayMask & Track::AccountDisplayDuration) != 0 && display.durationMs > 0)
                    supplied.durationMs = display.durationMs;
                if (supplied.title || supplied.durationMs)
                    m_legacyExtensionSuppliedDisplay.insert(itemId, supplied);
            }
        } else if (const auto existingIt = itemById.constFind(itemId); existingIt != itemById.cend()) {
            const auto prevIt = m_legacyExtensionSuppliedDisplay.constFind(itemId);
            const ExtensionSuppliedDisplay *prev = prevIt != m_legacyExtensionSuppliedDisplay.cend() ? &prevIt.value() : nullptr;
            const auto canFillText = [](const std::string &stored, const std::string &incoming,
                                        const std::optional<std::string> &prevSupplied) {
                if (incoming.empty() || stored == incoming) return false;
                return stored.empty() || (prevSupplied && stored == *prevSupplied);
            };
            const auto canFillDuration = [](qint64 stored, qint64 incoming,
                                            const std::optional<std::int64_t> &prevSupplied) {
                if (incoming <= 0 || stored == incoming) return false;
                return stored <= 0 || (prevSupplied && *prevSupplied > 0 && stored == *prevSupplied);
            };
            PlaylistItem updated = existingIt.value();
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
                    return false;
                }
                if (isExtTrack) {
                    m_legacyExtensionSuppliedDisplay.insert(itemId, filled);
                }
            }
        }
        if (!qTrackOcc.isEmpty()) links.insert(qTrackOcc, QString::number(itemId));
        keptIds.insert(itemId);
        desiredIds.push_back(itemId);
    }
    for (qint64 id : allCurrentIds) {
        if (!keptIds.contains(id)) {
            if (!m_playlists.removeItem(id)) return false;
            m_legacyExtensionSuppliedDisplay.remove(id);
        }
    }
    if (!desiredIds.empty() && !m_playlists.reorderItems(m_queueSourcePlaylistId, desiredIds)) {
        return false;
    }
    if (!m_playlistLinks.isEmpty()) setPlaylistLinks(std::move(links));
    m_basePlaylistTracks = targetTracks;
    ++m_playlistRevision;
    sourceChanged();
    playlistItemsChanged();
    return true;
}

QueueSession::PreconditionStatus QueueSession::applyTracksToBackingPlaylistFenced(
    const QVector<Track> &targetTracks,
    const PlaylistDiffPrecondition &precondition,
    const QString &revisionLabel)
{
    if (m_queueSourceKind != QStringLiteral("playlist")) {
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
    return applyTracksToBackingPlaylist(targetTracks, revisionLabel)
        ? PreconditionStatus::Ok
        : PreconditionStatus::Failed;
}

bool QueueSession::forkQueueAsNewPlaylist(const QString &name, const QVector<Track> &tracks)
{
    const QString trimmed = name.trimmed();
    if (trimmed.isEmpty() || tracks.isEmpty()) {
        return false;
    }
    if (m_core) {
        const auto routing = m_serviceRouting ? m_serviceRouting() : nullptr;
        auto inputs = playlistMirrorInputs(tracks, m_core->ratingCorePath(), routing.get(),
            [this](const Track &track) { return entryProvenanceForTrack(track); });
        if (inputs.empty()) return false;
        return submitCore({newQueueIdentity().toStdString(),
                           PlaylistCommand{CreatePlaylist{trimmed.toStdString(), {}, "manual", "private",
                                                          false, false, std::move(inputs)}}, {}});
    }
    if (!m_legacyPlaylists) {
        return false;
    }
    const qint64 playlistId = m_playlists.createPlaylist(trimmed.toStdString());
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
    if (m_queueSourceKind != QStringLiteral("playlist")) {
        return;
    }
    const std::string currentOccId = m_player.currentOccurrenceId();
    int restoredIndex = -1;
    if (!currentOccId.empty()) {
        for (int i = 0; i < m_basePlaylistTracks.size(); ++i) {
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
    const PlaylistDiffPrecondition &precondition, const QString &actorId)
{
    if (m_queueSourceKind != QStringLiteral("playlist")) {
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
        for (int i = 0; i < m_basePlaylistTracks.size(); ++i) {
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
                        PlayerCore::QueueResetIntent::DerivedEdit, actorId.toStdString(), /*recordUndo=*/true);
    m_player.prepareNext();
    sourceChanged();
    scheduleQueueStateSave();
    return PreconditionStatus::Ok;
}

void QueueSession::syncQueueIdentity()
{
    if (m_player.queue().empty() && !hasObservedLink()) {
        setQueueIdentity({});
    } else {
        ensureCurrentQueueIdentity();
    }
    scheduleQueueStateSave();
}

void QueueSession::prepareQueueForTrackAddition(const QVector<Track> &tracks)
{
    if (tracks.isEmpty()) return;
    if (m_queueSourceKind == QStringLiteral("playlist")) {
        if (m_playlistSyncMode != PlaylistSyncMode::LiveMirror) {
            return;
        }
        if (m_core) {
            if (m_suppressPlaylistMirror || m_queueSourcePlaylistCoreId.isEmpty()) return;
            AppendPlaylistOccurrences append{m_queueSourcePlaylistCoreId.toStdString(),
                playlistMirrorInputs(tracks, m_core->ratingCorePath(),
                    m_serviceRouting ? m_serviceRouting().get() : nullptr)};
            if (!append.occurrences.empty()) {
                m_playlistRevisions.push_back({QStringLiteral("Live mirror %1").arg(formatLocalHms()), m_basePlaylistTracks});
                if (m_playlistRevisions.size() > 32) m_playlistRevisions.removeFirst();
                // The player assigns occurrence IDs between aboutToAddTracks and queueChanged.
                QSet<QString> before;
                for (const auto &row : m_player.queue()) before.insert(QString::fromStdString(row.queueOccurrenceId));
                auto added = std::make_shared<QStringList>();
                auto singleShot = std::make_shared<muzaiten::native::ScopedConnection>();
                *singleShot = m_player.queueChanged.connectScoped(m_alive.token(), [this, singleShot, before, added] {
                    singleShot->disconnect();
                    for (const auto &row : m_player.queue()) {
                        const QString qOcc = QString::fromStdString(row.queueOccurrenceId);
                        if (!before.contains(qOcc)) added->append(qOcc);
                    }
                });
                const auto admitted = m_core->submit(m_alive.token(),
                    {newQueueIdentity().toStdString(), PlaylistCommand{std::move(append)}, {}},
                    [this, added, queue = m_queueId](CoreResult<CoreCommandOutcome> result) {
                        if (!result) { failed(QString::fromStdString(result.error().detail)); return; }
                        if (queue != m_queueId || result->occurrenceIds.size() != static_cast<std::size_t>(added->size())) return;
                        for (qsizetype i = 0; i < added->size(); ++i)
                            m_playlistLinks.insert(added->at(i), QString::fromStdString(result->occurrenceIds[static_cast<std::size_t>(i)]));
                        bumpPlaylistRevision();
                        scheduleQueueStateSave();
                    });
                if (!admitted) failed(QString::fromStdString(admitted.error().detail));
                m_basePlaylistTracks += tracks;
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
        QVector<Track> mirrored;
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
            m_playlistRevisions.push_back({QStringLiteral("Live mirror %1").arg(formatLocalHms()), m_basePlaylistTracks});
            if (m_playlistRevisions.size() > 32) m_playlistRevisions.removeFirst();
            m_basePlaylistTracks += mirrored;
            sourceChanged();
            playlistItemsChanged();
        }
    } else if (m_queueSourceKind == QStringLiteral("album")) {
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
    if (m_queueSourceKind == QStringLiteral("playlist") || hasObservedLink()) {
        if (!track.queueOccurrenceId.empty()) {
            m_ephemeralOccurrenceIds.insert(QString::fromStdString(track.queueOccurrenceId));
        } else {
            m_pendingEphemeralPaths.push_back(QString::fromStdString(track.path));
        }
        return;
    }
    if (m_queueSourceKind == QStringLiteral("album")) {
        markQueueAsSpontaneous();
    } else {
        ensureCurrentQueueIdentity();
    }
}

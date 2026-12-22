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

#include "native/Crypto.h"

#include <QCoreApplication>
#include <QJsonArray>
#include <QJsonDocument>
#include <QSet>
#include <QTimer>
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

QString fileNameFromPath(const QString &path)
{
    const qsizetype slash = path.lastIndexOf(u'/');
    return slash >= 0 ? path.mid(slash + 1) : path;
}

QString fileSuffixFromPath(const QString &path)
{
    const QString name = fileNameFromPath(path);
    if (name.isEmpty() || name == QLatin1String(".") || name == QLatin1String("..")) return {};
    const qsizetype dot = name.lastIndexOf(u'.');
    return dot >= 0 ? name.mid(dot + 1) : QString{};
}

QString cleanFsPath(const QString &path)
{
    if (path.isEmpty()) return {};
    std::string norm = std::filesystem::path(path.toUtf8().toStdString()).lexically_normal().string();
    while (norm.size() > 1 && norm.back() == '/') norm.pop_back();
    return QString::fromUtf8(norm.data(), static_cast<qsizetype>(norm.size()));
}

QString normalizedQueueSourceKind(const QString &kind)
{
    if (kind == QStringLiteral("album") || kind == QStringLiteral("playlist")) {
        return kind;
    }
    return QStringLiteral("queue");
}

bool queueSnapshotIsRadio(const QJsonObject &snapshot)
{
    return snapshot.value(QStringLiteral("source")).toString().trimmed() == QStringLiteral("radio");
}

qint64 queueSnapshotSavedAt(const QJsonObject &snapshot)
{
    qint64 savedAt = snapshot.value(QStringLiteral("savedAt")).toVariant().toLongLong();
    if (savedAt <= 0) {
        savedAt = static_cast<qint64>(snapshot.value(QStringLiteral("savedAt")).toDouble(0));
    }
    return savedAt;
}

QString queueSnapshotKey(const QJsonObject &snapshot)
{
    return QStringLiteral("%1|%2|%3")
        .arg(snapshot.value(QStringLiteral("id")).toString(),
             QString::number(queueSnapshotSavedAt(snapshot)),
             snapshot.value(QStringLiteral("name")).toString());
}

QJsonArray queueBacklogFromRoot(const QJsonObject &root)
{
    QJsonArray backlog;
    QSet<QString> seenIds;
    const auto appendSnapshot = [&backlog, &seenIds](const QJsonObject &snapshot) {
        if (snapshot.isEmpty() || queueSnapshotIsRadio(snapshot)) {
            return;
        }
        const QString id = snapshot.value(QStringLiteral("id")).toString();
        if (!id.isEmpty() && seenIds.contains(id)) {
            return;
        }
        backlog.append(snapshot);
        if (!id.isEmpty()) {
            seenIds.insert(id);
        }
    };

    appendSnapshot(root.value(QStringLiteral("previous")).toObject());
    for (const QJsonValue &value : root.value(QStringLiteral("backlog")).toArray()) {
        appendSnapshot(value.toObject());
    }
    return backlog;
}

QJsonArray radioQueueBacklogFromRoot(const QJsonObject &root)
{
    QJsonArray backlog;
    QSet<QString> seenIds;
    const auto appendSnapshot = [&backlog, &seenIds](QJsonObject snapshot, bool forceRadio) {
        if (snapshot.isEmpty()) {
            return;
        }
        if (forceRadio) {
            snapshot.insert(QStringLiteral("source"), QStringLiteral("radio"));
        } else if (!queueSnapshotIsRadio(snapshot)) {
            return;
        }
        const QString id = snapshot.value(QStringLiteral("id")).toString();
        if (!id.isEmpty() && seenIds.contains(id)) {
            return;
        }
        backlog.append(snapshot);
        if (!id.isEmpty()) {
            seenIds.insert(id);
        }
    };

    for (const QJsonValue &value : root.value(QStringLiteral("radioBacklog")).toArray()) {
        appendSnapshot(value.toObject(), true);
    }
    appendSnapshot(root.value(QStringLiteral("previous")).toObject(), false);
    for (const QJsonValue &value : root.value(QStringLiteral("backlog")).toArray()) {
        appendSnapshot(value.toObject(), false);
    }
    return backlog;
}

bool removeQueueSnapshotFromArray(QJsonArray *array, const QString &keyOrId)
{
    if (array == nullptr || keyOrId.isEmpty()) {
        return false;
    }
    for (qsizetype i = 0; i < array->size(); ++i) {
        const QJsonObject snapshot = array->at(i).toObject();
        if (queueSnapshotKey(snapshot) == keyOrId || snapshot.value(QStringLiteral("id")).toString() == keyOrId
            || snapshot.value(QStringLiteral("key")).toString() == keyOrId) {
            array->removeAt(i);
            return true;
        }
    }
    return false;
}

bool removeQueueSnapshotFromRoot(QJsonObject *root, const QString &keyOrId)
{
    if (root == nullptr || keyOrId.isEmpty()) {
        return false;
    }
    QJsonArray backlog = queueBacklogFromRoot(*root);
    QJsonArray radioBacklog = radioQueueBacklogFromRoot(*root);
    const bool removedFromBacklog = removeQueueSnapshotFromArray(&backlog, keyOrId);
    const bool removedFromRadioBacklog = removeQueueSnapshotFromArray(&radioBacklog, keyOrId);
    const bool removedAutomatic = removedFromBacklog || removedFromRadioBacklog;
    if (removedAutomatic) {
        root->remove(QStringLiteral("previous"));
        root->insert(QStringLiteral("backlog"), backlog);
        root->insert(QStringLiteral("radioBacklog"), radioBacklog);
        return true;
    }
    QJsonArray saved = root->value(QStringLiteral("saved")).toArray();
    if (removeQueueSnapshotFromArray(&saved, keyOrId)) {
        root->insert(QStringLiteral("saved"), saved);
        return true;
    }
    const QJsonObject previous = root->value(QStringLiteral("previous")).toObject();
    if (queueSnapshotKey(previous) == keyOrId || previous.value(QStringLiteral("id")).toString() == keyOrId) {
        root->remove(QStringLiteral("previous"));
        return true;
    }
    return false;
}

void trimQueueBacklog(QJsonArray *backlog, int limit)
{
    if (backlog == nullptr || limit <= 0) {
        return;
    }
    while (backlog->size() > limit) {
        backlog->removeLast();
    }
}

QVector<QJsonObject> automaticQueueSnapshotsFromRoot(const QJsonObject &root)
{
    QVector<QJsonObject> snapshots;
    for (const QJsonValue &value : queueBacklogFromRoot(root)) {
        const QJsonObject snapshot = value.toObject();
        if (!snapshot.isEmpty()) {
            snapshots.push_back(snapshot);
        }
    }
    for (const QJsonValue &value : radioQueueBacklogFromRoot(root)) {
        const QJsonObject snapshot = value.toObject();
        if (!snapshot.isEmpty()) {
            snapshots.push_back(snapshot);
        }
    }
    std::stable_sort(snapshots.begin(), snapshots.end(), [](const QJsonObject &left, const QJsonObject &right) {
        return queueSnapshotSavedAt(left) > queueSnapshotSavedAt(right);
    });
    return snapshots;
}

QJsonObject entityReferenceJson(const EntityReference &ref)
{
    return {{QStringLiteral("service"), ref.service}, {QStringLiteral("item"), ref.item},
            {QStringLiteral("key"), ref.key}};
}

QJsonObject trackEntitiesJson(const TrackEntityReferences &entities)
{
    QJsonArray artists;
    for (qsizetype i = 0; i < entities.artists.size(); ++i) {
        QJsonObject obj = entityReferenceJson(entities.artists[i]);
        if (i < entities.artistNames.size() && !entities.artistNames[i].isEmpty())
            obj.insert(QStringLiteral("name"), entities.artistNames[i]);
        artists.append(obj);
    }
    QJsonObject out{{QStringLiteral("extension"), entities.extension}, {QStringLiteral("artists"), artists}};
    if (entities.release) out.insert(QStringLiteral("release"), entityReferenceJson(*entities.release));
    return out;
}

std::optional<TrackEntityReferences> trackEntitiesFromJson(const QJsonObject &json)
{
    const auto read = [](const QJsonValue &value) -> std::optional<EntityReference> {
        const auto ref = value.toObject();
        EntityReference out{ref.value(QStringLiteral("service")).toString(),
                            ref.value(QStringLiteral("item")).toString(),
                            ref.value(QStringLiteral("key")).toString()};
        if (out.service.isEmpty() || out.item.isEmpty() || out.key.isEmpty()) return {};
        return out;
    };
    TrackEntityReferences entities{json.value(QStringLiteral("extension")).toString(), {},
                                   read(json.value(QStringLiteral("release"))), {}};
    if (entities.extension.isEmpty()) return {};
    const auto artists = json.value(QStringLiteral("artists")).toArray();
    if (artists.size() > 64) return {};
    QStringList names;
    bool hasAnyName = false;
    for (const auto &artist : artists) {
        if (const auto ref = read(artist)) {
            entities.artists.append(*ref);
            const QString name = artist.toObject().value(QStringLiteral("name")).toString();
            if (!name.isEmpty()) hasAnyName = true;
            names.append(name);
        }
    }
    if (hasAnyName) entities.artistNames = std::move(names);
    if (entities.artists.isEmpty() && !entities.release) return {};
    return entities;
}

QJsonObject trackToJson(const Track &track)
{
    const auto display = track.persistedDisplayFields(Track::Destination::Private);
    QJsonObject root;
    root.insert(QStringLiteral("path"), track.path);
    root.insert(QStringLiteral("parentDir"), track.parentDir);
    root.insert(QStringLiteral("filename"), track.filename);
    root.insert(QStringLiteral("title"), display.title);
    root.insert(QStringLiteral("artistName"), display.artistName);
    root.insert(QStringLiteral("albumArtistName"), display.albumArtistName);
    root.insert(QStringLiteral("albumTitle"), display.albumTitle);
    root.insert(QStringLiteral("date"), track.date);
    root.insert(QStringLiteral("originalDate"), track.originalDate);
    root.insert(QStringLiteral("trackNumber"), track.trackNumber);
    root.insert(QStringLiteral("discNumber"), track.discNumber);
    root.insert(QStringLiteral("durationMs"), QString::number(display.durationMs));
    root.insert(QStringLiteral("rating0To100"), track.rating0To100);
    root.insert(QStringLiteral("effectiveRating0To100"), track.effectiveRating0To100);
    root.insert(QStringLiteral("hasUserRating"), track.hasUserRating);
    root.insert(QStringLiteral("fileSize"), QString::number(track.fileSize));
    root.insert(QStringLiteral("missing"), track.missing);
    // Technical fields the playback path needs — codec especially, since the DSD
    // output strategy (native vs PCM) keys off it. Without these a restored queue
    // would lose its codec and silently fall back to PCM for DSD.
    root.insert(QStringLiteral("codec"), track.codec);
    root.insert(QStringLiteral("sampleRateHz"), track.sampleRateHz);
    root.insert(QStringLiteral("bitrateKbps"), track.bitrateKbps);
    root.insert(QStringLiteral("channels"), track.channels);
    root.insert(QStringLiteral("bitDepth"), track.bitDepth);
    if (!track.extensionListingId.isEmpty()) root.insert(QStringLiteral("extensionListingId"), track.extensionListingId);
    const auto &savedPin = track.extensionConnectionId;
    bool savedOccurrencePin = false;
    if (!track.queueOccurrenceBody.isEmpty()) {
        try {
            const auto occBody = decodeRecord(ByteView{
                reinterpret_cast<const std::uint8_t *>(track.queueOccurrenceBody.constData()),
                static_cast<std::size_t>(track.queueOccurrenceBody.size())});
            savedOccurrencePin = !textMember(occBody, "connection").empty();
        } catch (const CodecError &) {
        }
    }
    if (!savedPin.isEmpty()
        && (!track.extensionListing || track.extensionListing->accountScoped || savedOccurrencePin))
        root.insert(QStringLiteral("extensionConnectionId"), savedPin);
    if (!track.extensionArtworkRefDead && !track.extensionArtworkPublicFallback) {
        if (!track.extensionArtworkRef.isEmpty()) root.insert(QStringLiteral("extensionArtworkRef"), track.extensionArtworkRef);
        if (!track.extensionArtworkSha256.isEmpty()) root.insert(QStringLiteral("extensionArtworkSha256"), track.extensionArtworkSha256);
        if (track.extensionArtworkWidth > 0) root.insert(QStringLiteral("extensionArtworkWidth"), track.extensionArtworkWidth);
        if (track.extensionArtworkHeight > 0) root.insert(QStringLiteral("extensionArtworkHeight"), track.extensionArtworkHeight);
        if (track.extensionArtworkProvisional) root.insert(QStringLiteral("extensionArtworkProvisional"), true);
    }
    if (!track.extensionAlbumKey.isEmpty()) root.insert(QStringLiteral("extensionAlbumKey"), track.extensionAlbumKey);
    if (!track.extensionArtistKey.isEmpty()) root.insert(QStringLiteral("extensionArtistKey"), track.extensionArtistKey);
    if (track.extensionEntities)
        root.insert(QStringLiteral("extensionEntityRefs"), trackEntitiesJson(*track.extensionEntities));
    if (!track.sourceAttribution.isEmpty()) root.insert(QStringLiteral("sourceAttribution"), track.sourceAttribution);
    if (track.isPublicExtensionListing() && track.hasAccountDisplayMetadata()) {
        root.insert(QStringLiteral("accountDisplayMask"), static_cast<qint64>(track.extensionAccountDisplayMask));
        if (!track.extensionAccountDisplayExtension.isEmpty())
            root.insert(QStringLiteral("accountDisplayExtension"), track.extensionAccountDisplayExtension);
        if (!track.extensionAccountDisplayAccount.isEmpty())
            root.insert(QStringLiteral("accountDisplayAccount"), track.extensionAccountDisplayAccount);
    }
    return root;
}

Track trackFromJson(const QJsonObject &root)
{
    Track track;
    track.path = root.value(QStringLiteral("path")).toString();
    track.parentDir = root.value(QStringLiteral("parentDir")).toString();
    track.filename = root.value(QStringLiteral("filename")).toString(fileNameFromPath(track.path));
    track.title = root.value(QStringLiteral("title")).toString();
    track.artistName = root.value(QStringLiteral("artistName")).toString();
    track.albumArtistName = root.value(QStringLiteral("albumArtistName")).toString();
    track.albumTitle = root.value(QStringLiteral("albumTitle")).toString();
    track.date = root.value(QStringLiteral("date")).toString();
    track.originalDate = root.value(QStringLiteral("originalDate")).toString();
    track.trackNumber = root.value(QStringLiteral("trackNumber")).toInt();
    track.discNumber = root.value(QStringLiteral("discNumber")).toInt();
    track.durationMs = root.value(QStringLiteral("durationMs")).toString().toLongLong();
    track.rating0To100 = root.value(QStringLiteral("rating0To100")).toInt(Rating::unset);
    track.effectiveRating0To100 = root.value(QStringLiteral("effectiveRating0To100")).toInt(track.rating0To100);
    track.hasUserRating = root.value(QStringLiteral("hasUserRating")).toBool();
    track.fileSize = root.value(QStringLiteral("fileSize")).toString().toLongLong();
    track.missing = root.value(QStringLiteral("missing")).toBool(false);
    track.codec = root.value(QStringLiteral("codec")).toString();
    track.sampleRateHz = root.value(QStringLiteral("sampleRateHz")).toInt();
    track.bitrateKbps = root.value(QStringLiteral("bitrateKbps")).toInt();
    track.channels = root.value(QStringLiteral("channels")).toInt();
    track.bitDepth = root.value(QStringLiteral("bitDepth")).toInt();
    track.extensionListingId = root.value(QStringLiteral("extensionListingId")).toString();
    track.extensionConnectionId = root.value(QStringLiteral("extensionConnectionId")).toString();
    track.extensionArtworkRef = root.value(QStringLiteral("extensionArtworkRef")).toString();
    track.extensionArtworkProvisional = root.value(QStringLiteral("extensionArtworkProvisional")).toBool();
    track.extensionArtworkSha256 = root.value(QStringLiteral("extensionArtworkSha256")).toString();
    track.extensionArtworkWidth = root.value(QStringLiteral("extensionArtworkWidth")).toInt();
    track.extensionArtworkHeight = root.value(QStringLiteral("extensionArtworkHeight")).toInt();
    track.extensionAlbumKey = root.value(QStringLiteral("extensionAlbumKey")).toString();
    track.extensionArtistKey = root.value(QStringLiteral("extensionArtistKey")).toString();
    track.extensionEntities = trackEntitiesFromJson(root.value(QStringLiteral("extensionEntityRefs")).toObject());
    track.sourceAttribution = root.value(QStringLiteral("sourceAttribution")).toString();
    const quint32 accountMask = static_cast<quint32>(root.value(QStringLiteral("accountDisplayMask")).toInteger(0));
    if (accountMask != Track::AccountDisplayNone) {
        track.extensionAccountDisplayMask = accountMask;
        track.extensionAccountDisplayExtension = root.value(QStringLiteral("accountDisplayExtension")).toString();
        track.extensionAccountDisplayAccount = root.value(QStringLiteral("accountDisplayAccount")).toString();
    }
    // Snapshots without persisted codec fall back to the lower-cased file extension
    // for local paths so DSD detection recovers immediately.
    if (track.codec.isEmpty() && !track.hasServiceSource()) {
        track.codec = fileSuffixFromPath(track.path).toLower();
    }
    return track;
}
const Value *queueFields(const Value &body)
{
    return member(member(member(body, "extensions"), "org.muzaiten"), "queue");
}

bool validConnectionTypeId(const QString &value)
{
    if (value.isEmpty()) return false;
    try {
        const auto raw = value.toStdString();
        const auto parsed = TypeId::parse(raw);
        return parsed.prefix == "connection" && parsed.format() == raw;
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
    auto body = track.queueOccurrenceBody.isEmpty() ? object() : decodeRecord(ByteView{
        reinterpret_cast<const std::uint8_t *>(track.queueOccurrenceBody.constData()),
        static_cast<std::size_t>(track.queueOccurrenceBody.size())});
    eraseMember(body, "id");
    auto privateHints = object();
    scrubPrivateQueueFields(body, &privateHints);
    const auto mediaRef = MediaRef::fromUri(track.path);
    const bool isExtTrack = mediaRef || track.hasServiceSource() || !track.extensionListingId.isEmpty();
    ExtensionSuppliedDisplay nextSupplied = track.extensionSuppliedDisplay;
    if (auto *existingDisplay = editMember(body, "display");
        !existingDisplay || !get<Value::Map>(existingDisplay)) {
        auto display = object();
        setMember(display, "title", stringValue(displayFields.title.toStdString()));
        setMember(display, "artist", stringValue(displayFields.artistName.toStdString()));
        setMember(display, "album", stringValue(displayFields.albumTitle.toStdString()));
        setMember(display, "duration_ms", Value{static_cast<std::uint64_t>(std::max<qint64>(0, displayFields.durationMs))});
        setMember(body, "display", std::move(display));
        if (isExtTrack) {
            if ((track.extensionAccountDisplayMask & Track::AccountDisplayTitle) != 0 && !displayFields.title.isEmpty())
                nextSupplied.title = displayFields.title;
            if ((track.extensionAccountDisplayMask & Track::AccountDisplayDuration) != 0 && displayFields.durationMs > 0)
                nextSupplied.durationMs = displayFields.durationMs;
        }
        const auto recording = track.localCatalogue ? track.localCatalogue->recording : QString{};
        setMember(body, "recording", recording.isEmpty() ? Value{} : stringValue(recording.toStdString()));
        setMember(body, "status", stringValue(!recording.isEmpty() ? "resolved" : track.missing ? "missing" : "unresolved"));
        if (track.localFile) setMember(body, "bound_to", stringValue(track.localFile->id.toStdString()));
        else if (!track.extensionListingId.isEmpty()) setMember(body, "bound_to", stringValue(track.extensionListingId.toStdString()));
    } else {
        if (!member(*existingDisplay, "title")) setMember(*existingDisplay, "title", stringValue({}));
        if (!member(*existingDisplay, "artist")) setMember(*existingDisplay, "artist", stringValue({}));
        if (!member(*existingDisplay, "album")) setMember(*existingDisplay, "album", stringValue({}));
        if (!member(*existingDisplay, "duration_ms")) setMember(*existingDisplay, "duration_ms", Value{std::uint64_t{0}});
        const auto canFillText = [](std::string_view stored, const QString &incoming,
                                    const std::optional<QString> &prevSupplied) {
            if (incoming.isEmpty()) return false;
            const std::string want = incoming.toStdString();
            if (stored == want) return false;
            return stored.empty() || (prevSupplied && stored == prevSupplied->toStdString());
        };
        const auto canFillDuration = [](std::uint64_t stored, qint64 incoming,
                                        const std::optional<qint64> &prevSupplied) {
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
            setMember(*existingDisplay, "title", stringValue(displayFields.title.toStdString()));
            if (isExtTrack) nextSupplied.title = displayFields.title;
        }
        if (canFillText(existingArtist, displayFields.artistName, track.extensionSuppliedDisplay.artist)) {
            setMember(*existingDisplay, "artist", stringValue(displayFields.artistName.toStdString()));
            if (isExtTrack) nextSupplied.artist = displayFields.artistName;
        }
        if (canFillText(existingAlbum, displayFields.albumTitle, track.extensionSuppliedDisplay.album)) {
            setMember(*existingDisplay, "album", stringValue(displayFields.albumTitle.toStdString()));
            if (isExtTrack) nextSupplied.album = displayFields.albumTitle;
        }
        if (canFillDuration(existingDur, displayFields.durationMs, track.extensionSuppliedDisplay.durationMs)) {
            setMember(*existingDisplay, "duration_ms", Value{static_cast<std::uint64_t>(displayFields.durationMs)});
            if (isExtTrack) nextSupplied.durationMs = displayFields.durationMs;
        }
        if (textMember(body, "recording").empty() && track.localCatalogue && !track.localCatalogue->recording.isEmpty()) {
            setMember(body, "recording", stringValue(track.localCatalogue->recording.toStdString()));
            setMember(body, "status", stringValue("resolved"));
        }
        if (textMember(body, "bound_to").empty()) {
            if (track.localFile) setMember(body, "bound_to", stringValue(track.localFile->id.toStdString()));
            else if (!track.extensionListingId.isEmpty()) setMember(body, "bound_to", stringValue(track.extensionListingId.toStdString()));
        }
    }
    const bool hasSavedCorePin = !textMember(body, "connection").empty();
    if (publicListing && !hasSavedCorePin) {
        eraseMember(body, "connection");
        eraseMember(privateHints, "extension_connection");
    }
    const auto savedPin = (publicListing && !hasSavedCorePin) ? QString{} : track.extensionConnectionId;
    if (!member(body, "connection") && validConnectionTypeId(savedPin))
        setMember(body, "connection", stringValue(savedPin.toStdString()));

    const auto json = trackToJson(track);
    if (!queueFields(body)) {
        auto fields = object();
        for (const auto *key : {"albumArtistName", "date", "originalDate", "codec"}) {
            const auto val = json.value(QString::fromLatin1(key)).toString();
            if (!val.isEmpty()) setMember(fields, key, stringValue(val.toStdString()));
        }
        for (const auto *key : {"trackNumber", "discNumber", "sampleRateHz", "bitrateKbps", "channels", "bitDepth"}) {
            const int val = json.value(QString::fromLatin1(key)).toInt();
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
        const auto val = json.value(QString::fromLatin1(key)).toString();
        if (!val.isEmpty() && !(std::string_view(key) == "fileSize" && val == QLatin1String("0")))
            setMember(privateHints, key, stringValue(val.toStdString()));
    }
    if (isExtTrack) {
        if (mediaRef) {
            setMember(privateHints, "extension", stringValue(mediaRef->extensionId.toStdString()));
            setMember(privateHints, "media_uri", stringValue(track.path.toStdString()));
        } else {
            if (isExtensionMedia(track.path) || track.path.startsWith(QLatin1String("ext:")))
                setMember(privateHints, "media_uri", stringValue(track.path.toStdString()));
            if (track.extensionListing && !track.extensionListing->ownerExtension.isEmpty())
                setMember(privateHints, "extension", stringValue(track.extensionListing->ownerExtension.toStdString()));
        }
        if (track.extensionListing) {
            if (!track.extensionListing->service.isEmpty())
                setMember(privateHints, "service", stringValue(track.extensionListing->service.toStdString()));
            if (!track.extensionListing->key.isEmpty())
                setMember(privateHints, "service_key", stringValue(track.extensionListing->key.toStdString()));
        }
        if (!savedPin.isEmpty())
            setMember(privateHints, "extension_connection", stringValue(savedPin.toStdString()));
        if (!track.extensionListingId.isEmpty())
            setMember(privateHints, "extension_listing", stringValue(track.extensionListingId.toStdString()));
        if (!track.extensionArtworkRefDead && !track.extensionArtworkPublicFallback) {
            if (!track.extensionArtworkRef.isEmpty())
                setMember(privateHints, "artwork_ref", stringValue(track.extensionArtworkRef.toStdString()));
            if (!track.extensionArtworkSha256.isEmpty())
                setMember(privateHints, "artwork_sha256", stringValue(track.extensionArtworkSha256.toStdString()));
            if (track.extensionArtworkWidth > 0)
                setMember(privateHints, "artwork_width", Value{static_cast<std::uint64_t>(track.extensionArtworkWidth)});
            if (track.extensionArtworkHeight > 0)
                setMember(privateHints, "artwork_height", Value{static_cast<std::uint64_t>(track.extensionArtworkHeight)});
            if (track.extensionArtworkProvisional)
                setMember(privateHints, "artwork_provisional", Value{std::uint64_t{1}});
        }
        if (!track.extensionAlbumKey.isEmpty())
            setMember(privateHints, "album_key", stringValue(track.extensionAlbumKey.toStdString()));
        if (!track.extensionArtistKey.isEmpty())
            setMember(privateHints, "artist_key", stringValue(track.extensionArtistKey.toStdString()));
        if (track.extensionEntities) {
            const auto refs = QJsonDocument(trackEntitiesJson(*track.extensionEntities)).toJson(QJsonDocument::Compact);
            setMember(privateHints, "extension_entity_refs", stringValue(refs.toStdString()));
        }
        if (!track.sourceAttribution.isEmpty())
            setMember(privateHints, "source_attribution", stringValue(track.sourceAttribution.toStdString()));
        if (nextSupplied.title && !nextSupplied.title->isEmpty())
            setMember(privateHints, "supplied_title", stringValue(nextSupplied.title->toStdString()));
        if (nextSupplied.artist && !nextSupplied.artist->isEmpty())
            setMember(privateHints, "supplied_artist", stringValue(nextSupplied.artist->toStdString()));
        if (nextSupplied.album && !nextSupplied.album->isEmpty())
            setMember(privateHints, "supplied_album", stringValue(nextSupplied.album->toStdString()));
        if (nextSupplied.durationMs && *nextSupplied.durationMs > 0)
            setMember(privateHints, "supplied_duration_ms", Value{static_cast<std::uint64_t>(*nextSupplied.durationMs)});
        if (publicListing && track.hasAccountDisplayMetadata()) {
            setMember(privateHints, "account_display_mask",
                      Value{static_cast<std::uint64_t>(track.extensionAccountDisplayMask)});
            if (!track.extensionAccountDisplayExtension.isEmpty())
                setMember(privateHints, "account_display_extension",
                          stringValue(track.extensionAccountDisplayExtension.toStdString()));
            if (!track.extensionAccountDisplayAccount.isEmpty())
                setMember(privateHints, "account_display_account",
                          stringValue(track.extensionAccountDisplayAccount.toStdString()));
        }
    } else if (track.path.startsWith(u'/') || track.path.startsWith(QStringLiteral("http"), Qt::CaseInsensitive)) {
        // Absolute paths are display hints. Source selection uses Core bindings.
        setMember(privateHints, "local_hint", stringValue(track.path.toStdString()));
    }
    return {std::move(body), std::move(privateHints)};
}

Value queueOccurrenceBody(const Track &track)
{
    return queueOccurrenceParts(track).first;
}

QByteArray occurrenceBytes(const Value &body)
{
    const auto bytes = encodeRecord(body);
    return QByteArray(reinterpret_cast<const char *>(bytes.data()), bytes.size());
}

QString coreText(const Value *body, std::string_view field)
{
    const auto value = text(member(body, field));
    return QString::fromUtf8(value.data(), value.size());
}

QString validLegacyLocalDisplayPath(std::string_view value)
{
    if (value.empty() || value.front() != '/' || value.starts_with("//")
        || value.find('\0') != std::string_view::npos)
        return {};
    const auto raw = QByteArray(value.data(), static_cast<qsizetype>(value.size()));
    const QString decoded = QString::fromUtf8(raw);
    if (decoded.toUtf8() != raw || decoded.contains(QChar(u'\0'))) return {};
    const QString cleaned = cleanFsPath(decoded);
    if (cleaned.isEmpty() || !cleaned.startsWith(u'/') || cleaned.startsWith(QLatin1String("//"))
        || isExtensionMedia(cleaned) || fileNameFromPath(cleaned).isEmpty())
        return {};
    const auto native = cleaned.toUtf8().toStdString();
    if (LocalCatalogue::representablePath(native) != cleaned) return {};
    return cleaned;
}

bool hasCoreSavedQueues(const QJsonObject &root)
{
    return !root.value(QStringLiteral("saved")).toArray().isEmpty()
        || !root.value(QStringLiteral("backlog")).toArray().isEmpty()
        || !root.value(QStringLiteral("radioBacklog")).toArray().isEmpty();
}

bool trackUsesServiceRouting(const Track &track)
{
    return track.hasServiceSource()
        || !track.extensionListingId.isEmpty()
        || !track.extensionConnectionId.isEmpty()
        || !track.extensionListingError.isEmpty();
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
    QJsonObject json;
    const auto copyFields = [&](const Value *source) {
        if (const auto *values = get<Value::Map>(source)) {
            for (const auto &[key, value] : *values) {
                const auto name = asText(key);
                const auto field = QString::fromUtf8(name.data(), name.size());
                if (const auto *text = get<std::string>(&value)) json.insert(field, QString::fromStdString(*text));
                else if (const auto *number = get<std::uint64_t>(&value)) json.insert(field, static_cast<qint64>(*number));
            }
        }
    };
    const auto *fields = queueFields(body);
    const auto *hints = get<Value::Map>(&privateHints) ? &privateHints : nullptr;
    copyFields(fields);
    copyFields(hints);
    const auto hintText = [&](std::string_view key) {
        if (const auto v = coreText(hints, key); !v.isEmpty()) return v;
        return coreText(fields, key);
    };
    const auto hintUint = [&](std::string_view key) -> int {
        if (const auto *n = get<std::uint64_t>(member(hints, key))) return static_cast<int>(*n);
        if (const auto *n = get<std::uint64_t>(member(fields, key))) return static_cast<int>(*n);
        return 0;
    };
    const auto *display = member(body, "display");
    json.insert(QStringLiteral("title"), coreText(display, "title"));
    json.insert(QStringLiteral("artistName"), coreText(display, "artist"));
    json.insert(QStringLiteral("albumTitle"), coreText(display, "album"));
    if (const auto *duration = get<std::uint64_t>(member(display, "duration_ms")))
        json.insert(QStringLiteral("durationMs"), QString::number(*duration));
    const auto id = coreText(&body, "id");
    const auto mediaUri = hintText("media_uri");
    const auto hint = hintText("local_hint");
    QString displayPath = !mediaUri.isEmpty() ? mediaUri : hint;
    bool recoveredLegacyPath = false;
    if (displayPath.isEmpty() && textMember(body, "recording").empty()) {
        const auto *legacySource = member(member(body, "extensions"), "org.muzaiten.legacy-source.v1");
        const QString legacyPath = validLegacyLocalDisplayPath(text(member(legacySource, "path")));
        if (!legacyPath.isEmpty()) {
            displayPath = legacyPath;
            recoveredLegacyPath = true;
        }
    }
    json.insert(QStringLiteral("path"), displayPath.isEmpty() ? QStringLiteral("queue-occurrence:") + id : displayPath);
    auto track = trackFromJson(json);
    if (recoveredLegacyPath) {
        if (track.filename.isEmpty()) track.filename = fileNameFromPath(displayPath);
        if (track.parentDir.isEmpty()) {
            const std::string parent = std::filesystem::path(displayPath.toUtf8().toStdString()).parent_path().string();
            track.parentDir = QString::fromUtf8(parent.data(), static_cast<qsizetype>(parent.size()));
        }
    }
    track.queueOccurrenceId = id;
    track.queueOccurrenceBody = occurrenceBytes(body);
    track.missing = textMember(body, "status") == "missing";
    const auto bound = coreText(&body, "bound_to");
    if (bound.startsWith(QStringLiteral("listing_"))) track.extensionListingId = bound;
    else if (track.extensionListingId.isEmpty()) track.extensionListingId = hintText("extension_listing");
    if (track.extensionConnectionId.isEmpty()) {
        const auto conn = coreText(&body, "connection");
        track.extensionConnectionId = !conn.isEmpty() ? conn : hintText("extension_connection");
    }
    if (track.extensionArtworkRef.isEmpty()) {
        track.extensionArtworkRef = hintText("artwork_ref");
        track.extensionArtworkProvisional = hintUint("artwork_provisional") == 1;
    }
    if (track.extensionArtworkSha256.isEmpty())
        track.extensionArtworkSha256 = hintText("artwork_sha256");
    if (track.extensionArtworkWidth <= 0)
        track.extensionArtworkWidth = hintUint("artwork_width");
    if (track.extensionArtworkHeight <= 0)
        track.extensionArtworkHeight = hintUint("artwork_height");
    if (track.extensionAlbumKey.isEmpty())
        track.extensionAlbumKey = hintText("album_key");
    if (track.extensionArtistKey.isEmpty())
        track.extensionArtistKey = hintText("artist_key");
    track.extensionEntities = trackEntitiesFromJson(
        QJsonDocument::fromJson(coreText(hints, "extension_entity_refs").toUtf8()).object());
    if (track.sourceAttribution.isEmpty())
        track.sourceAttribution = hintText("source_attribution");
    if (const auto accountMask = static_cast<quint32>(hintUint("account_display_mask"));
        accountMask != Track::AccountDisplayNone) {
        track.extensionAccountDisplayMask = accountMask;
        track.extensionAccountDisplayExtension = hintText("account_display_extension");
        track.extensionAccountDisplayAccount = hintText("account_display_account");
    }
    if (const auto sTitle = hintText("supplied_title"); !sTitle.isEmpty())
        track.extensionSuppliedDisplay.title = sTitle;
    if (const auto sArtist = hintText("supplied_artist"); !sArtist.isEmpty())
        track.extensionSuppliedDisplay.artist = sArtist;
    if (const auto sAlbum = hintText("supplied_album"); !sAlbum.isEmpty())
        track.extensionSuppliedDisplay.album = sAlbum;
    if (const auto *sDur = get<std::uint64_t>(member(hints, "supplied_duration_ms"));
        sDur && *sDur > 0 && std::in_range<qint64>(*sDur)) {
        track.extensionSuppliedDisplay.durationMs = static_cast<qint64>(*sDur);
    }
    return track;
}

std::optional<SourceOccurrence> sourceOccurrenceFromBody(const Value &body, const QString &occurrenceId,
    const QString &extensionConnectionId = {})
{
    const auto recording = textMember(body, "recording");
    if (recording.empty()) return std::nullopt;
    SourceOccurrence result{occurrenceId.toStdString(), std::string(recording), {}, {}};
    if (const auto original = textMember(body, "bound_to"); !original.empty()) {
        std::string connection(textMember(body, "connection"));
        if (connection.empty() && validConnectionTypeId(extensionConnectionId))
            connection = extensionConnectionId.toStdString();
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

void applyHydratedTrack(Track *hydrated, const QString &selected, const Track &source)
{
    if (!hydrated || selected.isEmpty()) return;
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

QString selectCoreFile(CoreStore &core, LegacySource::PlaybackWitnesses &bridge,
    const std::shared_ptr<const SourceIndex> &index,
    const std::optional<std::vector<std::string>> &roots, const SourceOccurrence &occurrence,
    const SourcePreferences &preferences, Track *hydrated = nullptr,
    SourceAvailability availability = {})
{
    QString selected;
    const auto project = [&](const LocalDirectoryFile &file) {
        selected = LocalCatalogue::representablePath(file.path);
        if (hydrated && !selected.isEmpty()) {
            applyHydratedTrack(hydrated, selected, LocalCatalogue::projectLocalFile(file, selected).first);
        }
    };
    if (availability.unavailableLocalFiles.empty() && occurrence.original
        && !occurrence.original->connection && !occurrence.pinnedRelease && bridge.hasWitnesses()
        && bridge.visitOriginal(core, occurrence.recording, occurrence.original->id, roots, project)
        && !selected.isEmpty())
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
                    if (hydrated && !selected.isEmpty()) {
                        applyHydratedTrack(hydrated, selected, LocalCatalogue::projectLocalSummary(*summary, selected));
                    }
                } else if (adHoc) {
                    if (adHoc->id != id || adHoc->path != local->locator) return;
                    project(*adHoc);
                }
            }, {});
        if (resolved && !selected.isEmpty()) return selected;
        availability.unavailableLocalFiles.insert(id);
    }
    return {};
}

void readQueueListingIdentity(const CoreStore &core, const ServiceRoutingTable &routing, Track &track)
{
    if (track.localFile || track.extensionListingId.isEmpty()) return;
    const auto held = core.find(track.extensionListingId.toStdString());
    if (!held || !*held) {
        track.extensionListingError = held ? QStringLiteral("The saved listing is unavailable.")
                                           : QStringLiteral("Could not read the saved listing.");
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
            const auto owner = core.listingObservationOwner(track.extensionListingId.toStdString());
            if (!owner) {
                track.extensionListingError = QStringLiteral("Could not verify account listing ownership.");
                return;
            }
            if (*owner) {
                identity.ownerExtension = QString::fromStdString((*owner)->extension);
                identity.ownerAccount = QString::fromStdString((*owner)->account);
            }
            if (track.extensionConnectionId.isEmpty()
                && (identity.ownerAccount == QLatin1String("media")
                    || identity.ownerAccount == ExtensionCatalogue::extensionOwnerAccountToken
                    || identity.instance == identity.service + QLatin1String("/media/recording/recording"))) {
                const auto routed = routing.routeAccountListing(
                    identity.service, identity.key, identity.ownerExtension, identity.ownerAccount, identity.instance);
                if (routed.status == ServiceRouteResult::Status::Routed && !routed.connectionId.isEmpty())
                    track.extensionConnectionId = routed.connectionId;
            }
            const auto prevRef = MediaRef::fromUri(track.path);
            const auto extension = !identity.ownerExtension.isEmpty() ? identity.ownerExtension
                : (prevRef ? prevRef->extensionId : identity.service);
            const auto uri = !identity.ownerExtension.isEmpty() || !prevRef
                ? MediaRef{extension, identity.key}.toUri()
                : track.path;
            if (!uri.isEmpty() && track.path != uri) {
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
            QString savedCorePin;
            if (!track.queueOccurrenceBody.isEmpty()) {
                try {
                    const auto occBody = decodeRecord(ByteView{
                        reinterpret_cast<const std::uint8_t *>(track.queueOccurrenceBody.constData()),
                        static_cast<std::size_t>(track.queueOccurrenceBody.size())});
                    const auto occConn = coreText(&occBody, "connection");
                    if (validConnectionTypeId(occConn)) savedCorePin = occConn;
                } catch (const CodecError &) {
                    track.extensionListingError = QStringLiteral("Could not verify the saved account.");
                    return;
                }
            } else if (!track.isPublicExtensionListing() && validConnectionTypeId(track.extensionConnectionId)) {
                const auto connRow = core.find(track.extensionConnectionId.toStdString());
                if (connRow && *connRow && (*connRow)->kind == "connection") {
                    savedCorePin = track.extensionConnectionId;
                }
            }
            if (!savedCorePin.isEmpty()) {
                track.extensionConnectionId = savedCorePin;
            } else {
                track.extensionConnectionId.clear();
            }
            track.extensionListing = identity;
            auto route = !savedCorePin.isEmpty()
                ? routing.routeTrack(track, ServiceRoutingTable::TrackUse::ExtensionAction)
                : routing.routePublicListing(identity.service, identity.key);
            if (savedCorePin.isEmpty() && (route.status != ServiceRouteResult::Status::Routed || route.uri.isEmpty())) {
                // Preserve the original bound listing ID while routing an eligible
                // public same-as alias member; never widen to account listings.
                struct PublicAliasChoice {
                    QString listingId;
                    TrackListingIdentity identity;
                    ServiceRouteResult route;
                    bool isPrimary = false;
                };
                std::vector<PublicAliasChoice> choices;
                if (const auto aliasGroup = core.canonical(
                        AliasRelation::SameAs, track.extensionListingId.toStdString());
                    aliasGroup && aliasGroup->members.size() > 1) {
                    for (const auto &memberId : aliasGroup->members) {
                        const QString memberListingId = QString::fromStdString(memberId);
                        if (memberListingId == track.extensionListingId) continue;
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
                            if (memberRoute.status == ServiceRouteResult::Status::Routed && !memberRoute.uri.isEmpty()) {
                                const bool isPrimary = routing.primaryService(memberRoute.extensionId) == memberRoute.service;
                                choices.push_back({memberListingId, std::move(memberIdentity), std::move(memberRoute), isPrimary});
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
            track.extensionListingError = QStringLiteral("Could not read the saved listing.");
            return;
        }
        track.extensionListing = std::move(identity);
        track.missing = false;
    } catch (const CodecError &) {
        track.extensionListingError = QStringLiteral("Could not read the saved listing.");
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
    QHash<QString, QVector<qsizetype>> subjectTracks;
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
                QString selected;
                const auto project = [&](const LocalDirectoryFile &file) {
                    selected = LocalCatalogue::representablePath(file.path);
                    if (!selected.isEmpty()) {
                        applyHydratedTrack(&track, selected, LocalCatalogue::projectLocalFile(file, selected).first);
                    }
                };
                if (bridge.visitOriginal(core, occurrence->recording, occurrence->original->id, roots, project)
                    && !selected.isEmpty()) {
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
            identity.recording = QString::fromStdString(occurrence->recording);
            if (const auto group = index ? index->find(occurrence->recording) : nullptr) {
                identity.canonicalRecording = QString::fromStdString(group->canonical);
            } else if (const auto canonicalGroup = core.canonical(AliasRelation::SameAs, occurrence->recording);
                       canonicalGroup && !canonicalGroup->canonical.empty()) {
                identity.canonicalRecording = QString::fromStdString(canonicalGroup->canonical);
            }
            const auto subject = identity.canonicalRecording.isEmpty()
                ? occurrence->recording
                : identity.canonicalRecording.toStdString();
            const auto subjectKey = QString::fromStdString(subject);
            auto &indices = subjectTracks[subjectKey];
            if (indices.isEmpty()) subjects.push_back(subject);
            indices.push_back(i);
        } else if (extensionMedia) {
            const auto match = resolveExtensionObservation(core, routing, track);
            if (match.found()) {
                auto &identity = track.localCatalogue.emplace();
                identity.recording = QString::fromStdString(match.recordingId);
                identity.observedRecording = identity.recording;
                if (const auto canonicalGroup = core.canonical(AliasRelation::SameAs, match.recordingId);
                    canonicalGroup && !canonicalGroup->canonical.empty()) {
                    identity.canonicalRecording = QString::fromStdString(canonicalGroup->canonical);
                } else {
                    identity.canonicalRecording = identity.recording;
                }
                if (!match.listingId.empty() && track.extensionListingId.isEmpty())
                    track.extensionListingId = QString::fromStdString(match.listingId);
                const std::string subject = identity.canonicalRecording.toStdString();
                auto &indices = subjectTracks[identity.canonicalRecording];
                if (indices.isEmpty()) subjects.push_back(subject);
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
                    const QString selected = LocalCatalogue::representablePath(summary->path);
                    if (selected.isEmpty()) return;
                    applyHydratedTrack(&tracks[item.trackIndex], selected,
                        LocalCatalogue::projectLocalSummary(*summary, selected));
                    matched[idx] = true;
                } else if (adHoc) {
                    if (adHoc->id != item.fileId || adHoc->path != item.locator) return;
                    const QString selected = LocalCatalogue::representablePath(adHoc->path);
                    if (selected.isEmpty()) return;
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
                const auto indices = subjectTracks.value(QString::fromStdString(subject));
                if (rating.state == PersonalState::Unobserved) {
                    for (const qsizetype idx : indices) {
                        tracks[idx].hasUserRating = false;
                    }
                    return;
                }
                for (const qsizetype idx : indices) {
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
                const auto indices = subjectTracks.value(QString::fromStdString(subject));
                for (const qsizetype idx : indices) {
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
        if (track.localFile || !track.extensionListingId.isEmpty() || !track.extensionConnectionId.isEmpty()
            || !track.localCatalogue)
            return;
        const std::string targetRec = !track.localCatalogue->canonicalRecording.isEmpty()
            ? track.localCatalogue->canonicalRecording.toStdString()
            : track.localCatalogue->recording.toStdString();
        if (targetRec.empty()) return;
        const auto sources = core.recordingSources(targetRec);
        if (!sources) return;
        struct PublicChoice {
            QString listingId;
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
                if (route.status == ServiceRouteResult::Status::Routed && !route.uri.isEmpty()) {
                    const bool isPrimary = routing.primaryService(route.extensionId) == route.service;
                    choices.push_back({QString::fromStdString(candidateId), std::move(identity),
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
        if (!track.extensionListingId.isEmpty()) {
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
    const auto nativePath = track.path.toUtf8().toStdString();
    if (nativePath.empty()) return {};
    if (!track.localFile->adHoc) {
        if (const auto selected = core.ratingSelection(nativePath); selected && *selected) {
            const auto &held = **selected;
            if (held.file == track.localFile->id.toStdString() && !held.recording.empty()) {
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
        {track.localFile->id.toStdString(), track.localFile->placementVersion},
        [&](const LocalDirectoryFile &file) {
            if (scanWitnessMatchesPersisted(track.localFile->observed, file.observed) && !file.recording.empty())
                recording = std::string(file.recording);
        });
    return recording;
}

std::vector<QueueOccurrenceInput> queueInputs(const QVector<Track> &tracks, const CorePath &path,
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
        if (track.path.isEmpty()) continue;
        auto [body, privateHints] = queueOccurrenceParts(track);
        if (const auto id = links.value(track.queueOccurrenceId); !id.isEmpty())
            setMember(privateHints, "playlist_occurrence", stringValue(id.toStdString()));
        if (track.localFile && textMember(body, "recording").empty() && track.queueOccurrenceBody.isEmpty()) {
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
        inputs.push_back({track.queueOccurrenceId.toStdString(), std::move(occInput),
            hintMap && !hintMap->empty() ? encodeRecord(privateHints) : Bytes{}});
    }
    return inputs;
}

std::optional<PlaylistOccurrencePrivateMetadata> extensionOriginMetadata(const Track &track,
                                                                         bool includeMaskedSupplied = false)
{
    if (track.localFile || (!track.hasServiceSource() && track.extensionListingId.isEmpty()))
        return std::nullopt;
    PlaylistOccurrencePrivateMetadata meta;
    if (const auto ref = MediaRef::fromUri(track.path)) {
        meta.extensionId = ref->extensionId.toStdString();
        meta.mediaUri = track.path.toStdString();
    } else if (isExtensionMedia(track.path) || track.path.startsWith(QLatin1String("ext:"))) {
        meta.mediaUri = track.path.toStdString();
    }
    if (track.extensionListing) {
        if (!track.extensionListing->service.isEmpty())
            meta.service = track.extensionListing->service.toStdString();
        if (!track.extensionListing->key.isEmpty())
            meta.serviceKey = track.extensionListing->key.toStdString();
        if ((!meta.extensionId || meta.extensionId->empty()) && !track.extensionListing->ownerExtension.isEmpty())
            meta.extensionId = track.extensionListing->ownerExtension.toStdString();
    }
    if (includeMaskedSupplied) {
        const auto displayFields = track.persistedDisplayFields(Track::Destination::Private);
        if ((track.extensionAccountDisplayMask & Track::AccountDisplayTitle) != 0 && !displayFields.title.isEmpty())
            meta.suppliedTitle = displayFields.title.toStdString();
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
        if (track.path.isEmpty()) continue;
        const bool trackExplicitPublic = track.isPublicExtensionListing();
        const auto displayFields = track.persistedDisplayFields(Track::Destination::Private);
        auto body = object();
        auto display = object();
        setMember(display, "title", stringValue(displayFields.title.toStdString()));
        setMember(display, "artist", stringValue(displayFields.artistName.toStdString()));
        setMember(display, "album", stringValue(displayFields.albumTitle.toStdString()));
        setMember(display, "duration_ms", Value{static_cast<std::uint64_t>(std::max<qint64>(0, displayFields.durationMs))});
        setMember(body, "display", std::move(display));
        std::string recording = track.localCatalogue ? track.localCatalogue->recording.toStdString() : std::string{};
        std::string extensionListing = track.extensionListingId.toStdString();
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
            const auto id = track.localFile->id.toStdString();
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
        if (!track.queueOccurrenceBody.isEmpty()) {
            try {
                const auto occBody = decodeRecord(ByteView{
                    reinterpret_cast<const std::uint8_t *>(track.queueOccurrenceBody.constData()),
                    static_cast<std::size_t>(track.queueOccurrenceBody.size())});
                savedOccurrencePin = !textMember(occBody, "connection").empty();
            } catch (const CodecError &) {
            }
        }
        if ((!trackExplicitPublic || savedOccurrencePin) && validConnectionTypeId(track.extensionConnectionId)) {
            const auto id = track.extensionConnectionId.toStdString();
            if (isHeld(id, "connection")) setMember(body, "connection", stringValue(id));
        }
        inputs.push_back({encodeRecord(body), std::nullopt,
                          extensionOriginMetadata(track, /*includeMaskedSupplied=*/true),
                          provenanceFor ? provenanceFor(track) : std::nullopt});
    }
    return inputs;
}

QueueMetadata queueMetadata(const QJsonObject &snapshot)
{
    const int index = snapshot.value(QStringLiteral("index")).toInt(-1);
    const int next = index < 0 ? -1 : snapshot.value(QStringLiteral("playNextInsertIndex")).toInt(-1);
    return {{}, snapshot.value(QStringLiteral("name")).toString().toStdString(), index, next,
        normalizedQueueSourceKind(snapshot.value(QStringLiteral("sourceKind")).toString()).toStdString(),
        snapshot.value(QStringLiteral("sourcePlaylistCoreId")).toString().toStdString(),
        snapshot.value(QStringLiteral("sourceName")).toString().toStdString(), queueSnapshotSavedAt(snapshot),
        queueSnapshotIsRadio(snapshot) ? snapshot.value(QStringLiteral("id")).toString().toStdString() : std::string{}};
}

QVector<Track> snapshotTracks(const QJsonObject &snapshot)
{
    QVector<Track> tracks;
    for (const auto &entry : snapshot.value(QStringLiteral("tracks")).toArray()) {
        auto track = QueueSession::snapshotTrackFromJson(entry.toObject());
        if (!track.path.isEmpty()) tracks.push_back(std::move(track));
    }
    return tracks;
}

SourcePreferences sourcePreferences(const SettingsStore &state)
{
    SourcePreferences preferences;
    preferences.preferLocal = state.setting(QStringLiteral("playback.preferLocal")) == QStringLiteral("true");
    return preferences;
}


}

void QueueSession::hydrateListingIdentity(const CoreStore &core, const ServiceRoutingTable &routing, Track &track)
{
    if (!track.extensionListing && track.extensionListingError.isEmpty())
        readQueueListingIdentity(core, routing, track);
}

QueueSession::QueueSession(PlayerCore &player, Database &database, PlaylistDatabase &playlists,
                                       SettingsStore &state, QObject *parent, bool legacyPlaylists)
    : QObject(parent), m_player(player), m_database(database), m_playlists(playlists),
      m_legacyPlaylists(legacyPlaylists), m_state(state),
      m_saveTimer(new QTimer(this))
{
    m_saveTimer->setSingleShot(true);
    m_saveTimer->setInterval(500);
    connect(m_saveTimer, &QTimer::timeout, this, &QueueSession::saveQueueState);
    const auto alive = m_alive.token();
    m_nativeConns.push_back(m_player.queueChanged.connectScoped(alive, [this] { syncQueueIdentity(); }));
    m_nativeConns.push_back(m_player.queueReset.connectScoped(alive, [this] { syncQueueIdentity(); }));
    m_playlistSyncMode = m_state.setting(QStringLiteral("queue.playlistSyncMode")).trimmed() == QStringLiteral("live-mirror")
        ? PlaylistSyncMode::LiveMirror
        : PlaylistSyncMode::Staged;
    m_nativeConns.push_back(m_player.currentIndexChanged.connectScoped(alive, [this](int, bool) { scheduleQueueStateSave(); }));
    m_nativeConns.push_back(m_player.playNextRangeChanged.connectScoped(alive, [this]() { scheduleQueueStateSave(); }));
    m_nativeConns.push_back(m_player.queueTracksChanged.connectScoped(alive, [this](const QVector<int> &) { scheduleQueueStateSave(); }));
    m_nativeConns.push_back(m_player.queueChanged.connectScoped(alive, [this]() {
        if (!m_pendingEphemeralPaths.isEmpty()) {
            const auto &q = m_player.queue();
            for (const QString &path : m_pendingEphemeralPaths) {
                for (int i = static_cast<int>(q.size()) - 1; i >= 0; --i) {
                    if (q.at(i).path == path && !q.at(i).queueOccurrenceId.isEmpty()
                        && !m_ephemeralOccurrenceIds.contains(q.at(i).queueOccurrenceId)) {
                        m_ephemeralOccurrenceIds.insert(q.at(i).queueOccurrenceId);
                        break;
                    }
                }
            }
            m_pendingEphemeralPaths.clear();
        }
        if (!m_ephemeralOccurrenceIds.isEmpty() || !m_explicitEphemeralIds.isEmpty()) {
            QSet<QString> liveIds;
            for (const Track &t : m_player.queue()) {
                if (t.queueOccurrenceId.isEmpty()) continue;
                liveIds.insert(t.queueOccurrenceId);
                if (m_explicitEphemeralIds.contains(t.queueOccurrenceId)) {
                    m_ephemeralOccurrenceIds.insert(t.queueOccurrenceId);
                }
            }
            m_ephemeralOccurrenceIds.intersect(liveIds);
        }
    }));
    m_nativeConns.push_back(m_player.aboutToAddTracks.connectScoped(
        alive, [this](const QVector<Track> &tracks) { prepareQueueForTrackAddition(tracks); }));
    m_nativeConns.push_back(m_player.aboutToInjectLibraryTrack.connectScoped(
        alive, [this](const Track &track) { prepareQueueForLibraryInjection(track); }));
    m_nativeConns.push_back(m_player.radioActiveChanged.connectScoped(alive, [this](bool active) {
        if (active) markQueueAsSpontaneous();
    }));
}

QJsonObject QueueSession::snapshotTrackToJson(const Track &track, bool core, bool includeListingIdentity)
{
    auto json = trackToJson(track);
    if (core) {
        if (includeListingIdentity && track.extensionListing) {
            const auto &listing = *track.extensionListing;
            json.insert(QStringLiteral("listingIdentity"), QJsonObject{
                {QStringLiteral("service"), listing.service},
                {QStringLiteral("key"), listing.key},
                {QStringLiteral("ownerExtension"), listing.ownerExtension},
                {QStringLiteral("ownerAccount"), listing.ownerAccount},
                {QStringLiteral("instance"), listing.instance},
                {QStringLiteral("accountScoped"), listing.accountScoped},
            });
        }
        if (includeListingIdentity && !track.extensionListingError.isEmpty())
            json.insert(QStringLiteral("listingError"), track.extensionListingError);
        json.insert(QStringLiteral("occurrenceId"), track.queueOccurrenceId);
        json.insert(QStringLiteral("coreOccurrence"), QString::fromLatin1(occurrenceBytes(queueOccurrenceBody(track)).toBase64()));
        if (track.localCatalogue) {
            QJsonObject catalogue;
            if (!track.localCatalogue->recording.isEmpty())
                catalogue.insert(QStringLiteral("recording"), track.localCatalogue->recording);
            if (!track.localCatalogue->canonicalRecording.isEmpty())
                catalogue.insert(QStringLiteral("canonicalRecording"), track.localCatalogue->canonicalRecording);
            if (!track.localCatalogue->observedRecording.isEmpty())
                catalogue.insert(QStringLiteral("observedRecording"), track.localCatalogue->observedRecording);
            if (!catalogue.isEmpty()) json.insert(QStringLiteral("localCatalogue"), catalogue);
        }
        if (track.localFile && !track.localFile->id.isEmpty()) {
            QJsonObject file{
                {QStringLiteral("id"), track.localFile->id},
                {QStringLiteral("placementVersion"), QString::number(track.localFile->placementVersion)},
                {QStringLiteral("size"), QString::number(track.localFile->observed.signature.size)},
                {QStringLiteral("mtimeSeconds"), QString::number(track.localFile->observed.signature.mtimeSeconds)},
                {QStringLiteral("device"), QString::number(track.localFile->observed.device)},
                {QStringLiteral("inode"), QString::number(track.localFile->observed.inode)},
                {QStringLiteral("ctimeSeconds"), QString::number(track.localFile->observed.ctimeSeconds)},
                {QStringLiteral("ctimeNanoseconds"), track.localFile->observed.ctimeNanoseconds},
            };
            if (track.localFile->observed.signature.mtimeNanoseconds)
                file.insert(QStringLiteral("mtimeNanoseconds"), *track.localFile->observed.signature.mtimeNanoseconds);
            if (track.localFile->adHoc)
                file.insert(QStringLiteral("adHoc"), true);
            json.insert(QStringLiteral("localFile"), file);
        }
        if (track.mpdCatalogue)
            json.insert(QStringLiteral("mpdCatalogue"), true);
    }
    return json;
}

Track QueueSession::snapshotTrackFromJson(const QJsonObject &object)
{
    auto track = trackFromJson(object);
    if (const auto saved = object.value(QStringLiteral("savedExtensionConnectionId")); saved.isString())
        track.extensionConnectionId = saved.toString();
    const auto listing = object.value(QStringLiteral("listingIdentity")).toObject();
    if (!listing.isEmpty()) {
        track.extensionListing = TrackListingIdentity{
            .service = listing.value(QStringLiteral("service")).toString(),
            .key = listing.value(QStringLiteral("key")).toString(),
            .ownerExtension = listing.value(QStringLiteral("ownerExtension")).toString(),
            .ownerAccount = listing.value(QStringLiteral("ownerAccount")).toString(),
            .instance = listing.value(QStringLiteral("instance")).toString(),
            .accountScoped = listing.value(QStringLiteral("accountScoped")).toBool(),
        };
    }
    track.extensionListingError = object.value(QStringLiteral("listingError")).toString();
    track.queueOccurrenceId = object.value(QStringLiteral("occurrenceId")).toString();
    track.queueOccurrenceBody = QByteArray::fromBase64(object.value(QStringLiteral("coreOccurrence")).toString().toLatin1());
    if (const auto catalogueVal = object.value(QStringLiteral("localCatalogue")); catalogueVal.isObject()) {
        const auto catalogue = catalogueVal.toObject();
        LocalCatalogueIdentity identity;
        identity.recording = catalogue.value(QStringLiteral("recording")).toString();
        identity.canonicalRecording = catalogue.value(QStringLiteral("canonicalRecording")).toString();
        identity.observedRecording = catalogue.value(QStringLiteral("observedRecording")).toString();
        if (!identity.recording.isEmpty() || !identity.canonicalRecording.isEmpty()
            || !identity.observedRecording.isEmpty())
            track.localCatalogue = std::move(identity);
    }
    if (const auto fileVal = object.value(QStringLiteral("localFile")); fileVal.isObject()) {
        const auto file = fileVal.toObject();
        const QString id = file.value(QStringLiteral("id")).toString();
        if (!id.isEmpty()) {
            LocalFileIdentity identity;
            identity.id = id;
            identity.placementVersion = file.value(QStringLiteral("placementVersion")).toString().toLongLong();
            identity.observed.signature.size = file.value(QStringLiteral("size")).toString().toLongLong();
            identity.observed.signature.mtimeSeconds = file.value(QStringLiteral("mtimeSeconds")).toString().toLongLong();
            if (file.contains(QStringLiteral("mtimeNanoseconds")))
                identity.observed.signature.mtimeNanoseconds = file.value(QStringLiteral("mtimeNanoseconds")).toInt();
            identity.observed.device = file.value(QStringLiteral("device")).toString().toULongLong();
            identity.observed.inode = file.value(QStringLiteral("inode")).toString().toULongLong();
            identity.observed.ctimeSeconds = file.value(QStringLiteral("ctimeSeconds")).toString().toLongLong();
            identity.observed.ctimeNanoseconds = file.value(QStringLiteral("ctimeNanoseconds")).toInt();
            identity.adHoc = file.value(QStringLiteral("adHoc")).toBool(false);
            track.localFile = std::move(identity);
        }
    }
    track.mpdCatalogue = object.value(QStringLiteral("mpdCatalogue")).toBool(false);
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
            || (!m_coreSnapshots.isEmpty() && !hasCoreSavedQueues(m_coreSnapshots))) return;
        if (immediate) refreshCoreSnapshots();
        else scheduleCoreSnapshotRefresh();
    });
}

void QueueSession::serviceRoutingChanged()
{
    if (!m_core || !m_restored || !m_coreSnapshotsLoaded) return;
    if (!m_coreSnapshots.isEmpty() && !hasCoreSavedQueues(m_coreSnapshots)) return;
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

void QueueSession::stopRefreshing()
{
    m_refreshStopped = true;
    m_coreSnapshotRefreshPending = false;
    m_saveTimer->stop();
}

bool QueueSession::scheduleCoreSnapshotRefresh()
{
    if (m_refreshStopped || !m_core || !m_restored) return false;
    if (!m_coreSnapshotRefreshPending) {
        m_coreSnapshotRefreshPending = QMetaObject::invokeMethod(this, [this] {
            if (m_coreSnapshotRefreshPending) refreshCoreSnapshots();
        }, Qt::QueuedConnection);
    }
    return m_coreSnapshotRefreshPending;
}

void QueueSession::refreshCoreSnapshots()
{
    m_coreSnapshotRefreshPending = false;
    if (m_refreshStopped || !m_core) return;
    auto core = CoreStore::open(m_core->ratingCorePath());
    if (!core) {
        emit failed(QString::fromStdString(core.error().detail));
        return;
    }
    const auto docs = core->savedQueues();
    if (!docs) {
        emit failed(QString::fromStdString(docs.error().detail));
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
    QJsonArray saved, autoRing, radio;
    for (const auto &doc : *docs) {
        const auto &metadata = doc.metadata;
        const QString docId = QString::fromStdString(doc.id);
        const QByteArray fingerprint = snapshotOccurrencesFingerprint(doc.occurrences);
        QJsonArray tracks;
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
                tracks.append(snapshotTrackToJson(track, true, /*includeListingIdentity=*/true));
            }
        }
        anyExtensionTracks |= docHasExtensionTracks;
        nextCache.insert(docId, {fingerprint, tracks, docHasExtensionTracks});
        QJsonObject snapshot{{QStringLiteral("id"), docId},
            {QStringLiteral("key"), QString::fromStdString(metadata.key)},
            {QStringLiteral("name"), QString::fromStdString(metadata.name)},
            {QStringLiteral("savedAt"), static_cast<qint64>(metadata.savedAt)},
            {QStringLiteral("index"), static_cast<qint64>(metadata.currentIndex)},
            {QStringLiteral("playNextInsertIndex"), static_cast<qint64>(metadata.playNextIndex)},
            {QStringLiteral("sourceKind"), QString::fromStdString(metadata.sourceKind)},
            {QStringLiteral("sourcePlaylistCoreId"), QString::fromStdString(metadata.sourcePlaylist)},
            {QStringLiteral("sourceName"), QString::fromStdString(metadata.sourceName)},
            {QStringLiteral("tracks"), tracks}};
        if (doc.role == "radio") {
            snapshot.insert(QStringLiteral("source"), QStringLiteral("radio"));
            radio.append(snapshot);
        } else if (doc.role == "auto") {
            autoRing.append(snapshot);
        } else {
            saved.append(snapshot);
        }
    }
    m_hydratedSnapshots = std::move(nextCache);
    m_hydratedSnapshotRouting = routing;
    m_hydratedSnapshotHasExtensionTracks = anyExtensionTracks;
    m_coreSnapshotsLoaded = true;
    ++m_coreSnapshotRefreshCount;
    auto root = QJsonObject{{QStringLiteral("saved"), saved}, {QStringLiteral("backlog"), autoRing},
        {QStringLiteral("radioBacklog"), radio}};
    if (std::exchange(m_coreSnapshots, root) != root) emit snapshotsChanged();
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
        emit failed(QString::fromStdString(error.detail));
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
        for (const auto &track : m_player.queue()) present.insert(track.queueOccurrenceId);
        QVector<Track> tracks;
        QVector<std::pair<qsizetype, Track>> placements;
        for (const auto &row : outcome->committedQueueAppend) {
            auto track = queueOccurrenceTrack(decodeRecord(row.body),
                row.privateHints.empty() ? Value{} : decodeRecord(row.privateHints));
            if (track.path.isEmpty()) continue;
            if (present.contains(track.queueOccurrenceId)) {
                m_knownCoreOccurrences.insert(track.queueOccurrenceId);
                continue;
            }
            // A previously projected row missing from the live queue is a native removal.
            if (outcome->replayed && m_knownCoreOccurrences.contains(track.queueOccurrenceId)) continue;
            m_knownCoreOccurrences.insert(track.queueOccurrenceId);
            if (outcome->replayed) placements.append({static_cast<qsizetype>(row.place), std::move(track)});
            else tracks.append(std::move(track));
        }
        if (!tracks.isEmpty() || !placements.isEmpty()) {
            const auto routing = m_serviceRouting ? m_serviceRouting() : ServiceRoutingTable::empty();
            if (m_core) {
                if (const auto core = CoreStore::open(m_core->ratingCorePath())) {
                    for (Track &track : tracks) hydrateListingIdentity(*core, *routing, track);
                    for (auto &[place, track] : placements) hydrateListingIdentity(*core, *routing, track);
                }
            }
            if (m_extensionTrackHydrator) {
                if (!tracks.isEmpty()) m_extensionTrackHydrator(tracks);
                if (!placements.isEmpty()) {
                    QVector<Track> placedTracks;
                    placedTracks.reserve(placements.size());
                    for (const auto &[place, track] : placements) placedTracks.append(track);
                    m_extensionTrackHydrator(placedTracks);
                    for (qsizetype i = 0; i < placements.size() && i < placedTracks.size(); ++i)
                        placements[i].second = std::move(placedTracks[i]);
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
            if (!placements.isEmpty()) m_player.restoreEnqueuedTracks(placements);
            else if (playNext && m_player.queueIndex() >= 0) m_player.playTracksNext(tracks);
            else {
                const auto &queue = m_player.queue();
                int row = static_cast<int>(queue.size());
                while (row > m_player.queueIndex() + 1
                       && m_generatedIds.contains(queue.at(row - 1).queueOccurrenceId)) {
                    --row;
                }
                if (row == queue.size()) m_player.appendTracks(tracks);
                else {
                    // The writer appended at the physical tail. Persist the
                    // manual insertion ahead of recommendations as an edit.
                    m_deferredQueueSave = true;
                    m_player.insertTracksAt(row, tracks);
                }
            }
            if (playNext && hasObservedLink()) {
                QStringList detours;
                for (const auto &row : m_player.queue())
                    if (!present.contains(row.queueOccurrenceId)) detours.append(row.queueOccurrenceId);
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

void QueueSession::restoreEphemeralIds(const QJsonArray &ids, const QJsonArray &generated,
                                       const QString &autoplayRun, const QString &autoplayVia,
                                       const QJsonValue &generatedProvenance)
{
    const QString previousRun = m_autoplayRun;
    QSet<QString> live;
    for (const auto &track : m_player.queue()) {
        if (!track.queueOccurrenceId.isEmpty()) live.insert(track.queueOccurrenceId);
    }
    for (const auto &id : ids) {
        if (!id.isString()) continue;
        const auto occurrence = id.toString();
        if (!occurrence.isEmpty() && live.contains(occurrence)) {
            m_explicitEphemeralIds.insert(occurrence);
            m_ephemeralOccurrenceIds.insert(occurrence);
        }
    }
    for (const auto &id : generated) {
        if (!id.isString()) continue;
        const auto occurrence = id.toString();
        if (live.contains(occurrence) && m_explicitEphemeralIds.contains(occurrence)) {
            m_generatedIds.insert(occurrence);
        }
    }

    // Recompute provenance strictly for live generated rows.
    m_generatedProvenance.clear();
    const QString validatedTopRun = isValidEntryRunId(autoplayRun) ? autoplayRun : QString{};
    const QString validatedTopVia = isValidEntryVia(autoplayVia) ? autoplayVia : QString{};

    QString restoredRun;
    QString restoredVia;
    if (!generatedProvenance.isUndefined()) {
        if (generatedProvenance.isObject()) {
            const QJsonObject provObj = generatedProvenance.toObject();
            QString lastRun, lastVia, matchedTopVia;
            bool topRunMatched = false;
            for (const auto &track : m_player.queue()) {
                const QString &occ = track.queueOccurrenceId;
                if (occ.isEmpty() || !m_generatedIds.contains(occ)) continue;
                const QJsonValue entryVal = provObj.value(occ);
                if (!entryVal.isObject()) continue;
                const QJsonObject entry = entryVal.toObject();
                const QJsonValue viaVal = entry.value(QStringLiteral("via"));
                const QJsonValue runVal = entry.value(QStringLiteral("run"));
                const QString via = (viaVal.isString() && isValidEntryVia(viaVal.toString()))
                    ? viaVal.toString() : QString{};
                const QString run = (runVal.isString() && isValidEntryRunId(runVal.toString()))
                    ? runVal.toString() : QString{};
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
            return !track.queueOccurrenceId.isEmpty() && m_generatedIds.contains(track.queueOccurrenceId);
        });
        if (hasLiveGenerated) {
            const QString legacyVia = !validatedTopVia.isEmpty()
                ? validatedTopVia
                : (autoplayVia.isEmpty() ? QStringLiteral("autoplay") : QString{});
            if (!validatedTopRun.isEmpty() || !legacyVia.isEmpty()) {
                for (const auto &track : m_player.queue()) {
                    const QString &occ = track.queueOccurrenceId;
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
    if (m_autoplayRun != previousRun) emit autoplayRunChanged();
}

void QueueSession::writeGeneratedProvenance(QJsonObject &target, const QJsonArray &generated) const
{
    if (generated.isEmpty()) return;
    QJsonObject provenance;
    QString fallbackRun, fallbackVia, activeRunVia;
    bool activeRunLive = false;
    for (const QJsonValue &idVal : generated) {
        const QString occ = idVal.toString();
        if (occ.isEmpty()) continue;
        if (const auto it = m_generatedProvenance.constFind(occ); it != m_generatedProvenance.cend()) {
            const QString via = isValidEntryVia(it->first) ? it->first : QString{};
            const QString run = isValidEntryRunId(it->second) ? it->second : QString{};
            QJsonObject entry;
            if (!via.isEmpty()) entry.insert(QStringLiteral("via"), via);
            if (!run.isEmpty()) entry.insert(QStringLiteral("run"), run);
            if (!entry.isEmpty()) provenance.insert(occ, entry);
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
    if (!provenance.isEmpty()) {
        target.insert(QStringLiteral("generated_provenance"), provenance);
    }
    const QString topRun = (activeRunLive && isValidEntryRunId(m_autoplayRun))
        ? m_autoplayRun
        : fallbackRun;
    const QString topVia = activeRunLive
        ? (isValidEntryVia(m_autoplayVia) ? m_autoplayVia : activeRunVia)
        : fallbackVia;
    if (!topRun.isEmpty()) {
        target.insert(QStringLiteral("autoplay_run"), topRun);
        if (!topVia.isEmpty()) target.insert(QStringLiteral("autoplay_via"), topVia);
    }
}

void QueueSession::saveCoreEphemeralIds()
{
    if (m_explicitEphemeralIds.isEmpty() && m_generatedIds.isEmpty() && m_savedEphemeralJson.isEmpty()) return;
    QJsonArray ids, generated;
    for (const auto &track : m_player.queue()) {
        const QString &occ = track.queueOccurrenceId;
        if (occ.isEmpty()) continue;
        if (m_explicitEphemeralIds.contains(occ)) ids.append(occ);
        if (m_generatedIds.contains(occ)) generated.append(occ);
    }
    const auto key = QStringLiteral("queue.ephemeral");
    QJsonObject payload{{QStringLiteral("key"), m_queueId}, {QStringLiteral("ids"), ids},
                        {QStringLiteral("generated"), generated}};
    writeGeneratedProvenance(payload, generated);
    const auto encoded = ids.isEmpty() ? QString{} : QString::fromUtf8(QJsonDocument(payload).toJson(QJsonDocument::Compact));
    if (encoded == m_savedEphemeralJson) return;
    if (encoded.isEmpty() ? m_state.removeSetting(key) : m_state.setSetting(key, encoded)) {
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
    m_saveTimer->stop();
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
            if (root.libraryEnabled) enabled.push_back(cleanFsPath(root.path).toUtf8().toStdString());
    }
    if (m_coreSourceRoots == scope) return;
    m_coreSourceRoots = std::move(scope);
    m_hydratedSnapshots.clear();
    m_hydratedSnapshotRevision.reset();
    m_hydratedSnapshotRouting.reset();
    if (!m_player.queue().isEmpty()) m_player.prepareNext();
    if (m_core && m_restored && m_coreSnapshotsLoaded) refreshCoreSnapshots();
}

QString QueueSession::corePlaybackPath(const Track &track) const
{
    if (!m_core) return {};
    const auto occurrence = sourceOccurrence(track);
    if (!occurrence) {
        // A fresh file-explorer row can have a capture before it has a
        // catalogue association. Its exact placement still has a live witness.
        if (!track.queueOccurrenceBody.isEmpty() || !track.localFile) return {};
        const auto path = track.path.toUtf8().toStdString();
        if (!track.localFile->adHoc && m_coreSourceRoots && std::ranges::none_of(*m_coreSourceRoots, [&](const auto &root) {
                return path.starts_with(root == "/" ? root : root + '/');
            })) return {};
        auto core = CoreStore::open(m_core->ratingCorePath());
        if (!core) return {};
        QString selected;
        const auto checked = core->visitLocalFile(path,
            {track.localFile->id.toStdString(), track.localFile->placementVersion},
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
        return checked ? selected : QString{};
    }
    auto core = CoreStore::open(m_core->ratingCorePath());
    LegacySource::PlaybackWitnesses bridge(m_core->ratingCorePath());
    return core ? selectCoreFile(*core, bridge, m_core->sourceIndex(), m_coreSourceRoots, *occurrence,
        sourcePreferences(m_state)) : QString{};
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
    const auto addInt = [&hash](qint64 value) {
        hash.update(std::string_view(reinterpret_cast<const char *>(&value), sizeof(value)));
    };
    addString(m_queueId);
    addString(m_queueSourceKind);
    addInt(m_queueSourcePlaylistId);
    addString(m_queueSourceName);
    if (m_core) addString(m_queueSourcePlaylistCoreId);
    const QVector<Track> &queue = m_player.queue();
    addInt(queue.size());
    for (const Track &track : queue) {
        const auto display = track.persistedDisplayFields(Track::Destination::Private);
        if (track.extensionEntities) {
            const QByteArray entJson = QJsonDocument(trackEntitiesJson(*track.extensionEntities)).toJson(QJsonDocument::Compact);
            hash.update(std::string_view(entJson.constData(), static_cast<std::size_t>(entJson.size())));
        }
        addInt(track.extensionEntities.has_value());
        addString(track.queueOccurrenceId);
        const bool isGenerated = !track.queueOccurrenceId.isEmpty() && m_generatedIds.contains(track.queueOccurrenceId);
        addInt(isGenerated ? 1 : 0);
        if (isGenerated) {
            if (const auto it = m_generatedProvenance.constFind(track.queueOccurrenceId);
                it != m_generatedProvenance.cend()) {
                addString(isValidEntryVia(it->first) ? QStringView(it->first) : QStringView{});
                addString(isValidEntryRunId(it->second) ? QStringView(it->second) : QStringView{});
            } else {
                addString({});
                addString({});
            }
        }
        if (m_core) {
            addString(m_playlistLinks.value(track.queueOccurrenceId));
            addString(display.title);
            addString(display.artistName);
            addString(display.albumTitle);
            addInt(display.durationMs);
            addInt(static_cast<qint64>(track.extensionAccountDisplayMask));
            addString(track.extensionAccountDisplayExtension);
            addString(track.extensionAccountDisplayAccount);
            addString(track.extensionListingId);
            addString(track.extensionConnectionId);
            addString(track.localCatalogue ? track.localCatalogue->recording : QString{});
            addString(track.localFile ? track.localFile->id : QString{});
            addString(track.path);
            continue;
        }
        addString(track.path);
        addString(display.title);
        addString(display.artistName);
        addString(display.albumTitle);
        addInt(display.durationMs);
        addInt(static_cast<qint64>(track.extensionAccountDisplayMask));
        addString(track.extensionAccountDisplayExtension);
        addString(track.extensionAccountDisplayAccount);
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
            emit failed(QString::fromStdString(core.error().detail));
            return false;
        }
        const auto current = core->currentQueue();
        StartupTiming::mark("queue_snapshot_read", bool(current));
        if (!current) {
            emit failed(QString::fromStdString(current.error().detail));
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
            m_player.resetQueue(tracks, static_cast<int>(meta.currentIndex), static_cast<int>(meta.playNextIndex));
            restoreObservedQueue();
            m_savedEphemeralJson = m_state.setting(QStringLiteral("queue.ephemeral"));
            const auto detours = QJsonDocument::fromJson(m_savedEphemeralJson.toUtf8()).object();
            if (detours.value(QStringLiteral("key")).toString() == m_queueId) {
                restoreEphemeralIds(detours.value(QStringLiteral("ids")).toArray(),
                                    detours.value(QStringLiteral("generated")).toArray(),
                                    detours.value(QStringLiteral("autoplay_run")).toString(),
                                    detours.value(QStringLiteral("autoplay_via")).toString(),
                                    detours.value(QStringLiteral("generated_provenance")));
            }
            StartupTiming::mark("queue_model_inserted");
            if (m_extensionQueueRestored) m_extensionQueueRestored();
            for (const auto &track : m_player.queue()) m_knownCoreOccurrences.insert(track.queueOccurrenceId);
            m_saveTimer->stop();
            m_savedStructureFingerprint = currentQueueStructureFingerprint();
            m_coreCursor = std::pair{m_player.queueIndex(), m_player.playNextInsertIndex()};
        }
        m_restored = true;
        return true;
    }
    m_savedStructureFingerprint.clear();
    const QJsonObject root = QJsonDocument::fromJson(m_state.setting(QStringLiteral("queue.state")).toUtf8()).object();
    const QJsonArray trackValues = root.value(QStringLiteral("tracks")).toArray();
    StartupTiming::mark("queue_snapshot_read");
    QVector<Track> tracks;
    tracks.reserve(trackValues.size());
    QStringList localPaths;
    QVector<qsizetype> localRows;
    for (const QJsonValue &value : trackValues) {
        Track track = trackFromJson(value.toObject());
        track.queueOccurrenceId = value.toObject().value(QStringLiteral("occurrenceId")).toString();
        if (track.path.isEmpty()) continue;
        if (!track.hasServiceSource()) {
            localRows.append(tracks.size());
            localPaths.append(track.path);
        }
        tracks.append(std::move(track));
    }
    StartupTiming::mark("queue_rows_decoded");
    const auto refreshed = m_database.tracksForPaths(localPaths);
    for (qsizetype i = 0; i < refreshed.size(); ++i) {
        if (!refreshed[i].path.isEmpty()) {
            const auto occurrence = tracks[localRows[i]].queueOccurrenceId;
            tracks[localRows[i]] = refreshed[i];
            tracks[localRows[i]].queueOccurrenceId = occurrence;
        }
    }
    StartupTiming::mark("queue_local_metadata_read");
    if (m_extensionTrackHydrator) m_extensionTrackHydrator(tracks);

    StartupTiming::mark("queue_extension_metadata_read");

    // The cursor comes from `queue.cursor` when it belongs to this queue, else
    // from the cursor fields a structure document may carry. resetQueue() clamps
    // both fields to the loaded track count.
    const QString queueId = root.value(QStringLiteral("queueId")).toString();
    const QJsonObject cursor = QJsonDocument::fromJson(m_state.setting(QStringLiteral("queue.cursor")).toUtf8()).object();
    const bool cursorMatches = !queueId.isEmpty() && cursor.value(QStringLiteral("queueId")).toString() == queueId;
    const QJsonObject &cursorSource = cursorMatches ? cursor : root;
    const int savedIndex = cursorSource.value(QStringLiteral("index")).toInt(-1);
    m_queueId = queueId;
    m_queueSourceKind = normalizedQueueSourceKind(root.value(QStringLiteral("queueSourceKind")).toString(QStringLiteral("queue")));
    m_queueSourcePlaylistId = root.value(QStringLiteral("queueSourcePlaylistId")).toString().toLongLong();
    if (m_queueSourcePlaylistId <= 0) {
        m_queueSourcePlaylistId = static_cast<qint64>(root.value(QStringLiteral("queueSourcePlaylistId")).toDouble(0));
    }
    m_queueSourceName = root.value(QStringLiteral("queueSourceName")).toString();
    m_player.resetQueue(tracks, savedIndex,
                         cursorSource.value(QStringLiteral("playNextInsertIndex")).toInt(savedIndex + 1));
    restoreEphemeralIds(root.value(QStringLiteral("ephemeral")).toArray(),
                        root.value(QStringLiteral("generated")).toArray(),
                        root.value(QStringLiteral("autoplay_run")).toString(),
                        root.value(QStringLiteral("autoplay_via")).toString(),
                        root.value(QStringLiteral("generated_provenance")));
    restoreObservedQueue();
    StartupTiming::mark("queue_model_inserted");
    if (m_extensionQueueRestored) m_extensionQueueRestored();
    m_restored = true;
    return true;
}

void QueueSession::saveQueueState()
{
    m_saveTimer->stop();
    if (!m_restored) return;
    saveObservedQueue();
    if (m_core) {
        if (m_pendingExtensionEnqueues) {
            m_deferredQueueSave = true;
            return;
        }
        if (!m_coreCursor && !m_coreSaveFailed && m_player.queue().isEmpty()) return;
        ensureCurrentQueueIdentity();
        saveCoreQueueState();
        saveCoreEphemeralIds();
        return;
    }
    if (!m_player.queue().isEmpty()) {
        ensureCurrentQueueIdentity();
    }
    // The structure is written before the cursor: a crash between the two
    // leaves a cursor at most one save stale, and the load side clamps it.
    const QByteArray fingerprint = currentQueueStructureFingerprint();
    if (fingerprint != m_savedStructureFingerprint) {
        QJsonArray tracks, ephemeral, generated;
        for (const Track &track : m_player.queue()) {
            auto stored = trackToJson(track);
            stored.insert(QStringLiteral("occurrenceId"), track.queueOccurrenceId);
            if (!track.queueOccurrenceId.isEmpty() && m_generatedIds.contains(track.queueOccurrenceId)) {
                generated.append(track.queueOccurrenceId);
            }
            if (!track.queueOccurrenceId.isEmpty() && m_explicitEphemeralIds.contains(track.queueOccurrenceId)) {
                ephemeral.append(track.queueOccurrenceId);
            }
            tracks.append(stored);
        }
        QJsonObject root;
        if (!ephemeral.isEmpty()) root.insert(QStringLiteral("ephemeral"), ephemeral);
        if (!generated.isEmpty()) {
            root.insert(QStringLiteral("generated"), generated);
            writeGeneratedProvenance(root, generated);
        }
        root.insert(QStringLiteral("tracks"), tracks);
        root.insert(QStringLiteral("queueId"), m_queueId);
        root.insert(QStringLiteral("queueSourceKind"), m_queueSourceKind);
        root.insert(QStringLiteral("queueSourcePlaylistId"), QString::number(m_queueSourcePlaylistId));
        root.insert(QStringLiteral("queueSourceName"), m_queueSourceName);
        if (m_state.setSetting(QStringLiteral("queue.state"),
                                         QString::fromUtf8(QJsonDocument(root).toJson(QJsonDocument::Compact)))) {
            m_savedStructureFingerprint = fingerprint;
        }
    }

    QJsonObject cursor;
    cursor.insert(QStringLiteral("queueId"), m_queueId);
    cursor.insert(QStringLiteral("index"), m_player.queueIndex());
    cursor.insert(QStringLiteral("playNextInsertIndex"), m_player.playNextInsertIndex());
    m_state.setSetting(QStringLiteral("queue.cursor"), QString::fromUtf8(QJsonDocument(cursor).toJson(QJsonDocument::Compact)));
}

void QueueSession::scheduleQueueStateSave(bool immediate, int delayMs)
{
    if (immediate) {
        saveQueueState();
        return;
    }
    if (m_refreshStopped) return;
    const int targetMs = std::max(0, delayMs);
    if (!m_saveTimer->isActive() || m_saveTimer->remainingTime() > targetMs) {
        m_saveTimer->start(targetMs);
    }
}

QJsonObject QueueSession::queueSnapshotObject(const QString &name, const QString &source) const
{
    QJsonArray tracks;
    for (const Track &track : m_player.queue()) {
        tracks.append(snapshotTrackToJson(track, m_core != nullptr));
    }
    QJsonObject snapshot;
    snapshot.insert(QStringLiteral("id"), m_queueId);
    snapshot.insert(QStringLiteral("name"), name);
    snapshot.insert(QStringLiteral("savedAt"), nowEpochSecs());
    snapshot.insert(QStringLiteral("index"), m_player.queueIndex());
    snapshot.insert(QStringLiteral("playNextInsertIndex"), m_player.playNextInsertIndex());
    snapshot.insert(QStringLiteral("sourceKind"), m_queueSourceKind);
    snapshot.insert(QStringLiteral("sourcePlaylistId"), QString::number(m_queueSourcePlaylistId));
    snapshot.insert(QStringLiteral("sourceName"), m_queueSourceName);
    if (m_core) snapshot.insert(QStringLiteral("sourcePlaylistCoreId"), m_queueSourcePlaylistCoreId);
    const QString trimmedSource = source.trimmed();
    if (!trimmedSource.isEmpty()) {
        snapshot.insert(QStringLiteral("source"), trimmedSource);
    }
    snapshot.insert(QStringLiteral("tracks"), tracks);
    return snapshot;
}

QJsonObject QueueSession::loadQueueSnapshotsRoot() const
{
    if (!m_legacyPlaylists) {
        if (m_core && m_restored && (!m_coreSnapshotsLoaded || m_coreSnapshotRefreshPending)) {
            const_cast<QueueSession *>(this)->refreshCoreSnapshots();
        }
        return m_coreSnapshots;
    }
    return QJsonDocument::fromJson(m_state.setting(QStringLiteral("queue.snapshots")).toUtf8()).object();
}

void QueueSession::saveQueueSnapshotsRoot(const QJsonObject &root)
{
    if (!m_legacyPlaylists) return;
    m_state.setSetting(QStringLiteral("queue.snapshots"),
                        QString::fromUtf8(QJsonDocument(root).toJson(QJsonDocument::Compact)));
    emit snapshotsChanged();
}

QJsonObject QueueSession::queueSnapshotByKey(const QString &keyOrId) const
{
    if (keyOrId.isEmpty()) {
        return {};
    }
    const QJsonObject root = loadQueueSnapshotsRoot();
    for (const QJsonObject &snapshot : automaticQueueSnapshotsFromRoot(root)) {
        if (queueSnapshotKey(snapshot) == keyOrId || snapshot.value(QStringLiteral("id")).toString() == keyOrId
            || snapshot.value(QStringLiteral("key")).toString() == keyOrId) {
            return snapshot;
        }
    }
    for (const QJsonValue &value : root.value(QStringLiteral("saved")).toArray()) {
        const QJsonObject snapshot = value.toObject();
        if (queueSnapshotKey(snapshot) == keyOrId || snapshot.value(QStringLiteral("id")).toString() == keyOrId
            || snapshot.value(QStringLiteral("key")).toString() == keyOrId) {
            return snapshot;
        }
    }
    return {};
}

int QueueSession::savedQueueLimitSetting() const
{
    return savedQueueUnlimitedSetting() ? 0 : std::clamp(
        m_state.setting(QStringLiteral("queue.savedQueueLimit"), QString::number(kAutomaticSavedQueueLimit)).toInt(), 1, 10000);
}

int QueueSession::radioSavedQueueLimitSetting() const
{
    return radioSavedQueueUnlimitedSetting() ? 0 : std::clamp(
        m_state.setting(QStringLiteral("queue.radioSavedQueueLimit"), QString::number(kAutomaticSavedQueueLimit)).toInt(), 1, 10000);
}

bool QueueSession::savedQueueUnlimitedSetting() const
{
    const QString value = m_state.setting(QStringLiteral("queue.savedQueueUnlimited")).trimmed();
    return value == QStringLiteral("1") || value == QStringLiteral("true");
}

bool QueueSession::radioSavedQueueUnlimitedSetting() const
{
    const QString value = m_state.setting(QStringLiteral("queue.radioSavedQueueUnlimited")).trimmed();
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

QJsonObject QueueSession::captureCurrentQueueSnapshot(const QString &source)
{
    if (!currentQueueBacklogEligible()) {
        return {};
    }
    QJsonObject snapshot = queueSnapshotObject(QString(), source);
    if (snapshot.value(QStringLiteral("id")).toString().isEmpty()) {
        snapshot.insert(QStringLiteral("id"), newQueueIdentity());
    }
    return snapshot;
}

void QueueSession::pushQueueSnapshotToBacklog(const QJsonObject &snapshot)
{
    if (snapshot.isEmpty() || snapshot.value(QStringLiteral("tracks")).toArray().size() < 2) {
        return;
    }

    if (m_core) {
        const bool radio = queueSnapshotIsRadio(snapshot);
        const int limit = radio ? radioSavedQueueLimitSetting() : savedQueueLimitSetting();
        submitCore({newQueueIdentity().toStdString(),
            QueueCommand{PushQueueBacklog{queueMetadata(snapshot), queueInputs(snapshotTracks(snapshot), m_core->ratingCorePath()), radio, limit ? limit : -1}}, {}});
        return;
    }

    QJsonObject root = loadQueueSnapshotsRoot();
    const QString snapshotId = snapshot.value(QStringLiteral("id")).toString();
    QJsonArray backlog = queueBacklogFromRoot(root);
    QJsonArray radioBacklog = radioQueueBacklogFromRoot(root);
    const bool radioSnapshot = queueSnapshotIsRadio(snapshot);
    const int limit = radioSnapshot ? radioSavedQueueLimitSetting() : savedQueueLimitSetting();
    QJsonArray &targetBacklog = radioSnapshot ? radioBacklog : backlog;
    QJsonArray updatedBacklog;
    updatedBacklog.append(snapshot);
    for (const QJsonValue &value : targetBacklog) {
        const QJsonObject candidate = value.toObject();
        if (candidate.isEmpty() || (!snapshotId.isEmpty()
                                    && candidate.value(QStringLiteral("id")).toString() == snapshotId)) {
            continue;
        }
        updatedBacklog.append(candidate);
        if (limit > 0 && updatedBacklog.size() >= limit) {
            break;
        }
    }
    targetBacklog = updatedBacklog;
    root.remove(QStringLiteral("previous"));
    root.insert(QStringLiteral("backlog"), backlog);
    root.insert(QStringLiteral("radioBacklog"), radioBacklog);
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

int QueueSession::mergeSnapshot(const QJsonObject &snapshot, const QString &actorId)
{
    QVector<Track> tracks;
    if (m_core) {
        auto core = CoreStore::open(m_core->ratingCorePath());
        if (!core) return 0;
        const auto document = core->queueDocument(snapshot.value(QStringLiteral("id")).toString().toStdString());
        if (!document || !*document || (*document)->role == "current") return 0;
        LegacySource::PlaybackWitnesses bridge(m_core->ratingCorePath());
        const auto routing = m_serviceRouting ? m_serviceRouting() : ServiceRoutingTable::empty();
        tracks = hydrateQueueTracks(*core, bridge, m_core->sourceIndex(), m_coreSourceRoots,
            (*document)->occurrences, sourcePreferences(m_state), /*clearOccurrenceId=*/true, *routing);
    } else {
        for (const QJsonValue &value : snapshot.value(QStringLiteral("tracks")).toArray()) {
            Track track = trackFromJson(value.toObject());
            if (!track.path.isEmpty()) tracks.push_back(std::move(track));
        }
    }
    if (m_extensionTrackHydrator) m_extensionTrackHydrator(tracks);
    const auto before = m_player.queue().size();
    m_player.playTracksNext(tracks, actorId);
    if (m_extensionQueueRestored) m_extensionQueueRestored();
    return static_cast<int>(m_player.queue().size() - before);
}

QStringList QueueSession::enqueueEphemeral(QVector<Track> tracks, bool playNext, const QString &actorId)
{
    QStringList ids;
    ids.reserve(tracks.size());
    for (Track &track : tracks) {
        track.queueOccurrenceId = QString::fromStdString(muzaiten::musicdata::TypeId::mint("occurrence").format());
        m_explicitEphemeralIds.insert(track.queueOccurrenceId);
        m_ephemeralOccurrenceIds.insert(track.queueOccurrenceId);
        ids.push_back(track.queueOccurrenceId);
    }
    const bool wasSuppressed = std::exchange(m_suppressPlaylistMirror, true);
    if (playNext) {
        m_player.playTracksNext(tracks, actorId);
    } else {
        const auto &queue = m_player.queue();
        int row = static_cast<int>(queue.size());
        while (row > m_player.queueIndex() + 1
               && m_generatedIds.contains(queue.at(row - 1).queueOccurrenceId)) {
            --row;
        }
        if (row == queue.size()) m_player.appendTracks(tracks, actorId);
        else m_player.insertTracksAt(row, tracks, actorId);
    }
    m_suppressPlaylistMirror = wasSuppressed;
    ids.removeIf([this](const QString &id) {
        if (m_player.indexOfOccurrence(id) >= 0) return false;
        m_ephemeralOccurrenceIds.remove(id);
        m_explicitEphemeralIds.remove(id);
        return true;
    });
    return ids;
}

void QueueSession::restoreSnapshot(const QJsonObject &snapshot, const QString &snapshotKey, int playIndex)
{
    if (m_core) {
        auto core = CoreStore::open(m_core->ratingCorePath());
        if (!core) return;
        const auto key = snapshot.value(QStringLiteral("id")).toString().toStdString();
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
        m_player.resetQueue(restored, index, boundary);
        if (m_extensionQueueRestored) m_extensionQueueRestored();
        m_player.playAt(index, true, false, false);
        return;
    }

    QVector<Track> tracks;
    for (const QJsonValue &value : snapshot.value(QStringLiteral("tracks")).toArray()) {
        Track track = trackFromJson(value.toObject());
        if (!track.path.isEmpty()) {
            tracks.push_back(std::move(track));
        }
    }
    if (tracks.isEmpty()) {
        return;
    }
    if (m_extensionTrackHydrator) m_extensionTrackHydrator(tracks);
    pushCurrentQueueToBacklog(QString());
    QJsonObject root = loadQueueSnapshotsRoot();
    removeQueueSnapshotFromRoot(&root, snapshotKey);
    saveQueueSnapshotsRoot(root);
    setQueueIdentity(snapshot.value(QStringLiteral("id")).toString(),
                     snapshot.value(QStringLiteral("sourceKind")).toString(),
                     snapshot.value(QStringLiteral("sourcePlaylistId")).toVariant().toLongLong(),
                     snapshot.value(QStringLiteral("sourceName")).toString());
    const int index = std::clamp(playIndex, 0, static_cast<int>(tracks.size()) - 1);
    m_player.resetQueue(tracks, index);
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
            const auto id = snapshot.value(QStringLiteral("id")).toString();
            if (id.isEmpty() || seen.contains(id)) continue;
            seen.insert(id);
            command.keys.push_back(id.toStdString());
        }
        const int count = static_cast<int>(command.keys.size());
        return count && submitCore({newQueueIdentity().toStdString(), QueueCommand{std::move(command)}, {}}) ? count : 0;
    }
    QJsonObject root = loadQueueSnapshotsRoot();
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
    m_state.setSetting(QStringLiteral("queue.savedQueueLimit"), QString::number(regularLimit));
    m_state.setSetting(QStringLiteral("queue.radioSavedQueueLimit"), QString::number(radioLimit));
    m_state.setSetting(QStringLiteral("queue.savedQueueUnlimited"), regularUnlimited ? QStringLiteral("1") : QStringLiteral("0"));
    m_state.setSetting(QStringLiteral("queue.radioSavedQueueUnlimited"), radioUnlimited ? QStringLiteral("1") : QStringLiteral("0"));
    if (m_core) {
        submitCore({newQueueIdentity().toStdString(), QueueCommand{TrimQueueBacklogs{
            regularUnlimited ? -1 : regularLimit, radioUnlimited ? -1 : radioLimit}}, {}});
        return;
    }
    QJsonObject root = loadQueueSnapshotsRoot();
    QJsonArray backlog = queueBacklogFromRoot(root);
    QJsonArray radioBacklog = radioQueueBacklogFromRoot(root);
    trimQueueBacklog(&backlog, savedQueueLimitSetting());
    trimQueueBacklog(&radioBacklog, radioSavedQueueLimitSetting());
    root.remove(QStringLiteral("previous"));
    root.insert(QStringLiteral("backlog"), backlog);
    root.insert(QStringLiteral("radioBacklog"), radioBacklog);
    saveQueueSnapshotsRoot(root);
}

void QueueSession::saveCurrentQueueAs(const QString &name)
{
    if (name.isEmpty() || m_player.queue().isEmpty()) {
        return;
    }
    ensureCurrentQueueIdentity();
    QJsonObject snapshot = queueSnapshotObject(name);
    if (m_core) {
        submitCore({newQueueIdentity().toStdString(),
            QueueCommand{SaveNamedQueue{queueMetadata(snapshot), queueInputs(m_player.queue(), m_core->ratingCorePath(), {},
                [this](const Track &track) { return queueEntryProvenanceForTrack(track); })}}, {}});
        return;
    }
    snapshot.insert(QStringLiteral("id"), newQueueIdentity());
    QJsonObject root = loadQueueSnapshotsRoot();
    QJsonArray saved = root.value(QStringLiteral("saved")).toArray();
    bool replaced = false;
    for (qsizetype i = 0; i < saved.size(); ++i) {
        if (saved.at(i).toObject().value(QStringLiteral("name")).toString() == name) {
            saved.replace(i, snapshot);
            replaced = true;
            break;
        }
    }
    if (!replaced) {
        saved.append(snapshot);
    }
    root.insert(QStringLiteral("saved"), saved);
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
                if (!t.queueOccurrenceId.isEmpty()) liveIds.insert(t.queueOccurrenceId);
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
            ? m_player.queue()
            : QVector<Track>{};
        ++m_playlistRevision;
    }
    emit sourceChanged();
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
    emit sourceChanged();
}

void QueueSession::bumpPlaylistRevision()
{
    ++m_playlistRevision;
    emit playlistItemsChanged();
}

void QueueSession::setPlaylistSyncMode(PlaylistSyncMode mode)
{
    if (m_playlistSyncMode == mode) {
        return;
    }
    m_playlistSyncMode = mode;
    m_state.setSetting(QStringLiteral("queue.playlistSyncMode"),
                       mode == PlaylistSyncMode::LiveMirror ? QStringLiteral("live-mirror")
                                                            : QStringLiteral("staged"));
    emit sourceChanged();
}

QueuePlaylistDiffResult QueueSession::currentPlaylistDiff(bool includeEphemeral) const
{
    if (m_queueSourceKind != QStringLiteral("playlist")) {
        return {};
    }
    const int playNextBegin = m_player.queueIndex() >= 0 ? m_player.queueIndex() + 1 : -1;
    const int playNextEnd = m_player.playNextInsertIndex();
    return computeQueuePlaylistDiff(m_basePlaylistTracks,
                                    m_player.queue(),
                                    m_ephemeralOccurrenceIds,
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
            const auto linkedId = m_playlistLinks.isEmpty() ? track.queueOccurrenceId
                                                             : m_playlistLinks.value(track.queueOccurrenceId);
            if (!linkedId.isEmpty() && existingByOccId.contains(linkedId) && !usedIds.contains(linkedId)) {
                matched = existingByOccId.value(linkedId);
            } else if (m_playlistLinks.isEmpty()) {
                const auto display = track.persistedDisplayFields(Track::Destination::Private);
                const QString key = track.localCatalogue && !track.localCatalogue->recording.isEmpty()
                    ? QStringLiteral("rec:") + track.localCatalogue->recording
                    : QStringLiteral("meta:") + display.title + QLatin1Char('|') + display.artistName;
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
                    const QString boundKey = track.localFile
                        ? track.localFile->id
                        : track.extensionListingId;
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
                    const std::string wantTitle = displayFields.title.toStdString();
                    const std::string wantArtist = displayFields.artistName.toStdString();
                    const std::string wantAlbum = displayFields.albumTitle.toStdString();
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
                    const std::string wantRec = track.localCatalogue ? track.localCatalogue->recording.toStdString() : std::string{};
                    const bool recChanged = textMember(existingBody, "recording").empty()
                        && !wantRec.empty() && isHeld(wantRec, "recording");
                    const std::string wantBound = track.localFile
                        ? track.localFile->id.toStdString()
                        : track.extensionListingId.toStdString();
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
                            && (track.hasServiceSource() || !track.extensionListingId.isEmpty());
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
                if (!id.isEmpty()) links.insert(id, QString::fromStdString(finalOrder[i]));
            }
            setPlaylistLinks(std::move(links));
            if (!finalOrder.empty()) {
                submitCore({newQueueIdentity().toStdString(),
                            PlaylistCommand{ReorderPlaylistOccurrences{playlistCore, std::move(finalOrder)}}, {}});
            }
            m_basePlaylistTracks = targetTracks;
            ++m_playlistRevision;
            emit sourceChanged();
            emit playlistItemsChanged();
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
    const QVector<PlaylistItem> currentItems = m_playlists.items(m_queueSourcePlaylistId);
    QHash<QString, QVector<qint64>> idsByPath;
    QHash<qint64, PlaylistItem> itemById;
    QSet<qint64> allCurrentIds;
    for (const PlaylistItem &item : currentItems) {
        allCurrentIds.insert(item.id);
        idsByPath[item.trackPath].push_back(item.id);
        itemById.insert(item.id, item);
    }
    QHash<QString, int> cursorByPath;
    QSet<qint64> keptIds;
    PlaylistLinks links;
    QVector<qint64> desiredIds;
    desiredIds.reserve(targetTracks.size());
    for (const Track &track : targetTracks) {
        if (track.path.isEmpty()) continue;
        qint64 itemId = m_playlistLinks.value(track.queueOccurrenceId).toLongLong();
        if (!allCurrentIds.contains(itemId) || keptIds.contains(itemId)) itemId = 0;
        const auto it = idsByPath.constFind(track.path);
        if (m_playlistLinks.isEmpty() && it != idsByPath.cend()) {
            int &cursor = cursorByPath[track.path];
            if (cursor < it.value().size()) {
                itemId = it.value().at(cursor++);
            }
        }
        const auto display = track.persistedDisplayFields(Track::Destination::Private);
        const bool isExtTrack = !track.localFile && (track.hasServiceSource() || !track.extensionListingId.isEmpty());
        if (itemId <= 0) {
            PlaylistItem item;
            item.trackPath = track.path;
            item.titleSnapshot = display.title.isEmpty() ? track.filename : display.title;
            item.artistSnapshot = display.artistName.isEmpty() ? display.albumArtistName : display.artistName;
            item.albumSnapshot = display.albumTitle;
            item.durationMs = display.durationMs;
            item.status = track.missing ? PlaylistItemStatus::Missing : PlaylistItemStatus::Matched;
            item.effectiveRating0To100 = track.effectiveRating0To100;
            itemId = m_playlists.addItem(m_queueSourcePlaylistId, item);
            if (itemId <= 0) return false;
            if (isExtTrack) {
                ExtensionSuppliedDisplay supplied;
                if ((track.extensionAccountDisplayMask & Track::AccountDisplayTitle) != 0 && !display.title.isEmpty())
                    supplied.title = display.title;
                if ((track.extensionAccountDisplayMask & Track::AccountDisplayDuration) != 0 && display.durationMs > 0)
                    supplied.durationMs = display.durationMs;
                if (supplied.title || supplied.durationMs)
                    m_legacyExtensionSuppliedDisplay.insert(itemId, supplied);
            }
        } else if (const auto existingIt = itemById.constFind(itemId); existingIt != itemById.cend()) {
            const auto prevIt = m_legacyExtensionSuppliedDisplay.constFind(itemId);
            const ExtensionSuppliedDisplay *prev = prevIt != m_legacyExtensionSuppliedDisplay.cend() ? &prevIt.value() : nullptr;
            const auto canFillText = [](const QString &stored, const QString &incoming,
                                        const std::optional<QString> &prevSupplied) {
                if (incoming.isEmpty() || stored == incoming) return false;
                return stored.isEmpty() || (prevSupplied && stored == *prevSupplied);
            };
            const auto canFillDuration = [](qint64 stored, qint64 incoming,
                                            const std::optional<qint64> &prevSupplied) {
                if (incoming <= 0 || stored == incoming) return false;
                return stored <= 0 || (prevSupplied && *prevSupplied > 0 && stored == *prevSupplied);
            };
            PlaylistItem updated = existingIt.value();
            const QString desiredArtist = display.artistName.isEmpty() ? display.albumArtistName : display.artistName;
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
        if (!track.queueOccurrenceId.isEmpty()) links.insert(track.queueOccurrenceId, QString::number(itemId));
        keptIds.insert(itemId);
        desiredIds.push_back(itemId);
    }
    for (qint64 id : allCurrentIds) {
        if (!keptIds.contains(id)) {
            if (!m_playlists.removeItem(id)) return false;
            m_legacyExtensionSuppliedDisplay.remove(id);
        }
    }
    if (!desiredIds.isEmpty() && !m_playlists.reorderItems(m_queueSourcePlaylistId, desiredIds)) {
        return false;
    }
    if (!m_playlistLinks.isEmpty()) setPlaylistLinks(std::move(links));
    m_basePlaylistTracks = targetTracks;
    ++m_playlistRevision;
    emit sourceChanged();
    emit playlistItemsChanged();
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
    const qint64 playlistId = m_playlists.createPlaylist(trimmed);
    if (playlistId <= 0) {
        return false;
    }
    for (const Track &track : tracks) {
        if (track.path.isEmpty()) continue;
        const auto display = track.persistedDisplayFields(Track::Destination::Private);
        PlaylistItem item;
        item.trackPath = track.path;
        item.titleSnapshot = display.title.isEmpty() ? track.filename : display.title;
        item.artistSnapshot = display.artistName.isEmpty() ? display.albumArtistName : display.artistName;
        item.albumSnapshot = display.albumTitle;
        item.durationMs = display.durationMs;
        item.status = track.missing ? PlaylistItemStatus::Missing : PlaylistItemStatus::Matched;
        item.effectiveRating0To100 = track.effectiveRating0To100;
        m_playlists.addItem(playlistId, item);
    }
    emit playlistItemsChanged();
    return true;
}

void QueueSession::resetQueueToBasePlaylist()
{
    if (m_queueSourceKind != QStringLiteral("playlist")) {
        return;
    }
    const QString currentOccId = m_player.currentOccurrenceId();
    int restoredIndex = -1;
    if (!currentOccId.isEmpty()) {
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
    m_player.resetQueue(m_basePlaylistTracks, restoredIndex, -1,
                        PlayerCore::QueueResetIntent::DerivedEdit, {}, /*recordUndo=*/true);
    m_player.prepareNext();
    emit sourceChanged();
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
    const QString currentOccId = m_player.currentOccurrenceId();
    int restoredIndex = -1;
    if (!currentOccId.isEmpty()) {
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
    m_player.resetQueue(m_basePlaylistTracks, restoredIndex, -1,
                        PlayerCore::QueueResetIntent::DerivedEdit, actorId, /*recordUndo=*/true);
    m_player.prepareNext();
    emit sourceChanged();
    scheduleQueueStateSave();
    return PreconditionStatus::Ok;
}

void QueueSession::syncQueueIdentity()
{
    if (m_player.queue().isEmpty() && !hasObservedLink()) {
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
                for (const auto &row : m_player.queue()) before.insert(row.queueOccurrenceId);
                auto added = std::make_shared<QStringList>();
                auto singleShot = std::make_shared<muzaiten::native::ScopedConnection>();
                *singleShot = m_player.queueChanged.connectScoped(m_alive.token(), [this, singleShot, before, added] {
                    singleShot->disconnect();
                    for (const auto &row : m_player.queue())
                        if (!before.contains(row.queueOccurrenceId)) added->append(row.queueOccurrenceId);
                });
                const auto admitted = m_core->submit(m_alive.token(),
                    {newQueueIdentity().toStdString(), PlaylistCommand{std::move(append)}, {}},
                    [this, added, queue = m_queueId](CoreResult<CoreCommandOutcome> result) {
                        if (!result) { emit failed(QString::fromStdString(result.error().detail)); return; }
                        if (queue != m_queueId || result->occurrenceIds.size() != static_cast<std::size_t>(added->size())) return;
                        for (qsizetype i = 0; i < added->size(); ++i)
                            m_playlistLinks.insert(added->at(i), QString::fromStdString(result->occurrenceIds[i]));
                        bumpPlaylistRevision();
                        scheduleQueueStateSave();
                    });
                if (!admitted) emit failed(QString::fromStdString(admitted.error().detail));
                m_basePlaylistTracks += tracks;
                emit sourceChanged();
            }
            return;
        }
        if (!m_legacyPlaylists || m_suppressPlaylistMirror || m_queueSourcePlaylistId <= 0
            || std::ranges::any_of(tracks, [](const Track &track) { return track.localFile || track.localCatalogue; })) return;
        QSet<QString> existingPaths;
        for (const PlaylistItem &item : m_playlists.items(m_queueSourcePlaylistId)) {
            if (!item.trackPath.isEmpty()) existingPaths.insert(item.trackPath);
        }
        QVector<Track> mirrored;
        bool changed = false;
        for (const Track &track : tracks) {
            if (track.path.isEmpty() || existingPaths.contains(track.path)) continue;
            const auto display = track.persistedDisplayFields(Track::Destination::Private);
            PlaylistItem item;
            item.trackPath = track.path;
            item.titleSnapshot = display.title.isEmpty() ? track.filename : display.title;
            item.artistSnapshot = display.artistName.isEmpty() ? display.albumArtistName : display.artistName;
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
            emit sourceChanged();
            emit playlistItemsChanged();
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
    if (track.path.isEmpty()) return;
    if (m_queueSourceKind == QStringLiteral("playlist") || hasObservedLink()) {
        if (!track.queueOccurrenceId.isEmpty()) {
            m_ephemeralOccurrenceIds.insert(track.queueOccurrenceId);
        } else {
            m_pendingEphemeralPaths.push_back(track.path);
        }
        return;
    }
    if (m_queueSourceKind == QStringLiteral("album")) {
        markQueueAsSpontaneous();
    } else {
        ensureCurrentQueueIdentity();
    }
}

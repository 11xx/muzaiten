#include "extensions/ExtensionLibrary.h"

#include "core/MediaRef.h"
#include "musicdata/CodecError.h"
#include "musicdata/ReaderRules.h"
#include "musicdata/TransformRecords.h"
#include "musicdata/TypeId.h"
#include "native/Crypto.h"

#include <QJsonArray>
#include <QJsonDocument>
#include <QSet>

#include <algorithm>
#include <cmath>
#include <limits>

using namespace Qt::StringLiterals;

namespace ExtensionLibrary {
namespace {

using namespace muzaiten::domain;
using namespace muzaiten::musicdata;

bool hasUnsafeCharacters(const QString &text)
{
    for (QChar ch : text) {
        if (ch == QChar::Null || (ch.unicode() < 0x20 && ch != u'\t')) return true;
    }
    return false;
}

bool containsUrl(const QString &text)
{
    return text.contains(u"://"_s, Qt::CaseInsensitive);
}

bool validPlainText(const QString &text, qsizetype maxLen = 512, bool allowEmpty = true)
{
    if (text.isEmpty()) return allowEmpty;
    return text.size() <= maxLen && !hasUnsafeCharacters(text) && !containsUrl(text);
}

bool isSecretFieldName(const QString &name)
{
    const QString lower = name.toLower();
    return lower == u"url"_s || lower == u"uri"_s || lower == u"token"_s
        || lower == u"access_token"_s || lower == u"refresh_token"_s
        || lower == u"credentials"_s || lower == u"authorization"_s
        || lower == u"password"_s || lower == u"secret"_s
        || lower == u"lease"_s || lower == u"lease_id"_s;
}

bool validTypeId(const QString &text, std::string_view expectedPrefix)
{
    if (text.isEmpty() || text.size() > 128) return false;
    try {
        const auto parsed = TypeId::parse(text.toStdString());
        return parsed.prefix == expectedPrefix;
    } catch (const CodecError &) {
        return false;
    }
}

bool validHex64(const QString &text)
{
    if (text.size() != 64) return false;
    for (QChar ch : text) {
        const ushort u = ch.unicode();
        if (!((u >= '0' && u <= '9') || (u >= 'a' && u <= 'f'))) return false;
    }
    return true;
}

bool readNonNegativeInt(const QJsonValue &value, qint64 &out, qint64 maxVal = std::numeric_limits<qint64>::max())
{
    if (!value.isDouble()) return false;
    const double d = value.toDouble();
    if (!std::isfinite(d) || std::floor(d) != d || d < 0 || d > 9007199254740991.0) return false;
    const auto integer = static_cast<qint64>(d);
    if (integer > maxVal) return false;
    out = integer;
    return true;
}

std::expected<Value, QString> jsonToCbor(const QJsonValue &input, int depth = 0)
{
    if (depth > 8) return std::unexpected(u"invalid_library_request"_s);
    switch (input.type()) {
    case QJsonValue::Null:
    case QJsonValue::Undefined:
        return Value{};
    case QJsonValue::Bool:
        return Value{input.toBool()};
    case QJsonValue::Double: {
        const double d = input.toDouble();
        if (!std::isfinite(d)) return std::unexpected(u"invalid_library_request"_s);
        if (std::floor(d) == d && d >= -9007199254740991.0 && d <= 9007199254740991.0) {
            const auto i = static_cast<qint64>(d);
            if (i >= 0) return Value{static_cast<std::uint64_t>(i)};
            return Value{Negative{static_cast<std::uint64_t>(-(i + 1))}};
        }
        return stringValue(QString::number(d, 'g', 17).toStdString());
    }
    case QJsonValue::String: {
        const QString s = input.toString();
        if (!validPlainText(s, 2048, true)) return std::unexpected(u"invalid_library_request"_s);
        return stringValue(s.toStdString());
    }
    case QJsonValue::Array: {
        Value::Array array;
        const auto source = input.toArray();
        if (source.size() > 128) return std::unexpected(u"invalid_library_request"_s);
        array.reserve(static_cast<std::size_t>(source.size()));
        for (const auto &item : source) {
            auto converted = jsonToCbor(item, depth + 1);
            if (!converted) return std::unexpected(converted.error());
            array.push_back(std::move(*converted));
        }
        return Value{std::move(array)};
    }
    case QJsonValue::Object: {
        auto map = object();
        const auto obj = input.toObject();
        if (obj.size() > 64) return std::unexpected(u"invalid_library_request"_s);
        for (auto it = obj.constBegin(); it != obj.constEnd(); ++it) {
            if (!validPlainText(it.key(), 128, false) || isSecretFieldName(it.key()))
                return std::unexpected(u"invalid_library_request"_s);
            auto converted = jsonToCbor(it.value(), depth + 1);
            if (!converted) return std::unexpected(converted.error());
            setMember(map, it.key().toStdString(), std::move(*converted));
        }
        return map;
    }
    }
    return std::unexpected(u"invalid_library_request"_s);
}

QString personalStateName(PersonalState state)
{
    switch (state) {
    case PersonalState::Unobserved: return u"unobserved"_s;
    case PersonalState::Set: return u"set"_s;
    case PersonalState::Cleared: return u"cleared"_s;
    case PersonalState::Erased: return u"erased"_s;
    case PersonalState::Withheld: return u"withheld"_s;
    }
    return u"unobserved"_s;
}

QString coreText(const Value *body, std::string_view field)
{
    const auto view = text(member(body, field));
    return QString::fromUtf8(view.data(), static_cast<qsizetype>(view.size()));
}

CoreResult<bool> ownsListingForAccount(const CoreStore &core, const QString &extensionId,
                                       const QString &connectionId, const QSet<QString> &allowedConnections,
                                       std::span<const std::string> allowedServices,
                                       const QString &listing)
{
    const auto ext = extensionId.toStdString();
    const auto lst = listing.toStdString();
    if (allowedConnections.isEmpty())
        return core.ownsListing(ext, connectionId.toStdString(), lst, allowedServices);
    if (!connectionId.isEmpty()) {
        const auto direct = core.ownsListing(ext, connectionId.toStdString(), lst, allowedServices);
        if (!direct || *direct) return direct;
    }
    for (const auto &candidate : allowedConnections) {
        if (candidate == connectionId) continue;
        const auto owned = core.ownsListing(ext, candidate.toStdString(), lst, allowedServices);
        if (!owned || *owned) return owned;
    }
    return false;
}

CoreResult<std::optional<std::string>> listingForResolvedSubjectForAccount(
    const CoreStore &core, const QString &extensionId, const QString &connectionId,
    const QSet<QString> &allowedConnections, std::span<const std::string> allowedServices,
    const std::string &subjectId, const CoreViewOptions &options)
{
    const auto ext = extensionId.toStdString();
    if (allowedConnections.isEmpty())
        return core.listingForResolvedSubject(ext, connectionId.toStdString(), subjectId, options, allowedServices);
    if (!connectionId.isEmpty()) {
        const auto direct = core.listingForResolvedSubject(
            ext, connectionId.toStdString(), subjectId, options, allowedServices);
        if (!direct || direct->has_value()) return direct;
    }
    for (const auto &candidate : allowedConnections) {
        if (candidate == connectionId) continue;
        const auto found = core.listingForResolvedSubject(
            ext, candidate.toStdString(), subjectId, options, allowedServices);
        if (!found || found->has_value()) return found;
    }
    return std::optional<std::string>{};
}

CoreResult<std::vector<std::string>> listingResolvedSubjectsForAccount(
    const CoreStore &core, const QString &extensionId, const QString &connectionId,
    const QSet<QString> &allowedConnections, std::span<const std::string> allowedServices,
    const std::string &listingId, const CoreViewOptions &options)
{
    const auto ext = extensionId.toStdString();
    if (allowedConnections.isEmpty())
        return core.listingResolvedSubjects(ext, connectionId.toStdString(), listingId, options, allowedServices);
    if (!connectionId.isEmpty()) {
        const auto direct = core.listingResolvedSubjects(
            ext, connectionId.toStdString(), listingId, options, allowedServices);
        if (!direct || !direct->empty()) return direct;
    }
    for (const auto &candidate : allowedConnections) {
        if (candidate == connectionId) continue;
        const auto found = core.listingResolvedSubjects(
            ext, candidate.toStdString(), listingId, options, allowedServices);
        if (!found || !found->empty()) return found;
    }
    return std::vector<std::string>{};
}

CoreResult<bool> ownsOccurrence(const QString &extensionId, const QString &connectionId,
                                const QSet<QString> &allowedConnections,
                                std::span<const std::string> allowedServices,
                                const QString &rowExtension,
                                const QString &rowConnection, const QString &listing, const CoreStore &core)
{
    const auto connMatches = [&](const QString &candidate) {
        if (candidate.isEmpty()) return connectionId.isEmpty();
        return candidate == connectionId || allowedConnections.contains(candidate);
    };
    if (!rowExtension.isEmpty() && rowExtension != extensionId) return false;
    if (!rowConnection.isEmpty() && !connMatches(rowConnection)) return false;
    if (!listing.isEmpty())
        return ownsListingForAccount(core, extensionId, connectionId, allowedConnections, allowedServices, listing);
    return rowExtension == extensionId && connMatches(rowConnection);
}

CoreResult<QJsonObject> occurrenceJsonFromCore(const CorePlaylistOccurrence &row, const QString &extensionId,
                                   const QString &connectionId, const QSet<QString> &allowedConnections,
                                   std::span<const std::string> allowedServices,
                                   const ServiceRoutingTable *routing,
                                   const CoreStore &core,
                                   const CoreViewOptions &viewOptions,
                                   const PublicMetadataCacheLookup &publicCacheLookup)
{
    const Value &body = row.body;
    const Value *qFields = member(member(member(body, "extensions"), "org.muzaiten"), "queue");
    const Value *qHints = get<Value::Map>(&row.privateHints) ? &row.privateHints : nullptr;
    const auto hintText = [&](std::string_view key) {
        if (const auto value = coreText(qHints, key); !value.isEmpty()) return value;
        return coreText(qFields, key);
    };
    const auto hintUint = [&](std::string_view key) -> const std::uint64_t * {
        if (const auto *n = get<std::uint64_t>(member(qHints, key))) return n;
        return get<std::uint64_t>(member(qFields, key));
    };
    const QString id = coreText(&body, "id");
    const QString recording = coreText(&body, "recording");
    const QString boundTo = coreText(&body, "bound_to");
    const QString extField = hintText("extension");
    const QString nativeConn = coreText(&body, "connection");
    const QString connField = !nativeConn.isEmpty() ? nativeConn : hintText("extension_connection");
    const QString mediaUri = hintText("media_uri");
    const QString listingField = hintText("extension_listing");
    const QString effectiveListing = boundTo.startsWith(u"listing_"_s) ? boundTo : listingField;
    if (!hintText("local_hint").isEmpty()
        || (!listingField.isEmpty() && listingField != effectiveListing)) return {};
    const auto ref = MediaRef::fromUri(mediaUri);
    if (!mediaUri.isEmpty() && (!ref || ref->extensionId != extensionId)) return {};
    const auto owned = ownsOccurrence(extensionId, connectionId, allowedConnections, allowedServices,
        extField.isEmpty() && ref ? ref->extensionId : extField,
        connField, effectiveListing, core);
    if (!owned) return std::unexpected(owned.error());
    if (!*owned) return {};
    QString itemId = ref ? ref->item : QString{};
    if (itemId.isEmpty() && !effectiveListing.isEmpty()) {
        if (const auto held = core.find(effectiveListing.toStdString()); held && *held) {
            try {
                const auto listingBody = decodeRecord((*held)->body);
                itemId = coreText(&listingBody, "key");
            } catch (const CodecError &) {
            }
        }
    }

    const Value *display = member(body, "display");
    const auto *durationPtr = get<std::uint64_t>(member(display, "duration_ms"));
    Track displayTrack;
    displayTrack.path = !mediaUri.isEmpty()
        ? mediaUri
        : (!itemId.isEmpty() ? MediaRef{extField.isEmpty() ? extensionId : extField, itemId}.toUri() : QString{});
    displayTrack.title = coreText(display, "title");
    displayTrack.artistName = coreText(display, "artist");
    displayTrack.albumTitle = coreText(display, "album");
    if (durationPtr) displayTrack.durationMs = static_cast<qint64>(*durationPtr);
    displayTrack.extensionListingId = effectiveListing;
    displayTrack.extensionConnectionId = connField;
    if (!recording.isEmpty()) {
        displayTrack.localCatalogue.emplace();
        displayTrack.localCatalogue->recording = recording;
    }
    if (const auto *maskPtr = hintUint("account_display_mask"); maskPtr && *maskPtr != 0) {
        displayTrack.extensionAccountDisplayMask = static_cast<quint32>(*maskPtr);
        displayTrack.extensionAccountDisplayExtension = hintText("account_display_extension");
        displayTrack.extensionAccountDisplayAccount = hintText("account_display_account");
    }
    const auto safeDisplay = extensionFacingDisplayFields(
        displayTrack, extensionId, connectionId, allowedConnections,
        &core, routing, publicCacheLookup, &viewOptions);
    QJsonObject entry{
        {u"occurrence"_s, id},
        {u"position"_s, static_cast<qint64>(row.place)},
        {u"title"_s, safeDisplay.title},
        {u"artist"_s, safeDisplay.artistName},
        {u"album"_s, safeDisplay.albumTitle},
    };
    if (durationPtr || safeDisplay.durationMs > 0)
        entry.insert(u"duration_ms"_s, safeDisplay.durationMs);
    if (!recording.isEmpty()) entry.insert(u"recording"_s, recording);
    if (!effectiveListing.isEmpty()) entry.insert(u"listing"_s, effectiveListing);
    if (!itemId.isEmpty()) entry.insert(u"item"_s, itemId);
    const QString attribution = hintText("source_attribution");
    if (!attribution.isEmpty()) entry.insert(u"source_attribution"_s, attribution);
    const QString artworkRef = hintText("artwork_ref");
    if (!artworkRef.isEmpty()) {
        QJsonObject art{{u"ref"_s, artworkRef}};
        const QString sha = hintText("artwork_sha256");
        if (!sha.isEmpty()) art.insert(u"sha256"_s, sha);
        if (const auto *w = hintUint("artwork_width"); w && *w > 0)
            art.insert(u"width"_s, static_cast<qint64>(*w));
        if (const auto *h = hintUint("artwork_height"); h && *h > 0)
            art.insert(u"height"_s, static_cast<qint64>(*h));
        entry.insert(u"artwork"_s, art);
    }
    return entry;
}

CoreResult<QJsonObject> occurrenceJsonFromTrack(const Track &track, qsizetype position, const QString &extensionId,
                                    const QString &connectionId, const QSet<QString> &allowedConnections,
                                    std::span<const std::string> allowedServices,
                                    const ServiceRoutingTable *routing, const CoreStore &core,
                                    const CoreViewOptions &viewOptions,
                                    const PublicMetadataCacheLookup &publicCacheLookup)
{
    std::optional<MediaRef> ref;
    QString rowExtension;
    QString rowConnection;
    if (routing) {
        const auto route = routing->routeTrack(track, ServiceRoutingTable::TrackUse::ExtensionAction);
        if (route.status != ServiceRouteResult::Status::Routed) return {};
        ref = MediaRef::fromUri(route.uri);
        rowExtension = route.extensionId;
        rowConnection = (track.isPublicExtensionListing() && !track.extensionListingId.isEmpty())
            ? QString{}
            : route.connectionId;
    } else {
        ref = MediaRef::fromUri(track.path);
        rowExtension = ref ? ref->extensionId : QString{};
        rowConnection = track.extensionConnectionId;
    }
    if (!ref) return {};
    const auto owned = ownsOccurrence(extensionId, connectionId, allowedConnections, allowedServices,
        rowExtension, rowConnection, track.extensionListingId, core);
    if (!owned) return std::unexpected(owned.error());
    if (!*owned) return {};
    const auto display = extensionFacingDisplayFields(
        track, extensionId, connectionId, allowedConnections,
        &core, routing, publicCacheLookup, &viewOptions);
    QJsonObject entry{
        {u"occurrence"_s, track.queueOccurrenceId},
        {u"position"_s, static_cast<qint64>(position)},
        {u"item"_s, ref->item},
        {u"title"_s, display.title},
        {u"artist"_s, display.artistName},
        {u"album"_s, display.albumTitle},
        {u"duration_ms"_s, display.durationMs},
    };
    if (track.localCatalogue && !track.localCatalogue->recording.isEmpty())
        entry.insert(u"recording"_s, track.localCatalogue->recording);
    if (!track.extensionListingId.isEmpty()) entry.insert(u"listing"_s, track.extensionListingId);
    if (!track.sourceAttribution.isEmpty()) entry.insert(u"source_attribution"_s, track.sourceAttribution);
    if (!track.extensionArtworkRef.isEmpty()) {
        QJsonObject art{{u"ref"_s, track.extensionArtworkRef}};
        if (!track.extensionArtworkSha256.isEmpty()) art.insert(u"sha256"_s, track.extensionArtworkSha256);
        if (track.extensionArtworkWidth > 0) art.insert(u"width"_s, track.extensionArtworkWidth);
        if (track.extensionArtworkHeight > 0) art.insert(u"height"_s, track.extensionArtworkHeight);
        entry.insert(u"artwork"_s, art);
    }
    return entry;
}

} // namespace

std::expected<ReadRequest, QString> parseReadRequest(const QJsonObject &params, bool allowFileLocators)
{
    static const QSet<QString> allowedKeys{
        u"connection"_s, u"generation"_s, u"query"_s, u"limit"_s, u"cursor"_s,
        u"listings"_s, u"listing"_s, u"subjects"_s, u"include_file_locators"_s,
    };
    for (auto it = params.constBegin(); it != params.constEnd(); ++it) {
        if (!allowedKeys.contains(it.key()))
            return std::unexpected(u"invalid_library_request"_s);
    }
    ReadRequest req;
    const QString query = params.value(u"query"_s).toString();
    if (query == u"sources"_s) req.query = ReadRequest::Query::Sources;
    else if (query == u"personal"_s) req.query = ReadRequest::Query::Personal;
    else if (query == u"queue-occurrences"_s) req.query = ReadRequest::Query::QueueOccurrences;
    else return std::unexpected(u"invalid_library_request"_s);

    if (params.contains(u"limit"_s)) {
        qint64 limit = 0;
        if (!readNonNegativeInt(params.value(u"limit"_s), limit, maxPageLimit) || limit < 1)
            return std::unexpected(u"invalid_library_request"_s);
        req.limit = static_cast<int>(limit);
    }
    if (params.contains(u"cursor"_s) && !params.value(u"cursor"_s).isNull()) {
        if (!params.value(u"cursor"_s).isString())
            return std::unexpected(u"invalid_library_request"_s);
        req.cursor = params.value(u"cursor"_s).toString();
        if (req.cursor.isEmpty() || req.cursor.size() > 128 || hasUnsafeCharacters(req.cursor))
            return std::unexpected(u"stale_cursor"_s);
    }

    if (params.contains(u"include_file_locators"_s)) {
        if (req.query != ReadRequest::Query::Sources || !params.value(u"include_file_locators"_s).isBool())
            return std::unexpected(u"invalid_library_request"_s);
        req.includeFileLocators = params.value(u"include_file_locators"_s).toBool();
        if (req.includeFileLocators && !allowFileLocators)
            return std::unexpected(u"capability_denied"_s);
    }

    const auto parseIdList = [&](const QString &key, QStringList &target, std::string_view requiredPrefix) -> bool {
        if (!params.contains(key)) return true;
        const auto val = params.value(key);
        if (!val.isArray()) return false;
        const auto arr = val.toArray();
        if (arr.size() > maxPageLimit) return false;
        for (const auto &entry : arr) {
            if (!entry.isString()) return false;
            const QString id = entry.toString();
            if (id.isEmpty() || id.size() > 128 || hasUnsafeCharacters(id)) return false;
            if (!requiredPrefix.empty() && !validTypeId(id, requiredPrefix)) return false;
            target.append(id);
        }
        return true;
    };

    if (req.query == ReadRequest::Query::Sources) {
        if (params.contains(u"subjects"_s)) return std::unexpected(u"invalid_library_request"_s);
        if (params.contains(u"listing"_s)) {
            if (params.contains(u"listings"_s) || !params.value(u"listing"_s).isString())
                return std::unexpected(u"invalid_library_request"_s);
            const QString id = params.value(u"listing"_s).toString();
            if (!validTypeId(id, "listing")) return std::unexpected(u"invalid_library_request"_s);
            req.listings.append(id);
        } else if (!parseIdList(u"listings"_s, req.listings, "listing")) {
            return std::unexpected(u"invalid_library_request"_s);
        }
    } else if (req.query == ReadRequest::Query::Personal) {
        if (params.contains(u"listing"_s)) {
            if (params.contains(u"listings"_s) || !params.value(u"listing"_s).isString())
                return std::unexpected(u"invalid_library_request"_s);
            const QString id = params.value(u"listing"_s).toString();
            if (!validTypeId(id, "listing")) return std::unexpected(u"invalid_library_request"_s);
            req.listings.append(id);
        } else if (!parseIdList(u"listings"_s, req.listings, "listing")) {
            return std::unexpected(u"invalid_library_request"_s);
        }
        if (!parseIdList(u"subjects"_s, req.subjects, {}))
            return std::unexpected(u"invalid_library_request"_s);
        if (!req.listings.isEmpty() && !req.subjects.isEmpty())
            return std::unexpected(u"invalid_library_request"_s);
    } else {
        if (params.contains(u"listings"_s) || params.contains(u"listing"_s) || params.contains(u"subjects"_s))
            return std::unexpected(u"invalid_library_request"_s);
    }

    QJsonObject digestObj{
        {u"query"_s, query},
        {u"listings"_s, QJsonArray::fromStringList(req.listings)},
        {u"subjects"_s, QJsonArray::fromStringList(req.subjects)},
        {u"include_file_locators"_s, req.includeFileLocators},
    };
    const QByteArray digestPayload = QJsonDocument(digestObj).toJson(QJsonDocument::Compact);
    const auto digest = muzaiten::native::sha256Bytes(
        std::string_view(digestPayload.constData(), static_cast<size_t>(digestPayload.size())));
    req.queryDigest = QByteArray(reinterpret_cast<const char *>(digest.data()),
                                 static_cast<qsizetype>(digest.size()));
    return req;
}

std::expected<ReadResponse, QString> executeRead(const CorePath &corePath, const QString &extensionId,
                                                 const QString &connectionId, const ReadRequest &request,
                                                 ReadPosition position, bool allowFileLocators,
                                                 const QVector<Track> &liveQueueFallback,
                                                 const std::function<bool()> &cancelled,
                                                 std::shared_ptr<const ServiceRoutingTable> routing,
                                                 PublicMetadataCacheLookup publicCacheLookup)
{
    constexpr int listingWindow = 32;
    constexpr int queueWindow = 128;
    constexpr int maxExpandedRows = 256;
    constexpr qsizetype maxRowBytes = 64 * 1024;
    constexpr qsizetype maxPageBytes = 512 * 1024;
    const auto readError = [&](const CoreError &error) {
        if (error.code == CoreErrorCode::Cancelled && !cancelled()) return u"resource_limit"_s;
        return mapCoreError(error);
    };
    if (cancelled()) return std::unexpected(u"canceled"_s);
    auto core = CoreStore::openBoundedSnapshot(corePath, cancelled, 500000);
    if (!core) return std::unexpected(readError(core.error()));
    const auto install = core->installation();
    if (!install) return std::unexpected(readError(install.error()));
    const CoreViewOptions options{{}, cancelled, 4096, 1024 * 1024};
    const std::string ext = extensionId.toStdString();
    const std::string conn = connectionId.toStdString();
    if (connectionId == ExtensionCatalogue::extensionOwnerAccountToken)
        return std::unexpected(u"stale_connection"_s);
    std::vector<std::string> allowedServices;
    QSet<QString> allowedConnections;
    if (!connectionId.isEmpty()) allowedConnections.insert(connectionId);
    if (routing) {
        for (const QString &svc : routing->declaredServices(extensionId))
            allowedServices.push_back(svc.toStdString());
        if (const auto entry = routing->extension(extensionId);
            entry && entry->activeConnectionId == connectionId) {
            if (!entry->activeAccountId.isEmpty()) allowedConnections.insert(entry->activeAccountId);
            for (const auto &cid : entry->activeAccountConnectionIds) {
                if (!cid.isEmpty()) allowedConnections.insert(cid);
            }
        }
    }
    ReadResponse response;
    response.revision = install->frontier;
    if (position.revision && *position.revision != response.revision) return std::unexpected(u"stale_cursor"_s);
    response.next = position;
    response.next.revision = response.revision;
    qsizetype bytes = 0;
    bool oversized = false;
    const auto append = [&](QJsonObject row) {
        if (response.items.size() >= request.limit) return false;
        const auto size = QJsonDocument(row).toJson(QJsonDocument::Compact).size() + 1;
        if (size > maxRowBytes) { oversized = true; return false; }
        if (bytes + size > maxPageBytes) return false;
        response.items.append(std::move(row));
        bytes += size;
        return true;
    };
    const auto continuation = [&]() -> std::expected<ReadResponse, QString> {
        if (oversized) return std::unexpected(u"resource_limit"_s);
        response.hasMore = true;
        return response;
    };
    if (request.query == ReadRequest::Query::QueueOccurrences) {
        const auto page = core->currentQueuePage(position.queuePlace, queueWindow + 1);
        if (!page) return std::unexpected(readError(page.error()));
        if (*page) {
            int visited = 0;
            for (const auto &row : **page) {
                if (cancelled()) return std::unexpected(u"canceled"_s);
                if (++visited > queueWindow) return continuation();
                auto item = occurrenceJsonFromCore(row, extensionId, connectionId, allowedConnections, allowedServices,
                                                   routing.get(), *core, options, publicCacheLookup);
                if (!item) return std::unexpected(readError(item.error()));
                if (!item->isEmpty() && !append(std::move(*item))) return continuation();
                response.next.queuePlace = row.place + 1;
            }
        } else {
            const auto end = std::min(liveQueueFallback.size(), position.queuePlace + queueWindow);
            for (auto i = position.queuePlace; i < end; ++i) {
                if (cancelled()) return std::unexpected(u"canceled"_s);
                auto item = occurrenceJsonFromTrack(liveQueueFallback.at(i), i, extensionId, connectionId,
                                                    allowedConnections, allowedServices, routing.get(), *core,
                                                    options, publicCacheLookup);
                if (!item) return std::unexpected(readError(item.error()));
                if (!item->isEmpty() && !append(std::move(*item))) return continuation();
                response.next.queuePlace = i + 1;
            }
            if (end < liveQueueFallback.size()) return continuation();
        }
        return response;
    }

    using SubjectPair = std::pair<std::string, std::string>;
    const auto personal = [&](const SubjectPair &pair) -> std::expected<QJsonObject, QString> {
        const auto views = core->personalViews(install->listener, std::span(&pair.second, 1), {}, options);
        if (!views) return std::unexpected(readError(views.error()));
        const auto &view = views->front();
        QJsonObject rating{{u"state"_s, personalStateName(view.active.state)}};
        if (view.active.score) rating.insert(u"score"_s, static_cast<int>(*view.active.score));
        QJsonObject preference{{u"state"_s, personalStateName(view.preference.state)}};
        if (view.preference.value)
            preference.insert(u"value"_s, *view.preference.value == Preference::Like ? u"like"_s : u"dislike"_s);
        return QJsonObject{
            {u"listing"_s, QString::fromStdString(pair.first)}, {u"subject"_s, QString::fromStdString(view.subject)},
            {u"canonical_subject"_s, QString::fromStdString(view.ratings.canonicalSubject)},
            {u"rating"_s, rating}, {u"preference"_s, preference},
        };
    };

    if (!request.subjects.isEmpty()) {
        std::vector<SubjectPair> subjects;
        for (const auto &requested : request.subjects) {
            if (cancelled()) return std::unexpected(u"canceled"_s);
            auto id = requested.toStdString();
            const auto listing = listingForResolvedSubjectForAccount(
                *core, extensionId, connectionId, allowedConnections, allowedServices, id, options);
            if (!listing) return std::unexpected(readError(listing.error()));
            if (!*listing) return std::unexpected(u"scope_denied"_s);
            subjects.emplace_back(**listing, std::move(id));
        }
        for (auto i = position.offset; i < request.subjects.size(); ++i) {
            auto row = personal(subjects[static_cast<std::size_t>(i)]);
            if (!row) return std::unexpected(row.error());
            if (!append(std::move(*row))) return continuation();
            ++response.next.offset;
        }
        return response;
    }

    std::vector<std::string> candidates;
    if (request.listings.isEmpty()) {
        const auto page = core->listingCandidates(position.afterListing.toStdString(), listingWindow + 1);
        if (!page) return std::unexpected(readError(page.error()));
        candidates = *page;
    } else {
        // Validate the complete explicit scope before emitting any part of it.
        for (const auto &listing : request.listings) {
            const auto owned = ownsListingForAccount(
                *core, extensionId, connectionId, allowedConnections, allowedServices, listing);
            if (!owned) return std::unexpected(readError(owned.error()));
            if (!*owned) return std::unexpected(u"scope_denied"_s);
            if (listing > position.afterListing) candidates.push_back(listing.toStdString());
        }
        std::ranges::sort(candidates);
        candidates.erase(std::unique(candidates.begin(), candidates.end()), candidates.end());
    }

    int visited = 0;
    for (const auto &listing : candidates) {
        if (cancelled()) return std::unexpected(u"canceled"_s);
        if (++visited > listingWindow || response.items.size() >= request.limit) return continuation();
        const auto owned = ownsListingForAccount(
            *core, extensionId, connectionId, allowedConnections, allowedServices, QString::fromStdString(listing));
        if (!owned) return std::unexpected(readError(owned.error()));
        if (*owned) {
            const auto subjects = listingResolvedSubjectsForAccount(
                *core, extensionId, connectionId, allowedConnections, allowedServices, listing, options);
            if (!subjects) return std::unexpected(readError(subjects.error()));
            if (subjects->size() > maxExpandedRows) return std::unexpected(u"resource_limit"_s);
            qsizetype count = 0;
            if (request.query == ReadRequest::Query::Personal) {
                for (const auto &subject : *subjects) {
                    if (count++ < response.next.offset) continue;
                    auto row = personal({listing, subject});
                    if (!row) return std::unexpected(row.error());
                    if (!append(std::move(*row))) return continuation();
                    ++response.next.offset;
                }
            } else {
                for (const auto &recording : *subjects) {
                    if (prefix(recording) != "recording") continue;
                    const auto sources = core->recordingSources(recording, options);
                    if (!sources) return std::unexpected(readError(sources.error()));
                    for (const auto &src : *sources) {
                        if (cancelled()) return std::unexpected(u"canceled"_s);
                        if (src.kind == RecordingSourceKind::Listing && src.privateSource) {
                            const auto owns = ownsListingForAccount(
                                *core, extensionId, connectionId, allowedConnections, allowedServices,
                                QString::fromStdString(src.id));
                            if (!owns) return std::unexpected(readError(owns.error()));
                            if (!*owns) continue;
                        }
                        if (count >= maxExpandedRows) return std::unexpected(u"resource_limit"_s);
                        if (count++ < response.next.offset) continue;
                        if (src.bindings.size() > maxPageLimit) return std::unexpected(u"resource_limit"_s);
                        QJsonArray bindings;
                        for (const auto &binding : src.bindings) {
                            QJsonObject target{{u"target"_s, QString::fromStdString(binding.target)}};
                            if (binding.release) target.insert(u"release"_s, QString::fromStdString(*binding.release));
                            bindings.append(target);
                        }
                        QJsonObject row{
                            {u"listing"_s, QString::fromStdString(listing)},
                            {u"recording"_s, QString::fromStdString(recording)},
                            {u"source"_s, QString::fromStdString(src.id)},
                            {u"kind"_s, src.kind == RecordingSourceKind::File ? u"file"_s : u"listing"_s},
                            {u"private"_s, src.privateSource}, {u"bindings"_s, bindings},
                        };
                        if (src.kind == RecordingSourceKind::File && allowFileLocators && request.includeFileLocators) {
                            const auto loc = core->fileLocator(src.id);
                            if (!loc) return std::unexpected(readError(loc.error()));
                            if (*loc && !(*loc)->empty()) row.insert(u"locator"_s, QString::fromStdString(**loc));
                        }
                        if (!append(std::move(row))) return continuation();
                        ++response.next.offset;
                    }
                }
            }
        }
        response.next.afterListing = QString::fromStdString(listing);
        response.next.offset = 0;
    }
    return response;
}

std::expected<ParsedCommand, QString> parseCommandRequest(const QString &extensionId,
                                                          const QString &connectionId,
                                                          const QJsonObject &params,
                                                          const QStringList &allowedServices)
{
    if (connectionId == ExtensionCatalogue::extensionOwnerAccountToken)
        return std::unexpected(u"invalid_library_request"_s);
    std::vector<std::string> allowedServiceList;
    allowedServiceList.reserve(static_cast<std::size_t>(allowedServices.size()));
    for (const QString &svc : allowedServices)
        allowedServiceList.push_back(svc.toStdString());
    static const QSet<QString> allowedTop{
        u"connection"_s, u"generation"_s, u"operation_id"_s, u"command"_s, u"expected_revision"_s, u"args"_s,
    };
    for (auto it = params.constBegin(); it != params.constEnd(); ++it) {
        if (!allowedTop.contains(it.key()))
            return std::unexpected(u"invalid_library_request"_s);
    }

    const QString operationId = params.value(u"operation_id"_s).toString();
    const QString commandName = params.value(u"command"_s).toString();
    if (operationId.isEmpty() || operationId.size() > 80 || hasUnsafeCharacters(operationId))
        return std::unexpected(u"invalid_library_request"_s);
    qint64 expectedRev = -1;
    if (!params.contains(u"expected_revision"_s) || !readNonNegativeInt(params.value(u"expected_revision"_s), expectedRev))
        return std::unexpected(u"invalid_library_request"_s);
    if (!params.value(u"args"_s).isObject())
        return std::unexpected(u"invalid_library_request"_s);
    const QJsonObject args = params.value(u"args"_s).toObject();

    const std::string clientId = "ext:" + extensionId.toStdString() + ":" + operationId.toStdString();
    if (clientId.size() > 128)
        return std::unexpected(u"invalid_library_request"_s);

    ParsedCommand parsed;
    parsed.operationId = operationId;
    parsed.commandName = commandName;
    parsed.coreCommand.id = clientId;
    parsed.coreCommand.expectedFrontier = static_cast<std::uint64_t>(expectedRev);

    if (commandName == u"enqueue"_s) {
        static const QSet<QString> allowedArgs{u"items"_s, u"play_next"_s};
        for (auto it = args.constBegin(); it != args.constEnd(); ++it)
            if (!allowedArgs.contains(it.key())) return std::unexpected(u"invalid_library_request"_s);
        if (args.contains(u"play_next"_s) && !args.value(u"play_next"_s).isBool())
            return std::unexpected(u"invalid_library_request"_s);
        parsed.playNext = args.value(u"play_next"_s).toBool(false);
        if (!args.value(u"items"_s).isArray())
            return std::unexpected(u"invalid_library_request"_s);
        const auto items = args.value(u"items"_s).toArray();
        if (items.isEmpty() || items.size() > maxEnqueueItems)
            return std::unexpected(u"invalid_library_request"_s);

        static const QSet<QString> allowedItemKeys{
            u"item"_s, u"listing"_s, u"recording"_s, u"title"_s, u"artist"_s, u"album_artist"_s,
            u"album"_s, u"date"_s, u"codec"_s, u"duration_ms"_s, u"track_number"_s, u"disc_number"_s,
            u"sample_rate_hz"_s, u"bit_depth"_s, u"channels"_s, u"artwork"_s, u"source_attribution"_s,
        };
        AppendQueueOccurrences cmd;
        cmd.extension = extensionId.toStdString();
        cmd.connection = connectionId.toStdString();
        cmd.playNext = parsed.playNext;
        cmd.allowedServices = allowedServiceList;
        cmd.occurrences.reserve(static_cast<std::size_t>(items.size()));

        for (const auto &entryVal : items) {
            if (!entryVal.isObject()) return std::unexpected(u"invalid_library_request"_s);
            const auto obj = entryVal.toObject();
            for (auto it = obj.constBegin(); it != obj.constEnd(); ++it)
                if (!allowedItemKeys.contains(it.key())) return std::unexpected(u"invalid_library_request"_s);

            const QString item = obj.value(u"item"_s).toString();
            const QString listing = obj.value(u"listing"_s).toString();
            const QString recording = obj.value(u"recording"_s).toString();
            const QString title = obj.value(u"title"_s).toString();
            const QString artist = obj.value(u"artist"_s).toString();
            const QString albumArtist = obj.value(u"album_artist"_s).toString();
            const QString album = obj.value(u"album"_s).toString();
            const QString date = obj.value(u"date"_s).toString();
            const QString codec = obj.value(u"codec"_s).toString();
            const QString attribution = obj.value(u"source_attribution"_s).toString();

            if ((item.isEmpty() && listing.isEmpty()) || title.isEmpty())
                return std::unexpected(u"invalid_library_request"_s);
            if (!validPlainText(item, 512, true) || !validPlainText(title, 512, false)
                || !validPlainText(artist) || !validPlainText(albumArtist) || !validPlainText(album)
                || !validPlainText(date, 64) || !validPlainText(codec, 64) || !validPlainText(attribution))
                return std::unexpected(u"invalid_library_request"_s);
            if (!listing.isEmpty() && !validTypeId(listing, "listing"))
                return std::unexpected(u"invalid_library_request"_s);
            if (!recording.isEmpty() && !validTypeId(recording, "recording"))
                return std::unexpected(u"invalid_library_request"_s);

            qint64 durationMs = 0, trackNumber = 0, discNumber = 0, sampleRate = 0, bitDepth = 0, channels = 0;
            if (obj.contains(u"duration_ms"_s) && !readNonNegativeInt(obj.value(u"duration_ms"_s), durationMs))
                return std::unexpected(u"invalid_library_request"_s);
            if (obj.contains(u"track_number"_s) && !readNonNegativeInt(obj.value(u"track_number"_s), trackNumber, 9999))
                return std::unexpected(u"invalid_library_request"_s);
            if (obj.contains(u"disc_number"_s) && !readNonNegativeInt(obj.value(u"disc_number"_s), discNumber, 999))
                return std::unexpected(u"invalid_library_request"_s);
            if (obj.contains(u"sample_rate_hz"_s) && !readNonNegativeInt(obj.value(u"sample_rate_hz"_s), sampleRate, 20000000))
                return std::unexpected(u"invalid_library_request"_s);
            if (obj.contains(u"bit_depth"_s) && !readNonNegativeInt(obj.value(u"bit_depth"_s), bitDepth, 128))
                return std::unexpected(u"invalid_library_request"_s);
            if (obj.contains(u"channels"_s) && !readNonNegativeInt(obj.value(u"channels"_s), channels, 64))
                return std::unexpected(u"invalid_library_request"_s);

            QString artRef, artSha;
            qint64 artW = 0, artH = 0;
            if (obj.contains(u"artwork"_s) && !obj.value(u"artwork"_s).isNull()) {
                if (!obj.value(u"artwork"_s).isObject())
                    return std::unexpected(u"invalid_library_request"_s);
                const auto artObj = obj.value(u"artwork"_s).toObject();
                static const QSet<QString> allowedArtKeys{u"ref"_s, u"sha256"_s, u"width"_s, u"height"_s, u"attribution"_s};
                for (auto it = artObj.constBegin(); it != artObj.constEnd(); ++it)
                    if (!allowedArtKeys.contains(it.key())) return std::unexpected(u"invalid_library_request"_s);
                artRef = artObj.value(u"ref"_s).toString();
                if (!validPlainText(artRef, 512, false))
                    return std::unexpected(u"invalid_library_request"_s);
                if (artObj.contains(u"sha256"_s)) {
                    artSha = artObj.value(u"sha256"_s).toString();
                    if (!validHex64(artSha)) return std::unexpected(u"invalid_library_request"_s);
                }
                if (artObj.contains(u"width"_s) && (!readNonNegativeInt(artObj.value(u"width"_s), artW, 16384) || artW <= 0))
                    return std::unexpected(u"invalid_library_request"_s);
                if (artObj.contains(u"height"_s) && (!readNonNegativeInt(artObj.value(u"height"_s), artH, 16384) || artH <= 0))
                    return std::unexpected(u"invalid_library_request"_s);
            }

            const QString mediaItem = item.isEmpty() ? listing : item;
            const QString mediaUri = MediaRef{extensionId, mediaItem}.toUri();

            auto body = object();
            auto display = object();
            setMember(display, "title", stringValue(title.toStdString()));
            setMember(display, "artist", stringValue(artist.toStdString()));
            setMember(display, "album", stringValue(album.toStdString()));
            setMember(display, "duration_ms", Value{static_cast<std::uint64_t>(durationMs)});
            setMember(body, "display", std::move(display));
            setMember(body, "recording", recording.isEmpty() ? Value{} : stringValue(recording.toStdString()));
            setMember(body, "status", stringValue(recording.isEmpty() ? "unresolved" : "resolved"));
            if (!listing.isEmpty()) {
                setMember(body, "bound_to", stringValue(listing.toStdString()));
                cmd.listingIds.push_back(listing.toStdString());
            }
            if (validTypeId(connectionId, "connection"))
                setMember(body, "connection", stringValue(connectionId.toStdString()));

            auto qFields = object();
            if (!albumArtist.isEmpty()) setMember(qFields, "albumArtistName", stringValue(albumArtist.toStdString()));
            if (!date.isEmpty()) setMember(qFields, "date", stringValue(date.toStdString()));
            if (!codec.isEmpty()) setMember(qFields, "codec", stringValue(codec.toStdString()));
            if (trackNumber > 0) setMember(qFields, "trackNumber", Value{static_cast<std::uint64_t>(trackNumber)});
            if (discNumber > 0) setMember(qFields, "discNumber", Value{static_cast<std::uint64_t>(discNumber)});
            if (sampleRate > 0) setMember(qFields, "sampleRateHz", Value{static_cast<std::uint64_t>(sampleRate)});
            if (bitDepth > 0) setMember(qFields, "bitDepth", Value{static_cast<std::uint64_t>(bitDepth)});
            if (channels > 0) setMember(qFields, "channels", Value{static_cast<std::uint64_t>(channels)});
            if (!get<Value::Map>(&qFields)->empty()) {
                auto muzaitenExt = object();
                setMember(muzaitenExt, "queue", std::move(qFields));
                auto extensions = object();
                setMember(extensions, "org.muzaiten", std::move(muzaitenExt));
                setMember(body, "extensions", std::move(extensions));
            }

            auto privateHints = object();
            setMember(privateHints, "extension", stringValue(extensionId.toStdString()));
            if (!connectionId.isEmpty()) setMember(privateHints, "extension_connection", stringValue(connectionId.toStdString()));
            if (!listing.isEmpty()) setMember(privateHints, "extension_listing", stringValue(listing.toStdString()));
            setMember(privateHints, "media_uri", stringValue(mediaUri.toStdString()));
            if (!attribution.isEmpty()) setMember(privateHints, "source_attribution", stringValue(attribution.toStdString()));
            if (!artRef.isEmpty()) {
                setMember(privateHints, "artwork_ref", stringValue(artRef.toStdString()));
                if (!artSha.isEmpty()) setMember(privateHints, "artwork_sha256", stringValue(artSha.toStdString()));
                if (artW > 0) setMember(privateHints, "artwork_width", Value{static_cast<std::uint64_t>(artW)});
                if (artH > 0) setMember(privateHints, "artwork_height", Value{static_cast<std::uint64_t>(artH)});
            }

            auto encoded = encodeRecord(body);
            cmd.occurrences.push_back({{}, {std::move(encoded)}, encodeRecord(privateHints)});

        }
        parsed.coreCommand.body = QueueCommand{std::move(cmd)};
        return parsed;
    }

    if (commandName == u"propose-link"_s) {
        static const QSet<QString> allowedArgs{u"listing"_s, u"recording"_s, u"evidence"_s};
        for (auto it = args.constBegin(); it != args.constEnd(); ++it)
            if (!allowedArgs.contains(it.key())) return std::unexpected(u"invalid_library_request"_s);

        const QString listing = args.value(u"listing"_s).toString();
        const QString recording = args.value(u"recording"_s).toString();
        if (!validTypeId(listing, "listing") || !validTypeId(recording, "recording"))
            return std::unexpected(u"invalid_library_request"_s);
        if (!args.value(u"evidence"_s).isObject() || args.value(u"evidence"_s).toObject().isEmpty())
            return std::unexpected(u"invalid_library_request"_s);

        auto cbor = jsonToCbor(args.value(u"evidence"_s));
        if (!cbor) return std::unexpected(cbor.error());
        auto encoded = encodeRecord(*cbor);
        if (encoded.empty() || encoded.size() > 16384)
            return std::unexpected(u"invalid_library_request"_s);

        ProposeListingLink proposal;
        proposal.extension = extensionId.toStdString();
        proposal.connection = connectionId.toStdString();
        proposal.listing = listing.toStdString();
        proposal.recording = recording.toStdString();
        proposal.evidence = std::move(encoded);
        proposal.allowedServices = std::move(allowedServiceList);
        parsed.coreCommand.body = std::move(proposal);
        return parsed;
    }

    return std::unexpected(u"invalid_library_request"_s);
}

QString mapCoreError(const CoreError &error)
{
    if (error.detail == "CORE-COMMAND-ID-REUSED") return u"command_conflict"_s;
    if (error.detail == "scope_denied") return u"scope_denied"_s;
    switch (error.code) {
    case CoreErrorCode::StaleRevision: return u"stale_revision"_s;
    case CoreErrorCode::Unheld: return u"unknown_subject"_s;
    case CoreErrorCode::Busy: return u"extension_busy"_s;
    case CoreErrorCode::Unopened:
    case CoreErrorCode::UnsafePath:
    case CoreErrorCode::Storage:
    case CoreErrorCode::RecoveryRequired:
    case CoreErrorCode::MigrationRequired: return u"storage_unavailable"_s;
    case CoreErrorCode::Cancelled: return u"canceled"_s;
    case CoreErrorCode::ResourceRefused: return u"resource_limit"_s;
    default: return u"invalid_library_request"_s;
    }
}

QJsonObject formatCommandReply(const ParsedCommand &parsed,
                               const CoreCommandOutcome &outcome,
                               const std::optional<ExtensionConnectionRef> &connection)
{
    QJsonObject reply = connection ? connection->toJson() : QJsonObject{};
    reply.insert(u"operation_id"_s, parsed.operationId);
    if (outcome.acceptedFrontier)
        reply.insert(u"revision"_s, static_cast<qint64>(*outcome.acceptedFrontier));
    reply.insert(u"replayed"_s, outcome.replayed);
    if (parsed.commandName == u"enqueue"_s) {
        QJsonArray occurrences;
        for (const auto &id : outcome.occurrenceIds)
            occurrences.append(QString::fromStdString(id));
        reply.insert(u"occurrences"_s, occurrences);
    } else if (parsed.commandName == u"propose-link"_s && outcome.linkProposal) {
        reply.insert(u"link"_s, QString::fromStdString(outcome.linkProposal->link));
        reply.insert(u"evidence"_s, QString::fromStdString(outcome.linkProposal->evidence));
        reply.insert(u"state"_s, QString::fromStdString(outcome.linkProposal->state));
    }
    return reply;
}

} // namespace ExtensionLibrary

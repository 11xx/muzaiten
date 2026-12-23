#include "extensions/ExtensionLibrary.h"

#include "runtime/JsonQt.h"
#include "core/MediaRef.h"
#include "musicdata/CodecError.h"
#include "musicdata/ReaderRules.h"
#include "musicdata/TransformRecords.h"
#include "musicdata/TypeId.h"
#include "native/Crypto.h"

#include <QSet>

#include <algorithm>
#include <cmath>
#include <limits>

using namespace Qt::StringLiterals;
using muzaiten::native::Json;
namespace jsonqt = muzaiten::jsonqt;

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

bool readNonNegativeInt(const Json &value, qint64 &out, qint64 maxVal = std::numeric_limits<qint64>::max())
{
    if (!value.is_number()) return false;
    const auto integer = muzaiten::native::getInt64(value);
    if (!integer || *integer < 0 || *integer > 9007199254740991LL || *integer > maxVal) return false;
    out = static_cast<qint64>(*integer);
    return true;
}

std::expected<Value, QString> jsonToCbor(const Json &input, int depth = 0)
{
    if (depth > 8) return std::unexpected(u"invalid_library_request"_s);
    if (input.is_null()) {
        return Value{};
    }
    if (input.is_boolean()) {
        return Value{input.get<bool>()};
    }
    if (input.is_number()) {
        if (const auto integer = muzaiten::native::getInt64(input);
            integer && *integer >= -9007199254740991LL && *integer <= 9007199254740991LL) {
            if (*integer >= 0) return Value{static_cast<std::uint64_t>(*integer)};
            return Value{Negative{static_cast<std::uint64_t>(-(*integer + 1))}};
        }
        const double d = input.get<double>();
        if (!std::isfinite(d)) return std::unexpected(u"invalid_library_request"_s);
        return stringValue(QString::number(d, 'g', 17).toStdString());
    }
    if (input.is_string()) {
        const QString s = jsonqt::qstrVal(input);
        if (!validPlainText(s, 2048, true)) return std::unexpected(u"invalid_library_request"_s);
        return stringValue(s.toStdString());
    }
    if (input.is_array()) {
        Value::Array array;
        if (input.size() > 128) return std::unexpected(u"invalid_library_request"_s);
        array.reserve(input.size());
        for (const auto &item : input) {
            auto converted = jsonToCbor(item, depth + 1);
            if (!converted) return std::unexpected(converted.error());
            array.push_back(std::move(*converted));
        }
        return Value{std::move(array)};
    }
    if (input.is_object()) {
        auto map = object();
        if (input.size() > 64) return std::unexpected(u"invalid_library_request"_s);
        for (auto it = input.begin(); it != input.end(); ++it) {
            const QString key = QString::fromStdString(it.key());
            if (!validPlainText(key, 128, false) || isSecretFieldName(key))
                return std::unexpected(u"invalid_library_request"_s);
            auto converted = jsonToCbor(it.value(), depth + 1);
            if (!converted) return std::unexpected(converted.error());
            setMember(map, it.key(), std::move(*converted));
        }
        return map;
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

CoreResult<Json> occurrenceJsonFromCore(const CorePlaylistOccurrence &row, const QString &extensionId,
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
        || (!listingField.isEmpty() && listingField != effectiveListing)) return Json::object();
    const auto ref = MediaRef::fromUri(mediaUri.toStdString());
    const std::string extIdStd = extensionId.toStdString();
    if (!mediaUri.isEmpty() && (!ref || ref->extensionId != extIdStd)) return Json::object();
    const auto owned = ownsOccurrence(extensionId, connectionId, allowedConnections, allowedServices,
        extField.isEmpty() && ref ? QString::fromStdString(ref->extensionId) : extField,
        connField, effectiveListing, core);
    if (!owned) return std::unexpected(owned.error());
    if (!*owned) return Json::object();
    QString itemId = ref ? QString::fromStdString(ref->item) : QString{};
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
        ? mediaUri.toStdString()
        : (!itemId.isEmpty() ? MediaRef{extField.isEmpty() ? extIdStd : extField.toStdString(), itemId.toStdString()}.toUri() : std::string{});
    displayTrack.title = coreText(display, "title").toStdString();
    displayTrack.artistName = coreText(display, "artist").toStdString();
    displayTrack.albumTitle = coreText(display, "album").toStdString();
    if (durationPtr) displayTrack.durationMs = static_cast<qint64>(*durationPtr);
    displayTrack.extensionListingId = effectiveListing.toStdString();
    displayTrack.extensionConnectionId = connField.toStdString();
    if (!recording.isEmpty()) {
        displayTrack.localCatalogue.emplace();
        displayTrack.localCatalogue->recording = recording.toStdString();
    }
    if (const auto *maskPtr = hintUint("account_display_mask"); maskPtr && *maskPtr != 0) {
        displayTrack.extensionAccountDisplayMask = static_cast<quint32>(*maskPtr);
        displayTrack.extensionAccountDisplayExtension = hintText("account_display_extension").toStdString();
        displayTrack.extensionAccountDisplayAccount = hintText("account_display_account").toStdString();
    }
    std::unordered_set<std::string> allowedConnStd;
    allowedConnStd.reserve(static_cast<std::size_t>(allowedConnections.size()));
    for (const auto &cid : allowedConnections) allowedConnStd.insert(cid.toStdString());
    const auto safeDisplay = extensionFacingDisplayFields(
        displayTrack, extIdStd, connectionId.toStdString(), allowedConnStd,
        &core, routing, publicCacheLookup, &viewOptions);
    Json entry = {
        {"occurrence", jsonqt::jstr(id)},
        {"position", static_cast<qint64>(row.place)},
        {"title", jsonqt::jstr(safeDisplay.title)},
        {"artist", jsonqt::jstr(safeDisplay.artistName)},
        {"album", jsonqt::jstr(safeDisplay.albumTitle)},
    };
    if (durationPtr || safeDisplay.durationMs > 0)
        entry["duration_ms"] = safeDisplay.durationMs;
    if (!recording.isEmpty()) entry["recording"] = jsonqt::jstr(recording);
    if (!effectiveListing.isEmpty()) entry["listing"] = jsonqt::jstr(effectiveListing);
    if (!itemId.isEmpty()) entry["item"] = jsonqt::jstr(itemId);
    const QString attribution = hintText("source_attribution");
    if (!attribution.isEmpty()) entry["source_attribution"] = jsonqt::jstr(attribution);
    const QString artworkRef = hintText("artwork_ref");
    if (!artworkRef.isEmpty()) {
        Json art = {{"ref", jsonqt::jstr(artworkRef)}};
        const QString sha = hintText("artwork_sha256");
        if (!sha.isEmpty()) art["sha256"] = jsonqt::jstr(sha);
        if (const auto *w = hintUint("artwork_width"); w && *w > 0)
            art["width"] = static_cast<qint64>(*w);
        if (const auto *h = hintUint("artwork_height"); h && *h > 0)
            art["height"] = static_cast<qint64>(*h);
        entry["artwork"] = std::move(art);
    }
    return entry;
}

CoreResult<Json> occurrenceJsonFromTrack(const Track &track, qsizetype position, const QString &extensionId,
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
        if (route.status != ServiceRouteResult::Status::Routed) return Json::object();
        ref = MediaRef::fromUri(route.uri);
        rowExtension = QString::fromStdString(route.extensionId);
        rowConnection = (track.isPublicExtensionListing() && !track.extensionListingId.empty())
            ? QString{}
            : QString::fromStdString(route.connectionId);
    } else {
        ref = MediaRef::fromUri(track.path);
        rowExtension = ref ? QString::fromStdString(ref->extensionId) : QString{};
        rowConnection = QString::fromStdString(track.extensionConnectionId);
    }
    if (!ref) return Json::object();
    const auto owned = ownsOccurrence(extensionId, connectionId, allowedConnections, allowedServices,
        rowExtension, rowConnection, QString::fromStdString(track.extensionListingId), core);
    if (!owned) return std::unexpected(owned.error());
    if (!*owned) return Json::object();
    std::unordered_set<std::string> allowedConnStd;
    allowedConnStd.reserve(static_cast<std::size_t>(allowedConnections.size()));
    for (const auto &cid : allowedConnections) allowedConnStd.insert(cid.toStdString());
    const auto display = extensionFacingDisplayFields(
        track, extensionId.toStdString(), connectionId.toStdString(), allowedConnStd,
        &core, routing, publicCacheLookup, &viewOptions);
    Json entry = {
        {"occurrence", jsonqt::jstr(track.queueOccurrenceId)},
        {"position", static_cast<qint64>(position)},
        {"item", jsonqt::jstr(ref->item)},
        {"title", jsonqt::jstr(display.title)},
        {"artist", jsonqt::jstr(display.artistName)},
        {"album", jsonqt::jstr(display.albumTitle)},
        {"duration_ms", display.durationMs},
    };
    if (track.localCatalogue && !track.localCatalogue->recording.empty())
        entry["recording"] = jsonqt::jstr(track.localCatalogue->recording);
    if (!track.extensionListingId.empty()) entry["listing"] = jsonqt::jstr(track.extensionListingId);
    if (!track.sourceAttribution.empty()) entry["source_attribution"] = jsonqt::jstr(track.sourceAttribution);
    if (!track.extensionArtworkRef.empty()) {
        Json art = {{"ref", jsonqt::jstr(track.extensionArtworkRef)}};
        if (!track.extensionArtworkSha256.empty()) art["sha256"] = jsonqt::jstr(track.extensionArtworkSha256);
        if (track.extensionArtworkWidth > 0) art["width"] = track.extensionArtworkWidth;
        if (track.extensionArtworkHeight > 0) art["height"] = track.extensionArtworkHeight;
        entry["artwork"] = std::move(art);
    }
    return entry;
}

} // namespace

std::expected<ReadRequest, QString> parseReadRequest(const Json &params, bool allowFileLocators)
{
    if (!params.is_object()) return std::unexpected(u"invalid_library_request"_s);
    static const QSet<QString> allowedKeys{
        u"connection"_s, u"generation"_s, u"query"_s, u"limit"_s, u"cursor"_s,
        u"listings"_s, u"listing"_s, u"subjects"_s, u"include_file_locators"_s,
    };
    for (auto it = params.begin(); it != params.end(); ++it) {
        if (!allowedKeys.contains(QString::fromStdString(it.key())))
            return std::unexpected(u"invalid_library_request"_s);
    }
    ReadRequest req;
    const QString query = jsonqt::qstr(params, "query");
    if (query == u"sources"_s) req.query = ReadRequest::Query::Sources;
    else if (query == u"personal"_s) req.query = ReadRequest::Query::Personal;
    else if (query == u"queue-occurrences"_s) req.query = ReadRequest::Query::QueueOccurrences;
    else return std::unexpected(u"invalid_library_request"_s);

    if (const Json *limitVal = jsonqt::findField(params, "limit")) {
        qint64 limit = 0;
        if (!readNonNegativeInt(*limitVal, limit, maxPageLimit) || limit < 1)
            return std::unexpected(u"invalid_library_request"_s);
        req.limit = static_cast<int>(limit);
    }
    if (const Json *cursorVal = jsonqt::findField(params, "cursor"); cursorVal && !cursorVal->is_null()) {
        if (!cursorVal->is_string())
            return std::unexpected(u"invalid_library_request"_s);
        req.cursor = jsonqt::qstrVal(*cursorVal);
        if (req.cursor.isEmpty() || req.cursor.size() > 128 || hasUnsafeCharacters(req.cursor))
            return std::unexpected(u"stale_cursor"_s);
    }

    if (const Json *locVal = jsonqt::findField(params, "include_file_locators")) {
        if (req.query != ReadRequest::Query::Sources || !locVal->is_boolean())
            return std::unexpected(u"invalid_library_request"_s);
        req.includeFileLocators = locVal->get<bool>();
        if (req.includeFileLocators && !allowFileLocators)
            return std::unexpected(u"capability_denied"_s);
    }

    const auto parseIdList = [&](std::string_view key, QStringList &target, std::string_view requiredPrefix) -> bool {
        const Json *val = jsonqt::findField(params, key);
        if (!val) return true;
        if (!val->is_array()) return false;
        if (static_cast<qsizetype>(val->size()) > maxPageLimit) return false;
        for (const auto &entry : *val) {
            if (!entry.is_string()) return false;
            const QString id = jsonqt::qstrVal(entry);
            if (id.isEmpty() || id.size() > 128 || hasUnsafeCharacters(id)) return false;
            if (!requiredPrefix.empty() && !validTypeId(id, requiredPrefix)) return false;
            target.append(id);
        }
        return true;
    };

    if (req.query == ReadRequest::Query::Sources) {
        if (jsonqt::hasField(params, "subjects")) return std::unexpected(u"invalid_library_request"_s);
        if (const Json *listingVal = jsonqt::findField(params, "listing")) {
            if (jsonqt::hasField(params, "listings") || !listingVal->is_string())
                return std::unexpected(u"invalid_library_request"_s);
            const QString id = jsonqt::qstrVal(*listingVal);
            if (!validTypeId(id, "listing")) return std::unexpected(u"invalid_library_request"_s);
            req.listings.append(id);
        } else if (!parseIdList("listings", req.listings, "listing")) {
            return std::unexpected(u"invalid_library_request"_s);
        }
    } else if (req.query == ReadRequest::Query::Personal) {
        if (const Json *listingVal = jsonqt::findField(params, "listing")) {
            if (jsonqt::hasField(params, "listings") || !listingVal->is_string())
                return std::unexpected(u"invalid_library_request"_s);
            const QString id = jsonqt::qstrVal(*listingVal);
            if (!validTypeId(id, "listing")) return std::unexpected(u"invalid_library_request"_s);
            req.listings.append(id);
        } else if (!parseIdList("listings", req.listings, "listing")) {
            return std::unexpected(u"invalid_library_request"_s);
        }
        if (!parseIdList("subjects", req.subjects, {}))
            return std::unexpected(u"invalid_library_request"_s);
        if (!req.listings.isEmpty() && !req.subjects.isEmpty())
            return std::unexpected(u"invalid_library_request"_s);
    } else {
        if (jsonqt::hasField(params, "listings") || jsonqt::hasField(params, "listing") || jsonqt::hasField(params, "subjects"))
            return std::unexpected(u"invalid_library_request"_s);
    }

    Json digestObj = {
        {"query", jsonqt::jstr(query)},
        {"listings", jsonqt::toJsonStringArray(req.listings)},
        {"subjects", jsonqt::toJsonStringArray(req.subjects)},
        {"include_file_locators", req.includeFileLocators},
    };
    const std::string digestPayload = muzaiten::native::dumpJson(digestObj);
    const auto digest = muzaiten::native::sha256Bytes(digestPayload);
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
    if (conn == ExtensionCatalogue::extensionOwnerAccountToken)
        return std::unexpected(u"stale_connection"_s);
    std::vector<std::string> allowedServices;
    QSet<QString> allowedConnections;
    if (!connectionId.isEmpty()) allowedConnections.insert(connectionId);
    if (routing) {
        allowedServices = routing->declaredServices(ext);
        if (const auto entry = routing->extension(ext);
            entry && entry->activeConnectionId == conn) {
            if (!entry->activeAccountId.empty()) allowedConnections.insert(QString::fromStdString(entry->activeAccountId));
            for (const auto &cid : entry->activeAccountConnectionIds) {
                if (!cid.empty()) allowedConnections.insert(QString::fromStdString(cid));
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
    const auto append = [&](Json row) {
        if (static_cast<int>(response.items.size()) >= request.limit) return false;
        const auto size = static_cast<qsizetype>(muzaiten::native::dumpJson(row).size()) + 1;
        if (size > maxRowBytes) { oversized = true; return false; }
        if (bytes + size > maxPageBytes) return false;
        response.items.push_back(std::move(row));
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
                if (!item->empty() && !append(std::move(*item))) return continuation();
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
                if (!item->empty() && !append(std::move(*item))) return continuation();
                response.next.queuePlace = i + 1;
            }
            if (end < liveQueueFallback.size()) return continuation();
        }
        return response;
    }

    using SubjectPair = std::pair<std::string, std::string>;
    const auto personal = [&](const SubjectPair &pair) -> std::expected<Json, QString> {
        const auto views = core->personalViews(install->listener, std::span(&pair.second, 1), {}, options);
        if (!views) return std::unexpected(readError(views.error()));
        const auto &view = views->front();
        Json rating = {{"state", jsonqt::jstr(personalStateName(view.active.state))}};
        if (view.active.score) rating["score"] = static_cast<int>(*view.active.score);
        Json preference = {{"state", jsonqt::jstr(personalStateName(view.preference.state))}};
        if (view.preference.value)
            preference["value"] = *view.preference.value == Preference::Like ? "like" : "dislike";
        return Json{
            {"listing", pair.first}, {"subject", view.subject},
            {"canonical_subject", view.ratings.canonicalSubject},
            {"rating", std::move(rating)}, {"preference", std::move(preference)},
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
        if (++visited > listingWindow || static_cast<int>(response.items.size()) >= request.limit) return continuation();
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
                        Json bindings = Json::array();
                        for (const auto &binding : src.bindings) {
                            Json target = {{"target", binding.target}};
                            if (binding.release) target["release"] = *binding.release;
                            bindings.push_back(std::move(target));
                        }
                        Json row = {
                            {"listing", listing},
                            {"recording", recording},
                            {"source", src.id},
                            {"kind", src.kind == RecordingSourceKind::File ? "file" : "listing"},
                            {"private", src.privateSource},
                            {"bindings", std::move(bindings)},
                        };
                        if (src.kind == RecordingSourceKind::File && allowFileLocators && request.includeFileLocators) {
                            const auto loc = core->fileLocator(src.id);
                            if (!loc) return std::unexpected(readError(loc.error()));
                            if (*loc && !(*loc)->empty()) row["locator"] = **loc;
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
                                                          const Json &params,
                                                          const QStringList &allowedServices)
{
    if (!params.is_object()) return std::unexpected(u"invalid_library_request"_s);
    if (connectionId.toStdString() == ExtensionCatalogue::extensionOwnerAccountToken)
        return std::unexpected(u"invalid_library_request"_s);
    std::vector<std::string> allowedServiceList;
    allowedServiceList.reserve(static_cast<std::size_t>(allowedServices.size()));
    for (const QString &svc : allowedServices)
        allowedServiceList.push_back(svc.toStdString());
    static const QSet<QString> allowedTop{
        u"connection"_s, u"generation"_s, u"operation_id"_s, u"command"_s, u"expected_revision"_s, u"args"_s,
    };
    for (auto it = params.begin(); it != params.end(); ++it) {
        if (!allowedTop.contains(QString::fromStdString(it.key())))
            return std::unexpected(u"invalid_library_request"_s);
    }

    const QString operationId = jsonqt::qstr(params, "operation_id");
    const QString commandName = jsonqt::qstr(params, "command");
    if (operationId.isEmpty() || operationId.size() > 80 || hasUnsafeCharacters(operationId))
        return std::unexpected(u"invalid_library_request"_s);
    qint64 expectedRev = -1;
    const Json *expectedRevVal = jsonqt::findField(params, "expected_revision");
    if (!expectedRevVal || !readNonNegativeInt(*expectedRevVal, expectedRev))
        return std::unexpected(u"invalid_library_request"_s);
    const Json *argsPtr = jsonqt::findField(params, "args");
    if (!argsPtr || !argsPtr->is_object())
        return std::unexpected(u"invalid_library_request"_s);
    const Json &args = *argsPtr;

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
        for (auto it = args.begin(); it != args.end(); ++it)
            if (!allowedArgs.contains(QString::fromStdString(it.key()))) return std::unexpected(u"invalid_library_request"_s);
        if (const Json *playNextVal = jsonqt::findField(args, "play_next"); playNextVal && !playNextVal->is_boolean())
            return std::unexpected(u"invalid_library_request"_s);
        parsed.playNext = jsonqt::boolField(args, "play_next", false);
        const Json *itemsPtr = jsonqt::findField(args, "items");
        if (!itemsPtr || !itemsPtr->is_array())
            return std::unexpected(u"invalid_library_request"_s);
        const Json &items = *itemsPtr;
        if (items.empty() || static_cast<int>(items.size()) > maxEnqueueItems)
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
        cmd.occurrences.reserve(items.size());

        for (const auto &obj : items) {
            if (!obj.is_object()) return std::unexpected(u"invalid_library_request"_s);
            for (auto it = obj.begin(); it != obj.end(); ++it)
                if (!allowedItemKeys.contains(QString::fromStdString(it.key()))) return std::unexpected(u"invalid_library_request"_s);

            const QString item = jsonqt::qstr(obj, "item");
            const QString listing = jsonqt::qstr(obj, "listing");
            const QString recording = jsonqt::qstr(obj, "recording");
            const QString title = jsonqt::qstr(obj, "title");
            const QString artist = jsonqt::qstr(obj, "artist");
            const QString albumArtist = jsonqt::qstr(obj, "album_artist");
            const QString album = jsonqt::qstr(obj, "album");
            const QString date = jsonqt::qstr(obj, "date");
            const QString codec = jsonqt::qstr(obj, "codec");
            const QString attribution = jsonqt::qstr(obj, "source_attribution");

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
            if (const Json *v = jsonqt::findField(obj, "duration_ms"); v && !readNonNegativeInt(*v, durationMs))
                return std::unexpected(u"invalid_library_request"_s);
            if (const Json *v = jsonqt::findField(obj, "track_number"); v && !readNonNegativeInt(*v, trackNumber, 9999))
                return std::unexpected(u"invalid_library_request"_s);
            if (const Json *v = jsonqt::findField(obj, "disc_number"); v && !readNonNegativeInt(*v, discNumber, 999))
                return std::unexpected(u"invalid_library_request"_s);
            if (const Json *v = jsonqt::findField(obj, "sample_rate_hz"); v && !readNonNegativeInt(*v, sampleRate, 20000000))
                return std::unexpected(u"invalid_library_request"_s);
            if (const Json *v = jsonqt::findField(obj, "bit_depth"); v && !readNonNegativeInt(*v, bitDepth, 128))
                return std::unexpected(u"invalid_library_request"_s);
            if (const Json *v = jsonqt::findField(obj, "channels"); v && !readNonNegativeInt(*v, channels, 64))
                return std::unexpected(u"invalid_library_request"_s);

            QString artRef, artSha;
            qint64 artW = 0, artH = 0;
            if (const Json *artVal = jsonqt::findField(obj, "artwork"); artVal && !artVal->is_null()) {
                if (!artVal->is_object())
                    return std::unexpected(u"invalid_library_request"_s);
                const Json &artObj = *artVal;
                static const QSet<QString> allowedArtKeys{u"ref"_s, u"sha256"_s, u"width"_s, u"height"_s, u"attribution"_s};
                for (auto it = artObj.begin(); it != artObj.end(); ++it)
                    if (!allowedArtKeys.contains(QString::fromStdString(it.key()))) return std::unexpected(u"invalid_library_request"_s);
                artRef = jsonqt::qstr(artObj, "ref");
                if (!validPlainText(artRef, 512, false))
                    return std::unexpected(u"invalid_library_request"_s);
                if (jsonqt::hasField(artObj, "sha256")) {
                    artSha = jsonqt::qstr(artObj, "sha256");
                    if (!validHex64(artSha)) return std::unexpected(u"invalid_library_request"_s);
                }
                if (const Json *v = jsonqt::findField(artObj, "width"); v && (!readNonNegativeInt(*v, artW, 16384) || artW <= 0))
                    return std::unexpected(u"invalid_library_request"_s);
                if (const Json *v = jsonqt::findField(artObj, "height"); v && (!readNonNegativeInt(*v, artH, 16384) || artH <= 0))
                    return std::unexpected(u"invalid_library_request"_s);
            }

            const QString mediaItem = item.isEmpty() ? listing : item;
            const std::string mediaUri = MediaRef{extensionId.toStdString(), mediaItem.toStdString()}.toUri();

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
            setMember(privateHints, "media_uri", stringValue(mediaUri));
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
        for (auto it = args.begin(); it != args.end(); ++it)
            if (!allowedArgs.contains(QString::fromStdString(it.key()))) return std::unexpected(u"invalid_library_request"_s);

        const QString listing = jsonqt::qstr(args, "listing");
        const QString recording = jsonqt::qstr(args, "recording");
        if (!validTypeId(listing, "listing") || !validTypeId(recording, "recording"))
            return std::unexpected(u"invalid_library_request"_s);
        const Json *evidenceVal = jsonqt::findField(args, "evidence");
        if (!evidenceVal || !evidenceVal->is_object() || evidenceVal->empty())
            return std::unexpected(u"invalid_library_request"_s);

        auto cbor = jsonToCbor(*evidenceVal);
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

Json formatCommandReply(const ParsedCommand &parsed,
                        const CoreCommandOutcome &outcome,
                        const std::optional<ExtensionConnectionRef> &connection)
{
    Json reply = connection ? connection->toJson() : Json::object();
    reply["operation_id"] = jsonqt::jstr(parsed.operationId);
    if (outcome.acceptedFrontier)
        reply["revision"] = static_cast<qint64>(*outcome.acceptedFrontier);
    reply["replayed"] = outcome.replayed;
    if (parsed.commandName == u"enqueue"_s) {
        Json occurrences = Json::array();
        for (const auto &id : outcome.occurrenceIds)
            occurrences.push_back(id);
        reply["occurrences"] = std::move(occurrences);
    } else if (parsed.commandName == u"propose-link"_s && outcome.linkProposal) {
        reply["link"] = outcome.linkProposal->link;
        reply["evidence"] = outcome.linkProposal->evidence;
        reply["state"] = outcome.linkProposal->state;
    }
    return reply;
}

} // namespace ExtensionLibrary

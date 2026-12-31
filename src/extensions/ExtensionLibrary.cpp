#include "extensions/ExtensionLibrary.h"

#include "core/MediaRef.h"
#include "musicdata/CodecError.h"
#include "musicdata/ReaderRules.h"
#include "musicdata/TransformRecords.h"
#include "musicdata/TypeId.h"
#include "native/Crypto.h"
#include "native/Json.h"
#include "native/Utf8.h"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <limits>
#include <string>
#include <string_view>
#include <unordered_set>

using muzaiten::native::Json;

namespace ExtensionLibrary {
namespace {

using namespace muzaiten::domain;
using namespace muzaiten::musicdata;

bool hasUnsafeCharacters(std::string_view text)
{
    for (const char ch : text) {
        const auto u = static_cast<unsigned char>(ch);
        if (u == 0 || (u < 0x20u && ch != '\t')) return true;
    }
    return false;
}

bool containsUrl(std::string_view text)
{
    return text.find("://") != std::string_view::npos;
}

bool validPlainText(std::string_view text, std::size_t maxLen = 512, bool allowEmpty = true)
{
    if (text.empty()) return allowEmpty;
    return muzaiten::native::countUtf8CodePoints(text) <= maxLen
        && muzaiten::native::isValidUtf8(text)
        && !hasUnsafeCharacters(text) && !containsUrl(text);
}

bool isSecretFieldName(std::string_view name)
{
    const std::string lower = muzaiten::native::toLowerAscii(name);
    return lower == "url" || lower == "uri" || lower == "token"
        || lower == "access_token" || lower == "refresh_token"
        || lower == "credentials" || lower == "authorization"
        || lower == "password" || lower == "secret"
        || lower == "lease" || lower == "lease_id";
}

bool validTypeId(std::string_view text, std::string_view expectedPrefix)
{
    if (text.empty() || text.size() > 128) return false;
    try {
        const auto parsed = TypeId::parse(text);
        return parsed.prefix == expectedPrefix;
    } catch (const CodecError &) {
        return false;
    }
}

bool validHex64(std::string_view text)
{
    if (text.size() != 64) return false;
    for (const char ch : text) {
        if (!((ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f'))) return false;
    }
    return true;
}

bool readNonNegativeInt(const Json &value, std::int64_t &out, std::int64_t maxVal = std::numeric_limits<std::int64_t>::max())
{
    if (!value.is_number()) return false;
    const auto integer = muzaiten::native::getInt64(value);
    if (!integer || *integer < 0 || *integer > 9007199254740991LL || *integer > maxVal) return false;
    out = *integer;
    return true;
}

std::expected<Value, std::string> jsonToCbor(const Json &input, int depth = 0)
{
    if (depth > 8) return std::unexpected(std::string("invalid_library_request"));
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
        if (!std::isfinite(d)) return std::unexpected(std::string("invalid_library_request"));
        char buf[64]{};
        const auto [ptr, ec] = std::to_chars(buf, buf + sizeof(buf), d, std::chars_format::general, 17);
        if (ec != std::errc{}) return std::unexpected(std::string("invalid_library_request"));
        return stringValue(std::string_view(buf, static_cast<std::size_t>(ptr - buf)));
    }
    if (input.is_string()) {
        const std::string &s = input.get_ref<const std::string &>();
        if (!validPlainText(s, 2048, true)) return std::unexpected(std::string("invalid_library_request"));
        return stringValue(s);
    }
    if (input.is_array()) {
        Value::Array array;
        if (input.size() > 128) return std::unexpected(std::string("invalid_library_request"));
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
        if (input.size() > 64) return std::unexpected(std::string("invalid_library_request"));
        for (auto it = input.begin(); it != input.end(); ++it) {
            const std::string &key = it.key();
            if (!validPlainText(key, 128, false) || isSecretFieldName(key))
                return std::unexpected(std::string("invalid_library_request"));
            auto converted = jsonToCbor(it.value(), depth + 1);
            if (!converted) return std::unexpected(converted.error());
            setMember(map, key, std::move(*converted));
        }
        return map;
    }
    return std::unexpected(std::string("invalid_library_request"));
}

std::string personalStateName(PersonalState state)
{
    switch (state) {
    case PersonalState::Unobserved: return "unobserved";
    case PersonalState::Set: return "set";
    case PersonalState::Cleared: return "cleared";
    case PersonalState::Erased: return "erased";
    case PersonalState::Withheld: return "withheld";
    }
    return "unobserved";
}

std::string coreText(const Value *body, std::string_view field)
{
    return std::string(text(member(body, field)));
}

CoreResult<bool> ownsListingForAccount(const CoreStore &core, const std::string &extensionId,
                                       const std::string &connectionId,
                                       const std::unordered_set<std::string> &allowedConnections,
                                       std::span<const std::string> allowedServices,
                                       const std::string &listing)
{
    if (allowedConnections.empty())
        return core.ownsListing(extensionId, connectionId, listing, allowedServices);
    if (!connectionId.empty()) {
        const auto direct = core.ownsListing(extensionId, connectionId, listing, allowedServices);
        if (!direct || *direct) return direct;
    }
    for (const auto &candidate : allowedConnections) {
        if (candidate == connectionId) continue;
        const auto owned = core.ownsListing(extensionId, candidate, listing, allowedServices);
        if (!owned || *owned) return owned;
    }
    return false;
}

CoreResult<std::optional<std::string>> listingForResolvedSubjectForAccount(
    const CoreStore &core, const std::string &extensionId, const std::string &connectionId,
    const std::unordered_set<std::string> &allowedConnections, std::span<const std::string> allowedServices,
    const std::string &subjectId, const CoreViewOptions &options)
{
    if (allowedConnections.empty())
        return core.listingForResolvedSubject(extensionId, connectionId, subjectId, options, allowedServices);
    if (!connectionId.empty()) {
        const auto direct = core.listingForResolvedSubject(
            extensionId, connectionId, subjectId, options, allowedServices);
        if (!direct || direct->has_value()) return direct;
    }
    for (const auto &candidate : allowedConnections) {
        if (candidate == connectionId) continue;
        const auto found = core.listingForResolvedSubject(
            extensionId, candidate, subjectId, options, allowedServices);
        if (!found || found->has_value()) return found;
    }
    return std::optional<std::string>{};
}

CoreResult<std::vector<std::string>> listingResolvedSubjectsForAccount(
    const CoreStore &core, const std::string &extensionId, const std::string &connectionId,
    const std::unordered_set<std::string> &allowedConnections, std::span<const std::string> allowedServices,
    const std::string &listingId, const CoreViewOptions &options)
{
    if (allowedConnections.empty())
        return core.listingResolvedSubjects(extensionId, connectionId, listingId, options, allowedServices);
    if (!connectionId.empty()) {
        const auto direct = core.listingResolvedSubjects(
            extensionId, connectionId, listingId, options, allowedServices);
        if (!direct || !direct->empty()) return direct;
    }
    for (const auto &candidate : allowedConnections) {
        if (candidate == connectionId) continue;
        const auto found = core.listingResolvedSubjects(
            extensionId, candidate, listingId, options, allowedServices);
        if (!found || !found->empty()) return found;
    }
    return std::vector<std::string>{};
}

CoreResult<bool> ownsOccurrence(const std::string &extensionId, const std::string &connectionId,
                                const std::unordered_set<std::string> &allowedConnections,
                                std::span<const std::string> allowedServices,
                                const std::string &rowExtension,
                                const std::string &rowConnection, const std::string &listing, const CoreStore &core)
{
    const auto connMatches = [&](const std::string &candidate) {
        if (candidate.empty()) return connectionId.empty();
        return candidate == connectionId || allowedConnections.contains(candidate);
    };
    if (!rowExtension.empty() && rowExtension != extensionId) return false;
    if (!rowConnection.empty() && !connMatches(rowConnection)) return false;
    if (!listing.empty())
        return ownsListingForAccount(core, extensionId, connectionId, allowedConnections, allowedServices, listing);
    return rowExtension == extensionId && connMatches(rowConnection);
}

CoreResult<Json> occurrenceJsonFromCore(const CorePlaylistOccurrence &row, const std::string &extensionId,
                                        const std::string &connectionId,
                                        const std::unordered_set<std::string> &allowedConnections,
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
        if (auto value = coreText(qHints, key); !value.empty()) return value;
        return coreText(qFields, key);
    };
    const auto hintUint = [&](std::string_view key) -> const std::uint64_t * {
        if (const auto *n = get<std::uint64_t>(member(qHints, key))) return n;
        return get<std::uint64_t>(member(qFields, key));
    };
    const std::string id = coreText(&body, "id");
    const std::string recording = coreText(&body, "recording");
    const std::string boundTo = coreText(&body, "bound_to");
    const std::string extField = hintText("extension");
    const std::string nativeConn = coreText(&body, "connection");
    const std::string connField = !nativeConn.empty() ? nativeConn : hintText("extension_connection");
    const std::string mediaUri = hintText("media_uri");
    const std::string listingField = hintText("extension_listing");
    const std::string effectiveListing = boundTo.starts_with("listing_") ? boundTo : listingField;
    if (!hintText("local_hint").empty()
        || (!listingField.empty() && listingField != effectiveListing)) return Json::object();
    const auto ref = MediaRef::fromUri(mediaUri);
    if (!mediaUri.empty() && (!ref || ref->extensionId != extensionId)) return Json::object();
    const auto owned = ownsOccurrence(extensionId, connectionId, allowedConnections, allowedServices,
        extField.empty() && ref ? ref->extensionId : extField,
        connField, effectiveListing, core);
    if (!owned) return std::unexpected(owned.error());
    if (!*owned) return Json::object();
    // A row added by listing alone names the listing in its media address.
    const bool namesListing = ref && ref->item == effectiveListing;
    std::string itemId = ref && !namesListing ? ref->item : std::string{};
    if (itemId.empty() && !effectiveListing.empty()) {
        if (const auto held = core.find(effectiveListing); held && *held) {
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
    displayTrack.path = !mediaUri.empty() && !namesListing
        ? mediaUri
        : (!itemId.empty() ? MediaRef{extField.empty() ? extensionId : extField, itemId}.toUri() : std::string{});
    displayTrack.title = coreText(display, "title");
    displayTrack.artistName = coreText(display, "artist");
    displayTrack.albumTitle = coreText(display, "album");
    if (durationPtr) displayTrack.durationMs = static_cast<std::int64_t>(*durationPtr);
    displayTrack.extensionListingId = effectiveListing;
    displayTrack.extensionConnectionId = connField;
    if (!recording.empty()) {
        displayTrack.localCatalogue.emplace();
        displayTrack.localCatalogue->recording = recording;
    }
    if (const auto *maskPtr = hintUint("account_display_mask"); maskPtr && *maskPtr != 0) {
        displayTrack.extensionAccountDisplayMask = static_cast<std::uint32_t>(*maskPtr);
        displayTrack.extensionAccountDisplayExtension = hintText("account_display_extension");
        displayTrack.extensionAccountDisplayAccount = hintText("account_display_account");
    }
    const auto safeDisplay = extensionFacingDisplayFields(
        displayTrack, extensionId, connectionId, allowedConnections,
        &core, routing, publicCacheLookup, &viewOptions);
    Json entry = {
        {"occurrence", id},
        {"position", static_cast<std::int64_t>(row.place)},
        {"title", safeDisplay.title},
        {"artist", safeDisplay.artistName},
        {"album", safeDisplay.albumTitle},
    };
    if (durationPtr || safeDisplay.durationMs > 0)
        entry["duration_ms"] = safeDisplay.durationMs;
    if (!recording.empty()) entry["recording"] = recording;
    if (!effectiveListing.empty()) entry["listing"] = effectiveListing;
    if (!itemId.empty()) entry["item"] = itemId;
    const std::string attribution = hintText("source_attribution");
    if (!attribution.empty()) entry["source_attribution"] = attribution;
    const std::string artworkRef = hintText("artwork_ref");
    if (!artworkRef.empty()) {
        Json art = {{"ref", artworkRef}};
        const std::string sha = hintText("artwork_sha256");
        if (!sha.empty()) art["sha256"] = sha;
        if (const auto *w = hintUint("artwork_width"); w && *w > 0)
            art["width"] = static_cast<std::int64_t>(*w);
        if (const auto *h = hintUint("artwork_height"); h && *h > 0)
            art["height"] = static_cast<std::int64_t>(*h);
        entry["artwork"] = std::move(art);
    }
    return entry;
}

CoreResult<Json> occurrenceJsonFromTrack(const Track &track, std::size_t position, const std::string &extensionId,
                                         const std::string &connectionId,
                                         const std::unordered_set<std::string> &allowedConnections,
                                         std::span<const std::string> allowedServices,
                                         const ServiceRoutingTable *routing, const CoreStore &core,
                                         const CoreViewOptions &viewOptions,
                                         const PublicMetadataCacheLookup &publicCacheLookup)
{
    std::optional<MediaRef> ref;
    std::string rowExtension;
    std::string rowConnection;
    if (routing) {
        const auto route = routing->routeTrack(track, ServiceRoutingTable::TrackUse::ExtensionAction);
        if (route.status != ServiceRouteResult::Status::Routed) return Json::object();
        ref = MediaRef::fromUri(route.uri);
        rowExtension = route.extensionId;
        rowConnection = (track.isPublicExtensionListing() && !track.extensionListingId.empty())
            ? std::string{}
            : route.connectionId;
    } else {
        ref = MediaRef::fromUri(track.path);
        rowExtension = ref ? ref->extensionId : std::string{};
        rowConnection = track.extensionConnectionId;
    }
    if (!ref) return Json::object();
    const auto owned = ownsOccurrence(extensionId, connectionId, allowedConnections, allowedServices,
        rowExtension, rowConnection, track.extensionListingId, core);
    if (!owned) return std::unexpected(owned.error());
    if (!*owned) return Json::object();
    const auto display = extensionFacingDisplayFields(
        track, extensionId, connectionId, allowedConnections,
        &core, routing, publicCacheLookup, &viewOptions);
    Json entry = {
        {"occurrence", track.queueOccurrenceId},
        {"position", static_cast<std::int64_t>(position)},
        {"item", ref->item},
        {"title", display.title},
        {"artist", display.artistName},
        {"album", display.albumTitle},
        {"duration_ms", display.durationMs},
    };
    if (track.localCatalogue && !track.localCatalogue->recording.empty())
        entry["recording"] = track.localCatalogue->recording;
    if (!track.extensionListingId.empty()) entry["listing"] = track.extensionListingId;
    if (!track.sourceAttribution.empty()) entry["source_attribution"] = track.sourceAttribution;
    if (!track.extensionArtworkRef.empty()) {
        Json art = {{"ref", track.extensionArtworkRef}};
        if (!track.extensionArtworkSha256.empty()) art["sha256"] = track.extensionArtworkSha256;
        if (track.extensionArtworkWidth > 0) art["width"] = track.extensionArtworkWidth;
        if (track.extensionArtworkHeight > 0) art["height"] = track.extensionArtworkHeight;
        entry["artwork"] = std::move(art);
    }
    return entry;
}

} // namespace

std::expected<ReadRequest, std::string> parseReadRequest(const Json &params, bool allowFileLocators)
{
    if (!params.is_object()) return std::unexpected(std::string("invalid_library_request"));
    static const std::unordered_set<std::string_view> allowedKeys{
        "connection", "generation", "query", "limit", "cursor",
        "listings", "listing", "subjects", "include_file_locators",
    };
    for (auto it = params.begin(); it != params.end(); ++it) {
        if (!allowedKeys.contains(it.key()))
            return std::unexpected(std::string("invalid_library_request"));
    }
    ReadRequest req;
    const std::string query = muzaiten::native::getString(params, "query");
    if (query == "sources") req.query = ReadRequest::Query::Sources;
    else if (query == "personal") req.query = ReadRequest::Query::Personal;
    else if (query == "queue-occurrences") req.query = ReadRequest::Query::QueueOccurrences;
    else return std::unexpected(std::string("invalid_library_request"));

    if (const Json *limitVal = muzaiten::native::findField(params, "limit")) {
        std::int64_t limit = 0;
        if (!readNonNegativeInt(*limitVal, limit, maxPageLimit) || limit < 1)
            return std::unexpected(std::string("invalid_library_request"));
        req.limit = static_cast<int>(limit);
    }
    if (const Json *cursorVal = muzaiten::native::findField(params, "cursor"); cursorVal && !cursorVal->is_null()) {
        if (!cursorVal->is_string())
            return std::unexpected(std::string("invalid_library_request"));
        req.cursor = cursorVal->get<std::string>();
        if (req.cursor.empty() || req.cursor.size() > 128 || hasUnsafeCharacters(req.cursor))
            return std::unexpected(std::string("stale_cursor"));
    }

    if (const Json *locVal = muzaiten::native::findField(params, "include_file_locators")) {
        if (req.query != ReadRequest::Query::Sources || !locVal->is_boolean())
            return std::unexpected(std::string("invalid_library_request"));
        req.includeFileLocators = locVal->get<bool>();
        if (req.includeFileLocators && !allowFileLocators)
            return std::unexpected(std::string("capability_denied"));
    }

    const auto parseIdList = [&](std::string_view key, std::vector<std::string> &target, std::string_view requiredPrefix) -> bool {
        const Json *val = muzaiten::native::findField(params, key);
        if (!val) return true;
        if (!val->is_array()) return false;
        if (static_cast<int>(val->size()) > maxPageLimit) return false;
        for (const auto &entry : *val) {
            if (!entry.is_string()) return false;
            const std::string &id = entry.get_ref<const std::string &>();
            if (id.empty() || id.size() > 128 || hasUnsafeCharacters(id)) return false;
            if (!requiredPrefix.empty() && !validTypeId(id, requiredPrefix)) return false;
            target.push_back(id);
        }
        return true;
    };

    if (req.query == ReadRequest::Query::Sources) {
        if (params.contains("subjects")) return std::unexpected(std::string("invalid_library_request"));
        if (const Json *listingVal = muzaiten::native::findField(params, "listing")) {
            if (params.contains("listings") || !listingVal->is_string())
                return std::unexpected(std::string("invalid_library_request"));
            const std::string &id = listingVal->get_ref<const std::string &>();
            if (!validTypeId(id, "listing")) return std::unexpected(std::string("invalid_library_request"));
            req.listings.push_back(id);
        } else if (!parseIdList("listings", req.listings, "listing")) {
            return std::unexpected(std::string("invalid_library_request"));
        }
    } else if (req.query == ReadRequest::Query::Personal) {
        if (const Json *listingVal = muzaiten::native::findField(params, "listing")) {
            if (params.contains("listings") || !listingVal->is_string())
                return std::unexpected(std::string("invalid_library_request"));
            const std::string &id = listingVal->get_ref<const std::string &>();
            if (!validTypeId(id, "listing")) return std::unexpected(std::string("invalid_library_request"));
            req.listings.push_back(id);
        } else if (!parseIdList("listings", req.listings, "listing")) {
            return std::unexpected(std::string("invalid_library_request"));
        }
        if (!parseIdList("subjects", req.subjects, {}))
            return std::unexpected(std::string("invalid_library_request"));
        if (!req.listings.empty() && !req.subjects.empty())
            return std::unexpected(std::string("invalid_library_request"));
    } else {
        if (params.contains("listings") || params.contains("listing") || params.contains("subjects"))
            return std::unexpected(std::string("invalid_library_request"));
    }

    Json digestObj = {
        {"query", query},
        {"listings", muzaiten::native::toJsonStringArray(req.listings)},
        {"subjects", muzaiten::native::toJsonStringArray(req.subjects)},
        {"include_file_locators", req.includeFileLocators},
    };
    const std::string digestPayload = muzaiten::native::dumpJson(digestObj);
    const auto digest = muzaiten::native::sha256Bytes(digestPayload);
    req.queryDigest.assign(reinterpret_cast<const char *>(digest.data()), digest.size());
    return req;
}

std::expected<ReadResponse, std::string> executeRead(const CorePath &corePath, const std::string &extensionId,
                                                     const std::string &connectionId, const ReadRequest &request,
                                                     ReadPosition position, bool allowFileLocators,
                                                     const std::vector<Track> &liveQueueFallback,
                                                     const std::function<bool()> &cancelled,
                                                     std::shared_ptr<const ServiceRoutingTable> routing,
                                                     PublicMetadataCacheLookup publicCacheLookup)
{
    constexpr int listingWindow = 32;
    constexpr int queueWindow = 128;
    constexpr std::size_t maxExpandedRows = 256;
    constexpr std::size_t maxRowBytes = 64 * 1024;
    constexpr std::size_t maxPageBytes = 512 * 1024;
    const auto readError = [&](const CoreError &error) -> std::string {
        if (error.code == CoreErrorCode::Cancelled && !cancelled()) return "resource_limit";
        return mapCoreError(error);
    };
    if (cancelled()) return std::unexpected(std::string("canceled"));
    auto core = CoreStore::openBoundedSnapshot(corePath, cancelled, 500000);
    if (!core) return std::unexpected(readError(core.error()));
    const auto install = core->installation();
    if (!install) return std::unexpected(readError(install.error()));
    const CoreViewOptions options{{}, cancelled, 4096, 1024 * 1024};
    if (connectionId == ExtensionCatalogue::extensionOwnerAccountToken)
        return std::unexpected(std::string("stale_connection"));
    std::vector<std::string> allowedServices;
    std::unordered_set<std::string> allowedConnections;
    if (!connectionId.empty()) allowedConnections.insert(connectionId);
    if (routing) {
        allowedServices = routing->declaredServices(extensionId);
        if (const auto entry = routing->extension(extensionId);
            entry && entry->activeConnectionId == connectionId) {
            if (!entry->activeAccountId.empty()) allowedConnections.insert(entry->activeAccountId);
            for (const auto &cid : entry->activeAccountConnectionIds) {
                if (!cid.empty()) allowedConnections.insert(cid);
            }
        }
    }
    ReadResponse response;
    response.revision = install->frontier;
    if (position.revision && *position.revision != response.revision) return std::unexpected(std::string("stale_cursor"));
    response.next = position;
    response.next.revision = response.revision;
    std::size_t bytes = 0;
    bool oversized = false;
    const auto append = [&](Json row) {
        if (static_cast<int>(response.items.size()) >= request.limit) return false;
        const std::size_t size = muzaiten::native::dumpJson(row).size() + 1;
        if (size > maxRowBytes) { oversized = true; return false; }
        if (bytes + size > maxPageBytes) return false;
        response.items.push_back(std::move(row));
        bytes += size;
        return true;
    };
    const auto continuation = [&]() -> std::expected<ReadResponse, std::string> {
        if (oversized) return std::unexpected(std::string("resource_limit"));
        response.hasMore = true;
        return response;
    };
    if (request.query == ReadRequest::Query::QueueOccurrences) {
        const auto page = core->currentQueuePage(position.queuePlace, queueWindow + 1);
        if (!page) return std::unexpected(readError(page.error()));
        if (*page) {
            int visited = 0;
            for (const auto &row : **page) {
                if (cancelled()) return std::unexpected(std::string("canceled"));
                if (++visited > queueWindow) return continuation();
                auto item = occurrenceJsonFromCore(row, extensionId, connectionId, allowedConnections, allowedServices,
                                                   routing.get(), *core, options, publicCacheLookup);
                if (!item) return std::unexpected(readError(item.error()));
                if (!item->empty() && !append(std::move(*item))) return continuation();
                response.next.queuePlace = row.place + 1;
            }
        } else {
            const auto end = std::min(liveQueueFallback.size(), position.queuePlace + static_cast<std::size_t>(queueWindow));
            for (auto i = position.queuePlace; i < end; ++i) {
                if (cancelled()) return std::unexpected(std::string("canceled"));
                auto item = occurrenceJsonFromTrack(liveQueueFallback[i], i, extensionId, connectionId,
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
    const auto personal = [&](const SubjectPair &pair) -> std::expected<Json, std::string> {
        const auto views = core->personalViews(install->listener, std::span(&pair.second, 1), {}, options);
        if (!views) return std::unexpected(readError(views.error()));
        const auto &view = views->front();
        Json rating = {{"state", personalStateName(view.active.state)}};
        if (view.active.score) rating["score"] = static_cast<int>(*view.active.score);
        Json preference = {{"state", personalStateName(view.preference.state)}};
        if (view.preference.value)
            preference["value"] = *view.preference.value == Preference::Like ? "like" : "dislike";
        return Json{
            {"listing", pair.first}, {"subject", view.subject},
            {"canonical_subject", view.ratings.canonicalSubject},
            {"rating", std::move(rating)}, {"preference", std::move(preference)},
        };
    };

    if (!request.subjects.empty()) {
        std::vector<SubjectPair> subjects;
        for (const auto &requested : request.subjects) {
            if (cancelled()) return std::unexpected(std::string("canceled"));
            const auto listing = listingForResolvedSubjectForAccount(
                *core, extensionId, connectionId, allowedConnections, allowedServices, requested, options);
            if (!listing) return std::unexpected(readError(listing.error()));
            if (!*listing) return std::unexpected(std::string("scope_denied"));
            subjects.emplace_back(**listing, requested);
        }
        for (auto i = position.offset; i < request.subjects.size(); ++i) {
            auto row = personal(subjects[i]);
            if (!row) return std::unexpected(row.error());
            if (!append(std::move(*row))) return continuation();
            ++response.next.offset;
        }
        return response;
    }

    std::vector<std::string> candidates;
    if (request.listings.empty()) {
        const auto page = core->listingCandidates(position.afterListing, listingWindow + 1);
        if (!page) return std::unexpected(readError(page.error()));
        candidates = *page;
    } else {
        // Validate the complete explicit scope before emitting any part of it.
        for (const auto &listing : request.listings) {
            const auto owned = ownsListingForAccount(
                *core, extensionId, connectionId, allowedConnections, allowedServices, listing);
            if (!owned) return std::unexpected(readError(owned.error()));
            if (!*owned) return std::unexpected(std::string("scope_denied"));
            if (listing > position.afterListing) candidates.push_back(listing);
        }
        std::ranges::sort(candidates);
        candidates.erase(std::unique(candidates.begin(), candidates.end()), candidates.end());
    }

    int visited = 0;
    for (const auto &listing : candidates) {
        if (cancelled()) return std::unexpected(std::string("canceled"));
        if (++visited > listingWindow || static_cast<int>(response.items.size()) >= request.limit) return continuation();
        const auto owned = ownsListingForAccount(
            *core, extensionId, connectionId, allowedConnections, allowedServices, listing);
        if (!owned) return std::unexpected(readError(owned.error()));
        if (*owned) {
            const auto subjects = listingResolvedSubjectsForAccount(
                *core, extensionId, connectionId, allowedConnections, allowedServices, listing, options);
            if (!subjects) return std::unexpected(readError(subjects.error()));
            if (subjects->size() > maxExpandedRows) return std::unexpected(std::string("resource_limit"));
            std::size_t count = 0;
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
                        if (cancelled()) return std::unexpected(std::string("canceled"));
                        if (src.kind == RecordingSourceKind::Listing && src.privateSource) {
                            const auto owns = ownsListingForAccount(
                                *core, extensionId, connectionId, allowedConnections, allowedServices, src.id);
                            if (!owns) return std::unexpected(readError(owns.error()));
                            if (!*owns) continue;
                        }
                        if (count >= maxExpandedRows) return std::unexpected(std::string("resource_limit"));
                        if (count++ < response.next.offset) continue;
                        if (static_cast<int>(src.bindings.size()) > maxPageLimit) return std::unexpected(std::string("resource_limit"));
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
        response.next.afterListing = listing;
        response.next.offset = 0;
    }
    return response;
}

std::expected<ParsedCommand, std::string> parseCommandRequest(const std::string &extensionId,
                                                              const std::string &connectionId,
                                                              const Json &params,
                                                              const std::vector<std::string> &allowedServices)
{
    if (!params.is_object()) return std::unexpected(std::string("invalid_library_request"));
    if (connectionId == ExtensionCatalogue::extensionOwnerAccountToken)
        return std::unexpected(std::string("invalid_library_request"));
    static const std::unordered_set<std::string_view> allowedTop{
        "connection", "generation", "operation_id", "command", "expected_revision", "args",
    };
    for (auto it = params.begin(); it != params.end(); ++it) {
        if (!allowedTop.contains(it.key()))
            return std::unexpected(std::string("invalid_library_request"));
    }

    const std::string operationId = muzaiten::native::getString(params, "operation_id");
    const std::string commandName = muzaiten::native::getString(params, "command");
    if (operationId.empty() || operationId.size() > 80 || hasUnsafeCharacters(operationId))
        return std::unexpected(std::string("invalid_library_request"));
    std::int64_t expectedRev = -1;
    const Json *expectedRevVal = muzaiten::native::findField(params, "expected_revision");
    if (!expectedRevVal || !readNonNegativeInt(*expectedRevVal, expectedRev))
        return std::unexpected(std::string("invalid_library_request"));
    const Json *argsPtr = muzaiten::native::findField(params, "args");
    if (!argsPtr || !argsPtr->is_object())
        return std::unexpected(std::string("invalid_library_request"));
    const Json &args = *argsPtr;

    const std::string clientId = "ext:" + extensionId + ":" + operationId;
    if (clientId.size() > 128)
        return std::unexpected(std::string("invalid_library_request"));

    ParsedCommand parsed;
    parsed.operationId = operationId;
    parsed.commandName = commandName;
    parsed.coreCommand.id = clientId;
    parsed.coreCommand.expectedFrontier = static_cast<std::uint64_t>(expectedRev);

    if (commandName == "enqueue") {
        static const std::unordered_set<std::string_view> allowedArgs{"items", "play_next"};
        for (auto it = args.begin(); it != args.end(); ++it)
            if (!allowedArgs.contains(it.key())) return std::unexpected(std::string("invalid_library_request"));
        if (const Json *playNextVal = muzaiten::native::findField(args, "play_next"); playNextVal && !playNextVal->is_boolean())
            return std::unexpected(std::string("invalid_library_request"));
        parsed.playNext = muzaiten::native::getBool(args, "play_next", false);
        const Json *itemsPtr = muzaiten::native::findField(args, "items");
        if (!itemsPtr || !itemsPtr->is_array())
            return std::unexpected(std::string("invalid_library_request"));
        const Json &items = *itemsPtr;
        if (items.empty() || static_cast<int>(items.size()) > maxEnqueueItems)
            return std::unexpected(std::string("invalid_library_request"));

        static const std::unordered_set<std::string_view> allowedItemKeys{
            "item", "listing", "recording", "title", "artist", "album_artist",
            "album", "date", "codec", "duration_ms", "track_number", "disc_number",
            "sample_rate_hz", "bit_depth", "channels", "artwork", "source_attribution",
        };
        AppendQueueOccurrences cmd;
        cmd.extension = extensionId;
        cmd.connection = connectionId;
        cmd.playNext = parsed.playNext;
        cmd.allowedServices = allowedServices;
        cmd.occurrences.reserve(items.size());

        for (const auto &obj : items) {
            if (!obj.is_object()) return std::unexpected(std::string("invalid_library_request"));
            for (auto it = obj.begin(); it != obj.end(); ++it)
                if (!allowedItemKeys.contains(it.key())) return std::unexpected(std::string("invalid_library_request"));

            const std::string item = muzaiten::native::getString(obj, "item");
            const std::string listing = muzaiten::native::getString(obj, "listing");
            const std::string recording = muzaiten::native::getString(obj, "recording");
            const std::string title = muzaiten::native::getString(obj, "title");
            const std::string artist = muzaiten::native::getString(obj, "artist");
            const std::string albumArtist = muzaiten::native::getString(obj, "album_artist");
            const std::string album = muzaiten::native::getString(obj, "album");
            const std::string date = muzaiten::native::getString(obj, "date");
            const std::string codec = muzaiten::native::getString(obj, "codec");
            const std::string attribution = muzaiten::native::getString(obj, "source_attribution");

            if ((item.empty() && listing.empty()) || title.empty())
                return std::unexpected(std::string("invalid_library_request"));
            if (!validPlainText(item, 512, true) || !validPlainText(title, 512, false)
                || !validPlainText(artist) || !validPlainText(albumArtist) || !validPlainText(album)
                || !validPlainText(date, 64) || !validPlainText(codec, 64) || !validPlainText(attribution))
                return std::unexpected(std::string("invalid_library_request"));
            if (!listing.empty() && !validTypeId(listing, "listing"))
                return std::unexpected(std::string("invalid_library_request"));
            if (!recording.empty() && !validTypeId(recording, "recording"))
                return std::unexpected(std::string("invalid_library_request"));

            std::int64_t durationMs = 0, trackNumber = 0, discNumber = 0, sampleRate = 0, bitDepth = 0, channels = 0;
            if (const Json *v = muzaiten::native::findField(obj, "duration_ms"); v && !readNonNegativeInt(*v, durationMs))
                return std::unexpected(std::string("invalid_library_request"));
            if (const Json *v = muzaiten::native::findField(obj, "track_number"); v && !readNonNegativeInt(*v, trackNumber, 9999))
                return std::unexpected(std::string("invalid_library_request"));
            if (const Json *v = muzaiten::native::findField(obj, "disc_number"); v && !readNonNegativeInt(*v, discNumber, 999))
                return std::unexpected(std::string("invalid_library_request"));
            if (const Json *v = muzaiten::native::findField(obj, "sample_rate_hz"); v && !readNonNegativeInt(*v, sampleRate, 20000000))
                return std::unexpected(std::string("invalid_library_request"));
            if (const Json *v = muzaiten::native::findField(obj, "bit_depth"); v && !readNonNegativeInt(*v, bitDepth, 128))
                return std::unexpected(std::string("invalid_library_request"));
            if (const Json *v = muzaiten::native::findField(obj, "channels"); v && !readNonNegativeInt(*v, channels, 64))
                return std::unexpected(std::string("invalid_library_request"));

            std::string artRef, artSha;
            std::int64_t artW = 0, artH = 0;
            if (const Json *artVal = muzaiten::native::findField(obj, "artwork"); artVal && !artVal->is_null()) {
                if (!artVal->is_object())
                    return std::unexpected(std::string("invalid_library_request"));
                const Json &artObj = *artVal;
                static const std::unordered_set<std::string_view> allowedArtKeys{"ref", "sha256", "width", "height", "attribution"};
                for (auto it = artObj.begin(); it != artObj.end(); ++it)
                    if (!allowedArtKeys.contains(it.key())) return std::unexpected(std::string("invalid_library_request"));
                artRef = muzaiten::native::getString(artObj, "ref");
                if (!validPlainText(artRef, 512, false))
                    return std::unexpected(std::string("invalid_library_request"));
                if (artObj.contains("sha256")) {
                    artSha = muzaiten::native::getString(artObj, "sha256");
                    if (!validHex64(artSha)) return std::unexpected(std::string("invalid_library_request"));
                }
                if (const Json *v = muzaiten::native::findField(artObj, "width"); v && (!readNonNegativeInt(*v, artW, 16384) || artW <= 0))
                    return std::unexpected(std::string("invalid_library_request"));
                if (const Json *v = muzaiten::native::findField(artObj, "height"); v && (!readNonNegativeInt(*v, artH, 16384) || artH <= 0))
                    return std::unexpected(std::string("invalid_library_request"));
            }

            const std::string &mediaItem = item.empty() ? listing : item;
            const std::string mediaUri = MediaRef{extensionId, mediaItem}.toUri();

            auto body = object();
            auto display = object();
            setMember(display, "title", stringValue(title));
            setMember(display, "artist", stringValue(artist));
            setMember(display, "album", stringValue(album));
            setMember(display, "duration_ms", Value{static_cast<std::uint64_t>(durationMs)});
            setMember(body, "display", std::move(display));
            setMember(body, "recording", recording.empty() ? Value{} : stringValue(recording));
            setMember(body, "status", stringValue(recording.empty() ? "unresolved" : "resolved"));
            if (!listing.empty()) {
                setMember(body, "bound_to", stringValue(listing));
                cmd.listingIds.push_back(listing);
            }
            if (validTypeId(connectionId, "connection"))
                setMember(body, "connection", stringValue(connectionId));

            auto qFields = object();
            if (!albumArtist.empty()) setMember(qFields, "albumArtistName", stringValue(albumArtist));
            if (!date.empty()) setMember(qFields, "date", stringValue(date));
            if (!codec.empty()) setMember(qFields, "codec", stringValue(codec));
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
            setMember(privateHints, "extension", stringValue(extensionId));
            if (!connectionId.empty()) setMember(privateHints, "extension_connection", stringValue(connectionId));
            if (!listing.empty()) setMember(privateHints, "extension_listing", stringValue(listing));
            setMember(privateHints, "media_uri", stringValue(mediaUri));
            if (!attribution.empty()) setMember(privateHints, "source_attribution", stringValue(attribution));
            if (!artRef.empty()) {
                setMember(privateHints, "artwork_ref", stringValue(artRef));
                if (!artSha.empty()) setMember(privateHints, "artwork_sha256", stringValue(artSha));
                if (artW > 0) setMember(privateHints, "artwork_width", Value{static_cast<std::uint64_t>(artW)});
                if (artH > 0) setMember(privateHints, "artwork_height", Value{static_cast<std::uint64_t>(artH)});
            }

            auto encoded = encodeRecord(body);
            cmd.occurrences.push_back({{}, {std::move(encoded)}, encodeRecord(privateHints)});
        }
        parsed.coreCommand.body = QueueCommand{std::move(cmd)};
        return parsed;
    }

    if (commandName == "propose-link") {
        static const std::unordered_set<std::string_view> allowedArgs{"listing", "recording", "evidence"};
        for (auto it = args.begin(); it != args.end(); ++it)
            if (!allowedArgs.contains(it.key())) return std::unexpected(std::string("invalid_library_request"));

        const std::string listing = muzaiten::native::getString(args, "listing");
        const std::string recording = muzaiten::native::getString(args, "recording");
        if (!validTypeId(listing, "listing") || !validTypeId(recording, "recording"))
            return std::unexpected(std::string("invalid_library_request"));
        const Json *evidenceVal = muzaiten::native::findField(args, "evidence");
        if (!evidenceVal || !evidenceVal->is_object() || evidenceVal->empty())
            return std::unexpected(std::string("invalid_library_request"));

        auto cbor = jsonToCbor(*evidenceVal);
        if (!cbor) return std::unexpected(cbor.error());
        auto encoded = encodeRecord(*cbor);
        if (encoded.empty() || encoded.size() > 16384)
            return std::unexpected(std::string("invalid_library_request"));

        ProposeListingLink proposal;
        proposal.extension = extensionId;
        proposal.connection = connectionId;
        proposal.listing = listing;
        proposal.recording = recording;
        proposal.evidence = std::move(encoded);
        proposal.allowedServices = allowedServices;
        parsed.coreCommand.body = std::move(proposal);
        return parsed;
    }

    return std::unexpected(std::string("invalid_library_request"));
}

std::string mapCoreError(const CoreError &error)
{
    if (error.detail == "CORE-COMMAND-ID-REUSED") return "command_conflict";
    if (error.detail == "scope_denied") return "scope_denied";
    switch (error.code) {
    case CoreErrorCode::StaleRevision: return "stale_revision";
    case CoreErrorCode::Unheld: return "unknown_subject";
    case CoreErrorCode::Busy: return "extension_busy";
    case CoreErrorCode::Unopened:
    case CoreErrorCode::UnsafePath:
    case CoreErrorCode::Storage:
    case CoreErrorCode::RecoveryRequired:
    case CoreErrorCode::MigrationRequired: return "storage_unavailable";
    case CoreErrorCode::Cancelled: return "canceled";
    case CoreErrorCode::ResourceRefused: return "resource_limit";
    default: return "invalid_library_request";
    }
}

Json formatCommandReply(const ParsedCommand &parsed,
                        const CoreCommandOutcome &outcome,
                        const std::optional<ExtensionConnectionRef> &connection)
{
    Json reply = connection ? connection->toJson() : Json::object();
    reply["operation_id"] = parsed.operationId;
    if (outcome.acceptedFrontier)
        reply["revision"] = static_cast<std::int64_t>(*outcome.acceptedFrontier);
    reply["replayed"] = outcome.replayed;
    if (parsed.commandName == "enqueue") {
        Json occurrences = Json::array();
        for (const auto &id : outcome.occurrenceIds)
            occurrences.push_back(id);
        reply["occurrences"] = std::move(occurrences);
    } else if (parsed.commandName == "propose-link" && outcome.linkProposal) {
        reply["link"] = outcome.linkProposal->link;
        reply["evidence"] = outcome.linkProposal->evidence;
        reply["state"] = outcome.linkProposal->state;
    }
    return reply;
}

} // namespace ExtensionLibrary

#include "extensions/ExtensionHostInternal.h"
#include "domain/CoreStore.h"

namespace {
using muzaiten::extension_host_detail::approvalKey;
using muzaiten::extension_host_detail::containsStr;
using muzaiten::extension_host_detail::failure;
using muzaiten::extension_host_detail::grantFor;
using muzaiten::extension_host_detail::now;
using muzaiten::extension_host_detail::parseExtensionTrackObject;
using muzaiten::extension_host_detail::plainText;
using muzaiten::extension_host_detail::readApproval;

using muzaiten::native::Json;

bool hasControlChar(std::string_view text) noexcept
{
    std::size_t offset = 0;
    char32_t cp = 0;
    while (offset < text.size()) {
        offset += muzaiten::native::decodeUtf8(text, offset, cp);
        if (cp <= 0x1Fu || (cp >= 0x7Fu && cp <= 0x9Fu)) return true;
    }
    return false;
}

bool validListingField(std::string_view listing)
{
    if (listing.empty()) return true;
    if (listing.size() > 512 || !muzaiten::native::isValidUtf8(listing)
        || listing.find('\0') != std::string_view::npos || listing.find("://") != std::string_view::npos) {
        return false;
    }
    return !hasControlChar(listing);
}

bool validBoundedToken(std::string_view text, std::size_t maxUtf8Bytes)
{
    if (text.size() > maxUtf8Bytes || !muzaiten::native::isValidUtf8(text)
        || text.find('\0') != std::string_view::npos)
        return false;
    return !hasControlChar(text);
}

bool parseRadioPageObject(const std::string &extensionId, const ServiceRoutingTable *routing,
                          const Json &reply, ExtensionRadioPage &out)
{
    if (!reply.is_object()) return false;
    out.sessionId = muzaiten::native::getString(reply, "session_id");
    if (out.sessionId.empty() || out.sessionId.size() > 512) {
        return false;
    }
    out.title = plainText(muzaiten::native::getString(reply, "title"));
    out.nextCursor = muzaiten::native::getString(reply, "next_cursor");
    if (!validBoundedToken(out.nextCursor, 4096)) {
        return false;
    }
    const Json *tracksPtr = muzaiten::native::findField(reply, "tracks");
    if (!tracksPtr || !tracksPtr->is_array()) {
        return false;
    }
    if (tracksPtr->size() > 500) {
        return false;
    }
    const auto binding = ExtensionConnectionRef::read(reply);
    out.accountPin = binding ? binding->id : std::string{};
    out.tracks.reserve(tracksPtr->size());
    for (const auto &obj : *tracksPtr) {
        Track track;
        if (!parseExtensionTrackObject(extensionId, obj, track)) {
            return false;
        }
        const std::string item = muzaiten::native::getString(obj, "item");
        const std::string scope = muzaiten::native::trimUnicode(muzaiten::native::getString(obj, "scope"));
        const std::string service = muzaiten::native::trimUnicode(muzaiten::native::getString(obj, "service"));
        const std::string listing = muzaiten::native::trimUnicode(muzaiten::native::getString(obj, "listing"));
        if (!validListingField(listing)) {
            return false;
        }
        if (!listing.empty()) track.extensionListingId = listing;
        applyEffectiveActionItemScope(track, routing, extensionId, out.accountPin,
                                      scope, service, item, listing);
        out.tracks.push_back(std::move(track));
    }
    if (const Json *chipsPtr = muzaiten::native::findField(reply, "chips")) {
        if (!chipsPtr->is_array()) {
            return false;
        }
        if (chipsPtr->size() > 32) {
            return false;
        }
        for (const auto &obj : *chipsPtr) {
            const std::string chipId = muzaiten::native::getString(obj, "id");
            const std::string label = plainText(muzaiten::native::getString(obj, "label"));
            if (chipId.empty() || chipId.size() > 512 || label.empty()
                || muzaiten::native::countUtf8CodePoints(label) > 80) {
                return false;
            }
            out.chips.push_back({chipId, label, muzaiten::native::getBool(obj, "active", false)});
        }
    }
    return true;
}

static bool validPlaylistCursor(const Json *cursor)
{
    return cursor == nullptr || cursor->is_null()
        || (cursor->is_string() && !cursor->get_ref<const std::string &>().empty()
            && validBoundedToken(cursor->get_ref<const std::string &>(), 4096));
}
} // namespace

namespace muzaiten::extension_host_detail {

bool parseExtensionTrackObject(const std::string &extensionId, const Json &object, Track &out)
{
    if (!object.is_object()) return false;
    const std::string item = muzaiten::native::getString(object, "item");
    out.title = plainText(muzaiten::native::getString(object, "title"));
    if (item.empty() || item.size() > 512 || item.find('\0') != std::string::npos || out.title.empty()) {
        return false;
    }
    out.path = MediaRef{extensionId, item}.toUri();
    out.artistName = plainText(muzaiten::native::getString(object, "artist"));
    out.albumArtistName = plainText(muzaiten::native::getString(object, "album_artist"));
    out.albumTitle = plainText(muzaiten::native::getString(object, "album"));
    out.date = plainText(muzaiten::native::getString(object, "date"));
    out.codec = plainText(muzaiten::native::getString(object, "codec"));
    out.durationMs = std::max<std::int64_t>(0, muzaiten::native::getInt64(object, "duration_ms", 0));
    out.trackNumber = std::max(0, muzaiten::native::getInt(object, "track_number", 0));
    out.discNumber = std::max(0, muzaiten::native::getInt(object, "disc_number", 0));
    out.sampleRateHz = std::max(0, muzaiten::native::getInt(object, "sample_rate_hz", 0));
    out.bitDepth = std::max(0, muzaiten::native::getInt(object, "bit_depth", 0));
    out.channels = std::max(0, muzaiten::native::getInt(object, "channels", 0));
    if (const Json *artVal = muzaiten::native::findField(object, "artwork"); artVal && !artVal->is_null()) {
        if (const auto parsed = ExtensionArtworkDescriptor::parse(*artVal)) {
            out.extensionArtworkRef = parsed->ref;
            out.extensionArtworkSha256 = parsed->sha256Hex();
            out.extensionArtworkWidth = parsed->width.value_or(0);
            out.extensionArtworkHeight = parsed->height.value_or(0);
            out.extensionArtworkProvisional = parsed->provisional;
        }
    }
    const std::string likeStatus = muzaiten::native::toLowerAscii(plainText(muzaiten::native::getString(object, "like_status")));
    if (likeStatus == "like" || likeStatus == "dislike" || likeStatus == "indifferent") {
        out.extensionLikeStatus = likeStatus;
    }
    const std::string albumKey = plainText(muzaiten::native::getString(object, "album_key"));
    if (!albumKey.empty() && muzaiten::native::countUtf8CodePoints(albumKey) <= 512) out.extensionAlbumKey = albumKey;
    const std::string artistKey = plainText(muzaiten::native::getString(object, "artist_key"));
    if (!artistKey.empty() && muzaiten::native::countUtf8CodePoints(artistKey) <= 512) out.extensionArtistKey = artistKey;
    const std::string isrc = plainText(muzaiten::native::getString(object, "isrc"));
    if (!isrc.empty() && isrc.size() <= 32 && isrc.find("://") == std::string::npos)
        out.isrc = isrc;
    return true;
}

} // namespace muzaiten::extension_host_detail

bool ExtensionHost::Impl::registerLease(const MediaLease &lease)
{
    if (shuttingDown || lease.extensionId.empty() || lease.leaseId.empty()) return false;
    auto *entry = find(lease.extensionId);
    if (!entry || !live(*entry, lease.processGeneration) || entry->removing || entry->opening) return false;
    if (containsStr(entry->manifest.status.granted, "connections")) {
        if (!entry->binding || entry->binding->id != lease.connectionId
            || entry->binding->generation != lease.connectionGeneration)
            return false;
    }
    const auto existing = entry->leases.find(lease.leaseId);
    if (existing != entry->leases.end()) {
        if (existing->second.processGeneration == lease.processGeneration
            && (existing->second.occurrenceId != lease.occurrenceId
                || existing->second.connectionId != lease.connectionId
                || existing->second.connectionGeneration != lease.connectionGeneration))
            return false;
    } else if (lease.speculative) {
        const auto pendingForConn = static_cast<std::size_t>(std::ranges::count_if(
            entry->pendingLeaseResolves,
            [&](const auto &pair) { return pair.second == lease.connectionId; }));
        if (entry->leases.size() + pendingForConn
            >= static_cast<std::size_t>(entry->manifest.status.streamingCapacity.peakLiveLeases)) {
            return false;
        }
    }
    entry->leases[lease.leaseId] = lease;
    entry->idleSince = now();
    syncMaintenanceTimer();
    return true;
}

std::optional<std::uint64_t> ExtensionHost::Impl::beginRead(const PlayableSource &source, bool speculative)
{
    auto *entry = find(source.extensionId);
    if (!entry || !live(*entry, source.processGeneration) || entry->removing) return std::nullopt;
    if (speculative) {
        const auto &cap = entry->manifest.status.streamingCapacity;
        if (entry->readCount(source.connectionId) >= static_cast<std::size_t>(cap.concurrentReads)) return std::nullopt;
        if (source.lease.valid() && !entry->leases.contains(source.lease.leaseId)) return std::nullopt;
        if (cap.concurrentReads <= 1
            || entry->readCount(source.connectionId, true) >= static_cast<std::size_t>(cap.concurrentReads - 1))
            return std::nullopt;
    }
    const auto token = ++nextRequest;
    entry->readReservations[token] = {source.connectionId, source.queueOccurrenceId,
        source.lease.leaseId, source.processGeneration, speculative};
    return token;
}

void ExtensionHost::Impl::endRead(const std::string &extensionId, std::uint64_t reservation)
{
    if (auto *entry = find(extensionId)) entry->readReservations.erase(reservation);
    scheduleAutoUpdate();
}

void ExtensionHost::Impl::sendLeaseRelease(Entry &entry, const MediaLease &lease)
{
    if (!entry.process || !entry.process->ready() || !containsStr(entry.manifest.status.granted, "lease"))
        return;
    if (entry.generation != lease.processGeneration) return;
    Json params = {
        {"lease", lease.leaseId},
        {"occurrence", lease.occurrenceId},
    };
    if (!lease.connectionId.empty() && lease.connectionGeneration > 0) {
        params["connection"] = lease.connectionId;
        params["generation"] = lease.connectionGeneration;
    } else if (entry.binding) {
        const auto ctx = entry.binding->toJson();
        for (auto it = ctx.begin(); it != ctx.end(); ++it) params[it.key()] = it.value();
    }
    const auto reqId = ++nextRequest;
    entry.process->request(reqId, "lease.release", params, 2000, [](Async::Result<Json>) {}, 0, lease.speculative);
}

void ExtensionHost::Impl::releaseLease(const MediaLease &lease)
{
    if (lease.extensionId.empty() || lease.leaseId.empty()) return;
    auto *entry = find(lease.extensionId);
    if (!entry) return;
    const bool scopedConnections = containsStr(entry->manifest.status.granted, "connections");
    const auto it = entry->leases.find(lease.leaseId);
    if (it != entry->leases.end() && it->second.processGeneration == lease.processGeneration) {
        if (it->second.occurrenceId != lease.occurrenceId) return;
        if (scopedConnections
            && (it->second.connectionId != lease.connectionId || it->second.connectionGeneration != lease.connectionGeneration))
            return;
        entry->leases.erase(it);
        scheduleAutoUpdate();
    }
    if (!entry->enabled && !shuttingDown) return;
    if (scopedConnections) {
        if (!entry->binding || entry->binding->id != lease.connectionId
            || entry->binding->generation != lease.connectionGeneration)
            return;
    }
    if (entry->generation == lease.processGeneration && entry->process && entry->process->ready()) {
        sendLeaseRelease(*entry, lease);
        entry->idleSince = now();
    }
    syncMaintenanceTimer();
}

Async::RequestId ExtensionHost::Impl::checkLease(const MediaLease &lease, MediaResolver::CheckDone done)
{
    const auto reqId = ++nextRequest;
    const auto failCheck = [this, reqId, &done](std::string code) {
        post([reqId, code = std::move(code), cb = std::move(done)]() mutable {
            if (cb) cb({reqId, 0, Async::Status::Failed, {},
                        {std::move(code), "Extension playback lease is unavailable"}});
        });
        return reqId;
    };
    const std::string &extId = lease.extensionId;
    const std::string &leaseId = lease.leaseId;
    const std::string &connId = lease.connectionId;
    auto *entry = find(extId);
    if (shuttingDown || !entry || !live(*entry, lease.processGeneration) || entry->removing || entry->opening
        || !containsStr(entry->manifest.status.granted, "lease")) {
        return failCheck("lease_unavailable");
    }
    const auto held = entry->leases.find(leaseId);
    if (held == entry->leases.end() || held->second.processGeneration != lease.processGeneration
        || held->second.occurrenceId != lease.occurrenceId) {
        return failCheck("lease_unavailable");
    }
    if (containsStr(entry->manifest.status.granted, "connections")) {
        if (!entry->binding || entry->binding->id != connId
            || entry->binding->generation != lease.connectionGeneration)
            return failCheck("stale_connection");
    }
    Json params = {
        {"lease", lease.leaseId},
        {"occurrence", lease.occurrenceId},
    };
    if (entry->binding) {
        const auto ctx = entry->binding->toJson();
        for (auto it = ctx.begin(); it != ctx.end(); ++it) params[it.key()] = it.value();
    }
    requests[reqId] = extId;
    entry->idleSince = now();
    const std::uint64_t generation = lease.processGeneration;
    entry->process->request(reqId, "lease.check", params, 4000,
        [this, reqId, extId, leaseId, generation, done = std::move(done)](Async::Result<Json> reply) mutable {
            requests.erase(reqId);
            auto *current = find(extId);
            if (!reply.ok()) {
                if (current && current->generation == generation) current->leases.erase(leaseId);
                if (done) done({reqId, 0, Async::Status::Failed, {},
                                {reply.error.code.empty() ? std::string("lease_unavailable") : reply.error.code,
                                 "Extension playback lease is unavailable"}});
                return;
            }
            std::int64_t expiresAtMs = 0;
            const Json *expiresField = muzaiten::native::findField(*reply.value, "expires_at_ms");
            const bool validExpiry = expiresField && extensionPositiveInteger(*expiresField, expiresAtMs)
                && expiresAtMs > now() + 30000;
            if (!current || !live(*current, generation) || !current->leases.contains(leaseId) || !validExpiry) {
                if (current && current->generation == generation) current->leases.erase(leaseId);
                if (done) done({reqId, 0, Async::Status::Failed, {},
                                {"lease_unavailable",
                                 "Extension playback lease is unavailable"}});
                return;
            }
            current->leases[leaseId].expiresAtMs = expiresAtMs;
            current->idleSince = now();
            if (done) done({reqId, 0, Async::Status::Ok, LeaseCheckResult{expiresAtMs}, {}});
        });
    return reqId;
}

void ExtensionHost::Impl::invalidateLeases(Entry &entry, const std::string &leaseId, const std::string &reason,
                                           const std::string &connectionId)
{
    const std::string id = entry.manifest.status.id;
    if (leaseId.empty()) {
        const bool hadLeases = !entry.leases.empty();
        entry.leases.clear();
        if (hadLeases || reason == "extension_disabled"
            || reason == "signed_out"
            || reason == "connection_removed"
            || reason == "connection_replaced"
            || reason == "extension_exited") {
            mediaResolver.notifyLeaseInvalidated(id, connectionId, {}, reason);
        }
        return;
    }
    entry.leases.erase(leaseId);
    mediaResolver.notifyLeaseInvalidated(id, connectionId, leaseId, reason);
}

bool ExtensionHost::Impl::libraryRequestBinding(const Entry &entry, std::uint64_t generation, const Json &params,
                                                const std::string &capability, std::optional<ExtensionConnectionRef> &scopedOut,
                                                std::string &errorOut) const
{
    if (!containsStr(entry.manifest.status.granted, capability)) {
        errorOut = "capability_denied";
        return false;
    }
    const auto approved = readApproval(settings.setting(approvalKey(entry.manifest.status.id)));
    if (!containsStr(grantFor(entry.manifest, approved), capability)) {
        errorOut = "capability_denied";
        return false;
    }
    if (shuttingDown || !live(entry, generation) || entry.opening || entry.removing || entry.blocked) {
        errorOut = "extension_unavailable";
        return false;
    }
    if (containsStr(entry.manifest.status.granted, "connections")) {
        const auto ref = ExtensionConnectionRef::read(params);
        const auto *row = currentConnection(entry);
        if (!ref || entry.binding != ref || !row || row->status.ref != ref
            || row->fingerprint != approved.fingerprint) {
            errorOut = "stale_connection";
            return false;
        }
        scopedOut = ref;
    } else {
        scopedOut.reset();
    }
    return true;
}

void ExtensionHost::Impl::clearCheckedProvenance(Entry &entry)
{
    const std::string cachedPrefix = "ext-owner|0|" + entry.manifest.status.id + '|';
    {
        std::scoped_lock lock(publicCache->mutex);
        for (const auto &[key, _] : entry.publicProvenance)
            publicCache->checkedByOwnerKey.erase(key.cacheKey());
        std::erase_if(publicCache->cachedOrder, [&](const std::string &key) {
            if (!key.starts_with(cachedPrefix)) return false;
            publicCache->cachedByOwnerKey.erase(key);
            return true;
        });
    }
    entry.publicProvenance.clear();
    entry.publicProvenanceOrder.clear();
}

PublicMetadataCacheLookup ExtensionHost::Impl::makePublicCacheLookup(std::shared_ptr<const ServiceRoutingTable> routing) const
{
    return [state = publicCache, routing = std::move(routing)](const Track &track) -> std::optional<PublicExtensionMetadata> {
        if (track.extensionListing && track.extensionListing->accountScoped) return std::nullopt;
        std::vector<std::string> ownerKeys;
        if (const auto ref = MediaRef::fromUri(track.path); ref && !ref->extensionId.empty() && !ref->item.empty()) {
            ownerKeys.push_back(ExtensionTrackOwnerKey{
                ref->toUri(), ExtensionCatalogue::ObservationScope::Public, ref->extensionId, {}}.cacheKey());
        }
        if (routing && track.extensionListing && !track.extensionListing->accountScoped
            && !track.extensionListing->service.empty() && !track.extensionListing->key.empty()) {
            for (const auto &prov : routing->eligibleProviders(track.extensionListing->service)) {
                const std::string uri = MediaRef{prov.id, track.extensionListing->key}.toUri();
                const std::string key = ExtensionTrackOwnerKey{
                    uri, ExtensionCatalogue::ObservationScope::Public, prov.id, {}}.cacheKey();
                if (!containsStr(ownerKeys, key)) ownerKeys.push_back(key);
            }
        }
        if (ownerKeys.empty()) return std::nullopt;
        PublicExtensionMetadata out;
        std::scoped_lock lock(state->mutex);
        const auto merge = [&](const std::unordered_map<std::string, PublicExtensionMetadata> &map) {
            for (const std::string &key : ownerKeys) {
                if (const auto it = map.find(key); it != map.end()) {
                    if (out.title.empty() && !it->second.title.empty()) out.title = it->second.title;
                    if (out.durationMs <= 0 && it->second.durationMs > 0) out.durationMs = it->second.durationMs;
                    out.found |= it->second.found;
                }
            }
        };
        merge(state->checkedByOwnerKey);
        if (out.title.empty() || out.durationMs <= 0)
            merge(state->cachedByOwnerKey);
        if (!out.found && out.title.empty() && out.durationMs <= 0)
            return std::nullopt;
        out.found = true;
        return out;
    };
}

void ExtensionHost::Impl::requestLibraryRead(Entry &entry, std::uint64_t generation, const Json &params,
                                             const std::shared_ptr<ExtensionProcess::Incoming> &incoming,
                                             ExtensionProcess::IncomingReply reply)
{
    std::optional<ExtensionConnectionRef> scoped;
    std::string err;
    if (!libraryRequestBinding(entry, generation, params, "library.read", scoped, err)) {
        reply({}, err);
        return;
    }
    if (!hasCatalogueOwner()) {
        reply({}, "storage_unavailable");
        return;
    }
    const auto approved = readApproval(settings.setting(approvalKey(entry.manifest.status.id)));
    const bool allowFileLocators = containsStr(entry.manifest.status.granted, "library.files")
        && containsStr(grantFor(entry.manifest, approved), "library.files");
    auto parsed = ExtensionLibrary::parseReadRequest(params, allowFileLocators);
    if (!parsed) {
        reply({}, parsed.error());
        return;
    }
    if (libraryRead && !libraryRead->removed()) {
        reply({}, "extension_busy");
        return;
    }
    ExtensionLibrary::ReadPosition position;
    const std::string connId = scoped ? scoped->id : std::string{};
    const std::int64_t connGen = scoped ? scoped->generation : 0;
    if (!parsed->cursor.empty()) {
        ExtensionLibrary::CursorState state;
        if (const auto it = entry.libraryCursors.find(parsed->cursor); it != entry.libraryCursors.end()) {
            state = std::move(it->second);
            entry.libraryCursors.erase(it);
        }
        std::erase(entry.libraryCursorOrder, parsed->cursor);
        if (state.processGeneration != generation || state.connectionId != connId
            || state.connectionGeneration != connGen || state.queryDigest != parsed->queryDigest) {
            reply({}, "stale_cursor");
            return;
        }
        position = state.position;
    }
    std::vector<Track> liveQueue;
    if (parsed->query == ExtensionLibrary::ReadRequest::Query::QueueOccurrences && queueBridge.currentQueue)
        liveQueue = queueBridge.currentQueue();

    const auto corePath = catalogueOwner->ratingCorePath();
    const auto routing = q->serviceRouting();
    const auto publicLookup = makePublicCacheLookup(routing);
    const std::string id = entry.manifest.status.id;
    entry.idleSince = now();
    const muzaiten::native::Deadline deadline(750);
    const auto job = libraryRead = entry.libraryRead = std::make_shared<LibraryReadJob>(
        [corePath, id, connId, request = *parsed, position, allowFileLocators,
         liveQueue = std::move(liveQueue), routing, publicLookup, incoming, deadline](const std::atomic_bool &permit) {
            return ExtensionLibrary::executeRead(corePath, id, connId, request, position, allowFileLocators,
                liveQueue, [&] { return !permit || !incoming->active() || deadline.hasExpired(); },
                routing, publicLookup);
        });
    incoming->onRetired = [weak = std::weak_ptr(job)] {
        if (const auto active = weak.lock()) active->cancel();
    };
    job->start(*loop, alive.token(),
        [this, id, generation, scoped, connId, connGen, queryDigest = parsed->queryDigest,
         incoming, job, reply = std::move(reply)](LibraryReadResult result) mutable {
            auto *current = find(id);
            if (libraryRead == job) libraryRead.reset();
            if (current && current->libraryRead == job) current->libraryRead.reset();
            incoming->onRetired = {};
            if (shuttingDown) {
                checkShutdown();
                return;
            }
            if (!incoming->active()) return;
            if (!job->permitted() || !current || !live(*current, generation)
                || (scoped && (current->binding != scoped || current->opening || current->removing))) {
                reply({}, "stale_connection");
                return;
            }
            if (!result) {
                reply({}, result.error());
                return;
            }
            Json response = scoped ? scoped->toJson() : Json::object();
            response["revision"] = static_cast<std::int64_t>(result->revision);
            response["items"] = std::move(result->items);
            if (result->hasMore) {
                const std::string cursor = muzaiten::native::randomUuidV4();
                while (current->libraryCursorOrder.size() >= ExtensionLibrary::maxCursorsPerExtension) {
                    current->libraryCursors.erase(current->libraryCursorOrder.front());
                    current->libraryCursorOrder.pop_front();
                }
                current->libraryCursors[cursor] = {generation, connId, connGen, queryDigest, result->next};
                current->libraryCursorOrder.push_back(cursor);
                response["next"] = cursor;
            } else {
                response["next"] = nullptr;
            }
            current->idleSince = now();
            reply(std::move(response), {});
        });
}

void ExtensionHost::Impl::requestLibraryCommand(Entry &entry, std::uint64_t generation, const Json &params,
                                                const std::shared_ptr<ExtensionProcess::Incoming> &incoming,
                                                ExtensionProcess::IncomingReply reply)
{
    std::optional<ExtensionConnectionRef> scoped;
    std::string err;
    if (!libraryRequestBinding(entry, generation, params, "library.command", scoped, err)) {
        reply({}, err);
        return;
    }
    if (!hasCatalogueOwner()) {
        reply({}, "storage_unavailable");
        return;
    }
    const std::string id = entry.manifest.status.id;
    const std::string connId = scoped ? scoped->id : std::string{};
    auto parsed = ExtensionLibrary::parseCommandRequest(id, connId, params, entry.manifest.status.services);
    if (!parsed) {
        reply({}, parsed.error());
        return;
    }
    entry.idleSince = now();
    auto command = std::move(parsed->coreCommand);
    const bool playNext = parsed->playNext;
    muzaiten::domain::DomainCoordinator::QueueProjection project;
    if (parsed->commandName == "enqueue" && queueBridge.beginEnqueue)
        project = queueBridge.beginEnqueue(playNext);
    const auto submitted = catalogueOwner->submit(alive.token(), std::move(command),
        [this, id, generation, scoped, parsed = std::move(*parsed), incoming, reply]
        (muzaiten::domain::CoreResult<muzaiten::domain::CoreCommandOutcome> result) mutable {
            if (!incoming->active()) return;
            auto *current = find(id);
            if (!current || !live(*current, generation)
                || (scoped && (current->binding != scoped || current->opening || current->removing))) {
                reply({}, "stale_connection");
                return;
            }
            if (!result) {
                reply({}, ExtensionLibrary::mapCoreError(result.error()));
                return;
            }
            current->idleSince = now();
            reply(ExtensionLibrary::formatCommandReply(parsed, *result, scoped), {});
        }, project);
    if (!submitted) {
        if (project) project(nullptr);
        reply({}, ExtensionLibrary::mapCoreError(submitted.error()));
    }
}

Async::RequestId ExtensionHost::invokeAction(const std::string &id, const std::string &action, const Json &input,
                                             std::function<void(Async::Result<ActionResult>)> done)
{
    const auto *entry = d->find(id);
    const bool exists = entry && std::any_of(entry->manifest.status.actions.cbegin(), entry->manifest.status.actions.cend(),
                                             [&](const auto &a) { return a.id == action; });
    if (!exists || muzaiten::native::dumpJson(input).size() > 16384) {
        const auto request = ++d->nextRequest;
        d->post([done = std::move(done), request]() mutable {
            done({request, 0, Async::Status::Failed, {}, {"invalid_extension_action", "Invalid extension action or input"}});
        });
        return request;
    }
    const auto routing = serviceRouting();
    return d->request(id, "actions.invoke", Json{{"action", action}, {"input", input}},
        [id, routing, done = std::move(done)](Async::Result<Json> reply) mutable {
            Async::Result<ActionResult> result;
            result.request = reply.request; result.status = reply.status; result.error = reply.error;
            if (reply.ok()) {
                ActionResult actionResult;
                actionResult.kind = muzaiten::native::getString(*reply.value, "kind");
                bool valid = true;
                if (actionResult.kind == "message")
                    actionResult.message = plainText(muzaiten::native::getString(*reply.value, "text"));
                else if (actionResult.kind == "enqueue" || actionResult.kind == "play-next" || actionResult.kind == "play-now") {
                    const Json *itemsPtr = muzaiten::native::findField(*reply.value, "items");
                    valid = itemsPtr && itemsPtr->is_array() && itemsPtr->size() <= 5000;
                    const std::string connId = muzaiten::native::getString(*reply.value, "connection");
                    if (valid) {
                        for (const auto &object : *itemsPtr) {
                            if (!object.is_object()) { valid = false; break; }
                            const std::string item = muzaiten::native::getString(object, "item");
                            Track track;
                            track.title = plainText(muzaiten::native::getString(object, "title"));
                            if (item.empty() || item.size() > 512 || item.find('\0') != std::string::npos || track.title.empty()) { valid = false; break; }
                            track.path = MediaRef{id, item}.toUri();
                            track.artistName = plainText(muzaiten::native::getString(object, "artist"));
                            track.albumArtistName = plainText(muzaiten::native::getString(object, "album_artist"));
                            track.albumTitle = plainText(muzaiten::native::getString(object, "album"));
                            track.date = plainText(muzaiten::native::getString(object, "date"));
                            track.codec = plainText(muzaiten::native::getString(object, "codec"));
                            track.durationMs = std::max<std::int64_t>(0, muzaiten::native::getInt64(object, "duration_ms", 0));
                            track.trackNumber = std::max(0, muzaiten::native::getInt(object, "track_number", 0));
                            track.discNumber = std::max(0, muzaiten::native::getInt(object, "disc_number", 0));
                            track.sampleRateHz = std::max(0, muzaiten::native::getInt(object, "sample_rate_hz", 0));
                            track.bitDepth = std::max(0, muzaiten::native::getInt(object, "bit_depth", 0));
                            track.channels = std::max(0, muzaiten::native::getInt(object, "channels", 0));
                            const std::string scope = muzaiten::native::trimUnicode(muzaiten::native::getString(object, "scope"));
                            const std::string service = muzaiten::native::trimUnicode(muzaiten::native::getString(object, "service"));
                            const std::string listing = muzaiten::native::trimUnicode(muzaiten::native::getString(object, "listing"));
                            if (!validListingField(listing)) { valid = false; break; }
                            if (!listing.empty()) track.extensionListingId = listing;
                            applyEffectiveActionItemScope(track, routing.get(), id, connId,
                                                          scope, service, item, listing);
                            const std::string likeStatus = muzaiten::native::toLowerAscii(plainText(muzaiten::native::getString(object, "like_status")));
                            if (likeStatus == "like" || likeStatus == "dislike" || likeStatus == "indifferent") {
                                track.extensionLikeStatus = likeStatus;
                            }
                            const std::string albumKey = plainText(muzaiten::native::getString(object, "album_key"));
                            if (!albumKey.empty() && muzaiten::native::countUtf8CodePoints(albumKey) <= 512) track.extensionAlbumKey = albumKey;
                            const std::string artistKey = plainText(muzaiten::native::getString(object, "artist_key"));
                            if (!artistKey.empty() && muzaiten::native::countUtf8CodePoints(artistKey) <= 512) track.extensionArtistKey = artistKey;
                            const std::string isrc = plainText(muzaiten::native::getString(object, "isrc"));
                            if (!isrc.empty() && isrc.size() <= 32 && isrc.find("://") == std::string::npos)
                                track.isrc = isrc;
                            if (const Json *artVal = muzaiten::native::findField(object, "artwork");
                                artVal && !artVal->is_null()) {
                                if (const auto parsed = ExtensionArtworkDescriptor::parse(*artVal)) {
                                    track.extensionArtworkRef = parsed->ref;
                                    track.extensionArtworkSha256 = parsed->sha256Hex();
                                    track.extensionArtworkWidth = parsed->width.value_or(0);
                                    track.extensionArtworkHeight = parsed->height.value_or(0);
                                    track.extensionArtworkProvisional = parsed->provisional;
                                }
                            }
                            actionResult.tracks.push_back(std::move(track));
                        }
                    }
                } else valid = false;
                if (valid) result.value = std::move(actionResult);
                else {
                    result.status = Async::Status::Failed;
                    result.error = {"invalid_action_result", "Extension returned an invalid action result"};
                }
            }
            done(std::move(result));
        });
}

Async::RequestId ExtensionHost::listExtensionPlaylists(const std::string &id, const std::string &cursor,
                                                       std::function<void(Async::Result<ExtensionPlaylistList>)> done,
                                                       const std::string &accountPin)
{
    Json params = Json::object();
    if (!cursor.empty()) params["cursor"] = cursor;
    return d->requestTrackAction(id, "playlists.list", std::move(params), accountPin,
        [done = std::move(done)](Async::Result<Json> reply) mutable {
            Async::Result<ExtensionPlaylistList> result;
            result.request = reply.request; result.status = reply.status; result.error = reply.error;
            if (reply.ok()) {
                const Json *arrPtr = muzaiten::native::findField(*reply.value, "playlists");
                bool valid = arrPtr && arrPtr->is_array() && arrPtr->size() <= 500
                    && validPlaylistCursor(muzaiten::native::findField(*reply.value, "next"));
                std::unordered_set<std::string> ids;
                ExtensionPlaylistList list;
                list.nextCursor = muzaiten::native::getString(*reply.value, "next");
                if (valid) {
                    for (const auto &obj : *arrPtr) {
                        ExtensionPlaylistSummary summary;
                        summary.id = muzaiten::native::getString(obj, "id");
                        summary.title = plainText(muzaiten::native::getString(obj, "title"));
                        summary.revision = muzaiten::native::getString(obj, "revision");
                        summary.itemCount = muzaiten::native::getInt(obj, "item_count", -1);
                        summary.editable = muzaiten::native::getBool(obj, "editable", false);
                        if (muzaiten::native::trimUnicode(summary.id).empty() || summary.id.size() > 512 || summary.title.empty()
                            || summary.id.find('\0') != std::string::npos || ids.contains(summary.id)) {
                            valid = false;
                            break;
                        }
                        ids.insert(summary.id);
                        list.playlists.push_back(std::move(summary));
                    }
                }
                if (valid) result.value = std::move(list);
                else {
                    result.status = Async::Status::Failed;
                    result.error = {"invalid_playlist_list", "Extension returned an invalid playlist list"};
                }
            }
            done(std::move(result));
        });
}

Async::RequestId ExtensionHost::readExtensionPlaylist(const std::string &id, const std::string &playlistId, const std::string &cursor,
                                                      std::function<void(Async::Result<ExtensionPlaylistDetail>)> done,
                                                      const std::string &accountPin)
{
    Json params = {{"playlist_id", playlistId}};
    if (!cursor.empty()) params["cursor"] = cursor;
    const auto routing = serviceRouting();
    return d->requestTrackAction(id, "playlists.read", std::move(params), accountPin,
        [id, playlistId, routing, done = std::move(done)](Async::Result<Json> reply) mutable {
            Async::Result<ExtensionPlaylistDetail> result;
            result.request = reply.request; result.status = reply.status; result.error = reply.error;
            if (reply.ok()) {
                ExtensionPlaylistDetail detail;
                detail.playlistId = muzaiten::native::getString(*reply.value, "playlist_id");
                detail.title = plainText(muzaiten::native::getString(*reply.value, "title"));
                detail.revision = muzaiten::native::getString(*reply.value, "revision");
                detail.editable = muzaiten::native::getBool(*reply.value, "editable", false);
                detail.complete = muzaiten::native::getBool(*reply.value, "complete", false);
                detail.collectionKind = muzaiten::native::getString(*reply.value, "collection_kind");
                detail.ordering = muzaiten::native::getString(*reply.value, "ordering");
                const Json *total = muzaiten::native::findField(*reply.value, "total_count");
                detail.totalCount = total ? muzaiten::native::getInt(*total).value_or(-1) : -1;
                const Json *orderingsVal = muzaiten::native::findField(*reply.value, "available_orderings");
                bool orderingsValid = !orderingsVal || orderingsVal->is_null()
                    || (orderingsVal->is_array() && orderingsVal->size() <= 32);
                if (orderingsValid && orderingsVal && orderingsVal->is_array()) {
                    for (const auto &value : *orderingsVal) {
                        if (!value.is_string() || value.get_ref<const std::string &>().empty()
                            || !validBoundedToken(value.get_ref<const std::string &>(), 64)) {
                            orderingsValid = false;
                            break;
                        }
                        detail.availableOrderings.push_back(value.get<std::string>());
                    }
                }
                detail.nextCursor = muzaiten::native::getString(*reply.value, "next");
                const Json *itemsVal = muzaiten::native::findField(*reply.value, "items");
                bool valid = !playlistId.empty() && detail.playlistId == playlistId
                    && !muzaiten::native::trimUnicode(detail.revision).empty() && validBoundedToken(detail.revision, 512)
                    && validBoundedToken(detail.collectionKind, 64)
                    && validBoundedToken(detail.ordering, 64)
                    && orderingsValid
                    && validPlaylistCursor(muzaiten::native::findField(*reply.value, "next"))
                    && (!total || total->is_null() || detail.totalCount >= 0)
                    && itemsVal && itemsVal->is_array() && itemsVal->size() <= 5000;
                std::unordered_set<std::string> keys;
                const std::string connId = muzaiten::native::getString(*reply.value, "connection");
                if (valid) {
                    for (const auto &obj : *itemsVal) {
                        if (!obj.is_object()) { valid = false; break; }
                        ExtensionPlaylistItem entry;
                        entry.item = muzaiten::native::getString(obj, "item");
                        entry.occurrenceKey = muzaiten::native::getString(obj, "occurrence_key");
                        std::int64_t added = 0;
                        if (const Json *addedVal = muzaiten::native::findField(obj, "added_at_ms");
                            addedVal && extensionPositiveInteger(*addedVal, added)) {
                            entry.addedAtMs = added;
                        }
                        Json display = obj;
                        if (muzaiten::native::getString(display, "title").empty()) display["title"] = entry.item;
                        if (muzaiten::native::trimUnicode(entry.occurrenceKey).empty()
                            || entry.occurrenceKey.find('\0') != std::string::npos
                            || keys.contains(entry.occurrenceKey) || !parseExtensionTrackObject(id, display, entry.track)) {
                            valid = false;
                            break;
                        }
                        const std::string scope = muzaiten::native::trimUnicode(muzaiten::native::getString(obj, "scope"));
                        const std::string service = muzaiten::native::trimUnicode(muzaiten::native::getString(obj, "service"));
                        const std::string listing = muzaiten::native::trimUnicode(muzaiten::native::getString(obj, "listing"));
                        if (!validListingField(listing)) {
                            valid = false;
                            break;
                        }
                        if (!listing.empty()) entry.track.extensionListingId = listing;
                        applyEffectiveActionItemScope(entry.track, routing.get(), id, connId,
                                                      scope, service, entry.item, listing);
                        entry.track.queueOccurrenceId = entry.occurrenceKey;
                        keys.insert(entry.occurrenceKey);
                        detail.items.push_back(std::move(entry));
                    }
                }
                if (valid) result.value = std::move(detail);
                else {
                    result.status = Async::Status::Failed;
                    result.error = {"invalid_playlist_detail", "Extension returned an invalid playlist detail"};
                }
            }
            done(std::move(result));
        });
}

Async::RequestId ExtensionHost::applyExtensionPlaylistDiff(const std::string &id, const std::string &playlistId,
                                                           const std::string &expectedRevision,
                                                           const std::vector<ExtensionPlaylistDiffOp> &ops,
                                                           std::function<void(Async::Result<ExtensionPlaylistApplyResult>)> done,
                                                           const std::string &accountPin, bool confirmedReadd)
{
    Json params = Json::object();
    if (confirmedReadd) params["confirm_readd"] = true;
    if (!playlistId.empty()) params["playlist_id"] = playlistId;
    if (!expectedRevision.empty()) params["expected_revision"] = expectedRevision;
    Json opsArr = Json::array();
    for (const auto &op : ops) opsArr.push_back(op.toJson());
    params["ops"] = std::move(opsArr);
    return d->requestTrackAction(id, "playlists.apply_diff", std::move(params), accountPin,
        [playlistId, done = std::move(done)](Async::Result<Json> reply) mutable {
            Async::Result<ExtensionPlaylistApplyResult> result;
            result.request = reply.request; result.status = reply.status; result.error = reply.error;
            if (reply.ok()) {
                ExtensionPlaylistApplyResult applied;
                applied.playlistId = muzaiten::native::getString(*reply.value, "playlist_id");
                applied.revision = muzaiten::native::getString(*reply.value, "revision");
                bool valid = !applied.playlistId.empty() && !muzaiten::native::trimUnicode(applied.revision).empty()
                    && (playlistId.empty() || playlistId == applied.playlistId);
                std::unordered_set<std::string> seenKeys;
                if (const Json *keysVal = muzaiten::native::findField(*reply.value, "occurrence_keys")) {
                    if (!keysVal->is_array()) {
                        valid = false;
                    } else {
                        for (const auto &obj : *keysVal) {
                            const std::string item = muzaiten::native::getString(obj, "item");
                            const std::string occ = muzaiten::native::getString(obj, "occurrence_key");
                            if (item.empty() || occ.empty() || seenKeys.contains(occ)) { valid = false; break; }
                            seenKeys.insert(occ);
                            applied.occurrenceKeys.emplace_back(item, occ);
                        }
                    }
                }
                if (valid) result.value = std::move(applied);
                else {
                    result.status = Async::Status::Failed;
                    result.error = {"invalid_playlist_apply", "Extension returned an invalid playlist diff reply"};
                }
            }
            done(std::move(result));
        });
}

Async::RequestId ExtensionHost::sendTrackFeedback(const std::string &id, const std::string &item, const std::string &feedback,
                                                  std::function<void(Async::Result<ExtensionTrackFeedbackResult>)> done,
                                                  const std::string &connectionId)
{
    Json params = {{"item", item}, {"feedback", feedback}};
    if (!connectionId.empty()) params["connection"] = connectionId;
    return d->request(id, "track.feedback", params,
        [done = std::move(done)](Async::Result<Json> reply) mutable {
            Async::Result<ExtensionTrackFeedbackResult> result;
            result.request = reply.request; result.status = reply.status; result.error = reply.error;
            if (reply.ok()) {
                ExtensionTrackFeedbackResult fb{
                    muzaiten::native::getString(*reply.value, "item"),
                    muzaiten::native::getString(*reply.value, "feedback")
                };
                if (!fb.item.empty() && (fb.feedback == "like" || fb.feedback == "dislike" || fb.feedback == "clear")) {
                    result.value = std::move(fb);
                } else {
                    result.status = Async::Status::Failed;
                    result.error = {"invalid_feedback_reply", "Extension returned an invalid feedback reply"};
                }
            }
            done(std::move(result));
        });
}

bool ExtensionHost::canSendTrackFeedback(const std::string &extensionId) const
{
    const auto *entry = d->find(extensionId);
    return entry && entry->enabled
        && containsStr(entry->manifest.status.granted, "playlists.write");
}

bool ExtensionHost::extensionUsesConnections(const std::string &extensionId) const
{
    const auto routing = serviceRouting();
    const auto entry = routing->extension(extensionId);
    if (!entry) return false;
    // Verified grants determine whether a transport request needs an account binding.
    return routing->observationOwnersReady() ? entry->usesConnections : entry->hasAccountConnections();
}

std::string ExtensionHost::activeConnectionId(const std::string &extensionId) const
{
    const auto *entry = d->find(extensionId);
    if (!entry || !entry->enabled || !entry->binding || entry->opening || entry->removing
        || !entry->process || !entry->process->ready()) {
        return {};
    }
    return entry->binding->id;
}

Track::PersistedDisplayFields ExtensionHost::sharedExtensionDisplay(const Track &track) const
{
    const auto routing = serviceRouting();
    std::optional<muzaiten::domain::CoreStore> core;
    if (d->hasCatalogueOwner()) {
        if (auto opened = muzaiten::domain::CoreStore::open(d->catalogueOwner->ratingCorePath()))
            core.emplace(std::move(*opened));
    }
    return sharedExtensionDisplayFields(track, core ? &*core : nullptr, routing.get(),
                                        d->makePublicCacheLookup(routing));
}

PublicMetadataCacheLookup ExtensionHost::publicMetadataCacheLookup() const
{
    return d->makePublicCacheLookup(serviceRouting());
}

void ExtensionHost::notePublicTrackMetadata(const std::string &ownerCacheKey, const std::string &title, std::int64_t durationMs)
{
    if (!ownerCacheKey.starts_with("ext-owner|0|")) return;
    if (title.empty() && durationMs <= 0) return;
    constexpr std::size_t kMaxCachedPublicMetadata = 4096;
    std::scoped_lock lock(d->publicCache->mutex);
    if (!d->publicCache->cachedByOwnerKey.contains(ownerCacheKey)) {
        while (d->publicCache->cachedOrder.size() >= kMaxCachedPublicMetadata) {
            d->publicCache->cachedByOwnerKey.erase(d->publicCache->cachedOrder.front());
            d->publicCache->cachedOrder.pop_front();
        }
        d->publicCache->cachedOrder.push_back(ownerCacheKey);
    }
    auto &entry = d->publicCache->cachedByOwnerKey[ownerCacheKey];
    if (entry.title.empty() && !title.empty()) entry.title = title;
    if (entry.durationMs <= 0 && durationMs > 0) entry.durationMs = durationMs;
    entry.found = true;
}

ExtensionRadioSeed ExtensionHost::radioSeedFromTrack(const std::string &extensionId, const Track &seedTrack,
                                                     const std::string &accountPin) const
{
    const auto routing = serviceRouting();
    const auto extEntry = routing ? routing->extension(extensionId) : std::nullopt;
    const std::string targetConn = accountPin.empty() && extEntry ? extEntry->activeConnectionId : accountPin;
    std::unordered_set<std::string> allowedConnections;
    if (!targetConn.empty()) allowedConnections.insert(targetConn);
    if (extEntry && extEntry->activeConnectionId == targetConn) {
        if (!extEntry->activeAccountId.empty()) allowedConnections.insert(extEntry->activeAccountId);
        for (const std::string &cid : extEntry->activeAccountConnectionIds) {
            if (!cid.empty()) allowedConnections.insert(cid);
        }
    }
    std::optional<muzaiten::domain::CoreStore> core;
    if (d->hasCatalogueOwner()) {
        if (auto opened = muzaiten::domain::CoreStore::open(d->catalogueOwner->ratingCorePath()))
            core.emplace(std::move(*opened));
    }
    const auto display = extensionFacingDisplayFields(
        seedTrack, extensionId, targetConn, allowedConnections,
        core ? &*core : nullptr, routing.get(), d->makePublicCacheLookup(routing));
    const bool isExtensionRow = seedTrack.hasServiceSource() || !seedTrack.extensionListingId.empty();
    ExtensionRadioSeed seed;
    seed.kind = "track";
    seed.title = (!isExtensionRow && display.title.empty()) ? seedTrack.filename : display.title;
    seed.artist = display.artistName.empty() ? display.albumArtistName : display.artistName;
    seed.album = display.albumTitle;
    seed.durationMs = display.durationMs;
    return seed;
}

Async::RequestId ExtensionHost::startExtensionRadio(const std::string &id, const ExtensionRadioSeed &seed, const std::string &chip,
                                                    std::function<void(Async::Result<ExtensionRadioPage>)> done,
                                                    const std::string &accountPin)
{
    Json params = {{"seed", seed.toJson()}};
    if (!chip.empty()) params["chip"] = chip;
    const auto routing = serviceRouting();
    const auto route = routing->extension(id);
    const auto pin = accountPin.empty() && route ? route->activeConnectionId : accountPin;
    return d->requestTrackAction(id, "radio.start", std::move(params), pin,
        [id, routing, done = std::move(done)](Async::Result<Json> reply) mutable {
            Async::Result<ExtensionRadioPage> result;
            result.request = reply.request; result.status = reply.status; result.error = reply.error;
            if (reply.ok()) {
                ExtensionRadioPage page;
                if (parseRadioPageObject(id, routing.get(), *reply.value, page)) result.value = std::move(page);
                else {
                    result.status = Async::Status::Failed;
                    result.error = {"invalid_radio_reply", "Extension returned an invalid radio page"};
                }
            }
            done(std::move(result));
        }, extensionUsesConnections(id));
}

Async::RequestId ExtensionHost::nextExtensionRadio(const std::string &id, const std::string &sessionId, const std::string &cursor,
                                                   std::function<void(Async::Result<ExtensionRadioPage>)> done,
                                                   const std::string &accountPin)
{
    Json params = {{"session_id", sessionId}, {"cursor", cursor}};
    const auto routing = serviceRouting();
    return d->requestTrackAction(id, "radio.next", std::move(params), accountPin,
        [id, routing, done = std::move(done)](Async::Result<Json> reply) mutable {
            Async::Result<ExtensionRadioPage> result;
            result.request = reply.request; result.status = reply.status; result.error = reply.error;
            if (reply.ok()) {
                ExtensionRadioPage page;
                if (parseRadioPageObject(id, routing.get(), *reply.value, page)) result.value = std::move(page);
                else {
                    result.status = Async::Status::Failed;
                    result.error = {"invalid_radio_reply", "Extension returned an invalid radio continuation"};
                }
            }
            done(std::move(result));
        }, extensionUsesConnections(id));
}

Async::RequestId ExtensionHost::tuneExtensionRadio(const std::string &id, const std::string &sessionId, const std::string &chip,
                                                   std::function<void(Async::Result<ExtensionRadioPage>)> done,
                                                   const std::string &accountPin)
{
    Json params = {{"session_id", sessionId}, {"chip", chip}};
    const auto routing = serviceRouting();
    return d->requestTrackAction(id, "radio.tune", std::move(params), accountPin,
        [id, routing, done = std::move(done)](Async::Result<Json> reply) mutable {
            Async::Result<ExtensionRadioPage> result;
            result.request = reply.request; result.status = reply.status; result.error = reply.error;
            if (reply.ok()) {
                ExtensionRadioPage page;
                if (parseRadioPageObject(id, routing.get(), *reply.value, page)) result.value = std::move(page);
                else {
                    result.status = Async::Status::Failed;
                    result.error = {"invalid_radio_reply", "Extension returned an invalid radio tune reply"};
                }
            }
            done(std::move(result));
        }, extensionUsesConnections(id));
}
